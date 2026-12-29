// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/*
 * SkyFAT 内部共享声明：拆分后的各实现文件共用。
 */

#ifndef _SKYFAT_INTERNAL_H_
#define _SKYFAT_INTERNAL_H_

#include <fs/skyfat_core.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>


/* ---- 常量与 errno ---- */

#define SK_E_OK       0
#define SK_E_NOENT    2
#define SK_E_IO       5
#define SK_E_NOMEM    12
#define SK_E_ACCES    13
#define SK_E_BUSY     16
#define SK_E_EXIST    17
#define SK_E_XDEV     18
#define SK_E_NOTDIR   20
#define SK_E_ISDIR    21
#define SK_E_INVAL    22
#define SK_E_FBIG     27
#define SK_E_NOSPC    28
#define SK_E_ROFS     30
#define SK_E_NAMETOOLONG 36
#define SK_E_NOTEMPTY 39

#define SKY_FAT_MAX_MOUNTS 4
#define SKY_FAT_PATH_MAX 512
#define SKY_FAT_NAME_MAX 255

#ifndef O_RDONLY
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR   2
#endif
#ifndef O_CREAT
#define O_CREAT  0100
#define O_EXCL   0200
#define O_TRUNC  01000
#define O_APPEND 02000
#endif

/* ---- 挂载上下文 ---- */

struct SkyFatVol {
    bool used;
    bool read_only;
    SkyBlkDev dev;
    char name[64];
    uint32_t bps;
    uint32_t spc;
    uint32_t reserved;
    uint32_t num_fats;
    uint32_t root_ent_cnt;
    uint32_t fat_sz;
    uint32_t tot_sec;
    uint64_t root_start_sec;
    uint64_t data_start_sec;
    uint32_t clusters;
    uint32_t max_cluster;
    uint32_t cluster_bytes;
    uint32_t root_cluster;
    uint8_t fat_bits;
    uint16_t fsinfo_sec;
    uint16_t backup_boot_sec;
    uint32_t free_clusters;
    uint32_t alloc_hint;
    bool fsinfo_valid;
    char volume_label[12];
    uint8_t boot_sec[512];
};

/* ---- FAT 表原始字节扫描缓存 ---- */

/* 无分配地顺序扫描 FAT 表空闲簇（用于挂载和检查阶段）。 */
struct FatRawScan {
    uint8_t sec[512];
    uint32_t cached_lba;
    int valid;
};

/* ---- 镜像检查上下文 ---- */

struct FatCheckCtx {
    SkyFatVol *v;
    uint8_t *seen;
    uint32_t issues;
    int repair;
};

/* ---- 全局状态（定义在 skyfat_io.cpp）---- */

extern SkyFatVol g_fat_mounts[SKY_FAT_MAX_MOUNTS];
extern uint64_t (*g_fat_clock_fn)(void);


/* ---- 内存/字符串桩（skyfat_io.cpp，host 与内核两套实现）---- */
void *sf_alloc(size_t n);
void sf_free(void *p);
void *sf_memcpy(void *d, const void *s, size_t n);
void *sf_memset(void *d, int c, size_t n);
int sf_memcmp(const void *a, const void *b, size_t n);
size_t sf_strlen(const char *s);


/* ---- 跨翻译单元函数原型 ---- */

uint16_t rd16(const uint8_t *p);

uint32_t rd32(const uint8_t *p);

void wr16(uint8_t *p, uint16_t v);

void wr32(uint8_t *p, uint32_t v);

int name_eq_ci(const char *a, const char *b);

int str_eq(const char *a, const char *b);

void copy_str(char *dst, const char *src, size_t cap);

void normalize_mount_name(const char *src, char *dst, size_t cap);

uint64_t dos_to_unix(uint16_t date, uint16_t time);

void unix_to_dos(uint64_t t, uint16_t *date, uint16_t *time);

uint64_t fat_now(void);

void skyfat_set_clock(uint64_t (*clock_fn)(void));

int utf8_decode(const char *s, uint16_t *out, size_t cap, size_t *units);

size_t utf16_to_utf8(const uint16_t *u, size_t n, char *out, size_t cap);

uint8_t sfn_checksum(const uint8_t sfn[11]);

int vol_read_secs(SkyFatVol *v, uint64_t lba, uint32_t count, void *buf);

int vol_write_secs(SkyFatVol *v, uint64_t lba, uint32_t count,
                          const void *buf);

int vol_read_bytes(SkyFatVol *v, uint64_t off, uint32_t len, void *buf);

int vol_write_bytes(SkyFatVol *v, uint64_t off, uint32_t len,
                           const void *buf);

uint64_t cluster_to_byte(SkyFatVol *v, uint32_t cl);

int fat_is_eoc(SkyFatVol *v, uint32_t val);

int fat_is_bad(SkyFatVol *v, uint32_t val);

uint32_t fat_eoc_val(SkyFatVol *v);

uint32_t fat_mask_val(SkyFatVol *v, uint32_t val);

int fat_get(SkyFatVol *v, uint32_t cl, uint32_t *val);

int fat_set(SkyFatVol *v, uint32_t cl, uint32_t val);

int fat_scan_free(SkyFatVol *v, uint32_t *free_out, uint32_t *first_out);

int fsinfo_check_sec(const uint8_t sec[512], uint32_t *free_out,
                            uint32_t *next_out);

int fsinfo_sync(SkyFatVol *v);

int alloc_cluster(SkyFatVol *v, uint32_t *out);

void free_chain(SkyFatVol *v, uint32_t start);

void format_short_name(const uint8_t ent[32], char out[13]);

void dir_iter_init(SkyFatDir *it, SkyFatVol *v, uint32_t start_cluster,
                          int fixed_root);

int dir_iter_next_raw(SkyFatVol *v, SkyFatDir *it);

uint32_t root_start_cluster(SkyFatVol *v);

int root_is_fixed(SkyFatVol *v);

int dir_lookup(SkyFatVol *v, uint32_t start, int fixed,
                      const char *name, SkyFatDirEntry *out);

int try_exact_sfn(const char *name, uint8_t out11[11], uint8_t *ntflags);

int make_unique_sfn(SkyFatVol *v, uint32_t start, int fixed,
                           const char *name, uint8_t attr,
                           uint8_t out11[11], uint8_t *need_lfn);

void build_sfn_entry(uint8_t ent[32], const uint8_t name11[11],
                            uint8_t attr, uint8_t ntflags, uint32_t first_cluster,
                            uint32_t size, uint64_t ctime, uint64_t mtime,
                            uint64_t atime);

int dir_create_entry(SkyFatVol *v, uint32_t pstart, int pfixed,
                            const char *name, uint8_t attr, uint32_t cluster,
                            uint32_t size, uint64_t ctime, uint64_t mtime,
                            uint64_t atime, uint64_t *slot_out);

int dir_delete_entry(SkyFatVol *v, uint32_t start, int fixed,
                            uint64_t target_off);

int update_entry_cluster_size(SkyFatVol *v, uint64_t slot_off,
                                     uint32_t first_cluster, uint32_t size);

int update_entry_size_only(SkyFatVol *v, uint64_t slot_off,
                                  uint32_t size);

int update_entry_attrs(SkyFatVol *v, uint64_t slot_off, uint8_t attr);

int update_entry_times(SkyFatVol *v, uint64_t slot_off,
                              int set_ctime, uint64_t ctime,
                              int set_mtime, uint64_t mtime,
                              int set_atime, uint64_t atime);

int update_file_entry(SkyFatVol *v, SkyFatFile *f);

int read_entry_attr(SkyFatVol *v, uint64_t slot_off, uint8_t *attr);

SkyFatVol *find_fat_mount_path(const char *path, const char **rel);

SkyFatVol *find_fat_mount_name(const char *name);

int resolve_dir_rel(SkyFatVol *v, const char *rel, uint32_t *start_out,
                           int *fixed_out);

int split_parent(SkyFatVol *v, const char *path,
                        char parent_rel[SKY_FAT_PATH_MAX],
                        char base[SKY_FAT_NAME_MAX + 1]);

int resolve_entry(SkyFatVol *v, const char *path, uint32_t *pstart_out,
                         int *pfixed_out, char base[SKY_FAT_NAME_MAX + 1],
                         SkyFatDirEntry *de_out);

int dir_is_empty(SkyFatVol *v, uint32_t cluster);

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

int skyfat_stat(const char *path, SkyFatStat *out);

int skyfat_statfs(const char *mount_point, SkyFatStats *out);

int skyfat_truncate(const char *path, uint32_t size);

int skyfat_unlink(const char *path);

int skyfat_rmdir(const char *path);

int dir_is_descendant(SkyFatVol *v, uint32_t ancestor,
                             uint32_t cand_start, int cand_fixed);

int update_dotdot(SkyFatVol *v, uint32_t dir_cluster,
                         uint32_t new_parent);

int skyfat_rename(const char *old_path, const char *new_path);

int skyfat_set_attr(const char *path, uint8_t attr);

int skyfat_utime(const char *path, uint64_t atime, uint64_t mtime);

int skyfat_check(const char *mount_point, int repair, uint32_t *issues);

int skyfat_mount(SkyBlkDev dev, const char *mount_point, int read_only);

int skyfat_umount(const char *mount_point);

int skyfat_format(SkyBlkDev dev, int fat_bits, uint32_t total_sectors);


#endif
