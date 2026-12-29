//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#pragma once
#ifndef _SKYBOOT_AARCH64_BOOTINFO_H
#define _SKYBOOT_AARCH64_BOOTINFO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Parse the device tree block (FDT/DTB) handed over in x0 by the stub, fill
 * the static skyboot_info + memmap and assign skyboot_boot_info_ptr.
 *
 * dtb_pa == 0 or a malformed FDT falls back to the fixed QEMU virt layout
 * (0x40000000 .. 0x50000000, 256 MiB) with a warning.
 */
void aarch64_bootinfo_init(uint64_t dtb_pa);

#ifdef __cplusplus
}
#endif

#endif /* _SKYBOOT_AARCH64_BOOTINFO_H */
