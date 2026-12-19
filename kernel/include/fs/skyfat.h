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

/* 现代元数据与目录操作；返回 0 成功，负 errno 失败。 */
int32_t fatfs_stat(const char *path, SkyFatStat *out);
int32_t fatfs_statfs(const char *mount_point, SkyFatStats *out);
int32_t fatfs_truncate(const char *path, uint32_t size);
int32_t fatfs_unlink(const char *path);
int32_t fatfs_rmdir(const char *path);
int32_t fatfs_rename(const char *old_path, const char *new_path);
int32_t fatfs_set_attr(const char *path, uint8_t attr);
int32_t fatfs_utime(const char *path, uint64_t atime, uint64_t mtime);
int32_t fatfs_check(const char *mount_point, int repair, uint32_t *issues);
int32_t fatfs_dir_mk(const char *path);
int32_t fatfs_dir_open(SkyFatDir *dir, const char *path);
const SkyFatDirEntry *fatfs_dir_next(SkyFatDir *dir);
int32_t fatfs_dir_close(SkyFatDir *dir);
void fatfs_set_clock(uint64_t (*clock_fn)(void));

FS_TYPE IdentifyFat(VsDevType DriverType, uint32_t DriverID,
                    uint32_t PartitionID, bool Use_Virt_Image);

#endif