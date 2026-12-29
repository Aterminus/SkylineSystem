// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/*
 * 原创 FAT12/16/32 文件系统核心（SkyFAT）。
 * 与内核无关：块设备经 512 字节扇区回调接入，宿主测试可以用普通文件。
 * 支持 VFAT 长名 UTF-8 读写、目录/重命名/截断、属性与 DOS 时间戳、
 * FAT32 FSInfo/备份引导扇区同步以及镜像一致性检查。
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

#define SKY_FAT_ATTR_READ_ONLY 0x01
#define SKY_FAT_ATTR_HIDDEN    0x02
#define SKY_FAT_ATTR_SYSTEM    0x04
#define SKY_FAT_ATTR_VOLUME_ID 0x08
#define SKY_FAT_ATTR_DIRECTORY 0x10
#define SKY_FAT_ATTR_ARCHIVE   0x20
#define SKY_FAT_ATTR_LFN       0x0F

#define SKY_FAT_SEEK_SET 0
#define SKY_FAT_SEEK_CUR 1
#define SKY_FAT_SEEK_END 2

#define SKY_FAT_TIME_NOW 0xFFFFFFFFFFFFFFFFULL

/* 合成的 Unix 类型位（FAT 目录项本身没有类型位）。 */
#define SKY_FAT_S_IFREG 0x8000u
#define SKY_FAT_S_IFDIR 0x4000u
/* 策略性固定权限：FAT 无原生属主/权限位，所有对象统一映射 root:root，
 * 目录 0755 / 文件 0644；该映射只用于内核侧同一套 SkyPermCheckFile 判定，
 * 不持久化到镜像，也不表示真实多用户权限（策略性限制，见 sys_stat/access）。 */
#define SKY_FAT_MODE_FILE 0644u
#define SKY_FAT_MODE_DIR  0755u

/* skyfat_check 展开到 issues 的位掩码。 */
#define SKY_FAT_CHK_FREE_COUNT 0x01u
#define SKY_FAT_CHK_FSINFO     0x02u
#define SKY_FAT_CHK_CROSSLINK  0x04u
#define SKY_FAT_CHK_ORPHAN     0x08u
#define SKY_FAT_CHK_BAD_CLUSTER 0x10u
#define SKY_FAT_CHK_BAD_SIZE   0x20u
#define SKY_FAT_CHK_LFN        0x40u
#define SKY_FAT_CHK_CHAIN      0x80u

typedef struct SkyFatDirEntry {
    char name[256];
    char short_name[13];
    uint8_t name_length;
    uint8_t attr;
    uint32_t first_cluster;
    uint32_t size;
    uint64_t slot_offset;
    uint64_t ctime;
    uint64_t mtime;
    uint64_t atime;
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
    uint8_t lfn_have;
    uint8_t lfn_checksum;
    char lfn[256];
    uint16_t lfn16[260];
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

typedef struct SkyFatStat {
    uint8_t is_dir;
    uint8_t attr;
    uint8_t readonly;
    uint8_t hidden;
    uint8_t system;
    uint8_t archive;
    uint32_t first_cluster;
    uint32_t size;
    uint32_t clusters;
    uint64_t ctime;
    uint64_t mtime;
    uint64_t atime;
    /* 策略性合成属主与 mode：固定 root:root，目录 0755 / 文件 0644。 */
    uint32_t uid;
    uint32_t gid;
    uint32_t mode;
} SkyFatStat;

typedef struct SkyFatStats {
    uint32_t fat_bits;
    uint32_t bytes_per_sector;
    uint32_t sectors_per_cluster;
    uint32_t cluster_bytes;
    uint32_t total_clusters;
    uint32_t free_clusters;
    uint32_t total_sectors;
    uint32_t root_cluster;
    uint32_t read_only;
    uint64_t free_bytes;
    char volume_label[12];
} SkyFatStats;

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

/* 路径级元数据与目录操作。 */
int skyfat_stat(const char *path, SkyFatStat *out);
int skyfat_statfs(const char *mount_point, SkyFatStats *out);
int skyfat_truncate(const char *path, uint32_t size);
int skyfat_unlink(const char *path);
int skyfat_rmdir(const char *path);
int skyfat_rename(const char *old_path, const char *new_path);
int skyfat_set_attr(const char *path, uint8_t attr);
int skyfat_utime(const char *path, uint64_t atime, uint64_t mtime);
void skyfat_set_clock(uint64_t (*clock_fn)(void));

/* 镜像一致性检查/修复：issues 返回发现的问题位掩码。 */
int skyfat_check(const char *mount_point, int repair, uint32_t *issues);

/* 宿主测试用：在块设备上格式化指定 FAT 类型（12/16/32）。 */
int skyfat_format(SkyBlkDev dev, int fat_bits, uint32_t total_sectors);

#ifdef __cplusplus
}
#endif

#endif