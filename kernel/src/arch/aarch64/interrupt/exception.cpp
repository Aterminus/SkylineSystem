//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#include <arch/aarch64/interrupt/exception.h>
#include <arch/aarch64/interrupt/gicv3.h>
#include <arch/aarch64/time/timer.h>
#include <klib/kprintf.h>
#include <klib/klib.h>

// ---------------------------------------------------------------------------
// AArch64 exception dispatch. Register VBAR_EL1 is installed by the asm
// trampoline in vectors.S; this file owns the C-side decode and IRQ routing.
// ---------------------------------------------------------------------------

static const char *ec_name(uint8_t ec) {
    switch (ec) {
    case AARCH64_EC_UNKNOWN:          return "unknown/unknown reason";
    case AARCH64_EC_SVC_AARCH64:     return "SVC (AArch64)";
    case AARCH64_EC_SVC_AARCH32:     return "SVC (AArch32)";
    case AARCH64_EC_INSN_ABT_LOWEL:   return "instruction abort (lower EL)";
    case AARCH64_EC_INSN_ABT_CUREL:   return "instruction abort (current EL)";
    case AARCH64_EC_DATA_ABT_LOWEL:   return "data abort (lower EL)";
    case AARCH64_EC_DATA_ABT_CUREL:   return "data abort (current EL)";
    case AARCH64_EC_SERROR:           return "SError";
    case AARCH64_EC_BREAKPOINT_LOWEL: return "breakpoint (lower EL)";
    case AARCH64_EC_BREAKPOINT_CUREL: return "breakpoint (current EL)";
    default:                          return "reserved/other";
    }
}

// Weak SVC hook: module D may override with a strong syscall dispatcher.
// SVC ABI: x8 = number, x0..x5 = args, x0 = return value.
extern "C" __attribute__((weak))
long aarch64_svc_dispatch(trap_frame_t *tf) {
    (void)tf;
    kerrorln("[svc] weak default: unhandled SVC nr=%lu", tf->x[8]);
    return -1;
}

extern "C" void aarch64_el1_sync_handler(trap_frame_t *tf) {
    uint64_t esr  = tf->esr_el1;
    uint8_t  ec   = (uint8_t)((esr >> 26) & 0x3F);
    uint32_t iss  = (uint32_t)(esr & 0x01FFFFFFU);

    if (ec == AARCH64_EC_SVC_AARCH64 || ec == AARCH64_EC_SVC_AARCH32) {
        long rc = aarch64_svc_dispatch(tf);
        tf->x[0] = (uint64_t)rc;
        return;
    }

    kerrorln("[sync] EC=0x%02x (%s) ISS=0x%05x", ec, ec_name(ec), iss);
    kerrorln("[sync] ELR_EL1=0x%lx SPSR_EL1=0x%lx FAR_EL1=0x%lx",
             tf->elr_el1, tf->spsr_el1, tf->far_el1);
    Panic("aarch64 synchronous exception");
}

extern "C" void aarch64_el1_irq_handler(trap_frame_t *tf) {
    (void)tf;
    uint32_t intid = gic_ack();

    if (intid == GICV3_INTID_TIMER_PPI) {
        aarch64_timer_irq_handler();
    } else if (intid < GICV3_INTID_SPURIOUS) {
        kerrorln("[irq] unhandled INTID=%u", intid);
    }

    gic_eoi(intid);
}

extern "C" void aarch64_el1_fiq_handler(trap_frame_t *tf) {
    kerrorln("[fiq] ELR_EL1=0x%lx ESR_EL1=0x%lx", tf->elr_el1, tf->esr_el1);
    Panic("aarch64 FIQ");
}

extern "C" void aarch64_el1_serror_handler(trap_frame_t *tf) {
    kerrorln("[serror] ELR_EL1=0x%lx ESR_EL1=0x%lx FAR_EL1=0x%lx",
             tf->elr_el1, tf->esr_el1, tf->far_el1);
    Panic("aarch64 SError");
}

// Bring-up self test: GICv3 + 100 Hz generic timer, IRQ unmasked. Invoked from
// the A bring-up chain after "KERNEL STARTED!"; safe to leave uncalled.
extern "C" void aarch64_irq_selftest(void) {
    kinfoln("[irq] selftest: GICv3 + generic timer @100 Hz");
    gicv3_init();
    aarch64_timer_init(100);
    // Unmask the IRQ (I) bit in DAIF.
    asm volatile("msr daifclr, #(1 << 1)");
}
