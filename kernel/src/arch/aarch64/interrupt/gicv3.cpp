//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#include <arch/aarch64/interrupt/gicv3.h>
#include <arch/aarch64/asm/regs.h>
#include <klib/klib.h>
#include <klib/kprintf.h>

// ---------------------------------------------------------------------------
// GICv3 bring-up for the QEMU virt machine (Cortex-A72).
//
// Distributor: 0x08000000; redistributor frames start at 0x080a0000, one
// 128 KiB frame per core, indexed by MPIDR_EL1 Aff0 (QEMU virt layout:
// Aff0 = core index). Only the current CPU's own redistributor is touched
// here: a frame for a non-present core is not decoded by QEMU and reading it
// aborts, so an SMP-sized loop over fixed MAX_CPUS is unsafe on -smp 1.
// Other cores wake their own RD from the secondary entry via
// gicv3_init_this_cpu().
//
// Register accesses go through the HHDM direct-map window; device mapping is
// owned by the VMM layer.
// ---------------------------------------------------------------------------

#define GICD_CTLR          0x0000
#define GICD_TYPE          0x0004
#define GICD_IGROUPR0      0x0080
#define GICD_ISENABLER0    0x0100
#define GICD_ICENABLER0    0x0180

#define GICR_CTLR          0x0000
#define GICR_WAKER         0x0014
#define GICR_IGROUPR0      0x0080
#define GICR_ISENABLER0    0x0100
#define GICR_ICENABLER0    0x0180

// Each redistributor has two 64 KiB frames: the RD frame (offset 0x00000) and
// the SGI/PPI frame (offset 0x10000). PPI/SGI enable/group registers live in
// the SGI frame.
#define GICR_SGI_FRAME     0x10000

#define GICD_CTLR_ARE_NS       (1U << 4)
#define GICD_CTLR_ENABLE_G1NS  (1U << 1)

#define GICR_WAKER_SLEEP       (1U << 1)
#define GICR_WAKER_CHILD_ASLEEP (1U << 2)

static inline volatile uint32_t *gicd_reg(uint32_t off) {
    return (volatile uint32_t *)HIGHER_HALF((uintptr_t)(GICV3_GICD_BASE + off));
}

// Core index from MPIDR_EL1 Aff0 (QEMU virt: Aff0 = core index).
static inline uint32_t gicr_current_aff0(void) {
    return (uint32_t)(read_mpidr_el1() & 0xFFu);
}

static inline volatile uint32_t *gicr_rd_reg(uint32_t aff0, uint32_t off) {
    uint64_t pa = GICV3_GICR_BASE + (uint64_t)aff0 * GICV3_GICR_STRIDE + off;
    return (volatile uint32_t *)HIGHER_HALF((uintptr_t)pa);
}

static inline volatile uint32_t *gicr_sgi_reg(uint32_t aff0, uint32_t off) {
    uint64_t pa = GICV3_GICR_BASE + (uint64_t)aff0 * GICV3_GICR_STRIDE +
                  GICR_SGI_FRAME + off;
    return (volatile uint32_t *)HIGHER_HALF((uintptr_t)pa);
}

static inline uint32_t gic_read32(volatile uint32_t *p) {
    uint32_t v = *p;
    asm volatile("dsb sy" ::: "memory");
    return v;
}

static inline void gic_write32(volatile uint32_t *p, uint32_t v) {
    asm volatile("dsb sy" ::: "memory");
    *p = v;
    asm volatile("dsb sy" ::: "memory");
}

// Per-CPU GICv3 system interface setup.
static void gicv3_cpuif_init(void) {
    // ICC_SRE_EL1: enable system register interface (SRE = 1).
    asm volatile("msr icc_sre_el1, %0" :: "r"(1ULL));
    // Priority mask: accept all priorities.
    asm volatile("msr icc_pmr_el1, %0" :: "r"(0xFFULL));
    // Enable Group 1 non-secure interrupts on this CPU.
    asm volatile("msr icc_igrpen1_el1, %0" :: "r"(1ULL));
    asm volatile("isb");
}

// Wake this CPU's own redistributor and wait until its children are awake.
static void gicv3_init_rd(uint32_t aff0) {
    volatile uint32_t *waker = gicr_rd_reg(aff0, GICR_WAKER);
    uint32_t w = gic_read32(waker);
    gic_write32(waker, w & ~GICR_WAKER_SLEEP);
    do {
        asm volatile("nop");
        w = gic_read32(waker);
    } while (w & GICR_WAKER_CHILD_ASLEEP);
}

// Per-CPU GICv3 bring-up: wake own RD and enable the CPU interface. Called
// by the boot core from gicv3_init() and by each secondary core from its
// secondary entry.
void gicv3_init_this_cpu(void) {
    gicv3_init_rd(gicr_current_aff0());
    gicv3_cpuif_init();
}

void gicv3_init(void) {
    // Distributor: enable Group 1 non-secure with affinity routing (ARE_NS).
    gic_write32(gicd_reg(GICD_CTLR), GICD_CTLR_ARE_NS | GICD_CTLR_ENABLE_G1NS);

    // Boot core: bring up only its own redistributor + CPU interface.
    gicv3_init_this_cpu();
    kinfoln("[gicv3] distributor + local redistributor initialised");
}

void gic_enable_irq(uint32_t intid) {
    uint32_t reg = intid / 32;
    uint32_t bit = 1U << (intid % 32);

    if (intid < 32) {
        // SGI / PPI: current CPU's local redistributor SGI frame.
        uint32_t aff0 = gicr_current_aff0();
        gic_write32(gicr_sgi_reg(aff0, GICR_IGROUPR0 + reg * 4),
                     gic_read32(gicr_sgi_reg(aff0, GICR_IGROUPR0 + reg * 4)) | bit);
        gic_write32(gicr_sgi_reg(aff0, GICR_ISENABLER0 + reg * 4), bit);
    } else {
        // SPI: distributor.
        gic_write32(gicd_reg(GICD_IGROUPR0 + reg * 4),
                     gic_read32(gicd_reg(GICD_IGROUPR0 + reg * 4)) | bit);
        gic_write32(gicd_reg(GICD_ISENABLER0 + reg * 4), bit);
    }
    asm volatile("dsb sy" ::: "memory");
}

void gic_disable_irq(uint32_t intid) {
    uint32_t reg = intid / 32;
    uint32_t bit = 1U << (intid % 32);

    if (intid < 32) {
        uint32_t aff0 = gicr_current_aff0();
        gic_write32(gicr_sgi_reg(aff0, GICR_ICENABLER0 + reg * 4), bit);
    } else {
        gic_write32(gicd_reg(GICD_ICENABLER0 + reg * 4), bit);
    }
    asm volatile("dsb sy" ::: "memory");
}

uint32_t gic_ack(void) {
    uint64_t v;
    asm volatile("mrs %0, icc_iar1_el1" : "=r"(v));
    return (uint32_t)(v & 0x3FFU);
}

void gic_eoi(uint32_t intid) {
    asm volatile("msr icc_eoir1_el1, %0" :: "r"((uint64_t)intid));
}
