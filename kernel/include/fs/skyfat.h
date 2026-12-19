// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/*
 * SkyFAT 内核侧公开接口：挂载/卸载、识别，以及供 fs_fatfs.cpp 使用的文件操作表。
 */
#pragma once
#ifndef _SKYFAT_H_
#define _SKYFAT_H_

#include <stdint.h>
#include <stdbool.h>
#include <fs/skyfat_core.h>
#include <fs/fd.h>
#include <partition/identfstype.h>

extern FS_PDESC g_skyfat_fsops;

bool fatfs_kernel_init(const char *devname, const char *mpname, uint32_t wpart);
int32_t fatfs_umount(const char *mount_point);

FS_TYPE IdentifyFat(VsDevType DriverType, uint32_t DriverID,
                    uint32_t PartitionID, bool Use_Virt_Image);

#endif