//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#include <arch/aarch64/smp/psci.h>

#ifdef __aarch64__

uint64_t aarch64_psci_call(uint64_t fid, uint64_t a1, uint64_t a2, uint64_t a3) {
    register uint64_t x0 asm("x0") = fid;
    register uint64_t x1 asm("x1") = a1;
    register uint64_t x2 asm("x2") = a2;
    register uint64_t x3 asm("x3") = a3;
    // PSCI conduit on QEMU virt: HVC #0. x0 = fid, x1..x3 = arguments.
    asm volatile(
        "hvc #0"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
        :
        : "memory", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x16", "x17", "x18", "cc");
    return x0;
}

uint32_t aarch64_psci_version(void) {
    return (uint32_t)aarch64_psci_call(PSCI_VERSION, 0, 0, 0);
}

void aarch64_psci_system_off(void) {
    aarch64_psci_call(PSCI_SYSTEM_OFF, 0, 0, 0);
    // PSCI_SYSTEM_OFF should never return; park the core if firmware misbehaves.
    for (;;) {
        asm volatile("wfi");
    }
}

#endif // __aarch64__
