//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* Skyline x86_64 线程本地基址控制操作码（原生 sys_arch_prctl 使用）。 */
#pragma once

#define SKY_ARCH_SET_GS             0x1001
#define SKY_ARCH_SET_FS             0x1002
#define SKY_ARCH_GET_FS             0x1003
#define SKY_ARCH_GET_GS             0x1004

#define SKY_ARCH_GET_CPUID          0x1011
#define SKY_ARCH_SET_CPUID          0x1012

#define SKY_ARCH_GET_XCOMP_SUPP     0x1021
#define SKY_ARCH_GET_XCOMP_PERM     0x1022
#define SKY_ARCH_REQ_XCOMP_PERM     0x1023
#define SKY_ARCH_GET_XCOMP_GUEST_PERM 0x1024
#define SKY_ARCH_REQ_XCOMP_GUEST_PERM 0x1025
