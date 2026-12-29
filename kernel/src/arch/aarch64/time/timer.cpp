//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#include <arch/aarch64/time/timer.h>
#include <arch/aarch64/interrupt/gicv3.h>
#include <klib/kprintf.h>

// ---------------------------------------------------------------------------
// ARM generic timer (EL1 physical timer, CNTP_*). PPI INTID 30.
// ---------------------------------------------------------------------------

static volatile uint64_t g_ticks = 0;
static uint64_t g_timer_interval = 0;

// Optional scheduler tick hook; module D may supply a strong definition.
extern "C" __attribute__((weak))
void aarch64_sched_tick_hook(void) {
}

uint64_t aarch64_now_cycles(void) {
    uint64_t v;
    asm volatile("mrs %0, cntpct_el0" : "=r"(v));
    return v;
}

void aarch64_timer_init(uint32_t hz) {
    uint64_t freq;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(freq));

    g_timer_interval = freq / hz;

    // CNTP_CTL_EL0: bit0 ENABLE=1, bit1 IMASK=0, bit2 ISTATUS read-only.
    asm volatile("msr cntp_tval_el0, %0" :: "r"((uint64_t)(uint32_t)g_timer_interval));
    asm volatile("msr cntp_ctl_el0, %0" :: "r"(1ULL));

    gic_enable_irq(GICV3_INTID_TIMER_PPI);
    kinfoln("[timer] CNTFRQ=%lu interval=%lu target=%u Hz",
            freq, g_timer_interval, hz);
}

void aarch64_timer_irq_handler(void) {
    g_ticks++;

    // Re-arm one-shot interval timer.
    asm volatile("msr cntp_tval_el0, %0" :: "r"(g_timer_interval));

    aarch64_sched_tick_hook();

    // Bring-up heartbeat: one line per second at 100 Hz.
    if ((g_ticks % 100) == 0) {
        kinfoln("[timer] tick=%lu", g_ticks);
    }
}

uint64_t aarch64_uptime_ticks(void) {
    return g_ticks;
}
