// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/*
 * 原创 ext4 文件系统核心（SkyExt4）。
 *
 * 这一层只用标准定宽整数，不依赖内核头文件：内核侧通过 ext4_api.cpp
 * 提供块设备/内存/自旋锁钩子，宿主测试直接给一个普通文件当块设备。
 * 支持的磁盘布局：ext2/ext3/ext4 的块位图 + inode 表 + 线性目录；
 * 文件数据寻址同时支持 extent 树（深度 0/1/2）与经典直接/间接块表。
 * 写路径使用 extent 树，块大小 1K/2K/4K，兼容 32/64 位组描述符。
 */
#ifndef _SKYEXT4_CORE_H_
#define _SKYEXT4_CORE_H_

#include <stdint.h>
#include <stddef.h>
#include <fs/skyblkdev.h>

#ifdef __cplusplus
extern "C" {
#endif



#define SKY_EXT4_DE_UNKNOWN   0
#define SKY_EXT4_DE_REG_FILE  1
#define SKY_EXT4_DE_DIR       2
#define SKY_EXT4_DE_CHRDEV    3
#define SKY_EXT4_DE_BLKDEV    4
#define SKY_EXT4_DE_FIFO      5
#define SKY_EXT4_DE_SOCK      6
#define SKY_EXT4_DE_SYMLINK   7

#define SKY_EXT4_SEEK_SET 0
#define SKY_EXT4_SEEK_CUR 1
#define SKY_EXT4_SEEK_END 2

typedef struct ext4_file {
    struct SkyExt4Mount *mp;
    uint32_t inode;
    uint32_t open_flags;
    uint64_t fsize;
    uint64_t fpos;
    uint32_t file_type;
    uint32_t inode_flags;
    uint64_t blocks512;
    uint8_t  root[60];          /* inode i_block[60]：extent 树根或块表 */
} SkyExt4File;

typedef struct ext4_direntry {
    uint32_t inode;
    uint16_t entry_length;
    uint8_t  name_length;
    uint8_t  inode_type;
    uint8_t  name[255];
} SkyExt4DirEntry;

typedef struct ext4_dir {
    SkyExt4File f;
    SkyExt4DirEntry de;
    uint64_t next_off;
} SkyExt4Dir;

typedef struct SkyExt4Stats {
    uint32_t inodes_count;
    uint32_t free_inodes_count;
    uint64_t blocks_count;
    uint64_t free_blocks_count;
    uint32_t block_size;
    uint32_t block_group_count;
    uint32_t blocks_per_group;
    uint32_t inodes_per_group;
    char volume_name[16];
} SkyExt4Stats;

/* 挂载/卸载；返回 0 成功，负值为 -errno。 */
int skyext4_mount(SkyBlkDev dev, const char *mount_point, int read_only);
int skyext4_umount(const char *mount_point);
int skyext4_stats(const char *mount_point, SkyExt4Stats *out);

/* 文件操作；0 成功，正值为 errno。 */
int skyext4_open(SkyExt4File *f, const char *path, int flags);
int skyext4_read(SkyExt4File *f, void *buf, size_t size, size_t *rcnt);
int skyext4_write(SkyExt4File *f, const void *buf, size_t size, size_t *wcnt);
int skyext4_seek(SkyExt4File *f, uint64_t offset, uint32_t whence);
int skyext4_close(SkyExt4File *f);
uint64_t skyext4_fsize(SkyExt4File *f);

/* 目录操作；0 成功，正值为 errno。 */
int skyext4_dir_mk(const char *path);
int skyext4_dir_open(SkyExt4Dir *dir, const char *path);
const SkyExt4DirEntry *skyext4_dir_next(SkyExt4Dir *dir);
int skyext4_dir_close(SkyExt4Dir *dir);

/* 在内存块设备上创建一个最小但规范可用的 ext4 卷（宿主测试用）。 */
int skyext4_format(SkyBlkDev dev, uint32_t blocks_count);

#ifdef __cplusplus
}
#endif

#endif