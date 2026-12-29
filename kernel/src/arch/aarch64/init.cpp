//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

#include <stdint.h>
#include <stddef.h>
#include <boot/skyboot.h>
#include <klib/kprintf.h>
#include <klib/klib.h>
#include <klib/serial.h>
#include <arch/pinc.h>
#include <arch/aarch64/cpu/features.h>
#include <arch/aarch64/asm/regs.h>
#include <arch/aarch64/asm/tcr.h>
#include <arch/aarch64/asm/mair.h>
#include <mem/pmm.h>
#include <arch/aarch64/vmm/vmm.h>
#include <arch/aarch64/interrupt/exception.h>

// kprintf.cpp references this flag to select the console path.
uint32_t PrintFSERIAL = 0;

// skyboot_boot_info_ptr is owned here on aarch64; the x86_64 path defines it
// in arch/x86_64/start.S. main.cpp only takes an extern reference.
extern "C" struct skyboot_info *skyboot_boot_info_ptr = nullptr;

// hhdm_offset is defined in main.cpp (shared with the x86_64 build); klib.h
// carries the extern declaration, so this file only assigns it.
#define HHDM_OFFSET 0xffff000000000000ULL

// ---------------------------------------------------------------------------
// Early MMU bootstrap (weak default; module C supplies the strong definition).
//
// Minimal 48-bit / 4 KiB granule setup:
//   TTBR0: identity map RAM 0x40000000..0x7fffffff (Normal WB) and the
//          device window 0x00000000..0x3fffffff (Device nGnRnE).
//   TTBR1: kernel high half 0xffffffff80000000 -> phys 0x40000000 (1 GiB).
// ---------------------------------------------------------------------------
static uint64_t boot_ttbr0_l0[512] __attribute__((aligned(4096)));
static uint64_t boot_ttbr0_l1[512] __attribute__((aligned(4096)));
static uint64_t boot_ttbr1_l0[512] __attribute__((aligned(4096)));
static uint64_t boot_ttbr1_l1[512] __attribute__((aligned(4096)));

#define PT_VALID      (1ULL << 0)
#define PT_TABLE      (1ULL << 1)
#define PT_BLOCK      (0ULL << 1)
#define PT_AF         (1ULL << 10)
#define PT_SH_INNER   (3ULL << 8)
#define PT_ATTR(attr) ((uint64_t)(attr) << 2)

static uint64_t block_desc(uint64_t phys, uint64_t attr)
{
    return (phys & ~0x3FFFFFFFULL) | PT_VALID | PT_BLOCK | PT_AF |
           PT_SH_INNER | PT_ATTR(attr);
}

__attribute__((weak)) void aarch64_mmu_bootstrap(uint64_t dtb_pa)
{
    (void)dtb_pa;

    // TTBR0 identity mapping.
    boot_ttbr0_l0[0] = ((uint64_t)boot_ttbr0_l1 & 0x000FFFFFFFFFF000ULL) |
                       PT_VALID | PT_TABLE;
    boot_ttbr0_l1[0] = block_desc(0x00000000ULL, 1); // Device nGnRnE
    boot_ttbr0_l1[1] = block_desc(0x40000000ULL, 0); // Normal WB RAM

    // TTBR1 high-half kernel mapping.
    const uint64_t kernel_va = 0xffffffff80000000ULL;
    const uint64_t l0_idx = (kernel_va >> 39) & 0x1ff;
    const uint64_t l1_idx = (kernel_va >> 30) & 0x1ff;
    boot_ttbr1_l0[l0_idx] = ((uint64_t)boot_ttbr1_l1 & 0x000FFFFFFFFFF000ULL) |
                            PT_VALID | PT_TABLE;
    boot_ttbr1_l1[l1_idx] = block_desc(0x40000000ULL, 0);

    // MAIR: attr0 = Normal WB, attr1 = Device nGnRnE.
    write_mair_el1(0x00000000000000FFULL);

    uint64_t tcr = 0;
    tcr |= 16ULL << 0;    // T0SZ = 16 (48-bit VA)
    tcr |= 16ULL << 16;   // T1SZ = 16
    tcr |= 0ULL << 14;    // TG0 = 4 KiB
    tcr |= 2ULL << 30;   // TG1 = 4 KiB
    tcr |= 3ULL << 12;   // SH0 inner shareable
    tcr |= 1ULL << 8;    // IRGN0
    tcr |= 1ULL << 10;   // ORGN0
    tcr |= 3ULL << 28;   // SH1 inner shareable
    tcr |= 1ULL << 24;    // IRGN1
    tcr |= 1ULL << 26;   // ORGN1
    tcr |= 2ULL << 32;   // IPS = 40-bit
    tcr_el1_write(tcr);

    write_ttbr_el1(0, (uint64_t)boot_ttbr0_l0);
    write_ttbr_el1(1, (uint64_t)boot_ttbr1_l0);

    asm volatile("isb" ::: "memory");
    asm volatile("tlbi vmalle1is" ::: "memory");
    asm volatile("isb" ::: "memory");

    uint64_t sctlr;
    asm volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= (1ULL << 0);  // M: MMU enable
    sctlr |= (1ULL << 12); // I: instruction cache
    sctlr |= (1ULL << 2);  // C: data cache
    sctlr &= ~(1ULL << 1); // A: alignment check off
    asm volatile("msr sctlr_el1, %0" :: "r"(sctlr));
    asm volatile("isb" ::: "memory");
}

// Module C parses the DTB and fills skyboot_boot_info_ptr. The weak default
// leaves it NULL; a strong definition overrides this once it lands.
__attribute__((weak)) void aarch64_bootinfo_init(uint64_t dtb_pa)
{
    (void)dtb_pa;
}

// Module B installs the exception vector table; the weak no-op keeps the link
// green if its objects are not yet present.
__attribute__((weak)) void aarch64_exception_init(void)
{
}

void aarch64_init(void);

// ---------------------------------------------------------------------------
// High-half C entry. Reached from start.S after the MMU bootstrap.
// ---------------------------------------------------------------------------
extern "C" void aarch64_high_entry(uint64_t dtb_pa)
{
    hhdm_offset = HHDM_OFFSET;

    // Bring the PL011 console up before any milestone print; Serial::Write on
    // aarch64 routes through pl011_putc once SerialWorks is set.
    Serial::Init();

    aarch64_bootinfo_init(dtb_pa);

    aarch64_init();
}

void aarch64_init(void)
{
    WELCOME_AARCH64;
    CollectCPUFeatures();
    kpokln("Collected CPU Features in aarch64 architecture.!");
    kinfoln("Current EL:%d", GetCurrentEL());

    // PMM/VMM consume the bootinfo built by module C. When it is not ready
    // yet, skip the subsystems cleanly instead of dereferencing NULL.
    if (skyboot_boot_info_ptr != nullptr) {
        InitFunc("PMM", PMM::Init());
        InitFunc("VMM", VMM::Init());
    } else {
        kwarnln("PMM/VMM: bootinfo not ready, skipping early init");
    }

    aarch64_exception_init();

    // Module D hooks: SMP bring-up (PSCI CPU_ON) + SVC self-test. Weak so the
    // link stays clean before the smp/syscall objects are wired into the image.
    extern void aarch64_smp_selftest(void) __attribute__((weak));
    extern void aarch64_syscall_selftest(void) __attribute__((weak));
    if (aarch64_smp_selftest != NULL) {
        aarch64_smp_selftest();
    } else if (aarch64_syscall_selftest != NULL) {
        aarch64_syscall_selftest();
    }

    kpokln("KERNEL STARTED!");

    // Module B hook: GICv3 + CNTP timer interrupt self-test. Weak so the link
    // stays clean before the interrupt/timer objects are wired into the image.
    extern void aarch64_irq_selftest(void) __attribute__((weak));
    if (aarch64_irq_selftest != NULL) {
        aarch64_irq_selftest();
    }

    for (;;) {
        asm volatile("wfi");
    }
}
