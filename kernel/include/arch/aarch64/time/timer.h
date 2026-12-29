//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#pragma once
#ifndef _AARCH64_TIMER_H
#define _AARCH64_TIMER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Start the EL1 physical timer at `hz` ticks per second and unmask its PPI.
void aarch64_timer_init(uint32_t hz);

// Interrupt handler registered for GIC INTID 30. Re-arms the timer and bumps
// the tick counter.
void aarch64_timer_irq_handler(void);

// Number of timer interrupts since boot.
uint64_t aarch64_uptime_ticks(void);

// Free-running physical counter (CNTPCT_EL0), in timer clock cycles.
uint64_t aarch64_now_cycles(void);

#ifdef __cplusplus
}
#endif

#endif // _AARCH64_TIMER_H
