// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/*
 * 原创 FAT12/16/32 文件系统核心（SkyFAT）。
 * 与内核无关：块设备经 512 字节扇区回调接入，宿主测试可以用普通文件。
 */
#ifndef _SKYFAT_CORE_H_
#define _SKYFAT_CORE_H_

#include <stdint.h>
#include <stddef.h>
#include <fs/skyblkdev.h>

#ifdef __cplusplus
extern "C" {
#endif


typedef struct SkyFatVol SkyFatVol;

#define SKY_FAT_ATTR_DIRECTORY 0x10
#define SKY_FAT_ATTR_ARCHIVE   0x20

#define SKY_FAT_SEEK_SET 0
#define SKY_FAT_SEEK_CUR 1
#define SKY_FAT_SEEK_END 2

typedef struct SkyFatDirEntry {
    char name[256];
    char short_name[13];
    uint8_t name_length;
    uint8_t attr;
    uint32_t first_cluster;
    uint32_t size;
    uint64_t slot_offset;
} SkyFatDirEntry;

typedef struct SkyFatDir {
    SkyFatVol *vol;
    uint8_t is_fixed_root;
    uint8_t done;
    uint32_t start_cluster;
    uint32_t cur_cluster;
    uint32_t entry_idx;
    uint16_t lfn_len;
    uint8_t lfn_active;
    char lfn[256];
    SkyFatDirEntry de;
} SkyFatDir;

typedef struct SkyFatFile {
    SkyFatVol *vol;
    uint32_t first_cluster;
    uint32_t size;
    uint32_t pos;
    uint32_t open_flags;
    uint32_t parent_cluster;
    uint8_t parent_fixed_root;
    uint8_t valid;
    uint8_t is_dir;
    uint64_t slot_offset;
} SkyFatFile;

/* 返回 0 成功；失败返回负 errno。 */
int skyfat_mount(SkyBlkDev dev, const char *mount_point, int read_only);
int skyfat_umount(const char *mount_point);

/* 文件操作：0 成功，正值为 errno（与 SkyExt4 一致）。 */
int skyfat_open(SkyFatFile *f, const char *path, int flags);
int skyfat_read(SkyFatFile *f, void *buf, size_t size, size_t *rcnt);
int skyfat_write(SkyFatFile *f, const void *buf, size_t size, size_t *wcnt);
int skyfat_seek(SkyFatFile *f, uint64_t offset, uint32_t whence);
int skyfat_close(SkyFatFile *f);
uint64_t skyfat_fsize(SkyFatFile *f);

int skyfat_dir_mk(const char *path);
int skyfat_dir_open(SkyFatDir *dir, const char *path);
const SkyFatDirEntry *skyfat_dir_next(SkyFatDir *dir);
int skyfat_dir_close(SkyFatDir *dir);

/* 宿主测试用：在块设备上格式化指定 FAT 类型（12/16/32）。 */
int skyfat_format(SkyBlkDev dev, int fat_bits, uint32_t total_sectors);

#ifdef __cplusplus
}
#endif

#endif