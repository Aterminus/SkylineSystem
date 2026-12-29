//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/*
 * AArch64 VMM early initialization.
 *
 * The MMU and the early kernel/HHDM/MMIO mappings are installed by
 * aarch64_mmu_bootstrap() before the C++ kernel runs. This TU only records
 * that state and prints a short mapping summary; dynamic page-table allocation
 * and the full VMA/alloc path are wired up later once PMM and SMP are live.
 */

#include <arch/aarch64/vmm/vmm.h>
#include <klib/klib.h>
#include <boot/skyboot.h>

namespace VMM {

volatile bool IsPM5LVL = false;
pagemap_t *kernel_pagemap = nullptr;

void DetectPagingMode() {
    IsPM5LVL = (skyboot_boot_info_ptr &&
                skyboot_boot_info_ptr->paging_mode == SKYBOOT_PAGING_MODE_5LVL);
}

void Init() {
    DetectPagingMode();

    kinfoln("VMM: early mappings installed by aarch64_mmu_bootstrap "
            "(4-level, 4 KiB granule, MMU active)");

    if (skyboot_boot_info_ptr) {
        kinfoln("VMM: kernel VMA=0x%lx phys=0x%lx HHDM offset=0x%lx",
                (unsigned long)skyboot_boot_info_ptr->kernel_virtual_base,
                (unsigned long)skyboot_boot_info_ptr->kernel_physical_base,
                (unsigned long)skyboot_boot_info_ptr->hhdm_offset);
    }
}

} // namespace VMM
