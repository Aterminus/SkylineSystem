//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#pragma once
#ifndef _SKYBOOT_AARCH64_MMU_BOOTSTRAP_H
#define _SKYBOOT_AARCH64_MMU_BOOTSTRAP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Early MMU bring-up: build the static TTBR0/TTBR1 tables, program
 * MAIR/TCR/TTBR, enable the MMU and jump to aarch64_high_entry.
 * Runs from the low identity alias before the C++ kernel starts.
 */
void aarch64_mmu_bootstrap(uint64_t dtb_pa);

#ifdef __cplusplus
}
#endif

#endif /* _SKYBOOT_AARCH64_MMU_BOOTSTRAP_H */
