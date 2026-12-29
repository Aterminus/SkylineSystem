//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// PSCI v0.2 conduit: HVC #0 (QEMU virt, PSCI conduit = hvc).
// Function IDs per ARM SMC Calling Convention v1.1 / PSCI 0.2.
#define PSCI_VERSION            0x84000000ULL
#define PSCI_CPU_SUSPEND_64     0xC4000001ULL
#define PSCI_CPU_OFF            0x84000002ULL
#define PSCI_CPU_ON_64          0xC4000003ULL
#define PSCI_AFFINITY_INFO_64   0xC4000004ULL
#define PSCI_SYSTEM_OFF         0x84000008ULL
#define PSCI_SYSTEM_RESET       0x84000009ULL

// PSCI return codes (x0 on return).
#define PSCI_RET_SUCCESS              0
#define PSCI_RET_NOT_SUPPORTED       (-1)
#define PSCI_RET_INVALID_PARAMETERS  (-2)
#define PSCI_RET_DENIED              (-3)
#define PSCI_RET_ALREADY_ON          (-4)
#define PSCI_RET_ON_PENDING          (-5)
#define PSCI_RET_INTERNAL_FAILURE    (-6)
#define PSCI_RET_NOT_PRESENT         (-7)
#define PSCI_RET_DISABLED            (-8)
#define PSCI_RET_INVALID_ADDRESS     (-9)

// Low-level PSCI conduit call.
//   x0 = function id, x1 = arg1, x2 = arg2, x3 = arg3; `hvc #0`.
// Returns the value loaded back from x0 by the PSCI firmware.
uint64_t aarch64_psci_call(uint64_t fid, uint64_t a1, uint64_t a2, uint64_t a3);

// Convenience wrappers.
uint32_t aarch64_psci_version(void);
void     aarch64_psci_system_off(void);

#ifdef __cplusplus
}
#endif
