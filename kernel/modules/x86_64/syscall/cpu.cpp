//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#include <arch/x86_64/schedule/sched.h>
#include <arch/x86_64/schedule/syscall.h>
#include <klib/errno.h>
#include <elf/elf.h>
#include <mem/pmm.h>
#include <klib/kio.h>
#include <arch/x86_64/asm/prctl.h>

uint64_t sys_arch_prctl(uint64_t op, uint64_t extra,GENERATE_IGN4()) {
    IGNV_4();
    uint64_t temp=0;
    uint64_t *pdpt = (uint64_t*)Schedule::this_thread()->pagemap->toplvl[PML4E(extra)];
    if (!PAGE_EXISTS(pdpt)) 
        temp = EFAULT;
    switch (op) {
        case SKY_ARCH_SET_FS:
            wrmsr(FS_BASE, extra);
            break;
        case SKY_ARCH_SET_GS:
            wrmsr(GS_BASE,extra);
            break;
        case SKY_ARCH_GET_FS:
            temp = rdmsr(FS_BASE);
            break;
        case SKY_ARCH_GET_GS:
            temp = rdmsr(GS_BASE);
            break;
        case SKY_ARCH_GET_CPUID:
        case SKY_ARCH_SET_CPUID:
        case SKY_ARCH_GET_XCOMP_SUPP:
        case SKY_ARCH_GET_XCOMP_PERM:
        case SKY_ARCH_REQ_XCOMP_PERM:
        case SKY_ARCH_GET_XCOMP_GUEST_PERM:
        case SKY_ARCH_REQ_XCOMP_GUEST_PERM:
            break;
        default:
            kerror("[sys_arch_prctl]: %d not implemented.\n", op);
            return -EINVAL;
            break;
    }
    return temp;
}
