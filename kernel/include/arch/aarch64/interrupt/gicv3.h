//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#pragma once
#ifndef _AARCH64_GICV3_H
#define _AARCH64_GICV3_H

#include <stdint.h>

// QEMU virt machine GICv3 memory map (physical addresses).
#define GICV3_GICD_BASE   0x08000000UL
#define GICV3_GICR_BASE   0x080a0000UL
#define GICV3_GICR_STRIDE 0x00020000UL  // 128 KiB per redistributor frame
#define GICV3_MAX_CPUS    2

// Shared peripheral / private interrupt identifiers used by this bring-up.
#define GICV3_INTID_TIMER_PPI  30        // ARM generic physical timer, PPI

// Special INTIDs returned by ICC_IAR1_EL1.
#define GICV3_INTID_SPURIOUS  1023U

#ifdef __cplusplus
extern "C" {
#endif

// Early GICv3 distributor + local redistributor + per-CPU interface setup.
// Only the boot core's own RD is woken here.
void gicv3_init(void);

// Per-CPU bring-up: wake the current CPU's own RD and enable the CPU
// interface. Called by gicv3_init() on the boot core and by each secondary
// core from its secondary entry.
void gicv3_init_this_cpu(void);

// Route enable/disable for one interrupt. SPIs (INTID >= 32) go through the
// distributor; SGIs/PPIs (INTID < 32) go through the local redistributor.
void gic_enable_irq(uint32_t intid);
void gic_disable_irq(uint32_t intid);

// Ack returns the highest-priority pending interrupt (INTID); EOI signals end
// of processing to the distributor.
uint32_t gic_ack(void);
void gic_eoi(uint32_t intid);

#ifdef __cplusplus
}
#endif

#endif // _AARCH64_GICV3_H
