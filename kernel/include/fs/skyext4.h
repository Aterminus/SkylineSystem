// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/*
 * SkyExt4 内核侧公开接口。
 * 结构体与常量保持原目录 API 的 ABI，内部实现全部换成原创核心。
 */
#pragma once
#ifndef _SKY_EXT4_H_
#define _SKY_EXT4_H_

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <fs/skyext4_core.h>
#include <partition/identfstype.h>

using ext4_file = SkyExt4File;
using ext4_direntry = SkyExt4DirEntry;
using ext4_dir = SkyExt4Dir;

#define EXT4_DE_UNKNOWN  SKY_EXT4_DE_UNKNOWN
#define EXT4_DE_REG_FILE SKY_EXT4_DE_REG_FILE
#define EXT4_DE_DIR      SKY_EXT4_DE_DIR
#define EXT4_DE_CHRDEV   SKY_EXT4_DE_CHRDEV
#define EXT4_DE_BLKDEV   SKY_EXT4_DE_BLKDEV
#define EXT4_DE_FIFO     SKY_EXT4_DE_FIFO
#define EXT4_DE_SOCK     SKY_EXT4_DE_SOCK
#define EXT4_DE_SYMLINK  SKY_EXT4_DE_SYMLINK

struct ext4_mount_stats {
    uint32_t inodes_count;
    uint32_t free_inodes_count;
    uint64_t blocks_count;
    uint64_t free_blocks_count;
    uint32_t block_size;
    uint32_t block_group_count;
    uint32_t blocks_per_group;
    uint32_t inodes_per_group;
    char volume_name[16];
    uint32_t desc_size;
    uint32_t features_compat;
    uint32_t features_incompat;
    uint32_t features_ro_compat;
    uint32_t read_only;
};

bool ext4_kernel_init(const char *devname, const char *mpname, uint32_t wpart);
int32_t ext4_umount(const char *mount_point);
int32_t ext4_mount_point_stats(const char *mount_point,
                               struct ext4_mount_stats *stats);

int32_t ext4_fopen2(ext4_file *file, const char *path, int32_t flags);
int32_t ext4_fclose(ext4_file *file);
int32_t ext4_fread(ext4_file *file, void *buf, size_t size, size_t *rcnt);
int32_t ext4_fwrite(ext4_file *file, const void *buf, size_t size,
                    size_t *wcnt);
int32_t ext4_fseek(ext4_file *file, uint64_t offset, uint32_t origin);
uint64_t ext4_fsize(ext4_file *file);

int32_t ext4_dir_mk(const char *path);
int32_t ext4_dir_open(ext4_dir *dir, const char *path);
const ext4_direntry *ext4_dir_entry_next(ext4_dir *dir);
int32_t ext4_dir_close(ext4_dir *dir);

/* 现代 POSIX 元数据、链接与目录操作；返回 0 成功，负 errno 失败。 */
int32_t ext4_stat(const char *path, SkyExt4Stat *out, int follow);
int32_t ext4_truncate(const char *path, uint64_t size);
int32_t ext4_unlink(const char *path);
int32_t ext4_rmdir(const char *path);
int32_t ext4_rename(const char *old_path, const char *new_path);
int32_t ext4_link(const char *old_path, const char *new_path);
int32_t ext4_symlink(const char *target, const char *link_path);
int32_t ext4_readlink(const char *path, char *buf, size_t size,
                      size_t *out_len);
int32_t ext4_chmod(const char *path, uint32_t mode);
int32_t ext4_chown(const char *path, uint32_t uid, uint32_t gid);
int32_t ext4_utimens(const char *path, uint64_t atime, uint64_t mtime);
void ext4_set_clock(uint64_t (*clock_fn)(void));

FS_TYPE IdentifyExtx(VsDevType DriverType, uint32_t DriverID,
                     uint32_t PartitionID, bool Use_Virt_Image);

#endif