// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/*
 * 原创 ext4 文件系统核心实现（SkyExt4）。
 * 不包含任何第三方文件系统代码：超级块、组描述符、位图、inode 表、
 * extent 树、线性目录与经典块表都在本文件内按 ext4 磁盘格式解析。
 */
#include <fs/skyext4_core.h>

#ifdef SKYFS_HOST_TEST
#include <stdlib.h>
#include <string.h>
static void *sf_alloc(size_t n) { return calloc(1, n); }
static void sf_free(void *p) { free(p); }
#define sf_memcpy memcpy
#define sf_memset memset
#define sf_memcmp memcmp
static size_t sf_strlen_local(const char *s) { return strlen(s); }
#else
extern "C" void *kmalloc(uint64_t size);
extern "C" void kfree(void *p);
static void *sf_alloc(size_t n) { return kmalloc((uint64_t)n); }
static void sf_free(void *p) { kfree(p); }
static void *sf_memcpy(void *d, const void *s, size_t n)
{
    uint8_t *dp = (uint8_t *)d;
    const uint8_t *sp = (const uint8_t *)s;
    for (size_t i = 0; i < n; i++) dp[i] = sp[i];
    return d;
}
static void *sf_memset(void *d, int c, size_t n)
{
    uint8_t *dp = (uint8_t *)d;
    for (size_t i = 0; i < n; i++) dp[i] = (uint8_t)c;
    return d;
}
static int sf_memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    }
    return 0;
}
static size_t sf_strlen_local(const char *s)
{
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}
#endif
#define sf_strlen sf_strlen_local

/* 标准 errno 数值，和内核 syscall ABI 对齐。 */
#define SK_E_OK        0
#define SK_E_PERM      1
#define SK_E_NOENT     2
#define SK_E_IO        5
#define SK_E_NOMEM     12
#define SK_E_ACCES     13
#define SK_E_EXIST     17
#define SK_E_NOTDIR    20
#define SK_E_ISDIR     21
#define SK_E_INVAL     22
#define SK_E_NOSPC     28
#define SK_E_ROFS      30
#define SK_E_NAMETOOLONG 36
#define SK_E_NOTEMPTY  39
#define SK_E_LOOP      40
#define SK_E_NOTSUP    95

#define SKY_EXT4_MAX_MOUNTS 4
#define SKY_EXT4_PATH_MAX 512
#define SKY_EXT4_NAME_MAX 255

#define EXT4_INCOMPAT_FILETYPE  0x0002u
#define EXT4_INCOMPAT_RECOVER   0x0004u
#define EXT4_INCOMPAT_EXTENTS   0x0040u
#define EXT4_INCOMPAT_64BIT     0x0080u
#define EXT4_INCOMPAT_CSUM_SEED 0x2000u
#define EXT4_RO_COMPAT_SPARSE_SUPER 0x0001u
#define EXT4_RO_COMPAT_LARGE_FILE   0x0002u
#define EXT4_RO_COMPAT_HUGE_FILE    0x0008u
#define EXT4_RO_COMPAT_DIR_NLINK    0x0020u
#define EXT4_RO_COMPAT_EXTRA_ISIZE  0x0040u
#define EXT4_RO_COMPAT_METADATA_CSUM 0x0400u
#define EXT4_EXTENTS_FL         0x00080000u
#define EXT4_INDEX_FL           0x00001000u
#define EXT4_EXTENT_MAGIC       0xF30Au

#define S_IFMT   0xF000
#define S_IFDIR  0x4000
#define S_IFREG  0x8000
#define S_IFLNK  0xA000

#ifndef O_ACCMODE
#define O_ACCMODE 3
#endif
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

struct SkyExt4Mount {
    bool used;
    bool read_only;
    SkyBlkDev dev;
    char name[64];
    uint8_t sb[1024];
    uint32_t block_size;
    uint64_t blocks_count;
    uint64_t free_blocks_count;
    uint64_t inodes_count;
    uint64_t free_inodes_count;
    uint32_t blocks_per_group;
    uint32_t inodes_per_group;
    uint32_t inode_size;
    uint32_t first_ino;
    uint32_t first_data_block;
    uint32_t group_count;
    uint32_t desc_size;
    uint32_t incompat;
    uint32_t compat;
    uint32_t ro_compat;
    bool metadata_csum;
    uint32_t csum_seed;
    uint64_t alloc_hint;
    uint64_t gdt_block;
    uint32_t gdt_blocks;
    uint8_t *gdt;
};

struct SkyInode {
    uint16_t mode;
    uint32_t uid;
    uint32_t gid;
    uint16_t links;
    uint32_t flags;
    uint32_t generation;
    uint64_t size;
    uint64_t blocks512;
    uint64_t atime;
    uint64_t ctime;
    uint64_t mtime;
    uint64_t crtime;
    uint8_t block[60];
};

static SkyExt4Mount g_mounts[SKY_EXT4_MAX_MOUNTS];
static uint64_t (*g_clock_fn)(void) = nullptr;

static uint64_t ext4_now(void)
{
    return g_clock_fn ? g_clock_fn() : 0u;
}
static uint32_t make_inode_generation(uint32_t ino, uint64_t now)
{
    uint32_t g = (uint32_t)(now ^ (now >> 32)) ^ (ino * 2654435761u) ^
                 0x9E3779B9u;
    return g ? g : 1u;
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}
static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)(v >> 24);
}
static uint32_t align4(uint32_t v) { return (v + 3u) & ~3u; }

/* ext4 元数据校验使用 CRC32C（Castagnoli，反转多项式 0x82F63B78），
   内核与宿主共用这一份不依赖第三方库的实现。 */
static uint32_t crc32c_update(uint32_t crc, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
    }
    return crc;
}

/* 目录块/extent 块和 inode 的校验种子都先混入 inode 号与 generation。 */
static uint32_t inode_csum_seed_raw(uint32_t seed, uint32_t ino, uint32_t gen)
{
    uint8_t raw[4];
    wr32(raw, ino);
    uint32_t crc = crc32c_update(seed, raw, 4);
    wr32(raw, gen);
    return crc32c_update(crc, raw, 4);
}
static uint32_t inode_csum_seed(SkyExt4Mount *mp, uint32_t ino, uint32_t gen)
{
    return inode_csum_seed_raw(mp->csum_seed, ino, gen);
}
static uint32_t inode_block_seed(SkyExt4Mount *mp, uint32_t ino, uint32_t gen)
{
    return mp->metadata_csum ? inode_csum_seed(mp, ino, gen) : 0u;
}

static int mb_rw(SkyExt4Mount *mp, uint64_t blk, uint32_t count, void *buf,
                 bool write)
{
    if (!mp || !mp->dev.read || !mp->dev.write || count == 0)
        return SK_E_IO;
    uint32_t spb = mp->block_size / 512u;
    if (spb == 0) return SK_E_IO;
    if (blk >= mp->blocks_count || count > mp->blocks_count - blk)
        return SK_E_IO;
    uint64_t lba = blk * spb;
    uint64_t secs = (uint64_t)count * spb;
    if (lba + secs > mp->dev.sectors) return SK_E_IO;
    if (secs > 0xFFFFFFFFu) return SK_E_IO;
    int r;
    if (write)
        r = mp->dev.write(mp->dev.ctx, lba, (uint32_t)secs, buf);
    else
        r = mp->dev.read(mp->dev.ctx, lba, (uint32_t)secs, buf);
    return r == 0 ? SK_E_OK : SK_E_IO;
}
static int mb_read(SkyExt4Mount *mp, uint64_t blk, uint32_t count, void *buf)
{
    return mb_rw(mp, blk, count, buf, false);
}
static int mb_write(SkyExt4Mount *mp, uint64_t blk, uint32_t count,
                    const void *buf)
{
    return mb_rw(mp, blk, count, (void *)buf, true);
}

static void gd_update_csum(SkyExt4Mount *mp, uint32_t group)
{
    if (!mp->metadata_csum || !mp->gdt || group >= mp->group_count) return;
    uint8_t *d = mp->gdt + (uint64_t)group * mp->desc_size;
    uint8_t raw[4];
    wr32(raw, group);
    wr16(d + 0x1E, 0);
    uint32_t crc = crc32c_update(mp->csum_seed, raw, 4);
    crc = crc32c_update(crc, d, mp->desc_size);
    wr16(d + 0x1E, (uint16_t)(crc & 0xFFFFu));
}

static int sync_sb(SkyExt4Mount *mp)
{
    if (mp->metadata_csum)
        wr32(mp->sb + 1020, crc32c_update(0xFFFFFFFFu, mp->sb, 1020));
    /* 主超级块固定在字节偏移 1024，占两个 512 字节扇区。 */
    return mp->dev.write(mp->dev.ctx, 2u, 2u, mp->sb) == 0 ? SK_E_OK
                                                          : SK_E_IO;
}
static int sync_gdt(SkyExt4Mount *mp)
{
    if (!mp->gdt || !mp->gdt_blocks) return SK_E_IO;
    if (mp->metadata_csum)
        for (uint32_t g = 0; g < mp->group_count; g++) gd_update_csum(mp, g);
    return mb_write(mp, mp->gdt_block, mp->gdt_blocks, mp->gdt);
}

static uint8_t *gd_ptr(SkyExt4Mount *mp, uint32_t group)
{
    if (group >= mp->group_count) return nullptr;
    return mp->gdt + (uint64_t)group * mp->desc_size;
}
static uint64_t gd_block_bitmap(SkyExt4Mount *mp, uint32_t g)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return 0;
    uint64_t v = rd32(p + 0);
    if (mp->desc_size >= 64) v |= (uint64_t)rd32(p + 32) << 32;
    return v;
}
static uint64_t gd_inode_bitmap(SkyExt4Mount *mp, uint32_t g)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return 0;
    uint64_t v = rd32(p + 4);
    if (mp->desc_size >= 64) v |= (uint64_t)rd32(p + 36) << 32;
    return v;
}
static uint64_t gd_inode_table(SkyExt4Mount *mp, uint32_t g)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return 0;
    uint64_t v = rd32(p + 8);
    if (mp->desc_size >= 64) v |= (uint64_t)rd32(p + 40) << 32;
    return v;
}
static uint32_t gd_free_blocks(SkyExt4Mount *mp, uint32_t g)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return 0;
    uint32_t v = rd16(p + 12);
    if (mp->desc_size >= 64) v |= (uint32_t)rd16(p + 44) << 16;
    return v;
}
static void gd_set_free_blocks(SkyExt4Mount *mp, uint32_t g, uint32_t v)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return;
    wr16(p + 12, (uint16_t)(v & 0xFFFFu));
    if (mp->desc_size >= 64) wr16(p + 44, (uint16_t)(v >> 16));
}
static uint32_t gd_free_inodes(SkyExt4Mount *mp, uint32_t g)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return 0;
    uint32_t v = rd16(p + 14);
    if (mp->desc_size >= 64) v |= (uint32_t)rd16(p + 46) << 16;
    return v;
}
static void gd_set_free_inodes(SkyExt4Mount *mp, uint32_t g, uint32_t v)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return;
    wr16(p + 14, (uint16_t)(v & 0xFFFFu));
    if (mp->desc_size >= 64) wr16(p + 46, (uint16_t)(v >> 16));
}
static uint32_t gd_used_dirs(SkyExt4Mount *mp, uint32_t g)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return 0;
    uint32_t v = rd16(p + 16);
    if (mp->desc_size >= 64) v |= (uint32_t)rd16(p + 48) << 16;
    return v;
}
static void gd_set_used_dirs(SkyExt4Mount *mp, uint32_t g, uint32_t v)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return;
    wr16(p + 16, (uint16_t)(v & 0xFFFFu));
    if (mp->desc_size >= 64) wr16(p + 48, (uint16_t)(v >> 16));
}
static void gd_set_bitmap_csum(SkyExt4Mount *mp, uint32_t g,
                               const uint8_t *bitmap, int inode_bitmap)
{
    if (!mp->metadata_csum) return;
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return;
    uint32_t len = inode_bitmap ? mp->inodes_per_group / 8u
                                : mp->blocks_per_group / 8u;
    if (len > mp->block_size) len = mp->block_size;
    uint32_t crc = crc32c_update(mp->csum_seed, bitmap, len);
    if (inode_bitmap) {
        wr16(p + 0x1A, (uint16_t)(crc & 0xFFFFu));
        if (mp->desc_size >= 64) wr16(p + 0x3A, (uint16_t)(crc >> 16));
    } else {
        wr16(p + 0x18, (uint16_t)(crc & 0xFFFFu));
        if (mp->desc_size >= 64) wr16(p + 0x38, (uint16_t)(crc >> 16));
    }
}

static int gd_verify_bitmap_csum(SkyExt4Mount *mp, uint32_t g,
                                 int inode_bitmap)
{
    if (!mp->metadata_csum) return SK_E_OK;
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return SK_E_IO;
    if (rd16(p + 0x12) & 3u) return SK_E_OK;
    uint64_t blk = inode_bitmap ? gd_inode_bitmap(mp, g)
                                : gd_block_bitmap(mp, g);
    uint32_t len = inode_bitmap ? mp->inodes_per_group / 8u
                                : mp->blocks_per_group / 8u;
    if (len > mp->block_size) len = mp->block_size;
    uint8_t *bm = (uint8_t *)sf_alloc(mp->block_size);
    if (!bm) return SK_E_NOMEM;
    if (mb_read(mp, blk, 1, bm)) { sf_free(bm); return SK_E_IO; }
    uint32_t crc = crc32c_update(mp->csum_seed, bm, len);
    sf_free(bm);
    uint32_t stored;
    if (inode_bitmap) {
        stored = rd16(p + 0x1A);
        if (mp->desc_size >= 64) stored |= (uint32_t)rd16(p + 0x3A) << 16;
    } else {
        stored = rd16(p + 0x18);
        if (mp->desc_size >= 64) stored |= (uint32_t)rd16(p + 0x38) << 16;
    }
    return crc == stored ? SK_E_OK : SK_E_IO;
}

static void sb_set_free_blocks(SkyExt4Mount *mp, uint64_t v)
{
    wr32(mp->sb + 12, (uint32_t)(v & 0xFFFFFFFFu));
    if (mp->desc_size >= 64) wr32(mp->sb + 344, (uint32_t)(v >> 32));
}
static void sb_set_free_inodes(SkyExt4Mount *mp, uint64_t v)
{
    /* ext4 的 s_inodes_count/s_free_inodes_count 只有 32 位；
       64 位扩展区偏移 348 是 s_min_extra_isize，不能拿来存高 32 位。 */
    wr32(mp->sb + 16, (uint32_t)(v & 0xFFFFFFFFu));
}

/* ------------------------------------------------------------------ */
/* inode 表                                                             */
/* ------------------------------------------------------------------ */
static int inode_io(SkyExt4Mount *mp, uint64_t ino, SkyInode *out,
                    const SkyInode *in, bool full)
{
    if (ino == 0 || ino > mp->inodes_count) return SK_E_INVAL;
    uint32_t g = (uint32_t)((ino - 1) / mp->inodes_per_group);
    uint32_t idx = (uint32_t)((ino - 1) % mp->inodes_per_group);
    uint64_t table = gd_inode_table(mp, g);
    if (!table) return SK_E_IO;
    uint64_t bytes = (uint64_t)idx * mp->inode_size;
    uint64_t blk = table + bytes / mp->block_size;
    uint32_t off = (uint32_t)(bytes % mp->block_size);
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return SK_E_NOMEM;
    int rc = mb_read(mp, blk, 1, buf);
    if (rc) { sf_free(buf); return rc; }
    uint8_t *p = buf + off;
    uint32_t inode_bytes = mp->inode_size;
    if (inode_bytes > mp->block_size - off)
        inode_bytes = mp->block_size - off;
    if (in) {
        if (full) {
            sf_memset(p, 0, inode_bytes);
            if (mp->inode_size >= 130u) {
                uint32_t ex = mp->inode_size - 128u;
                if (ex > 32u) ex = 32u;
                wr16(p + 128, (uint16_t)ex);
            }
        }
        wr16(p + 0, in->mode);
        wr16(p + 2, (uint16_t)(in->uid & 0xFFFFu));
        wr16(p + 120, (uint16_t)(in->uid >> 16));
        wr16(p + 24, (uint16_t)(in->gid & 0xFFFFu));
        wr16(p + 122, (uint16_t)(in->gid >> 16));
        wr16(p + 26, in->links);
        wr32(p + 100, in->generation);
        wr32(p + 8, (uint32_t)in->atime);
        wr32(p + 12, (uint32_t)in->ctime);
        wr32(p + 16, (uint32_t)in->mtime);
        wr32(p + 4, (uint32_t)(in->size & 0xFFFFFFFFu));
        wr32(p + 108, (uint32_t)(in->size >> 32));
        wr32(p + 28, (uint32_t)(in->blocks512 & 0xFFFFFFFFu));
        wr16(p + 116, (uint16_t)(in->blocks512 >> 32));
        wr32(p + 32, in->flags);
        sf_memcpy(p + 40, in->block, 60);
        if (mp->inode_size >= 152u) {
            /* extra 字段低 2 位是秒数高 2 位，其余是纳秒。 */
            uint32_t high = (uint32_t)((in->atime >> 32) & 3u);
            wr32(p + 132, high);
            high = (uint32_t)((in->ctime >> 32) & 3u);
            wr32(p + 136, high);
            high = (uint32_t)((in->mtime >> 32) & 3u);
            wr32(p + 140, high);
            wr32(p + 144, (uint32_t)in->crtime);
            high = (uint32_t)((in->crtime >> 32) & 3u);
            wr32(p + 148, high);
        }
        if (mp->metadata_csum) {
            int has_hi = mp->inode_size > 128u && inode_bytes >= 132u &&
                         rd16(p + 128) >= 4u;
            wr16(p + 124, 0);
            if (has_hi) wr16(p + 130, 0);
            uint32_t crc = inode_csum_seed(mp, (uint32_t)ino, rd32(p + 100));
            crc = crc32c_update(crc, p, inode_bytes);
            wr16(p + 124, (uint16_t)(crc & 0xFFFFu));
            if (has_hi) wr16(p + 130, (uint16_t)(crc >> 16));
        }
        rc = mb_write(mp, blk, 1, buf);
        sf_free(buf);
        return rc;
    }
    if (mp->metadata_csum) {
        int has_hi = mp->inode_size > 128u && inode_bytes >= 132u &&
                     rd16(p + 128) >= 4u;
        uint16_t lo = rd16(p + 124);
        uint16_t hi = has_hi ? rd16(p + 130) : 0;
        wr16(p + 124, 0);
        if (has_hi) wr16(p + 130, 0);
        uint32_t crc = inode_csum_seed(mp, (uint32_t)ino, rd32(p + 100));
        crc = crc32c_update(crc, p, inode_bytes);
        wr16(p + 124, lo);
        if (has_hi) wr16(p + 130, hi);
        /* e2tools/libext2fs 创建的 inode 可能没有 extra_isize，只写低 16 位。 */
        if ((uint16_t)(crc & 0xFFFFu) != lo ||
            (has_hi && (uint16_t)(crc >> 16) != hi)) {
            sf_free(buf);
            return SK_E_IO;
        }
    }
    if (out) {
        sf_memset(out, 0, sizeof(*out));
        out->mode = rd16(p + 0);
        out->uid = (uint32_t)rd16(p + 2) |
                   ((uint32_t)rd16(p + 120) << 16);
        out->gid = (uint32_t)rd16(p + 24) |
                   ((uint32_t)rd16(p + 122) << 16);
        out->links = rd16(p + 26);
        out->flags = rd32(p + 32);
        out->generation = rd32(p + 100);
        out->size = (uint64_t)rd32(p + 4) | ((uint64_t)rd32(p + 108) << 32);
        out->blocks512 = (uint64_t)rd32(p + 28) |
                         ((uint64_t)rd16(p + 116) << 32);
        out->atime = rd32(p + 8);
        out->ctime = rd32(p + 12);
        out->mtime = rd32(p + 16);
        if (mp->inode_size >= 152u) {
            out->atime |= ((uint64_t)(rd32(p + 132) & 3u) << 32);
            out->ctime |= ((uint64_t)(rd32(p + 136) & 3u) << 32);
            out->mtime |= ((uint64_t)(rd32(p + 140) & 3u) << 32);
            out->crtime = (uint64_t)rd32(p + 144) |
                          ((uint64_t)(rd32(p + 148) & 3u) << 32);
        }
        sf_memcpy(out->block, p + 40, 60);
    }
    sf_free(buf);
    return SK_E_OK;
}
static int inode_read(SkyExt4Mount *mp, uint64_t ino, SkyInode *out)
{
    return inode_io(mp, ino, out, nullptr, false);
}
static int inode_write(SkyExt4Mount *mp, uint64_t ino, const SkyInode *in,
                       bool full)
{
    return inode_io(mp, ino, nullptr, in, full);
}
static uint8_t inode_type_from_mode(uint16_t mode)
{
    switch (mode & S_IFMT) {
        case S_IFREG: return SKY_EXT4_DE_REG_FILE;
        case S_IFDIR: return SKY_EXT4_DE_DIR;
        case S_IFLNK: return SKY_EXT4_DE_SYMLINK;
        default: return SKY_EXT4_DE_UNKNOWN;
    }
}
static int inode_is_dir(const SkyInode *in)
{
    return in && (in->mode & S_IFMT) == S_IFDIR;
}
static int inode_is_symlink(const SkyInode *in)
{
    return in && (in->mode & S_IFMT) == S_IFLNK;
}

/* ------------------------------------------------------------------ */
/* 块/inode 分配                                                        */
/* ------------------------------------------------------------------ */
static void zero_block(SkyExt4Mount *mp, uint64_t blk)
{
    uint8_t *z = (uint8_t *)sf_alloc(mp->block_size);
    if (!z) return;
    sf_memset(z, 0, mp->block_size);
    mb_write(mp, blk, 1, z);
    sf_free(z);
}
static uint64_t alloc_block(SkyExt4Mount *mp, uint64_t hint_block)
{
    if (mp->read_only) return 0;
    uint8_t *bm = (uint8_t *)sf_alloc(mp->block_size);
    if (!bm) return 0;
    uint64_t hint = hint_block ? hint_block : mp->alloc_hint;
    if (hint < mp->first_data_block) hint = mp->first_data_block;
    uint32_t start_g = 0;
    uint64_t start_bit = 0;
    if (hint >= mp->first_data_block && hint < mp->blocks_count) {
        uint64_t rel = hint - mp->first_data_block;
        uint64_t g = rel / mp->blocks_per_group;
        if (g < mp->group_count) {
            start_g = (uint32_t)g;
            start_bit = rel % mp->blocks_per_group;
        }
    }
    for (uint32_t n = 0; n < mp->group_count; n++) {
        uint32_t g = (start_g + n) % mp->group_count;
        uint64_t first = mp->first_data_block +
                         (uint64_t)g * mp->blocks_per_group;
        uint64_t valid = mp->blocks_count - first;
        if (valid > mp->blocks_per_group) valid = mp->blocks_per_group;
        uint8_t *gd = gd_ptr(mp, g);
        if (!gd || (rd16(gd + 0x12) & 3u)) continue;
        uint64_t bmap_blk = gd_block_bitmap(mp, g);
        if (!bmap_blk) continue;
        if (mb_read(mp, bmap_blk, 1, bm)) continue;
        uint64_t begin = (n == 0 && start_bit < valid) ? start_bit : 0u;
        for (uint64_t pass = 0; pass < 2; pass++) {
            uint64_t lo = pass == 0 ? begin : 0u;
            uint64_t hi = pass == 0 ? valid : begin;
            for (uint64_t bit = lo; bit < hi; bit++) {
                if (bm[bit >> 3] & (uint8_t)(1u << (bit & 7))) continue;
                bm[bit >> 3] |= (uint8_t)(1u << (bit & 7));
                if (mb_write(mp, bmap_blk, 1, bm)) break;
                gd_set_bitmap_csum(mp, g, bm, 0);
                uint32_t fb = gd_free_blocks(mp, g);
                if (fb > 0) gd_set_free_blocks(mp, g, fb - 1);
                if (mp->free_blocks_count > 0) {
                    mp->free_blocks_count--;
                    sb_set_free_blocks(mp, mp->free_blocks_count);
                }
                sync_gdt(mp);
                sync_sb(mp);
                uint64_t out = first + bit;
                mp->alloc_hint = out + 1u;
                sf_free(bm);
                return out;
            }
        }
    }
    sf_free(bm);
    return 0;
}
static void free_block(SkyExt4Mount *mp, uint64_t blk)
{
    if (mp->read_only || blk < mp->first_data_block ||
        blk >= mp->blocks_count)
        return;
    uint32_t g = (uint32_t)((blk - mp->first_data_block) / mp->blocks_per_group);
    uint64_t bit = (blk - mp->first_data_block) % mp->blocks_per_group;
    uint64_t bmap_blk = gd_block_bitmap(mp, g);
    if (!bmap_blk) return;
    uint8_t *bm = (uint8_t *)sf_alloc(mp->block_size);
    if (!bm) return;
    if (mb_read(mp, bmap_blk, 1, bm) == 0) {
        if (bm[bit >> 3] & (uint8_t)(1u << (bit & 7))) {
            bm[bit >> 3] &= (uint8_t)~(1u << (bit & 7));
            if (mb_write(mp, bmap_blk, 1, bm) == 0) {
                gd_set_bitmap_csum(mp, g, bm, 0);
                gd_set_free_blocks(mp, g, gd_free_blocks(mp, g) + 1);
                mp->free_blocks_count++;
                sb_set_free_blocks(mp, mp->free_blocks_count);
                sync_gdt(mp);
                sync_sb(mp);
                if (mp->alloc_hint == 0 || blk < mp->alloc_hint)
                    mp->alloc_hint = blk;
            }
        }
    }
    sf_free(bm);
}
static uint64_t alloc_inode(SkyExt4Mount *mp)
{
    if (mp->read_only) return 0;
    uint8_t *bm = (uint8_t *)sf_alloc(mp->block_size);
    if (!bm) return 0;
    for (uint32_t g = 0; g < mp->group_count; g++) {
        uint64_t valid = mp->inodes_count -
                         (uint64_t)g * mp->inodes_per_group;
        if (valid > mp->inodes_per_group) valid = mp->inodes_per_group;
        uint8_t *gd = gd_ptr(mp, g);
        if (!gd || (rd16(gd + 0x12) & 3u)) continue;
        uint64_t imap = gd_inode_bitmap(mp, g);
        if (!imap) continue;
        if (mb_read(mp, imap, 1, bm)) continue;
        for (uint64_t bit = 0; bit < valid; bit++) {
            if (bm[bit >> 3] & (uint8_t)(1u << (bit & 7))) continue;
            bm[bit >> 3] |= (uint8_t)(1u << (bit & 7));
            if (mb_write(mp, imap, 1, bm)) break;
            gd_set_bitmap_csum(mp, g, bm, 1);
            uint32_t fi = gd_free_inodes(mp, g);
            if (fi > 0) gd_set_free_inodes(mp, g, fi - 1);
            if (mp->free_inodes_count > 0) {
                mp->free_inodes_count--;
                sb_set_free_inodes(mp, mp->free_inodes_count);
            }
            sync_gdt(mp);
            sync_sb(mp);
            sf_free(bm);
            return (uint64_t)g * mp->inodes_per_group + bit + 1;
        }
    }
    sf_free(bm);
    return 0;
}
static void free_inode(SkyExt4Mount *mp, uint64_t ino)
{
    if (mp->read_only || ino == 0 || ino > mp->inodes_count) return;
    uint32_t g = (uint32_t)((ino - 1) / mp->inodes_per_group);
    uint64_t bit = (ino - 1) % mp->inodes_per_group;
    uint64_t imap = gd_inode_bitmap(mp, g);
    if (!imap) return;
    uint8_t *bm = (uint8_t *)sf_alloc(mp->block_size);
    if (!bm) return;
    if (mb_read(mp, imap, 1, bm) == 0) {
        if (bm[bit >> 3] & (uint8_t)(1u << (bit & 7))) {
            bm[bit >> 3] &= (uint8_t)~(1u << (bit & 7));
            if (mb_write(mp, imap, 1, bm) == 0) {
                gd_set_bitmap_csum(mp, g, bm, 1);
                gd_set_free_inodes(mp, g, gd_free_inodes(mp, g) + 1);
                mp->free_inodes_count++;
                sb_set_free_inodes(mp, mp->free_inodes_count);
                sync_gdt(mp);
                sync_sb(mp);
            }
        }
    }
    sf_free(bm);
}

/* ------------------------------------------------------------------ */
/* extent 树与块映射                                                    */
/* ------------------------------------------------------------------ */
static void extent_root_init(uint8_t root[60])
{
    sf_memset(root, 0, 60);
    wr16(root + 0, EXT4_EXTENT_MAGIC);
    wr16(root + 2, 0);
    wr16(root + 4, 4);
    wr16(root + 6, 0);
    wr32(root + 8, 0);
}
static void extent_hdr_init(uint8_t *buf, uint16_t max_entries, uint16_t depth)
{
    sf_memset(buf, 0, 12);
    wr16(buf + 0, EXT4_EXTENT_MAGIC);
    wr16(buf + 2, 0);
    wr16(buf + 4, max_entries);
    wr16(buf + 6, depth);
    wr32(buf + 8, 0);
}
static void extent_entry_set(uint8_t *p, uint32_t logical, uint64_t phys,
                             uint16_t len)
{
    wr32(p + 0, logical);
    wr16(p + 4, len);
    wr16(p + 6, (uint16_t)(phys >> 32));
    wr32(p + 8, (uint32_t)(phys & 0xFFFFFFFFu));
}
static uint64_t extent_entry_phys(const uint8_t *p)
{
    return (uint64_t)rd32(p + 8) | ((uint64_t)rd16(p + 6) << 32);
}
static uint32_t extent_entry_logical(const uint8_t *p)
{
    return rd32(p);
}
static uint16_t extent_entry_len(const uint8_t *p)
{
    return rd16(p + 4);
}
static void extent_index_set(uint8_t *p, uint32_t logical, uint64_t leaf)
{
    wr32(p + 0, logical);
    wr32(p + 4, (uint32_t)(leaf & 0xFFFFFFFFu));
    wr16(p + 8, (uint16_t)(leaf >> 32));
    wr16(p + 10, 0);
}

static int extent_block_verify(SkyExt4Mount *mp, const uint8_t *node,
                               uint32_t block_seed)
{
    if (!mp->metadata_csum) return 0;
    uint16_t max = rd16(node + 4);
    uint32_t tail = 12u + (uint32_t)max * 12u;
    if (tail + 4u > mp->block_size) return 1;
    uint32_t crc = crc32c_update(block_seed, node, tail);
    return crc == rd32(node + tail) ? 0 : 1;
}
static void extent_block_seal(SkyExt4Mount *mp, uint8_t *node,
                              uint32_t block_seed)
{
    if (!mp->metadata_csum) return;
    uint16_t max = rd16(node + 4);
    uint32_t tail = 12u + (uint32_t)max * 12u;
    if (tail + 4u > mp->block_size) return;
    uint32_t crc = crc32c_update(block_seed, node, tail);
    wr32(node + tail, crc);
}

/* 返回 0=命中，1=空洞/未找到，负值=格式错误。 */
static int extent_lookup_node(SkyExt4Mount *mp, const uint8_t *node,
                              uint16_t depth, uint32_t logical,
                              uint64_t *phys_out, int *unwritten_out,
                              uint32_t block_seed)
{
    if (rd16(node + 0) != EXT4_EXTENT_MAGIC) return -SK_E_IO;
    uint16_t entries = rd16(node + 2);
    uint16_t max = rd16(node + 4);
    if (entries > max) return -SK_E_IO;
    if (depth == 0) {
        const uint8_t *e = node + 12;
        for (uint16_t i = 0; i < entries; i++, e += 12) {
            uint32_t start = extent_entry_logical(e);
            uint16_t raw = extent_entry_len(e);
            if (raw == 0) continue;
            int unw = 0;
            uint32_t len;
            if (raw > 32768u) {
                unw = 1;
                len = raw - 32768u;
            } else {
                len = raw;
            }
            if (logical < start) break;
            if (logical < start + len) {
                *phys_out = extent_entry_phys(e) + (logical - start);
                if (unwritten_out) *unwritten_out = unw;
                return 0;
            }
        }
        return 1;
    }
    uint16_t child_depth = (uint16_t)(depth - 1u);
    const uint8_t *idx = node + 12;
    int chosen = -1;
    for (uint16_t i = 0; i < entries; i++, idx += 12) {
        uint32_t start = rd32(idx);
        if (start <= logical) chosen = i;
        else break;
    }
    if (chosen < 0) chosen = 0;
    if (chosen >= entries) return 1;
    idx = node + 12 + (uint16_t)chosen * 12;
    uint64_t child = (uint64_t)rd32(idx + 4) |
                     ((uint64_t)rd16(idx + 8) << 32);
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return -SK_E_NOMEM;
    if (mb_read(mp, child, 1, buf)) {
        sf_free(buf);
        return -SK_E_IO;
    }
    uint16_t hdr_depth = rd16(buf + 6);
    if (hdr_depth != child_depth || extent_block_verify(mp, buf, block_seed)) {
        sf_free(buf);
        return -SK_E_IO;
    }
    int r = extent_lookup_node(mp, buf, child_depth, logical, phys_out,
                               unwritten_out, block_seed);
    sf_free(buf);
    return r;
}

static int classic_block_lookup(SkyExt4Mount *mp, const uint8_t root[60],
                                uint32_t logical, uint64_t *phys_out)
{
    uint32_t per = mp->block_size / 4u;
    uint32_t ptrs[15];
    for (int i = 0; i < 15; i++) ptrs[i] = rd32(root + i * 4);
    if (logical < 12u) {
        *phys_out = ptrs[logical];
        return *phys_out ? 0 : 1;
    }
    logical -= 12u;
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return -SK_E_NOMEM;
    if (logical < per) {
        if (!ptrs[12]) { sf_free(buf); return 1; }
        if (mb_read(mp, ptrs[12], 1, buf)) { sf_free(buf); return -SK_E_IO; }
        *phys_out = rd32(buf + logical * 4u);
        sf_free(buf);
        return *phys_out ? 0 : 1;
    }
    logical -= per;
    if (logical < per * per) {
        if (!ptrs[13]) { sf_free(buf); return 1; }
        if (mb_read(mp, ptrs[13], 1, buf)) { sf_free(buf); return -SK_E_IO; }
        uint32_t p1 = rd32(buf + (logical / per) * 4u);
        if (!p1) { sf_free(buf); return 1; }
        if (mb_read(mp, p1, 1, buf)) { sf_free(buf); return -SK_E_IO; }
        *phys_out = rd32(buf + (logical % per) * 4u);
        sf_free(buf);
        return *phys_out ? 0 : 1;
    }
    sf_free(buf);
    return 1;
}

/* 0=命中，1=空洞，负值=错误。 */
static int map_logical(SkyExt4Mount *mp, uint32_t inode_flags,
                       const uint8_t root[60], uint64_t logical,
                       uint64_t *phys_out, int *unwritten_out,
                       uint32_t block_seed)
{
    *phys_out = 0;
    if (unwritten_out) *unwritten_out = 0;
    if (inode_flags & EXT4_EXTENTS_FL) {
        if (rd16(root) != EXT4_EXTENT_MAGIC) return -SK_E_IO;
        uint16_t depth = rd16(root + 6);
        if (depth > 5) return -SK_E_IO;
        if (depth == 0) {
            return extent_lookup_node(mp, root, 0, (uint32_t)logical,
                                      phys_out, unwritten_out, block_seed);
        }
        uint16_t entries = rd16(root + 2);
        const uint8_t *idx = root + 12;
        int chosen = -1;
        for (uint16_t i = 0; i < entries; i++, idx += 12) {
            uint32_t start = rd32(idx);
            if (start <= (uint32_t)logical) chosen = i;
            else break;
        }
        if (chosen < 0) chosen = 0;
        if (chosen >= entries || chosen >= 4) return 1;
        idx = root + 12 + (uint16_t)chosen * 12;
        uint64_t child = (uint64_t)rd32(idx + 4) |
                         ((uint64_t)rd16(idx + 8) << 32);
        uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
        if (!buf) return -SK_E_NOMEM;
        if (mb_read(mp, child, 1, buf)) { sf_free(buf); return -SK_E_IO; }
        if (rd16(buf + 6) != (uint16_t)(depth - 1u) ||
            extent_block_verify(mp, buf, block_seed)) {
            sf_free(buf);
            return -SK_E_IO;
        }
        int r = extent_lookup_node(mp, buf, (uint16_t)(depth - 1u),
                                   (uint32_t)logical, phys_out, unwritten_out,
                                   block_seed);
        sf_free(buf);
        return r;
    }
    if (logical > 0xFFFFFFFFu) return 1;
    return classic_block_lookup(mp, root, (uint32_t)logical, phys_out);
}

struct ExtentSplit {
    int active;
    uint32_t logical;
    uint64_t blk;
};

static uint16_t extent_node_max(SkyExt4Mount *mp)
{
    return (uint16_t)((mp->block_size - 12u) / 12u);
}
static int extent_store_node(SkyExt4Mount *mp, uint8_t *node,
                             uint64_t node_blk, int is_root,
                             uint32_t block_seed)
{
    if (is_root || !node_blk) return SK_E_OK;
    extent_block_seal(mp, node, block_seed);
    return mb_write(mp, node_blk, 1, node);
}
static int extent_insert_entry(SkyExt4Mount *mp, uint8_t *node,
                               uint32_t node_bytes, uint16_t max,
                               uint16_t depth, uint32_t insert_idx,
                               const uint8_t ins[12], uint64_t node_blk,
                               int is_root, ExtentSplit *split,
                               uint32_t block_seed, uint64_t *meta_added)
{
    uint16_t entries = rd16(node + 2);
    if (entries < max) {
        if (insert_idx > entries) insert_idx = entries;
        if (entries > insert_idx) {
            sf_memcpy(node + 12 + (uint32_t)(insert_idx + 1u) * 12u,
                      node + 12 + (uint32_t)insert_idx * 12u,
                      (size_t)(entries - insert_idx) * 12u);
        }
        sf_memcpy(node + 12 + (uint32_t)insert_idx * 12u, ins, 12);
        wr16(node + 2, (uint16_t)(entries + 1u));
        return extent_store_node(mp, node, node_blk, is_root, block_seed);
    }
    if (entries != max) return SK_E_IO;
    uint32_t total = (uint32_t)max + 1u;
    uint8_t *arr = (uint8_t *)sf_alloc((size_t)total * 12u);
    if (!arr) return SK_E_NOMEM;
    if (insert_idx > entries) insert_idx = entries;
    for (uint32_t i = 0; i < total; i++) {
        if (i < insert_idx) sf_memcpy(arr + i * 12u, node + 12 + i * 12u, 12);
        else if (i == insert_idx) sf_memcpy(arr + i * 12u, ins, 12);
        else sf_memcpy(arr + i * 12u, node + 12 + (i - 1u) * 12u, 12);
    }
    uint64_t new_blk = alloc_block(mp, 0);
    if (!new_blk) { sf_free(arr); return SK_E_NOSPC; }
    uint8_t *nb = (uint8_t *)sf_alloc(mp->block_size);
    if (!nb) { sf_free(arr); free_block(mp, new_blk); return SK_E_NOMEM; }
    uint32_t left = total / 2u;
    uint32_t right = total - left;
    sf_memset(nb, 0, mp->block_size);
    extent_hdr_init(nb, max, depth);
    wr16(nb + 2, (uint16_t)right);
    sf_memcpy(nb + 12, arr + left * 12u, (size_t)right * 12u);
    wr16(node + 2, (uint16_t)left);
    sf_memcpy(node + 12, arr, (size_t)left * 12u);
    if (max + 1u <= (uint32_t)node_bytes / 12u)
        sf_memset(node + 12 + left * 12u, 0,
                  (size_t)(total - left) * 12u <= node_bytes - 12u - left * 12u
                      ? (size_t)(total - left) * 12u
                      : (node_bytes - 12u - left * 12u));
    extent_block_seal(mp, nb, block_seed);
    int rc = mb_write(mp, new_blk, 1, nb);
    if (rc) {
        sf_free(nb);
        sf_free(arr);
        free_block(mp, new_blk);
        return rc;
    }
    rc = extent_store_node(mp, node, node_blk, is_root, block_seed);
    if (rc) {
        sf_free(nb);
        sf_free(arr);
        free_block(mp, new_blk);
        return rc;
    }
    if (meta_added) (*meta_added)++;
    if (split) {
        split->active = 1;
        split->logical = rd32(nb + 12);
        split->blk = new_blk;
    }
    sf_free(nb);
    sf_free(arr);
    return SK_E_OK;
}

static int extent_insert_node(SkyExt4Mount *mp, uint8_t *node,
                              uint32_t node_bytes, uint16_t max,
                              uint16_t depth, uint32_t logical, uint64_t phys,
                              uint64_t node_blk, int is_root,
                              ExtentSplit *split, uint32_t block_seed,
                              uint64_t *meta_added)
{
    if (rd16(node + 0) != EXT4_EXTENT_MAGIC) return SK_E_IO;
    uint16_t entries = rd16(node + 2);
    if (entries > max) return SK_E_IO;
    if (depth == 0) {
        uint16_t idx = 0;
        const uint8_t *e = node + 12;
        while (idx < entries && extent_entry_logical(e) < logical) {
            idx++;
            e += 12;
        }
        if (idx < entries && extent_entry_logical(e) == logical)
            return SK_E_EXIST;
        if (idx > 0) {
            uint8_t *left = node + 12 + (uint32_t)(idx - 1u) * 12u;
            uint32_t lstart = extent_entry_logical(left);
            uint32_t llen = extent_entry_len(left);
            uint64_t lphys = extent_entry_phys(left);
            int unw = llen > 32768u;
            uint32_t real = unw ? llen - 32768u : llen;
            if (!unw && real < 32765u && lstart + real == logical &&
                lphys + real == phys) {
                wr16(left + 4, (uint16_t)(real + 1u));
                return extent_store_node(mp, node, node_blk, is_root,
                                         block_seed);
            }
        }
        if (idx < entries) {
            uint8_t *right = node + 12 + (uint32_t)idx * 12u;
            uint32_t rstart = extent_entry_logical(right);
            uint16_t rraw = extent_entry_len(right);
            uint64_t rphys = extent_entry_phys(right);
            int unw = rraw > 32768u;
            uint32_t rlen = unw ? rraw - 32768u : rraw;
            if (!unw && rlen < 32765u && logical + 1u == rstart &&
                phys + 1u == rphys) {
                wr32(right + 0, logical);
                wr16(right + 4, (uint16_t)(rlen + 1u));
                wr16(right + 6, (uint16_t)(phys >> 32));
                wr32(right + 8, (uint32_t)(phys & 0xFFFFFFFFu));
                return extent_store_node(mp, node, node_blk, is_root,
                                         block_seed);
            }
        }
        uint8_t ins[12];
        extent_entry_set(ins, logical, phys, 1);
        if (entries >= max) {
            if (is_root) return SK_E_NOSPC;
            return extent_insert_entry(mp, node, node_bytes, max, depth, idx,
                                       ins, node_blk, is_root, split,
                                       block_seed, meta_added);
        }
        return extent_insert_entry(mp, node, node_bytes, max, depth, idx, ins,
                                   node_blk, is_root, split, block_seed,
                                   meta_added);
    }
    if (entries == 0) {
        if (is_root) return SK_E_IO;
        return SK_E_IO;
    }
    uint16_t child_idx = 0;
    const uint8_t *idxp = node + 12;
    for (uint16_t i = 0; i < entries; i++, idxp += 12) {
        if (rd32(idxp) <= logical) child_idx = i;
        else break;
    }
    idxp = node + 12 + (uint32_t)child_idx * 12u;
    uint64_t child_blk = (uint64_t)rd32(idxp + 4) |
                         ((uint64_t)rd16(idxp + 8) << 32);
    uint8_t *child = (uint8_t *)sf_alloc(mp->block_size);
    if (!child) return SK_E_NOMEM;
    int rc = mb_read(mp, child_blk, 1, child);
    if (rc) { sf_free(child); return rc; }
    if (rd16(child + 6) != (uint16_t)(depth - 1u) ||
        extent_block_verify(mp, child, block_seed)) {
        sf_free(child);
        return SK_E_IO;
    }
    uint16_t cmax = rd16(child + 4);
    if (cmax == 0 || cmax > extent_node_max(mp)) {
        sf_free(child);
        return SK_E_IO;
    }
    ExtentSplit csplit;
    sf_memset(&csplit, 0, sizeof(csplit));
    rc = extent_insert_node(mp, child, mp->block_size, cmax,
                            (uint16_t)(depth - 1u), logical, phys, child_blk,
                            0, &csplit, block_seed, meta_added);
    if (rc) { sf_free(child); return rc; }
    if (!csplit.active) { sf_free(child); return SK_E_OK; }
    uint8_t ins[12];
    extent_index_set(ins, csplit.logical, csplit.blk);
    uint16_t pos = 0;
    const uint8_t *p = node + 12;
    while (pos < entries && rd32(p) < csplit.logical) { pos++; p += 12; }
    if (entries >= max) {
        sf_free(child);
        if (is_root) return SK_E_NOSPC;
        return extent_insert_entry(mp, node, node_bytes, max, depth, pos, ins,
                                   node_blk, is_root, split, block_seed,
                                   meta_added);
    }
    rc = extent_insert_entry(mp, node, node_bytes, max, depth, pos, ins,
                             node_blk, is_root, split, block_seed, meta_added);
    sf_free(child);
    return rc;
}

static int extent_grow_root(SkyExt4Mount *mp, uint8_t root[60],
                            uint16_t depth, uint32_t logical,
                            uint32_t block_seed, uint64_t *meta_added)
{
    uint16_t entries = rd16(root + 2);
    if (entries > 4) return SK_E_IO;
    uint64_t child_blk = alloc_block(mp, 0);
    if (!child_blk) return SK_E_NOSPC;
    uint8_t *child = (uint8_t *)sf_alloc(mp->block_size);
    if (!child) { free_block(mp, child_blk); return SK_E_NOMEM; }
    sf_memset(child, 0, mp->block_size);
    uint16_t cmax = extent_node_max(mp);
    extent_hdr_init(child, cmax, depth);
    wr16(child + 2, entries);
    if (entries) sf_memcpy(child + 12, root + 12, (size_t)entries * 12u);
    extent_block_seal(mp, child, block_seed);
    int rc = mb_write(mp, child_blk, 1, child);
    if (rc) {
        sf_free(child);
        free_block(mp, child_blk);
        return rc;
    }
    uint32_t first = entries ? rd32(child + 12) : logical;
    sf_free(child);
    if (meta_added) (*meta_added)++;
    extent_root_init(root);
    wr16(root + 2, 1);
    wr16(root + 6, (uint16_t)(depth + 1u));
    extent_index_set(root + 12, first, child_blk);
    return SK_E_OK;
}

static int extent_append(SkyExt4Mount *mp, uint8_t root[60], uint32_t logical,
                         uint64_t phys, uint32_t block_seed,
                         uint64_t *meta_added)
{
    if (meta_added) *meta_added = 0;
    if (rd16(root + 0) != EXT4_EXTENT_MAGIC) extent_root_init(root);
    uint16_t depth = rd16(root + 6);
    if (depth > 4) return SK_E_IO;
    uint16_t max = rd16(root + 4);
    if (max == 0 || max > 4) { max = 4; wr16(root + 4, 4); }
    uint16_t entries = rd16(root + 2);
    if (entries > max) return SK_E_IO;
    if (entries >= max) {
        if (depth >= 4) return SK_E_NOSPC;
        int gr = extent_grow_root(mp, root, depth, logical, block_seed,
                                  meta_added);
        if (gr) return gr;
        depth = (uint16_t)(depth + 1u);
        max = 4;
    }
    ExtentSplit split;
    sf_memset(&split, 0, sizeof(split));
    int rc = extent_insert_node(mp, root, 60, max, depth, logical, phys, 0, 1,
                                &split, block_seed, meta_added);
    if (rc) return rc;
    if (split.active) return SK_E_IO;
    return SK_E_OK;
}

static void free_extent_leaf_blocks(SkyExt4Mount *mp, const uint8_t *node,
                                    uint16_t depth);
static void free_extent_node(SkyExt4Mount *mp, const uint8_t *node,
                             uint16_t depth, bool is_root, uint64_t root_blk)
{
    if (rd16(node + 0) != EXT4_EXTENT_MAGIC) return;
    uint16_t entries = rd16(node + 2);
    uint16_t max = rd16(node + 4);
    if (entries > max) return;
    if (depth == 0) {
        const uint8_t *e = node + 12;
        for (uint16_t i = 0; i < entries; i++, e += 12) {
            uint16_t raw = extent_entry_len(e);
            if (!raw) continue;
            uint32_t len = raw > 32768u ? raw - 32768u : raw;
            uint64_t start = extent_entry_phys(e);
            for (uint32_t j = 0; j < len; j++) free_block(mp, start + j);
        }
    } else {
        const uint8_t *idx = node + 12;
        for (uint16_t i = 0; i < entries; i++, idx += 12) {
            uint64_t child = (uint64_t)rd32(idx + 4) |
                             ((uint64_t)rd16(idx + 8) << 32);
            uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
            if (!buf) continue;
            if (mb_read(mp, child, 1, buf) == 0)
                free_extent_node(mp, buf, (uint16_t)(depth - 1u), false, 0);
            sf_free(buf);
            free_block(mp, child);
        }
    }
    if (!is_root && root_blk) free_block(mp, root_blk);
}
static void free_extent_leaf_blocks(SkyExt4Mount *mp, const uint8_t *node,
                                    uint16_t depth)
{
    free_extent_node(mp, node, depth, true, 0);
}

/* 把 extent 树裁剪到 keep_blocks 个逻辑块以内，释放尾部数据块。 */
static int extent_trim_node(SkyExt4Mount *mp, uint8_t *node, uint16_t depth,
                            uint64_t node_blk, int is_root,
                            uint32_t keep_blocks, uint64_t *freed,
                            int *empty_out, uint32_t block_seed)
{
    if (rd16(node + 0) != EXT4_EXTENT_MAGIC) return SK_E_IO;
    uint16_t entries = rd16(node + 2);
    uint16_t max = rd16(node + 4);
    if (entries > max) return SK_E_IO;
    if (depth == 0) {
        uint16_t out = 0;
        for (uint16_t i = 0; i < entries; i++) {
            uint8_t ent[12];
            sf_memcpy(ent, node + 12 + (uint32_t)i * 12u, 12);
            uint32_t start = extent_entry_logical(ent);
            uint16_t raw = extent_entry_len(ent);
            if (!raw) continue;
            int unw = raw > 32768u;
            uint32_t len = unw ? raw - 32768u : raw;
            uint64_t phys = extent_entry_phys(ent);
            if (start >= keep_blocks) {
                for (uint32_t j = 0; j < len; j++) free_block(mp, phys + j);
                if (freed) *freed += len;
                continue;
            }
            if ((uint64_t)start + len > keep_blocks) {
                uint32_t keep_len = keep_blocks - start;
                for (uint32_t j = keep_len; j < len; j++)
                    free_block(mp, phys + j);
                if (freed) *freed += len - keep_len;
                wr16(ent + 4, (uint16_t)(keep_len | (unw ? 32768u : 0u)));
                len = keep_len;
            }
            if (len == 0) continue;
            sf_memcpy(node + 12 + (uint32_t)out * 12u, ent, 12);
            out++;
        }
        wr16(node + 2, out);
        int rc = extent_store_node(mp, node, node_blk, is_root, block_seed);
        if (empty_out) *empty_out = (out == 0);
        return rc;
    }
    uint16_t out = 0;
    for (uint16_t i = 0; i < entries; i++) {
        uint8_t idx[12];
        sf_memcpy(idx, node + 12 + (uint32_t)i * 12u, 12);
        uint64_t child_blk = (uint64_t)rd32(idx + 4) |
                             ((uint64_t)rd16(idx + 8) << 32);
        uint8_t *child = (uint8_t *)sf_alloc(mp->block_size);
        if (!child) return SK_E_NOMEM;
        int rc = mb_read(mp, child_blk, 1, child);
        if (rc) { sf_free(child); return rc; }
        if (extent_block_verify(mp, child, block_seed)) {
            sf_free(child);
            return SK_E_IO;
        }
        int cempty = 0;
        rc = extent_trim_node(mp, child, (uint16_t)(depth - 1u), child_blk, 0,
                              keep_blocks, freed, &cempty, block_seed);
        if (rc) { sf_free(child); return rc; }
        if (cempty) {
            sf_free(child);
            free_block(mp, child_blk);
            if (freed) (*freed)++;
            continue;
        }
        uint32_t first = rd32(child + 12);
        sf_free(child);
        wr32(idx + 0, first);
        if (out != i)
            sf_memcpy(node + 12 + (uint32_t)out * 12u, idx, 12);
        out++;
    }
    wr16(node + 2, out);
    int rc = extent_store_node(mp, node, node_blk, is_root, block_seed);
    if (empty_out) *empty_out = (out == 0);
    return rc;
}
static void free_classic_blocks(SkyExt4Mount *mp, const uint8_t root[60])
{
    uint32_t ptrs[15];
    for (int i = 0; i < 15; i++) ptrs[i] = rd32(root + i * 4);
    for (int i = 0; i < 12; i++)
        if (ptrs[i]) free_block(mp, ptrs[i]);
    uint32_t per = mp->block_size / 4u;
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return;
    if (ptrs[12] && mb_read(mp, ptrs[12], 1, buf) == 0) {
        for (uint32_t i = 0; i < per; i++) {
            uint32_t b = rd32(buf + i * 4u);
            if (b) free_block(mp, b);
        }
        free_block(mp, ptrs[12]);
    }
    if (ptrs[13] && mb_read(mp, ptrs[13], 1, buf) == 0) {
        for (uint32_t i = 0; i < per; i++) {
            uint32_t p1 = rd32(buf + i * 4u);
            if (!p1) continue;
            uint8_t *b2 = (uint8_t *)sf_alloc(mp->block_size);
            if (b2 && mb_read(mp, p1, 1, b2) == 0) {
                for (uint32_t j = 0; j < per; j++) {
                    uint32_t b = rd32(b2 + j * 4u);
                    if (b) free_block(mp, b);
                }
            }
            if (b2) sf_free(b2);
            free_block(mp, p1);
        }
        free_block(mp, ptrs[13]);
    }
    sf_free(buf);
}

/* ------------------------------------------------------------------ */
/* 挂载点与路径                                                         */
/* ------------------------------------------------------------------ */
#ifdef SKYFS_HOST_TEST
static int strcmp_n(const char *a, const char *b)
{
    return strcmp(a, b);
}
#else
static int strcmp_n(const char *a, const char *b)
{
    while (*a && *b && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}
#endif
static void normalize_mount_name(const char *src, char *dst, size_t cap)
{
    size_t n = sf_strlen(src);
    while (n > 1 && src[n - 1] == '/') n--;
    if (n >= cap) n = cap - 1;
    sf_memcpy(dst, src, n);
    dst[n] = '\0';
}
static SkyExt4Mount *find_mount_path(const char *path, const char **rel)
{
    if (!path || path[0] != '/') return nullptr;
    SkyExt4Mount *best = nullptr;
    const char *best_rel = nullptr;
    size_t best_len = 0;
    for (int i = 0; i < SKY_EXT4_MAX_MOUNTS; i++) {
        SkyExt4Mount *mp = &g_mounts[i];
        if (!mp->used) continue;
        size_t n = sf_strlen(mp->name);
        if (n == 1 && mp->name[0] == '/') {
            if (!best) { best = mp; best_rel = path; best_len = 1; }
            continue;
        }
        if (sf_strlen(path) < n) continue;
        int eq = 1;
        for (size_t j = 0; j < n; j++)
            if (path[j] != mp->name[j]) { eq = 0; break; }
        if (!eq) continue;
        if (path[n] != '\0' && path[n] != '/') continue;
        if (n > best_len) {
            best = mp;
            best_rel = path + n;
            best_len = n;
        }
    }
    if (best && rel) {
        const char *p = best_rel ? best_rel : path;
        while (*p == '/') p++;
        *rel = p;
    }
    return best;
}
static SkyExt4Mount *find_mount_name(const char *name)
{
    char norm[64];
    normalize_mount_name(name, norm, sizeof(norm));
    for (int i = 0; i < SKY_EXT4_MAX_MOUNTS; i++) {
        if (!g_mounts[i].used) continue;
        if (!strcmp_n(g_mounts[i].name, norm)) return &g_mounts[i];
    }
    return nullptr;
}

static int dir_lookup(SkyExt4Mount *mp, uint32_t dir_ino, const SkyInode *dir,
                      const char *name, size_t name_len, uint32_t *ino_out,
                      uint8_t *type_out);
static int split_parent_path(SkyExt4Mount *mp, const char *path,
                             char parent_rel[SKY_EXT4_PATH_MAX],
                             char base[SKY_EXT4_NAME_MAX + 1]);

static int read_symlink_inode(SkyExt4Mount *mp, uint32_t ino,
                              const SkyInode *in, char *buf, size_t cap,
                              size_t *out_len)
{
    if (!in || !buf || cap == 0 || !inode_is_symlink(in)) return SK_E_INVAL;
    uint64_t sz = in->size;
    if (sz >= cap) return SK_E_NAMETOOLONG;
    if (sz < 60u && !(in->flags & EXT4_EXTENTS_FL)) {
        if (sz) sf_memcpy(buf, in->block, (size_t)sz);
        buf[sz] = '\0';
        if (out_len) *out_len = (size_t)sz;
        return SK_E_OK;
    }
    uint8_t *blk = (uint8_t *)sf_alloc(mp->block_size);
    if (!blk) return SK_E_NOMEM;
    size_t done = 0;
    int err = SK_E_OK;
    while (done < sz) {
        uint64_t lb = done / mp->block_size;
        uint32_t off = (uint32_t)(done % mp->block_size);
        size_t chunk = mp->block_size - off;
        if (chunk > sz - done) chunk = (size_t)(sz - done);
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, in->flags, in->block, lb, &phys, &unw,
                             inode_block_seed(mp, ino, in->generation));
        if (mr < 0) { err = -mr; break; }
        if (mr != 0 || !phys || unw) {
            sf_memset(buf + done, 0, chunk);
        } else {
            if (mb_read(mp, phys, 1, blk)) { err = SK_E_IO; break; }
            sf_memcpy(buf + done, blk + off, chunk);
        }
        done += chunk;
    }
    sf_free(blk);
    if (err) return err;
    buf[sz] = '\0';
    if (out_len) *out_len = (size_t)sz;
    return SK_E_OK;
}

static int resolve_from(SkyExt4Mount *mp, uint32_t base_ino, const char *rel,
                        int follow_last, uint32_t *ino_out,
                        SkyInode *inode_out)
{
    char work[SKY_EXT4_PATH_MAX * 2u];
    size_t rlen = sf_strlen(rel ? rel : "");
    if (rlen >= SKY_EXT4_PATH_MAX) return SK_E_NAMETOOLONG;
    if (rlen) sf_memcpy(work, rel, rlen);
    work[rlen] = '\0';
    uint32_t cur = base_ino;
    SkyInode cur_in;
    int rc = inode_read(mp, cur, &cur_in);
    if (rc) return rc;
    int links = 0;
    char *cursor = work;
    for (;;) {
        char *p = cursor;
        while (*p == '/') p++;
        if (!*p) break;
        if (!inode_is_dir(&cur_in)) return SK_E_NOTDIR;
        char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len > SKY_EXT4_NAME_MAX) return SK_E_NAMETOOLONG;
        while (*p == '/') p++;
        int last = (*p == '\0');
        cursor = p;
        uint32_t next = 0;
        uint8_t ntype = 0;
        rc = dir_lookup(mp, cur, &cur_in, start, len, &next, &ntype);
        if (rc) return rc;
        SkyInode next_in;
        rc = inode_read(mp, next, &next_in);
        if (rc) return rc;
        if (inode_is_symlink(&next_in) && (!last || follow_last)) {
            if (++links > 8) return SK_E_LOOP;
            char target[SKY_EXT4_PATH_MAX];
            size_t tlen = 0;
            rc = read_symlink_inode(mp, next, &next_in, target, sizeof(target),
                                    &tlen);
            if (rc) return rc;
            if (tlen == 0) return SK_E_NOENT;
            uint32_t next_base = cur;
            const char *tgt = target;
            size_t mplen = sf_strlen(mp->name);
            if (tgt[0] == '/') {
                next_base = 2;
                if (mplen > 0 && sf_strlen(tgt) >= mplen &&
                    sf_memcmp(tgt, mp->name, mplen) == 0 &&
                    (tgt[mplen] == '\0' || tgt[mplen] == '/')) {
                    tgt += mplen;
                }
                while (*tgt == '/') tgt++;
            }
            size_t tl = sf_strlen(tgt);
            size_t rest_len = sf_strlen(cursor);
            if (tl + (rest_len ? 1u + rest_len : 0u) >= sizeof(work))
                return SK_E_NAMETOOLONG;
            char rebuilt[SKY_EXT4_PATH_MAX * 2u];
            size_t pos = 0;
            if (tl) { sf_memcpy(rebuilt + pos, tgt, tl); pos += tl; }
            if (rest_len) {
                if (pos) rebuilt[pos++] = '/';
                sf_memcpy(rebuilt + pos, cursor, rest_len);
                pos += rest_len;
            }
            rebuilt[pos] = '\0';
            sf_memcpy(work, rebuilt, pos + 1u);
            cursor = work;
            cur = next_base;
            rc = inode_read(mp, cur, &cur_in);
            if (rc) return rc;
            continue;
        }
        cur = next;
        cur_in = next_in;
        if (last) break;
    }
    if (ino_out) *ino_out = cur;
    if (inode_out) *inode_out = cur_in;
    return SK_E_OK;
}

static int resolve_rel(SkyExt4Mount *mp, const char *rel, uint32_t *ino_out,
                       SkyInode *inode_out)
{
    return resolve_from(mp, 2, rel, 1, ino_out, inode_out);
}
static int lookup_nofollow(SkyExt4Mount *mp, const char *path,
                           uint32_t *ino_out, SkyInode *inode_out)
{
    char parent_rel[SKY_EXT4_PATH_MAX];
    char base[SKY_EXT4_NAME_MAX + 1];
    int rc = split_parent_path(mp, path, parent_rel, base);
    if (rc) {
        if (rc == SK_E_ISDIR && path && path[0] == '/') {
            const char *rel = nullptr;
            find_mount_path(path, &rel);
            if (rel && (!*rel || (rel[0] == '/' && rel[1] == '\0'))) {
                if (ino_out) *ino_out = 2;
                return inode_out ? inode_read(mp, 2, inode_out) : SK_E_OK;
            }
        }
        return rc;
    }
    uint32_t parent_ino = 2;
    SkyInode parent_in;
    rc = resolve_rel(mp, parent_rel, &parent_ino, &parent_in);
    if (rc) return rc;
    if (!inode_is_dir(&parent_in)) return SK_E_NOTDIR;
    uint32_t ino = 0;
    uint8_t ftype = 0;
    rc = dir_lookup(mp, parent_ino, &parent_in, base, sf_strlen(base), &ino,
                    &ftype);
    if (rc) return rc;
    if (ino_out) *ino_out = ino;
    if (inode_out) return inode_read(mp, ino, inode_out);
    return SK_E_OK;
}

/* 返回 0=找到，SK_E_NOTDIR/ENOENT 等。 */
static int split_parent_path(SkyExt4Mount *mp, const char *path,
                             char parent_rel[SKY_EXT4_PATH_MAX],
                             char base[SKY_EXT4_NAME_MAX + 1])
{
    const char *rel = nullptr;
    if (find_mount_path(path, &rel) != mp) return SK_E_INVAL;
    size_t len = sf_strlen(rel);
    while (len > 0 && rel[len - 1] == '/') len--;
    if (len == 0) return SK_E_ISDIR;
    if (len >= SKY_EXT4_PATH_MAX) return SK_E_NAMETOOLONG;
    char work[SKY_EXT4_PATH_MAX];
    sf_memcpy(work, rel, len);
    work[len] = '\0';
    int slash = -1;
    for (int i = (int)len - 1; i >= 0; i--)
        if (work[i] == '/') { slash = i; break; }
    const char *b = slash >= 0 ? work + slash + 1 : work;
    size_t blen = sf_strlen(b);
    if (blen == 0) return SK_E_ISDIR;
    if (blen > SKY_EXT4_NAME_MAX) return SK_E_NAMETOOLONG;
    sf_memcpy(base, b, blen + 1);
    if (slash < 0) {
        parent_rel[0] = '\0';
    } else {
        size_t plen = (size_t)slash;
        sf_memcpy(parent_rel, work, plen);
        parent_rel[plen] = '\0';
    }
    return SK_E_OK;
}

/* ------------------------------------------------------------------ */
/* 目录读/查找/添加                                                     */
/* ------------------------------------------------------------------ */
static uint8_t dir_entry_type_from_disk(SkyExt4Mount *mp, uint8_t raw_type,
                                        uint32_t ino)
{
    if (raw_type != 0 || !(mp->incompat & EXT4_INCOMPAT_FILETYPE))
        return raw_type;
    SkyInode in;
    if (inode_read(mp, ino, &in) == 0)
        return inode_type_from_mode(in.mode);
    return SKY_EXT4_DE_UNKNOWN;
}

static uint32_t dir_block_limit(SkyExt4Mount *mp)
{
    return mp->metadata_csum ? mp->block_size - 12u : mp->block_size;
}
static int dir_block_verify(SkyExt4Mount *mp, const uint8_t *buf,
                            uint32_t dir_ino, uint32_t gen)
{
    if (!mp->metadata_csum) return SK_E_OK;
    uint32_t lim = mp->block_size - 12u;
    const uint8_t *t = buf + lim;
    if (rd32(t) != 0 || rd16(t + 4) != 12u || t[6] != 0x00u ||
        t[7] != 0xDEu)
        return SK_E_IO;
    uint32_t crc = crc32c_update(inode_csum_seed(mp, dir_ino, gen), buf, lim);
    return crc == rd32(t + 8) ? SK_E_OK : SK_E_IO;
}
static void dir_block_seal(SkyExt4Mount *mp, uint8_t *buf, uint32_t dir_ino,
                           uint32_t gen)
{
    if (!mp->metadata_csum) return;
    uint32_t lim = mp->block_size - 12u;
    uint8_t *t = buf + lim;
    wr32(t, 0);
    wr16(t + 4, 12);
    t[6] = 0x00u;
    t[7] = 0xDEu;
    uint32_t crc = crc32c_update(inode_csum_seed(mp, dir_ino, gen), buf, lim);
    wr32(t + 8, crc);
}

static int dir_lookup(SkyExt4Mount *mp, uint32_t dir_ino, const SkyInode *dir,
                      const char *name, size_t name_len, uint32_t *ino_out,
                      uint8_t *type_out)
{
    if (!dir || (dir->mode & S_IFMT) != S_IFDIR) return SK_E_NOTDIR;
    uint64_t blocks = (dir->size + mp->block_size - 1) / mp->block_size;
    if (blocks == 0) return SK_E_IO;
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return SK_E_NOMEM;
    int result = SK_E_NOENT;
    uint32_t block_seed = inode_block_seed(mp, dir_ino, dir->generation);
    uint32_t lim = dir_block_limit(mp);
    for (uint64_t bi = 0; bi < blocks; bi++) {
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, dir->flags, dir->block, bi, &phys, &unw,
                             block_seed);
        if (mr < 0) { result = -mr; break; }
        if (mr != 0 || phys == 0 || unw) continue;
        if (mb_read(mp, phys, 1, buf)) { result = SK_E_IO; break; }
        if (dir_block_verify(mp, buf, dir_ino, dir->generation)) {
            result = SK_E_IO;
            break;
        }
        uint32_t off = 0;
        while (off + 8u <= lim) {
            uint32_t eino = rd32(buf + off);
            uint16_t rec = rd16(buf + off + 4);
            uint8_t nlen = buf[off + 6];
            uint8_t ftype = buf[off + 7];
            if (rec < 8u || (rec & 3u) || off + rec > lim)
                break;
            if (eino != 0 && nlen == name_len && off + 8u + nlen <= lim &&
                sf_memcmp(buf + off + 8, name, name_len) == 0) {
                *ino_out = eino;
                if (type_out)
                    *type_out = dir_entry_type_from_disk(mp, ftype, eino);
                sf_free(buf);
                return SK_E_OK;
            }
            off += rec;
        }
    }
    sf_free(buf);
    return result;
}

static int dir_add_entry(SkyExt4Mount *mp, uint32_t dir_ino, SkyInode *dir,
                         const char *name, size_t name_len, uint32_t target_ino,
                         uint8_t file_type)
{
    if (name_len == 0 || name_len > SKY_EXT4_NAME_MAX) return SK_E_INVAL;
    if ((dir->mode & S_IFMT) != S_IFDIR) return SK_E_NOTDIR;
    uint32_t need = align4((uint32_t)(8u + name_len));
    uint64_t blocks = (dir->size + mp->block_size - 1) / mp->block_size;
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return SK_E_NOMEM;
    if (blocks == 0) blocks = 1;
    uint32_t block_seed = inode_block_seed(mp, dir_ino, dir->generation);
    uint32_t lim = dir_block_limit(mp);
    for (uint64_t bi = 0; bi < blocks; bi++) {
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, dir->flags, dir->block, (uint32_t)bi, &phys,
                             &unw, block_seed);
        if (mr < 0) { sf_free(buf); return -mr; }
        if (mr != 0 || phys == 0 || unw) continue;
        if (mb_read(mp, phys, 1, buf)) { sf_free(buf); return SK_E_IO; }
        if (dir_block_verify(mp, buf, dir_ino, dir->generation)) {
            sf_free(buf);
            return SK_E_IO;
        }
        uint32_t off = 0;
        while (off + 8u <= lim) {
            uint32_t eino = rd32(buf + off);
            uint16_t rec = rd16(buf + off + 4);
            uint8_t nlen = buf[off + 6];
            if (rec < 8u || (rec & 3u) || off + rec > lim)
                break;
            uint32_t actual = align4((uint32_t)8u + nlen);
            if (eino == 0) {
                if (rec >= need) {
                    wr32(buf + off, target_ino);
                    wr16(buf + off + 4, rec);
                    buf[off + 6] = (uint8_t)name_len;
                    buf[off + 7] = file_type;
                    sf_memcpy(buf + off + 8, name, name_len);
                    dir_block_seal(mp, buf, dir_ino, dir->generation);
                    if (mb_write(mp, phys, 1, buf)) {
                        sf_free(buf);
                        return SK_E_IO;
                    }
                    dir->flags &= ~EXT4_INDEX_FL;
                    sf_free(buf);
                    return inode_write(mp, dir_ino, dir, false);
                }
                off += rec;
                continue;
            }
            if (rec >= actual && rec - actual >= need) {
                wr16(buf + off + 4, (uint16_t)actual);
                uint32_t noff = off + actual;
                wr32(buf + noff, target_ino);
                wr16(buf + noff + 4, (uint16_t)(rec - actual));
                buf[noff + 6] = (uint8_t)name_len;
                buf[noff + 7] = file_type;
                sf_memcpy(buf + noff + 8, name, name_len);
                dir_block_seal(mp, buf, dir_ino, dir->generation);
                if (mb_write(mp, phys, 1, buf)) {
                    sf_free(buf);
                    return SK_E_IO;
                }
                dir->flags &= ~EXT4_INDEX_FL;
                sf_free(buf);
                return inode_write(mp, dir_ino, dir, false);
            }
            off += rec;
        }
    }
    /* 现有目录块没有足够空位：追加一个目录块。 */
    uint64_t new_blk = alloc_block(mp, 0);
    if (!new_blk) { sf_free(buf); return SK_E_NOSPC; }
    sf_memset(buf, 0, mp->block_size);
    wr32(buf + 0, target_ino);
    wr16(buf + 4, (uint16_t)lim);
    buf[6] = (uint8_t)name_len;
    buf[7] = file_type;
    sf_memcpy(buf + 8, name, name_len);
    dir_block_seal(mp, buf, dir_ino, dir->generation);
    int rc = mb_write(mp, new_blk, 1, buf);
    if (rc) { free_block(mp, new_blk); sf_free(buf); return rc; }
    sf_free(buf);
    uint64_t meta_added = 0;
    rc = extent_append(mp, dir->block, (uint32_t)blocks, new_blk, block_seed,
                       &meta_added);
    if (rc) { free_block(mp, new_blk); return rc; }
    dir->size = (blocks + 1u) * mp->block_size;
    dir->blocks512 += (1u + meta_added) * (mp->block_size / 512u);
    dir->flags = (dir->flags | EXT4_EXTENTS_FL) & ~EXT4_INDEX_FL;
    dir->mtime = ext4_now();
    dir->ctime = dir->mtime;
    return inode_write(mp, dir_ino, dir, false);
}

static int dir_remove_entry(SkyExt4Mount *mp, uint32_t dir_ino, SkyInode *dir,
                            const char *name, size_t name_len)
{
    if (!dir || (dir->mode & S_IFMT) != S_IFDIR) return SK_E_NOTDIR;
    if (name_len == 0 || name_len > SKY_EXT4_NAME_MAX) return SK_E_INVAL;
    uint64_t blocks = (dir->size + mp->block_size - 1) / mp->block_size;
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return SK_E_NOMEM;
    uint32_t block_seed = inode_block_seed(mp, dir_ino, dir->generation);
    uint32_t lim = dir_block_limit(mp);
    for (uint64_t bi = 0; bi < blocks; bi++) {
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, dir->flags, dir->block, (uint32_t)bi, &phys,
                             &unw, block_seed);
        if (mr < 0) { sf_free(buf); return -mr; }
        if (mr != 0 || !phys || unw) continue;
        if (mb_read(mp, phys, 1, buf)) { sf_free(buf); return SK_E_IO; }
        if (dir_block_verify(mp, buf, dir_ino, dir->generation)) {
            sf_free(buf);
            return SK_E_IO;
        }
        uint32_t off = 0;
        int32_t prev_off = -1;
        while (off + 8u <= lim) {
            uint32_t eino = rd32(buf + off);
            uint16_t rec = rd16(buf + off + 4);
            uint8_t nlen = buf[off + 6];
            if (rec < 8u || (rec & 3u) || off + rec > lim) break;
            if (eino != 0 && nlen == name_len &&
                off + 8u + nlen <= lim &&
                sf_memcmp(buf + off + 8, name, name_len) == 0) {
                if (prev_off >= 0) {
                    uint16_t prec = rd16(buf + (uint32_t)prev_off + 4);
                    wr16(buf + (uint32_t)prev_off + 4,
                         (uint16_t)(prec + rec));
                } else {
                    wr32(buf + off, 0);
                }
                dir_block_seal(mp, buf, dir_ino, dir->generation);
                int rc = mb_write(mp, phys, 1, buf);
                sf_free(buf);
                if (rc) return rc;
                dir->flags &= ~EXT4_INDEX_FL;
                dir->mtime = ext4_now();
                dir->ctime = dir->mtime;
                return inode_write(mp, dir_ino, dir, false);
            }
            prev_off = (int32_t)off;
            off += rec;
        }
    }
    sf_free(buf);
    return SK_E_NOENT;
}

/* ------------------------------------------------------------------ */
/* 新建目录/文件                                                        */
/* ------------------------------------------------------------------ */
static int make_empty_dir_block(SkyExt4Mount *mp, uint64_t phys,
                                uint32_t self_ino, uint32_t parent_ino,
                                uint32_t self_gen)
{
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return SK_E_NOMEM;
    sf_memset(buf, 0, mp->block_size);
    uint32_t lim = dir_block_limit(mp);
    wr32(buf + 0, self_ino);
    wr16(buf + 4, 12);
    buf[6] = 1;
    buf[7] = SKY_EXT4_DE_DIR;
    buf[8] = '.';
    wr32(buf + 12, parent_ino);
    wr16(buf + 16, (uint16_t)(lim - 12u));
    buf[18] = 2;
    buf[19] = SKY_EXT4_DE_DIR;
    buf[20] = '.';
    buf[21] = '.';
    dir_block_seal(mp, buf, self_ino, self_gen);
    int rc = mb_write(mp, phys, 1, buf);
    sf_free(buf);
    return rc;
}
static int create_dir_in_parent(SkyExt4Mount *mp, uint32_t parent_ino,
                                SkyInode *parent, const char *name,
                                size_t name_len, uint32_t *new_ino_out)
{
    uint64_t ino = alloc_inode(mp);
    if (!ino) return SK_E_NOSPC;
    uint64_t datablk = alloc_block(mp, 0);
    if (!datablk) { free_inode(mp, ino); return SK_E_NOSPC; }
    uint64_t now = ext4_now();
    uint32_t ngen = make_inode_generation((uint32_t)ino, now);
    int rc = make_empty_dir_block(mp, datablk, (uint32_t)ino, parent_ino,
                                  ngen);
    if (rc) {
        free_block(mp, datablk);
        free_inode(mp, ino);
        return rc;
    }
    SkyInode nd;
    sf_memset(&nd, 0, sizeof(nd));
    nd.mode = (uint16_t)(S_IFDIR | 0755);
    nd.links = 2;
    nd.flags = EXT4_EXTENTS_FL;
    nd.generation = ngen;
    nd.size = mp->block_size;
    nd.blocks512 = mp->block_size / 512u;
    nd.atime = now;
    nd.ctime = now;
    nd.mtime = now;
    nd.crtime = now;
    extent_root_init(nd.block);
    wr16(nd.block + 2, 1);
    extent_entry_set(nd.block + 12, 0, datablk, 1);
    rc = inode_write(mp, ino, &nd, true);
    if (rc) {
        free_block(mp, datablk);
        free_inode(mp, ino);
        return rc;
    }
    rc = dir_add_entry(mp, parent_ino, parent, name, name_len,
                       (uint32_t)ino, SKY_EXT4_DE_DIR);
    if (rc) {
        free_block(mp, datablk);
        free_inode(mp, ino);
        return rc;
    }
    parent->links++;
    parent->mtime = now;
    parent->ctime = now;
    inode_write(mp, parent_ino, parent, false);
    uint32_t g = (uint32_t)((ino - 1) / mp->inodes_per_group);
    gd_set_used_dirs(mp, g, gd_used_dirs(mp, g) + 1);
    sync_gdt(mp);
    if (new_ino_out) *new_ino_out = (uint32_t)ino;
    return SK_E_OK;
}

int skyext4_dir_mk(const char *path)
{
    if (!path || path[0] != '/') return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
    if (!rel || !*rel || (rel[0] == '/' && rel[1] == '\0')) return SK_E_OK;
    char parent_rel[SKY_EXT4_PATH_MAX];
    char base[SKY_EXT4_NAME_MAX + 1];
    int rc = split_parent_path(mp, path, parent_rel, base);
    if (rc == SK_E_ISDIR) return SK_E_OK;
    if (rc) return rc;
    uint32_t parent_ino = 2;
    SkyInode parent_in;
    rc = resolve_rel(mp, parent_rel, &parent_ino, &parent_in);
    if (rc == SK_E_NOENT) {
        /* mkdir -p 语义：递归创建缺失的父目录。 */
        char parent_abs[SKY_EXT4_PATH_MAX];
        size_t mplen = sf_strlen(mp->name);
        size_t prlen = sf_strlen(parent_rel);
        if (2u + mplen + prlen >= sizeof(parent_abs)) return SK_E_NAMETOOLONG;
        size_t pos = 0;
        sf_memcpy(parent_abs, mp->name, mplen);
        pos = mplen;
        if (prlen) {
            if (pos == 0 || parent_abs[pos - 1] != '/') parent_abs[pos++] = '/';
            if (parent_rel[0] == '/') {
                sf_memcpy(parent_abs + pos, parent_rel + 1, prlen);
                pos += prlen - 1u;
            } else {
                sf_memcpy(parent_abs + pos, parent_rel, prlen);
                pos += prlen;
            }
        }
        parent_abs[pos] = '\0';
        rc = skyext4_dir_mk(parent_abs);
        if (rc) return rc;
        rc = resolve_rel(mp, parent_rel, &parent_ino, &parent_in);
    }
    if (rc) return rc;
    if (!inode_is_dir(&parent_in)) return SK_E_NOTDIR;
    size_t blen = sf_strlen(base);
    uint32_t child = 0;
    uint8_t ctype = 0;
    rc = dir_lookup(mp, parent_ino, &parent_in, base, blen, &child, &ctype);
    if (rc == SK_E_OK) {
        SkyInode child_in;
        rc = inode_read(mp, child, &child_in);
        if (rc) return rc;
        return inode_is_dir(&child_in) ? SK_E_OK : SK_E_NOTDIR;
    }
    if (rc != SK_E_NOENT) return rc;
    rc = create_dir_in_parent(mp, parent_ino, &parent_in, base, blen, &child);
    return rc;
}

/* ------------------------------------------------------------------ */
/* 文件操作                                                             */
/* ------------------------------------------------------------------ */
static void file_fill_from_inode(SkyExt4File *f, SkyExt4Mount *mp,
                                 uint32_t ino, const SkyInode *in, int flags)
{
    sf_memset(f, 0, sizeof(*f));
    f->mp = mp;
    f->inode = ino;
    f->inode_generation = in->generation;
    f->open_flags = (uint32_t)flags;
    f->fsize = in->size;
    f->fpos = (flags & O_APPEND) ? in->size : 0;
    f->file_type = inode_type_from_mode(in->mode);
    f->inode_flags = in->flags;
    f->blocks512 = in->blocks512;
    sf_memcpy(f->root, in->block, 60);
}
static int file_sync_inode(SkyExt4File *f)
{
    SkyExt4Mount *mp = f->mp;
    if (!mp) return SK_E_IO;
    SkyInode in;
    int rc = inode_read(mp, f->inode, &in);
    if (rc) return rc;
    in.size = f->fsize;
    in.blocks512 = f->blocks512;
    in.flags = f->inode_flags;
    sf_memcpy(in.block, f->root, 60);
    uint64_t now = ext4_now();
    in.mtime = now;
    in.ctime = now;
    return inode_write(mp, f->inode, &in, false);
}
/* 修改 inode 大小：收缩时回收 extent 尾部数据块并清零末块尾，
   增长时只改 i_size（稀疏空洞读取返回 0）。 */
static int inode_truncate_to(SkyExt4Mount *mp, uint32_t ino, SkyInode *in,
                             uint64_t new_size)
{
    uint64_t old_size = in->size;
    uint32_t bs = mp->block_size;
    uint32_t block_seed = inode_block_seed(mp, ino, in->generation);
    if (new_size == old_size) return SK_E_OK;
    if (new_size < old_size) {
        uint64_t keep = (new_size + bs - 1u) / bs;
        uint64_t freed = 0;
        uint32_t bper = bs / 512u;
        if (in->flags & EXT4_EXTENTS_FL) {
            if (rd16(in->block) == EXT4_EXTENT_MAGIC) {
                uint16_t depth = rd16(in->block + 6);
                if (depth > 4) return SK_E_IO;
                int empty = 0;
                int rc = extent_trim_node(mp, in->block, depth, 0, 1,
                                          (uint32_t)keep, &freed, &empty,
                                          block_seed);
                if (rc) return rc;
                if (empty) extent_root_init(in->block);
            } else {
                extent_root_init(in->block);
            }
            uint64_t drop = freed * bper;
            if (drop >= in->blocks512) in->blocks512 = 0;
            else in->blocks512 -= drop;
        } else if (new_size == 0) {
            free_classic_blocks(mp, in->block);
            extent_root_init(in->block);
            in->flags |= EXT4_EXTENTS_FL;
            in->blocks512 = 0;
        }
        if (new_size > 0 && (new_size % bs) != 0) {
            uint32_t off = (uint32_t)(new_size % bs);
            uint64_t lb = keep - 1u;
            uint64_t phys = 0;
            int unw = 0;
            int mr = map_logical(mp, in->flags, in->block, lb, &phys, &unw,
                                 block_seed);
            if (mr < 0) return -mr;
            if (mr == 0 && phys && !unw && !mp->read_only) {
                uint8_t *blk = (uint8_t *)sf_alloc(bs);
                if (!blk) return SK_E_NOMEM;
                if (mb_read(mp, phys, 1, blk) == 0) {
                    sf_memset(blk + off, 0, bs - off);
                    mb_write(mp, phys, 1, blk);
                }
                sf_free(blk);
            }
        }
    }
    in->size = new_size;
    uint64_t now = ext4_now();
    in->mtime = now;
    in->ctime = now;
    return SK_E_OK;
}
static int inode_truncate_zero(SkyExt4Mount *mp, uint32_t ino, SkyInode *in)
{
    return inode_truncate_to(mp, ino, in, 0);
}

int skyext4_open(SkyExt4File *f, const char *path, int flags)
{
    if (!f || !path) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    sf_memset(f, 0, sizeof(*f));
    int acc = flags & 3;
    if (acc == O_WRONLY || acc == O_RDWR) {
        if (mp->read_only) return SK_E_ROFS;
    }
    char parent_rel[SKY_EXT4_PATH_MAX];
    char base[SKY_EXT4_NAME_MAX + 1];
    int rc = split_parent_path(mp, path, parent_rel, base);
    if (rc) return rc;
    uint32_t parent_ino = 2;
    SkyInode parent_in;
    rc = resolve_rel(mp, parent_rel, &parent_ino, &parent_in);
    if (rc) return rc;
    if ((parent_in.mode & S_IFMT) != S_IFDIR) return SK_E_NOTDIR;
    size_t blen = sf_strlen(base);
    uint32_t ino = 0;
    uint8_t ftype = 0;
    bool exists = false;
    rc = dir_lookup(mp, parent_ino, &parent_in, base, blen, &ino, &ftype);
    if (rc == SK_E_OK) {
        exists = true;
    } else if (rc != SK_E_NOENT) {
        return rc;
    }
    if (exists) {
        SkyInode in;
        rc = inode_read(mp, ino, &in);
        if (rc) return rc;
        if (inode_is_symlink(&in)) {
            rc = resolve_rel(mp, rel, &ino, &in);
            if (rc) return rc;
        }
        if ((in.mode & S_IFMT) == S_IFDIR) return SK_E_ISDIR;
        if ((flags & O_CREAT) && (flags & O_EXCL)) return SK_E_EXIST;
        if ((flags & O_TRUNC) && acc != O_RDONLY) {
            rc = inode_truncate_zero(mp, ino, &in);
            if (rc) return rc;
            rc = inode_write(mp, ino, &in, false);
            if (rc) return rc;
        }
        file_fill_from_inode(f, mp, ino, &in, flags);
        return SK_E_OK;
    }
    if (!(flags & O_CREAT)) return SK_E_NOENT;
    uint64_t nino = alloc_inode(mp);
    if (!nino) return SK_E_NOSPC;
    SkyInode in;
    sf_memset(&in, 0, sizeof(in));
    in.mode = (uint16_t)(S_IFREG | 0644);
    in.links = 1;
    in.flags = EXT4_EXTENTS_FL;
    in.size = 0;
    in.blocks512 = 0;
    uint64_t now = ext4_now();
    in.generation = make_inode_generation((uint32_t)nino, now);
    in.atime = now;
    in.ctime = now;
    in.mtime = now;
    in.crtime = now;
    extent_root_init(in.block);
    rc = inode_write(mp, nino, &in, true);
    if (rc) { free_inode(mp, nino); return rc; }
    rc = dir_add_entry(mp, parent_ino, &parent_in, base, blen, (uint32_t)nino,
                       SKY_EXT4_DE_REG_FILE);
    if (rc) {
        free_inode(mp, nino);
        return rc;
    }
    file_fill_from_inode(f, mp, (uint32_t)nino, &in, flags);
    return SK_E_OK;
}

int skyext4_read(SkyExt4File *f, void *buf, size_t size, size_t *rcnt)
{
    if (rcnt) *rcnt = 0;
    if (!f || !f->mp) return SK_E_INVAL;
    if (size == 0) return SK_E_OK;
    if (!buf) return SK_E_INVAL;
    if (f->file_type != SKY_EXT4_DE_REG_FILE) return SK_E_ISDIR;
    SkyExt4Mount *mp = f->mp;
    if (f->fpos >= f->fsize) return SK_E_OK;
    uint64_t avail = f->fsize - f->fpos;
    size_t want = size;
    if ((uint64_t)want > avail) want = (size_t)avail;
    uint8_t *blk = (uint8_t *)sf_alloc(mp->block_size);
    if (!blk) return SK_E_NOMEM;
    size_t done = 0;
    int err = SK_E_OK;
    while (done < want) {
        uint64_t pos = f->fpos + done;
        uint64_t lb = pos / mp->block_size;
        uint32_t off = (uint32_t)(pos % mp->block_size);
        size_t chunk = mp->block_size - off;
        if (chunk > want - done) chunk = want - done;
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, f->inode_flags, f->root, lb, &phys, &unw,
                             inode_block_seed(mp, f->inode,
                                              f->inode_generation));
        if (mr < 0) { err = -mr; break; }
        if (mr != 0 || phys == 0 || unw) {
            sf_memset((uint8_t *)buf + done, 0, chunk);
        } else {
            if (mb_read(mp, phys, 1, blk)) { err = SK_E_IO; break; }
            sf_memcpy((uint8_t *)buf + done, blk + off, chunk);
        }
        done += chunk;
    }
    sf_free(blk);
    if (done > 0) {
        f->fpos += done;
        if (rcnt) *rcnt = done;
        if (!mp->read_only) {
            SkyInode in;
            if (inode_read(mp, f->inode, &in) == 0) {
                uint64_t now = ext4_now();
                if (in.atime != now) {
                    in.atime = now;
                    inode_write(mp, f->inode, &in, false);
                }
            }
        }
        return SK_E_OK;
    }
    return err;
}

int skyext4_write(SkyExt4File *f, const void *buf, size_t size, size_t *wcnt)
{
    if (wcnt) *wcnt = 0;
    if (!f || !f->mp) return SK_E_INVAL;
    if (size == 0) return SK_E_OK;
    if (!buf) return SK_E_INVAL;
    SkyExt4Mount *mp = f->mp;
    if (mp->read_only) return SK_E_ROFS;
    int acc = (int)(f->open_flags & 3);
    if (acc == O_RDONLY) return SK_E_ACCES;
    if (f->file_type != SKY_EXT4_DE_REG_FILE) return SK_E_ISDIR;
    if (f->open_flags & O_APPEND) f->fpos = f->fsize;
    uint8_t *blk = (uint8_t *)sf_alloc(mp->block_size);
    if (!blk) return SK_E_NOMEM;
    size_t done = 0;
    int err = SK_E_OK;
    while (done < size) {
        uint64_t pos = f->fpos + done;
        uint64_t lb = pos / mp->block_size;
        uint32_t off = (uint32_t)(pos % mp->block_size);
        size_t chunk = mp->block_size - off;
        if (chunk > size - done) chunk = size - done;
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, f->inode_flags, f->root, lb, &phys, &unw,
                             inode_block_seed(mp, f->inode,
                                              f->inode_generation));
        if (mr < 0) { err = -mr; break; }
        int new_block = 0;
        if (mr != 0 || phys == 0 || unw) {
            if (!(f->inode_flags & EXT4_EXTENTS_FL))
                extent_root_init(f->root);
            uint64_t nb = alloc_block(mp, 0);
            if (!nb) { err = SK_E_NOSPC; break; }
            uint64_t meta_added = 0;
            int ar = extent_append(mp, f->root, (uint32_t)lb, nb,
                                   inode_block_seed(mp, f->inode,
                                                    f->inode_generation),
                                   &meta_added);
            if (ar) {
                free_block(mp, nb);
                err = ar;
                break;
            }
            f->inode_flags |= EXT4_EXTENTS_FL;
            f->blocks512 += (1u + meta_added) * (mp->block_size / 512u);
            phys = nb;
            new_block = 1;
        }
        if (off == 0 && chunk == mp->block_size) {
            if (mb_write(mp, phys, 1, (const uint8_t *)buf + done)) {
                err = SK_E_IO;
                break;
            }
        } else {
            if (new_block) {
                sf_memset(blk, 0, mp->block_size);
            } else if (unw) {
                sf_memset(blk, 0, mp->block_size);
            } else {
                if (mb_read(mp, phys, 1, blk)) { err = SK_E_IO; break; }
            }
            sf_memcpy(blk + off, (const uint8_t *)buf + done, chunk);
            if (mb_write(mp, phys, 1, blk)) { err = SK_E_IO; break; }
        }
        done += chunk;
        uint64_t end = pos + chunk;
        if (end > f->fsize) f->fsize = end;
        if (end > f->fpos) { /* fpos 在循环末尾统一推进 */ }
    }
    sf_free(blk);
    if (done > 0) {
        f->fpos += done;
        int sr = file_sync_inode(f);
        if (sr && err == SK_E_OK) err = sr;
    }
    if (wcnt) *wcnt = done;
    return err;
}

int skyext4_seek(SkyExt4File *f, uint64_t offset, uint32_t whence)
{
    if (!f || !f->mp) return SK_E_INVAL;
    uint64_t base = 0;
    if (whence == SKY_EXT4_SEEK_SET) base = 0;
    else if (whence == SKY_EXT4_SEEK_CUR) base = f->fpos;
    else if (whence == SKY_EXT4_SEEK_END) base = f->fsize;
    else return SK_E_INVAL;
    if (offset > ~(uint64_t)0 - base) return SK_E_INVAL;
    uint64_t np = base + offset;
    f->fpos = np;
    return SK_E_OK;
}
int skyext4_close(SkyExt4File *f)
{
    if (!f) return SK_E_INVAL;
    f->mp = nullptr;
    return SK_E_OK;
}
uint64_t skyext4_fsize(SkyExt4File *f)
{
    return f ? f->fsize : 0;
}

/* ------------------------------------------------------------------ */
/* 现代元数据、目录项与符号链接                                          */
/* ------------------------------------------------------------------ */
static int inode_release_data(SkyExt4Mount *mp, uint32_t ino, SkyInode *in)
{
    if (inode_is_symlink(in) && in->size < 60u &&
        !(in->flags & EXT4_EXTENTS_FL)) {
        in->blocks512 = 0;
        in->size = 0;
        extent_root_init(in->block);
        in->flags |= EXT4_EXTENTS_FL;
        return SK_E_OK;
    }
    if (in->flags & EXT4_EXTENTS_FL) {
        if (rd16(in->block) == EXT4_EXTENT_MAGIC) {
            uint16_t depth = rd16(in->block + 6);
            if (depth <= 4) {
                uint64_t freed = 0;
                int empty = 0;
                int rc = extent_trim_node(mp, in->block, depth, 0, 1, 0,
                                          &freed, &empty,
                                          inode_block_seed(mp, ino,
                                                           in->generation));
                if (rc) return rc;
            }
        }
    } else {
        free_classic_blocks(mp, in->block);
    }
    extent_root_init(in->block);
    in->flags |= EXT4_EXTENTS_FL;
    in->size = 0;
    in->blocks512 = 0;
    return SK_E_OK;
}

static int dir_is_empty(SkyExt4Mount *mp, uint32_t dir_ino,
                        const SkyInode *dir)
{
    uint64_t blocks = (dir->size + mp->block_size - 1u) / mp->block_size;
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return SK_E_NOMEM;
    uint32_t block_seed = inode_block_seed(mp, dir_ino, dir->generation);
    uint32_t lim = dir_block_limit(mp);
    for (uint64_t bi = 0; bi < blocks; bi++) {
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, dir->flags, dir->block, bi, &phys, &unw,
                             block_seed);
        if (mr < 0) { sf_free(buf); return -mr; }
        if (mr != 0 || !phys || unw) continue;
        if (mb_read(mp, phys, 1, buf)) { sf_free(buf); return SK_E_IO; }
        if (dir_block_verify(mp, buf, dir_ino, dir->generation)) {
            sf_free(buf);
            return SK_E_IO;
        }
        uint32_t off = 0;
        while (off + 8u <= lim) {
            uint32_t eino = rd32(buf + off);
            uint16_t rec = rd16(buf + off + 4);
            uint8_t nlen = buf[off + 6];
            if (rec < 8u || (rec & 3u) || off + rec > lim) break;
            if (eino != 0 && nlen > 0) {
                const uint8_t *nm = buf + off + 8;
                int dot = (nlen == 1 && nm[0] == '.');
                int dotdot = (nlen == 2 && nm[0] == '.' && nm[1] == '.');
                if (!dot && !dotdot) {
                    sf_free(buf);
                    return SK_E_NOTEMPTY;
                }
            }
            off += rec;
        }
    }
    sf_free(buf);
    return SK_E_OK;
}

static int dir_set_dotdot(SkyExt4Mount *mp, uint32_t dir_ino, SkyInode *dir,
                          uint32_t new_parent)
{
    uint64_t phys = 0;
    int unw = 0;
    int mr = map_logical(mp, dir->flags, dir->block, 0, &phys, &unw,
                         inode_block_seed(mp, dir_ino, dir->generation));
    if (mr < 0) return -mr;
    if (mr != 0 || !phys || unw) return SK_E_IO;
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return SK_E_NOMEM;
    if (mb_read(mp, phys, 1, buf)) { sf_free(buf); return SK_E_IO; }
    if (dir_block_verify(mp, buf, dir_ino, dir->generation)) {
        sf_free(buf);
        return SK_E_IO;
    }
    if (rd16(buf + 4) < 12u) { sf_free(buf); return SK_E_IO; }
    uint32_t e2 = rd32(buf + 12);
    uint16_t r2 = rd16(buf + 16);
    uint8_t n2 = buf[18];
    if (e2 != 0 && r2 >= 12u && n2 == 2 && buf[20] == '.' &&
        buf[21] == '.') {
        wr32(buf + 12, new_parent);
    } else {
        wr32(buf + 12, new_parent);
    }
    dir_block_seal(mp, buf, dir_ino, dir->generation);
    int rc = mb_write(mp, phys, 1, buf);
    sf_free(buf);
    return rc;
}

static int dir_contains_ancestor(SkyExt4Mount *mp, uint32_t old_dir_ino,
                                 uint32_t start_parent_ino)
{
    uint32_t cur = start_parent_ino;
    for (int depth = 0; depth < 1024; depth++) {
        if (cur == old_dir_ino) return 1;
        if (cur == 2) return 0;
        SkyInode ci;
        if (inode_read(mp, cur, &ci)) return 0;
        if (!inode_is_dir(&ci)) return 0;
        uint32_t up = 0;
        uint8_t ft = 0;
        if (dir_lookup(mp, cur, &ci, "..", 2, &up, &ft)) return 0;
        if (up == cur || up == 0) return 0;
        cur = up;
    }
    return 0;
}

static int dir_unlink_orphan(SkyExt4Mount *mp, uint32_t ino, SkyInode *in,
                             int free_dir_always)
{
    if (inode_is_dir(in)) {
        inode_release_data(mp, ino, in);
        SkyInode z;
        sf_memset(&z, 0, sizeof(z));
        inode_write(mp, ino, &z, true);
        free_inode(mp, ino);
        uint32_t g = (uint32_t)((ino - 1u) / mp->inodes_per_group);
        uint32_t ud = gd_used_dirs(mp, g);
        if (ud > 0) {
            gd_set_used_dirs(mp, g, ud - 1u);
            sync_gdt(mp);
        }
        in->links = 0;
        in->size = 0;
        return SK_E_OK;
    }
    if (free_dir_always) return SK_E_OK;
    uint16_t links = in->links;
    if (links > 1) {
        in->links = (uint16_t)(links - 1u);
        in->ctime = ext4_now();
        return inode_write(mp, ino, in, false);
    }
    int rc = inode_release_data(mp, ino, in);
    if (rc) return rc;
    SkyInode z;
    sf_memset(&z, 0, sizeof(z));
    inode_write(mp, ino, &z, true);
    free_inode(mp, ino);
    in->links = 0;
    in->size = 0;
    return SK_E_OK;
}

int skyext4_stat(const char *path, SkyExt4Stat *out, int follow)
{
    if (!path || !path[0] || !out) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    uint32_t ino = 0;
    SkyInode in;
    int rc;
    if (follow) {
        rc = resolve_rel(mp, rel, &ino, &in);
    } else {
        rc = lookup_nofollow(mp, path, &ino, &in);
    }
    if (rc) return rc;
    sf_memset(out, 0, sizeof(*out));
    out->inode = ino;
    out->mode = in.mode;
    out->uid = in.uid;
    out->gid = in.gid;
    out->links = in.links;
    out->size = in.size;
    out->blocks512 = in.blocks512;
    out->atime = in.atime;
    out->ctime = in.ctime;
    out->mtime = in.mtime;
    out->crtime = in.crtime;
    out->file_type = inode_type_from_mode(in.mode);
    return SK_E_OK;
}

int skyext4_truncate(const char *path, uint64_t size)
{
    if (!path || !path[0]) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
    uint32_t ino = 0;
    SkyInode in;
    int rc = resolve_rel(mp, rel, &ino, &in);
    if (rc) return rc;
    if (inode_is_dir(&in)) return SK_E_ISDIR;
    if ((in.mode & S_IFMT) != S_IFREG) return SK_E_INVAL;
    rc = inode_truncate_to(mp, ino, &in, size);
    if (rc) return rc;
    return inode_write(mp, ino, &in, false);
}

int skyext4_unlink(const char *path)
{
    if (!path || !path[0]) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
    char parent_rel[SKY_EXT4_PATH_MAX];
    char base[SKY_EXT4_NAME_MAX + 1];
    int rc = split_parent_path(mp, path, parent_rel, base);
    if (rc) return rc;
    uint32_t parent_ino = 2;
    SkyInode parent_in;
    rc = resolve_rel(mp, parent_rel, &parent_ino, &parent_in);
    if (rc) return rc;
    if (!inode_is_dir(&parent_in)) return SK_E_NOTDIR;
    size_t blen = sf_strlen(base);
    uint32_t ino = 0;
    uint8_t ft = 0;
    rc = dir_lookup(mp, parent_ino, &parent_in, base, blen, &ino, &ft);
    if (rc) return rc;
    SkyInode in;
    rc = inode_read(mp, ino, &in);
    if (rc) return rc;
    if (inode_is_dir(&in)) return SK_E_ISDIR;
    rc = dir_remove_entry(mp, parent_ino, &parent_in, base, blen);
    if (rc) return rc;
    return dir_unlink_orphan(mp, ino, &in, 0);
}

int skyext4_rmdir(const char *path)
{
    if (!path || !path[0]) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
    char parent_rel[SKY_EXT4_PATH_MAX];
    char base[SKY_EXT4_NAME_MAX + 1];
    int rc = split_parent_path(mp, path, parent_rel, base);
    if (rc) return rc;
    uint32_t parent_ino = 2;
    SkyInode parent_in;
    rc = resolve_rel(mp, parent_rel, &parent_ino, &parent_in);
    if (rc) return rc;
    if (!inode_is_dir(&parent_in)) return SK_E_NOTDIR;
    size_t blen = sf_strlen(base);
    uint32_t ino = 0;
    uint8_t ft = 0;
    rc = dir_lookup(mp, parent_ino, &parent_in, base, blen, &ino, &ft);
    if (rc) return rc;
    SkyInode in;
    rc = inode_read(mp, ino, &in);
    if (rc) return rc;
    if (!inode_is_dir(&in)) return SK_E_NOTDIR;
    rc = dir_is_empty(mp, ino, &in);
    if (rc) return rc;
    rc = dir_remove_entry(mp, parent_ino, &parent_in, base, blen);
    if (rc) return rc;
    rc = dir_unlink_orphan(mp, ino, &in, 1);
    if (rc) return rc;
    if (parent_in.links > 0) parent_in.links--;
    parent_in.mtime = ext4_now();
    parent_in.ctime = parent_in.mtime;
    return inode_write(mp, parent_ino, &parent_in, false);
}

int skyext4_link(const char *old_path, const char *new_path)
{
    if (!old_path || !old_path[0] || !new_path || !new_path[0])
        return SK_E_INVAL;
    const char *orel = nullptr;
    const char *nrel = nullptr;
    SkyExt4Mount *mp = find_mount_path(old_path, &orel);
    SkyExt4Mount *nmp = find_mount_path(new_path, &nrel);
    if (!mp || !nmp || mp != nmp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
    uint32_t oino = 0;
    SkyInode oin;
    int rc = lookup_nofollow(mp, old_path, &oino, &oin);
    if (rc) return rc;
    if (inode_is_dir(&oin)) return SK_E_PERM;
    char parent_rel[SKY_EXT4_PATH_MAX];
    char base[SKY_EXT4_NAME_MAX + 1];
    rc = split_parent_path(mp, new_path, parent_rel, base);
    if (rc) return rc;
    uint32_t parent_ino = 2;
    SkyInode parent_in;
    rc = resolve_rel(mp, parent_rel, &parent_ino, &parent_in);
    if (rc) return rc;
    if (!inode_is_dir(&parent_in)) return SK_E_NOTDIR;
    size_t blen = sf_strlen(base);
    uint32_t ex = 0;
    uint8_t ft = 0;
    rc = dir_lookup(mp, parent_ino, &parent_in, base, blen, &ex, &ft);
    if (rc == SK_E_OK) return SK_E_EXIST;
    if (rc != SK_E_NOENT) return rc;
    if (oin.links >= 65000u) return SK_E_NOSPC;
    oin.links++;
    oin.ctime = ext4_now();
    rc = inode_write(mp, oino, &oin, false);
    if (rc) return rc;
    rc = dir_add_entry(mp, parent_ino, &parent_in, base, blen, oino,
                       inode_type_from_mode(oin.mode));
    if (rc) {
        oin.links--;
        inode_write(mp, oino, &oin, false);
        return rc;
    }
    return SK_E_OK;
}

int skyext4_symlink(const char *target, const char *link_path)
{
    if (!target || !target[0] || !link_path || !link_path[0])
        return SK_E_INVAL;
    size_t tlen = sf_strlen(target);
    if (tlen >= SKY_EXT4_PATH_MAX) return SK_E_NAMETOOLONG;
    const char *lrel = nullptr;
    SkyExt4Mount *mp = find_mount_path(link_path, &lrel);
    if (!mp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
    char parent_rel[SKY_EXT4_PATH_MAX];
    char base[SKY_EXT4_NAME_MAX + 1];
    int rc = split_parent_path(mp, link_path, parent_rel, base);
    if (rc) return rc;
    uint32_t parent_ino = 2;
    SkyInode parent_in;
    rc = resolve_rel(mp, parent_rel, &parent_ino, &parent_in);
    if (rc) return rc;
    if (!inode_is_dir(&parent_in)) return SK_E_NOTDIR;
    size_t blen = sf_strlen(base);
    uint32_t ex = 0;
    uint8_t ft = 0;
    rc = dir_lookup(mp, parent_ino, &parent_in, base, blen, &ex, &ft);
    if (rc == SK_E_OK) return SK_E_EXIST;
    if (rc != SK_E_NOENT) return rc;
    uint64_t ino = alloc_inode(mp);
    if (!ino) return SK_E_NOSPC;
    SkyInode in;
    sf_memset(&in, 0, sizeof(in));
    uint64_t now = ext4_now();
    in.mode = (uint16_t)(S_IFLNK | 0777);
    in.links = 1;
    in.generation = make_inode_generation((uint32_t)ino, now);
    in.atime = now;
    in.ctime = now;
    in.mtime = now;
    in.crtime = now;
    in.size = tlen;
    if (tlen < 60u) {
        in.flags = 0;
        sf_memcpy(in.block, target, tlen);
    } else {
        in.flags = EXT4_EXTENTS_FL;
        extent_root_init(in.block);
        uint32_t bs = mp->block_size;
        uint32_t nblocks = (uint32_t)((tlen + bs - 1u) / bs);
        uint8_t *blk = (uint8_t *)sf_alloc(bs);
        if (!blk) { free_inode(mp, ino); return SK_E_NOMEM; }
        for (uint32_t i = 0; i < nblocks; i++) {
            uint64_t nb = alloc_block(mp, 0);
            if (!nb) {
                sf_free(blk);
                inode_release_data(mp, (uint32_t)ino, &in);
                free_inode(mp, ino);
                return SK_E_NOSPC;
            }
            sf_memset(blk, 0, bs);
            size_t off = (size_t)i * bs;
            size_t chunk = tlen - off;
            if (chunk > bs) chunk = bs;
            sf_memcpy(blk, target + off, chunk);
            if (mb_write(mp, nb, 1, blk)) {
                sf_free(blk);
                free_block(mp, nb);
                inode_release_data(mp, (uint32_t)ino, &in);
                free_inode(mp, ino);
                return SK_E_IO;
            }
            uint64_t meta_added = 0;
            rc = extent_append(mp, in.block, i, nb,
                               inode_block_seed(mp, (uint32_t)ino,
                                                in.generation),
                               &meta_added);
            if (rc) {
                sf_free(blk);
                free_block(mp, nb);
                inode_release_data(mp, (uint32_t)ino, &in);
                free_inode(mp, ino);
                return rc;
            }
            in.blocks512 += (1u + meta_added) * (bs / 512u);
        }
        sf_free(blk);
    }
    rc = inode_write(mp, ino, &in, true);
    if (rc) {
        inode_release_data(mp, (uint32_t)ino, &in);
        free_inode(mp, ino);
        return rc;
    }
    rc = dir_add_entry(mp, parent_ino, &parent_in, base, blen, (uint32_t)ino,
                       SKY_EXT4_DE_SYMLINK);
    if (rc) {
        inode_release_data(mp, (uint32_t)ino, &in);
        free_inode(mp, ino);
        return rc;
    }
    return SK_E_OK;
}

int skyext4_readlink(const char *path, char *buf, size_t size,
                     size_t *out_len)
{
    if (out_len) *out_len = 0;
    if (!path || !path[0]) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    uint32_t ino = 0;
    SkyInode in;
    int rc = lookup_nofollow(mp, path, &ino, &in);
    if (rc) return rc;
    if (!inode_is_symlink(&in)) return SK_E_INVAL;
    char target[SKY_EXT4_PATH_MAX];
    size_t tlen = 0;
    rc = read_symlink_inode(mp, ino, &in, target, sizeof(target), &tlen);
    if (rc) return rc;
    if (size > 0 && !buf) return SK_E_INVAL;
    size_t n = tlen < size ? tlen : size;
    if (n) sf_memcpy(buf, target, n);
    if (out_len) *out_len = n;
    return SK_E_OK;
}

int skyext4_chmod(const char *path, uint32_t mode)
{
    if (!path || !path[0]) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
    uint32_t ino = 0;
    SkyInode in;
    int rc = resolve_rel(mp, rel, &ino, &in);
    if (rc) return rc;
    in.mode = (uint16_t)((in.mode & S_IFMT) | (mode & 07777u));
    in.ctime = ext4_now();
    return inode_write(mp, ino, &in, false);
}

int skyext4_chown(const char *path, uint32_t uid, uint32_t gid)
{
    if (!path || !path[0]) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
    uint32_t ino = 0;
    SkyInode in;
    int rc = resolve_rel(mp, rel, &ino, &in);
    if (rc) return rc;
    if (uid != 0xFFFFFFFFu) in.uid = uid;
    if (gid != 0xFFFFFFFFu) in.gid = gid;
    in.ctime = ext4_now();
    return inode_write(mp, ino, &in, false);
}

int skyext4_utimens(const char *path, uint64_t atime, uint64_t mtime)
{
    if (!path || !path[0]) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyExt4Mount *mp = find_mount_path(path, &rel);
    if (!mp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
    uint32_t ino = 0;
    SkyInode in;
    int rc = resolve_rel(mp, rel, &ino, &in);
    if (rc) return rc;
    uint64_t now = ext4_now();
    if (atime == SKY_EXT4_TIME_NOW) atime = now;
    if (mtime == SKY_EXT4_TIME_NOW) mtime = now;
    in.atime = atime;
    in.mtime = mtime;
    in.ctime = now;
    return inode_write(mp, ino, &in, false);
}

void skyext4_set_clock(uint64_t (*clock_fn)(void))
{
    g_clock_fn = clock_fn;
}

int skyext4_rename(const char *old_path, const char *new_path)
{
    if (!old_path || !old_path[0] || !new_path || !new_path[0])
        return SK_E_INVAL;
    const char *orel = nullptr;
    const char *nrel = nullptr;
    SkyExt4Mount *mp = find_mount_path(old_path, &orel);
    SkyExt4Mount *nmp = find_mount_path(new_path, &nrel);
    if (!mp || !nmp || mp != nmp) return SK_E_INVAL;
    if (mp->read_only) return SK_E_ROFS;
    char old_parent_rel[SKY_EXT4_PATH_MAX];
    char old_base[SKY_EXT4_NAME_MAX + 1];
    char new_parent_rel[SKY_EXT4_PATH_MAX];
    char new_base[SKY_EXT4_NAME_MAX + 1];
    int rc = split_parent_path(mp, old_path, old_parent_rel, old_base);
    if (rc) return rc;
    rc = split_parent_path(mp, new_path, new_parent_rel, new_base);
    if (rc) return rc;
    uint32_t old_parent_ino = 2, new_parent_ino = 2;
    SkyInode old_parent_in, new_parent_in;
    rc = resolve_rel(mp, old_parent_rel, &old_parent_ino, &old_parent_in);
    if (rc) return rc;
    rc = resolve_rel(mp, new_parent_rel, &new_parent_ino, &new_parent_in);
    if (rc) return rc;
    if (!inode_is_dir(&old_parent_in) || !inode_is_dir(&new_parent_in))
        return SK_E_NOTDIR;
    size_t old_blen = sf_strlen(old_base);
    size_t new_blen = sf_strlen(new_base);
    uint32_t old_ino = 0, target_ino = 0;
    uint8_t ft = 0;
    rc = dir_lookup(mp, old_parent_ino, &old_parent_in, old_base, old_blen,
                    &old_ino, &ft);
    if (rc) return rc;
    SkyInode old_in;
    rc = inode_read(mp, old_ino, &old_in);
    if (rc) return rc;
    int old_is_dir = inode_is_dir(&old_in);
    rc = dir_lookup(mp, new_parent_ino, &new_parent_in, new_base, new_blen,
                    &target_ino, &ft);
    int has_target = 0;
    SkyInode target_in;
    if (rc == SK_E_OK) {
        has_target = 1;
        if (target_ino == old_ino) return SK_E_OK;
        rc = inode_read(mp, target_ino, &target_in);
        if (rc) return rc;
        if (inode_is_dir(&target_in)) {
            if (!old_is_dir) return SK_E_ISDIR;
            rc = dir_is_empty(mp, target_ino, &target_in);
            if (rc) return rc;
        } else if (old_is_dir) {
            return SK_E_NOTDIR;
        }
    } else if (rc != SK_E_NOENT) {
        return rc;
    }
    if (old_is_dir &&
        dir_contains_ancestor(mp, old_ino, new_parent_ino))
        return SK_E_INVAL;
    int same_parent = (old_parent_ino == new_parent_ino);
    int old_dir_delta = old_is_dir ? -1 : 0;
    int new_dir_delta = (has_target && inode_is_dir(&target_in) ? -1 : 0) +
                        (old_is_dir ? 1 : 0);
    rc = dir_remove_entry(mp, old_parent_ino, &old_parent_in, old_base,
                          old_blen);
    if (rc) return rc;
    if (has_target) {
        rc = dir_remove_entry(mp, new_parent_ino, &new_parent_in, new_base,
                              new_blen);
        if (rc) {
            SkyInode op;
            if (inode_read(mp, old_parent_ino, &op) == 0)
                dir_add_entry(mp, old_parent_ino, &op, old_base, old_blen,
                              old_ino, inode_type_from_mode(old_in.mode));
            return rc;
        }
    }
    rc = dir_add_entry(mp, new_parent_ino, &new_parent_in, new_base, new_blen,
                       old_ino, inode_type_from_mode(old_in.mode));
    if (rc) {
        SkyInode op;
        if (inode_read(mp, old_parent_ino, &op) == 0)
            dir_add_entry(mp, old_parent_ino, &op, old_base, old_blen, old_ino,
                          inode_type_from_mode(old_in.mode));
        return rc;
    }
    if (old_is_dir && !same_parent) {
        rc = dir_set_dotdot(mp, old_ino, &old_in, new_parent_ino);
        if (rc) return rc;
    }
    if (has_target) {
        rc = dir_unlink_orphan(mp, target_ino, &target_in, 0);
        if (rc) return rc;
    }
    if (same_parent) {
        SkyInode p;
        if (inode_read(mp, old_parent_ino, &p) == 0) {
            int delta = old_dir_delta + new_dir_delta;
            if (delta < 0) {
                int d = -delta;
                if ((int)p.links > d) p.links = (uint16_t)(p.links - d);
                else p.links = 1;
            } else {
                p.links = (uint16_t)(p.links + delta);
            }
            uint64_t now = ext4_now();
            p.mtime = now;
            p.ctime = now;
            inode_write(mp, old_parent_ino, &p, false);
        }
    } else {
        SkyInode op, np;
        if (inode_read(mp, old_parent_ino, &op) == 0) {
            if (old_dir_delta < 0 && op.links > 0) op.links--;
            uint64_t now = ext4_now();
            op.mtime = now;
            op.ctime = now;
            inode_write(mp, old_parent_ino, &op, false);
        }
        if (inode_read(mp, new_parent_ino, &np) == 0) {
            int delta = new_dir_delta;
            if (delta < 0) {
                if (np.links > 0) np.links--;
            } else {
                np.links = (uint16_t)(np.links + delta);
            }
            uint64_t now = ext4_now();
            np.mtime = now;
            np.ctime = now;
            inode_write(mp, new_parent_ino, &np, false);
        }
    }
    if (!old_is_dir) {
        old_in.ctime = ext4_now();
        inode_write(mp, old_ino, &old_in, false);
    } else {
        old_in.ctime = ext4_now();
        old_in.mtime = old_in.ctime;
        inode_write(mp, old_ino, &old_in, false);
    }
    return SK_E_OK;
}

/* ------------------------------------------------------------------ */
/* 目录枚举                                                             */
/* ------------------------------------------------------------------ */
int skyext4_dir_open(SkyExt4Dir *dir, const char *path)
{
    if (!dir || !path) return SK_E_INVAL;
    sf_memset(dir, 0, sizeof(*dir));
    SkyExt4Mount *mp = find_mount_path(path, nullptr);
    if (!mp) return SK_E_INVAL;
    uint32_t ino = 0;
    SkyInode in;
    const char *rel = nullptr;
    find_mount_path(path, &rel);
    int rc = resolve_rel(mp, rel, &ino, &in);
    if (rc) return rc;
    if ((in.mode & S_IFMT) != S_IFDIR) return SK_E_NOTDIR;
    file_fill_from_inode(&dir->f, mp, ino, &in, O_RDONLY);
    dir->f.file_type = SKY_EXT4_DE_DIR;
    dir->next_off = 0;
    return SK_E_OK;
}
const SkyExt4DirEntry *skyext4_dir_next(SkyExt4Dir *dir)
{
    if (!dir || !dir->f.mp) return nullptr;
    SkyExt4Mount *mp = dir->f.mp;
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return nullptr;
    uint32_t block_seed = inode_block_seed(mp, dir->f.inode,
                                           dir->f.inode_generation);
    uint32_t lim = dir_block_limit(mp);
    while (dir->next_off < dir->f.fsize) {
        uint64_t bi = dir->next_off / mp->block_size;
        uint32_t off = (uint32_t)(dir->next_off % mp->block_size);
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, dir->f.inode_flags, dir->f.root, bi, &phys,
                             &unw, block_seed);
        if (mr < 0) break;
        if (mr != 0 || phys == 0 || unw) {
            dir->next_off = (bi + 1u) * mp->block_size;
            continue;
        }
        if (mb_read(mp, phys, 1, buf)) break;
        if (dir_block_verify(mp, buf, dir->f.inode,
                             dir->f.inode_generation) != SK_E_OK)
            break;
        bool progressed = false;
        while (off + 8u <= lim) {
            uint32_t eino = rd32(buf + off);
            uint16_t rec = rd16(buf + off + 4);
            uint8_t nlen = buf[off + 6];
            uint8_t ftype = buf[off + 7];
            if (rec < 8u || (rec & 3u) || off + rec > lim)
                break;
            progressed = true;
            uint32_t eoff = off;
            dir->next_off = bi * mp->block_size + off + rec;
            off += rec;
            if (eino == 0 || nlen == 0) continue;
            sf_memset(&dir->de, 0, sizeof(dir->de));
            dir->de.inode = eino;
            dir->de.entry_length = rec;
            dir->de.name_length = nlen;
            dir->de.inode_type = dir_entry_type_from_disk(mp, ftype, eino);
            sf_memcpy(dir->de.name, buf + eoff + 8, nlen);
            dir->de.name[nlen] = '\0';
            sf_free(buf);
            return &dir->de;
        }
        if (!progressed || dir->next_off < bi * mp->block_size ||
            dir->next_off >= bi * mp->block_size + lim) {
            dir->next_off = (bi + 1u) * mp->block_size;
        }
    }
    sf_free(buf);
    return nullptr;
}
int skyext4_dir_close(SkyExt4Dir *dir)
{
    if (!dir) return SK_E_INVAL;
    dir->f.mp = nullptr;
    return SK_E_OK;
}

/* ------------------------------------------------------------------ */
/* 挂载/卸载/统计                                                       */
/* ------------------------------------------------------------------ */
int skyext4_mount(SkyBlkDev dev, const char *mount_point, int read_only)
{
    if (!mount_point || !dev.read || !dev.write || dev.sectors < 4)
        return -SK_E_INVAL;
    char norm[64];
    normalize_mount_name(mount_point, norm, sizeof(norm));
    if (!norm[0]) return -SK_E_INVAL;
    SkyExt4Mount *mp = nullptr;
    for (int i = 0; i < SKY_EXT4_MAX_MOUNTS; i++) {
        if (!g_mounts[i].used) {
            if (!mp) mp = &g_mounts[i];
        } else if (!strcmp_n(g_mounts[i].name, norm)) {
            return -SK_E_EXIST;
        }
    }
    if (!mp) return -SK_E_NOMEM;
    sf_memset(mp, 0, sizeof(*mp));
    mp->dev = dev;
    sf_memcpy(mp->name, norm, sf_strlen(norm) + 1);
    mp->read_only = read_only != 0;
    if (dev.read(dev.ctx, 2u, 2u, mp->sb) != 0) return -SK_E_IO;
    if (rd16(mp->sb + 56) != 0xEF53u) return -SK_E_INVAL;
    uint32_t log_bs = rd32(mp->sb + 24);
    if (log_bs > 2u) return -SK_E_NOTSUP;
    mp->block_size = 1024u << log_bs;
    if (mp->block_size < 1024u || mp->block_size > 4096u)
        return -SK_E_NOTSUP;
    mp->incompat = rd32(mp->sb + 96);
    mp->compat = rd32(mp->sb + 92);
    mp->ro_compat = rd32(mp->sb + 100);
    mp->metadata_csum = (mp->ro_compat & EXT4_RO_COMPAT_METADATA_CSUM) != 0;
    if (mp->metadata_csum) {
        if (mp->sb[0x175] != 1u) return -SK_E_NOTSUP;
        uint32_t stored = rd32(mp->sb + 1020);
        if (stored != crc32c_update(0xFFFFFFFFu, mp->sb, 1020))
            return -SK_E_IO;
        if (mp->incompat & EXT4_INCOMPAT_CSUM_SEED)
            mp->csum_seed = rd32(mp->sb + 0x270);
        else
            mp->csum_seed = crc32c_update(0xFFFFFFFFu, mp->sb + 104, 16);
    }
    mp->inode_size = rd16(mp->sb + 88);
    if (mp->inode_size < 128u) mp->inode_size = 128u;
    if (mp->inode_size > mp->block_size) return -SK_E_NOTSUP;
    mp->blocks_per_group = rd32(mp->sb + 32);
    mp->inodes_per_group = rd32(mp->sb + 40);
    if (!mp->blocks_per_group || !mp->inodes_per_group) return -SK_E_INVAL;
    mp->first_data_block = rd32(mp->sb + 20);
    mp->blocks_count = rd32(mp->sb + 4);
    mp->free_blocks_count = rd32(mp->sb + 12);
    mp->inodes_count = rd32(mp->sb + 0);
    mp->free_inodes_count = rd32(mp->sb + 16);
    mp->first_ino = rd32(mp->sb + 84);
    if (mp->incompat & EXT4_INCOMPAT_64BIT) {
        mp->blocks_count |= (uint64_t)rd32(mp->sb + 336) << 32;
        mp->free_blocks_count |= (uint64_t)rd32(mp->sb + 344) << 32;
        /* ext4 的 inode 计数固定为 32 位；偏移 348 是 s_min_extra_isize。 */
    }
    mp->desc_size = (mp->incompat & EXT4_INCOMPAT_64BIT)
                        ? rd16(mp->sb + 254)
                        : 32u;
    if (mp->desc_size < 32u || mp->desc_size > mp->block_size)
        mp->desc_size = (mp->incompat & EXT4_INCOMPAT_64BIT) ? 64u : 32u;
    if (!mp->blocks_count) return -SK_E_INVAL;
    mp->group_count =
        (uint32_t)((mp->blocks_count + mp->blocks_per_group - 1u) /
                   mp->blocks_per_group);
    if (mp->group_count == 0 || mp->group_count > 1024u) return -SK_E_NOTSUP;
    mp->gdt_block = (uint64_t)mp->first_data_block + 1u;
    uint64_t gdt_bytes = (uint64_t)mp->group_count * mp->desc_size;
    uint64_t gdt_blocks = (gdt_bytes + mp->block_size - 1u) / mp->block_size;
    if (gdt_blocks == 0 || gdt_blocks > 1024u) return -SK_E_NOTSUP;
    mp->gdt_blocks = (uint32_t)gdt_blocks;
    mp->gdt = (uint8_t *)sf_alloc((size_t)(gdt_blocks * mp->block_size));
    if (!mp->gdt) return -SK_E_NOMEM;
    if (mb_read(mp, mp->gdt_block, mp->gdt_blocks, mp->gdt)) {
        sf_free(mp->gdt);
        mp->gdt = nullptr;
        return -SK_E_IO;
    }
    if (mp->metadata_csum) {
        for (uint32_t g = 0; g < mp->group_count; g++) {
            uint8_t *d = mp->gdt + (uint64_t)g * mp->desc_size;
            uint16_t stored = rd16(d + 0x1E);
            uint8_t raw[4];
            wr32(raw, g);
            wr16(d + 0x1E, 0);
            uint32_t crc = crc32c_update(mp->csum_seed, raw, 4);
            crc = crc32c_update(crc, d, mp->desc_size);
            wr16(d + 0x1E, stored);
            if ((uint16_t)(crc & 0xFFFFu) != stored ||
                gd_verify_bitmap_csum(mp, g, 0) != SK_E_OK ||
                gd_verify_bitmap_csum(mp, g, 1) != SK_E_OK) {
                sf_free(mp->gdt);
                mp->gdt = nullptr;
                return -SK_E_IO;
            }
        }
        SkyInode root;
        if (inode_read(mp, 2u, &root) != SK_E_OK ||
            (root.mode & S_IFMT) != S_IFDIR) {
            sf_free(mp->gdt);
            mp->gdt = nullptr;
            return -SK_E_IO;
        }
    }
    if (!mp->read_only && (mp->incompat & EXT4_INCOMPAT_RECOVER)) {
        wr32(mp->sb + 96, mp->incompat & ~EXT4_INCOMPAT_RECOVER);
        mp->incompat &= ~EXT4_INCOMPAT_RECOVER;
        wr16(mp->sb + 58, 1);
        sync_sb(mp);
    }
    mp->used = true;
    return 0;
}

int skyext4_umount(const char *mount_point)
{
    SkyExt4Mount *mp = find_mount_name(mount_point);
    if (!mp) return -SK_E_NOENT;
    if (mp->gdt) sf_free(mp->gdt);
    sf_memset(mp, 0, sizeof(*mp));
    return 0;
}
int skyext4_stats(const char *mount_point, SkyExt4Stats *out)
{
    if (!out) return -SK_E_INVAL;
    SkyExt4Mount *mp = find_mount_name(mount_point);
    if (!mp) return -SK_E_NOENT;
    sf_memset(out, 0, sizeof(*out));
    out->inodes_count = (uint32_t)mp->inodes_count;
    out->free_inodes_count = (uint32_t)mp->free_inodes_count;
    out->blocks_count = mp->blocks_count;
    out->free_blocks_count = mp->free_blocks_count;
    out->block_size = mp->block_size;
    out->block_group_count = mp->group_count;
    out->blocks_per_group = mp->blocks_per_group;
    out->inodes_per_group = mp->inodes_per_group;
    for (int i = 0; i < 16; i++) out->volume_name[i] = (char)mp->sb[120 + i];
    out->desc_size = mp->desc_size;
    out->features_compat = mp->compat;
    out->features_incompat = mp->incompat;
    out->features_ro_compat = mp->ro_compat;
    out->read_only = mp->read_only ? 1u : 0u;
    return 0;
}

/* ------------------------------------------------------------------ */
static int ext4_group_has_super(uint32_t g)
{
    if (g == 0 || g == 1) return 1;
    static const uint32_t bases[3] = {3u, 5u, 7u};
    for (int i = 0; i < 3; i++) {
        uint64_t v = bases[i];
        while (v < g) v *= bases[i];
        if (v == g) return 1;
    }
    return 0;
}

/* 现代格式化：64 位组描述符、256 字节 inode、extent、稀疏超级块备份，
   并默认启用 metadata_csum（超级块/组描述符/位图/inode/目录/extent 尾）
   和 CSUM_SEED。支持最多 64 个块组（每组 32768 块，4K 块大小）。 */
int skyext4_format(SkyBlkDev dev, uint32_t blocks_count)
{
    /* 每组块数与 8 对齐，否则块位图末尾半字节的有效位会被 e2fsck
       视作填充区，整个卷过不了只读检查。 */
    if (!dev.read || !dev.write || blocks_count < 64u ||
        (blocks_count & 7u) != 0) return -SK_E_INVAL;
    const uint32_t bs = 4096u;
    const uint32_t spb = bs / 512u;
    const uint32_t inodes_per_group = 512u;
    const uint32_t inode_size = 256u;
    const uint32_t itable_blocks = inodes_per_group * inode_size / bs;
    uint32_t blocks_per_group = blocks_count > 32768u ? 32768u : blocks_count;
    uint32_t group_count =
        (uint32_t)((blocks_count + blocks_per_group - 1u) / blocks_per_group);
    if (group_count == 0 || group_count > 64u) return -SK_E_INVAL;
    if ((uint64_t)blocks_count * spb > dev.sectors) return -SK_E_NOMEM;
    const uint32_t desc_size = 64u;
    uint32_t gdt_blocks = (uint32_t)(((uint64_t)group_count * desc_size +
                                      bs - 1u) / bs);
    if (gdt_blocks == 0) gdt_blocks = 1u;
    /* 先检查每个块组的元数据与根目录数据块放得下。 */
    for (uint32_t g = 0; g < group_count; g++) {
        uint32_t base = g * blocks_per_group;
        uint32_t valid = blocks_count - base;
        if (valid > blocks_per_group) valid = blocks_per_group;
        uint32_t meta = ext4_group_has_super(g) ? (1u + gdt_blocks) : 0u;
        uint32_t need = meta + 2u + itable_blocks + (g == 0 ? 1u : 0u);
        if (valid < need) return -SK_E_INVAL;
    }
    uint8_t *blk = (uint8_t *)sf_alloc(bs);
    uint8_t *sb = (uint8_t *)sf_alloc(1024);
    uint8_t *gdt = (uint8_t *)sf_alloc((size_t)gdt_blocks * bs);
    if (!blk || !sb || !gdt) {
        if (blk) sf_free(blk);
        if (sb) sf_free(sb);
        if (gdt) sf_free(gdt);
        return -SK_E_NOMEM;
    }
    uint64_t now = ext4_now();
    uint32_t root_gen = make_inode_generation(2u, now);
    uint64_t total_free_blocks = 0;
    uint64_t total_inodes = (uint64_t)group_count * inodes_per_group;
    uint64_t total_free_inodes = total_inodes - 10u;
    uint32_t meta0 = 1u + gdt_blocks, root_data = 0;
    uint32_t dir_lim = bs - 12u, dseed = 0, itable0 = 0, icrc = 0;
    uint8_t *dtail = nullptr, *ip = nullptr;
    sf_memset(sb, 0, 1024);
    sf_memset(gdt, 0, (size_t)gdt_blocks * bs);
    for (int i = 0; i < 16; i++) sb[104 + i] = (uint8_t)(0x5Au + i * 7u);
    uint32_t seed = crc32c_update(0xFFFFFFFFu, sb + 104, 16);
    wr32(sb + 0, (uint32_t)total_inodes);
    wr32(sb + 4, blocks_count & 0xFFFFFFFFu);
    wr32(sb + 8, 0);             /* 保留块数 */
    wr32(sb + 16, (uint32_t)total_free_inodes);
    wr32(sb + 20, 0);            /* first_data_block：4K 块下为 0 */
    wr32(sb + 24, 2);            /* 4096 字节块 */
    wr32(sb + 28, 2);            /* 4096 字节簇 */
    wr32(sb + 32, blocks_per_group);
    wr32(sb + 36, blocks_per_group);
    wr32(sb + 40, inodes_per_group);
    wr32(sb + 44, 0);            /* 挂载时间 */
    wr32(sb + 48, 0);            /* 写入时间 */
    wr16(sb + 52, 0);
    wr16(sb + 54, 0xFFFFu);      /* 不限制挂载次数 */
    wr16(sb + 56, 0xEF53u);
    wr16(sb + 58, 1);            /* 干净卷 */
    wr16(sb + 60, 1);            /* 遇到错误继续 */
    wr16(sb + 62, 0);
    wr16(sb + 64, 0);
    wr16(sb + 66, 0);
    wr16(sb + 68, 0);
    wr32(sb + 72, 0);            /* 创建者系统编号（ext4 兼容值 0） */
    wr32(sb + 76, 1);            /* 动态 rev */
    wr32(sb + 84, 11);           /* 首个非保留 inode */
    wr16(sb + 88, (uint16_t)inode_size);
    wr16(sb + 90, 0);            /* 主超级块 */
    wr32(sb + 92, 0);            /* compat */
    wr32(sb + 96, EXT4_INCOMPAT_FILETYPE | EXT4_INCOMPAT_EXTENTS |
                      EXT4_INCOMPAT_64BIT | EXT4_INCOMPAT_CSUM_SEED);
    wr32(sb + 100, EXT4_RO_COMPAT_SPARSE_SUPER | EXT4_RO_COMPAT_LARGE_FILE |
                       EXT4_RO_COMPAT_HUGE_FILE | EXT4_RO_COMPAT_DIR_NLINK |
                       EXT4_RO_COMPAT_EXTRA_ISIZE |
                       EXT4_RO_COMPAT_METADATA_CSUM);
    const char *vol = "skyext4-modern";
    for (int i = 0; vol[i] && i < 16; i++) sb[120 + i] = (uint8_t)vol[i];
    sb[0x175] = 1;               /* s_checksum_type：CRC32C */
    wr32(sb + 0x270, seed);      /* s_checksum_seed */
    sb[252] = 1;                 /* half_md4 */
    wr16(sb + 254, (uint16_t)desc_size);
    wr32(sb + 336, (uint32_t)((uint64_t)blocks_count >> 32));
    wr32(sb + 340, 0);
    wr16(sb + 348, 32);          /* min_extra_isize */
    wr16(sb + 350, 32);          /* want_extra_isize */
    /* 组描述符与位图先落盘，再填入位图校验和，最后统一封组描述符校验。 */
    for (uint32_t g = 0; g < group_count; g++) {
        uint32_t base = g * blocks_per_group;
        uint32_t valid = blocks_count - base;
        if (valid > blocks_per_group) valid = blocks_per_group;
        uint32_t meta = ext4_group_has_super(g) ? (1u + gdt_blocks) : 0u;
        uint32_t used = meta + 2u + itable_blocks + (g == 0 ? 1u : 0u);
        uint32_t freeb = valid - used;
        total_free_blocks += freeb;
        uint64_t block_bitmap = (uint64_t)base + meta;
        uint64_t inode_bitmap = block_bitmap + 1u;
        uint64_t itable = inode_bitmap + 1u;
        uint8_t *d = gdt + (size_t)g * desc_size;
        wr32(d + 0, (uint32_t)(block_bitmap & 0xFFFFFFFFu));
        wr32(d + 4, (uint32_t)(inode_bitmap & 0xFFFFFFFFu));
        wr32(d + 8, (uint32_t)(itable & 0xFFFFFFFFu));
        wr32(d + 32, (uint32_t)(block_bitmap >> 32));
        wr32(d + 36, (uint32_t)(inode_bitmap >> 32));
        wr32(d + 40, (uint32_t)(itable >> 32));
        wr16(d + 12, (uint16_t)(freeb & 0xFFFFu));
        wr16(d + 44, (uint16_t)(freeb >> 16));
        uint32_t freei = inodes_per_group - (g == 0 ? 10u : 0u);
        wr16(d + 14, (uint16_t)(freei & 0xFFFFu));
        wr16(d + 46, (uint16_t)(freei >> 16));
        wr16(d + 16, (uint16_t)(g == 0 ? 1u : 0u));
        sf_memset(blk, 0, bs);
        for (uint32_t b = 0; b < used; b++)
            blk[b >> 3] |= (uint8_t)(1u << (b & 7));
        for (uint32_t b = valid; b < bs * 8u; b++)
            blk[b >> 3] |= (uint8_t)(1u << (b & 7));
        if (dev.write(dev.ctx, block_bitmap * spb, spb, blk) != 0)
            goto io_fail;
        uint32_t bpcrc = crc32c_update(seed, blk, blocks_per_group / 8u);
        wr16(d + 0x18, (uint16_t)(bpcrc & 0xFFFFu));
        wr16(d + 0x38, (uint16_t)(bpcrc >> 16));
        sf_memset(blk, 0, bs);
        if (g == 0) {
            for (uint32_t i = 0; i < 10u; i++)
                blk[i >> 3] |= (uint8_t)(1u << (i & 7));
        }
        for (uint32_t i = inodes_per_group; i < bs * 8u; i++)
            blk[i >> 3] |= (uint8_t)(1u << (i & 7));
        if (dev.write(dev.ctx, inode_bitmap * spb, spb, blk) != 0)
            goto io_fail;
        uint32_t ipcrc = crc32c_update(seed, blk, inodes_per_group / 8u);
        wr16(d + 0x1A, (uint16_t)(ipcrc & 0xFFFFu));
        wr16(d + 0x3A, (uint16_t)(ipcrc >> 16));
        sf_memset(blk, 0, bs);
        for (uint32_t i = 0; i < itable_blocks; i++) {
            if (dev.write(dev.ctx, (itable + i) * spb, spb, blk) != 0)
                goto io_fail;
        }
    }
    wr32(sb + 12, (uint32_t)(total_free_blocks & 0xFFFFFFFFu));
    wr32(sb + 344, (uint32_t)(total_free_blocks >> 32));
    for (uint32_t g = 0; g < group_count; g++) {
        uint8_t *d = gdt + (size_t)g * desc_size;
        uint8_t raw[4];
        wr32(raw, g);
        wr16(d + 0x1E, 0);
        uint32_t crc = crc32c_update(seed, raw, 4);
        crc = crc32c_update(crc, d, desc_size);
        wr16(d + 0x1E, (uint16_t)(crc & 0xFFFFu));
    }
    wr32(sb + 1020, crc32c_update(0xFFFFFFFFu, sb, 1020));
    /* 根目录数据块（组 0 的第一个数据块），带 12 字节目录校验尾。 */
    root_data = meta0 + 2u + itable_blocks;
    sf_memset(blk, 0, bs);
    wr32(blk + 0, 2);
    wr16(blk + 4, 12);
    blk[6] = 1;
    blk[7] = SKY_EXT4_DE_DIR;
    blk[8] = '.';
    wr32(blk + 12, 2);
    wr16(blk + 16, (uint16_t)(dir_lim - 12u));
    blk[18] = 2;
    blk[19] = SKY_EXT4_DE_DIR;
    blk[20] = '.';
    blk[21] = '.';
    dseed = inode_csum_seed_raw(seed, 2u, root_gen);
    dtail = blk + dir_lim;
    wr32(dtail, 0);
    wr16(dtail + 4, 12);
    dtail[6] = 0x00u;
    dtail[7] = 0xDEu;
    wr32(dtail + 8, crc32c_update(dseed, blk, dir_lim));
    if (dev.write(dev.ctx, (uint64_t)root_data * spb, spb, blk) != 0)
        goto io_fail;
    /* 根 inode 2（组 0 inode 表第二项）。 */
    itable0 = meta0 + 2u;
    sf_memset(blk, 0, bs);
    ip = blk + (uint64_t)1u * inode_size;
    wr16(ip + 0, (uint16_t)(S_IFDIR | 0755));
    wr16(ip + 26, 2);
    wr32(ip + 100, root_gen);
    wr32(ip + 4, bs);
    wr32(ip + 8, (uint32_t)now);
    wr32(ip + 12, (uint32_t)now);
    wr32(ip + 16, (uint32_t)now);
    wr32(ip + 28, bs / 512u);
    wr32(ip + 32, EXT4_EXTENTS_FL);
    wr16(ip + 40 + 0, EXT4_EXTENT_MAGIC);
    wr16(ip + 40 + 2, 1);
    wr16(ip + 40 + 4, 4);
    wr16(ip + 40 + 6, 0);
    wr32(ip + 40 + 12 + 0, 0);
    wr16(ip + 40 + 12 + 4, 1);
    wr16(ip + 40 + 12 + 6, 0);
    wr32(ip + 40 + 12 + 8, root_data);
    wr16(ip + 128, 32);          /* extra_isize */
    wr32(ip + 132, (uint32_t)(now >> 32) & 3u);
    wr32(ip + 136, (uint32_t)(now >> 32) & 3u);
    wr32(ip + 140, (uint32_t)(now >> 32) & 3u);
    wr32(ip + 144, (uint32_t)now);
    wr32(ip + 148, (uint32_t)(now >> 32) & 3u);
    wr16(ip + 124, 0);
    wr16(ip + 130, 0);
    icrc = crc32c_update(inode_csum_seed_raw(seed, 2u, root_gen),
                         ip, inode_size);
    wr16(ip + 124, (uint16_t)(icrc & 0xFFFFu));
    wr16(ip + 130, (uint16_t)(icrc >> 16));
    if (dev.write(dev.ctx, (uint64_t)itable0 * spb, spb, blk) != 0)
        goto io_fail;
    /* 主块 0：前 1024 字节全零，超级块位于偏移 1024。 */
    sf_memset(blk, 0, bs);
    sf_memcpy(blk + 1024, sb, 1024);
    if (dev.write(dev.ctx, 0, spb, blk) != 0) goto io_fail;
    /* 主组描述符表。 */
    for (uint32_t i = 0; i < gdt_blocks; i++) {
        if (dev.write(dev.ctx, (uint64_t)(1u + i) * spb, spb,
                      gdt + (size_t)i * bs) != 0)
            goto io_fail;
    }
    /* 稀疏超级块备份：各自带正确的 s_block_group_nr 与校验和。 */
    for (uint32_t g = 1; g < group_count; g++) {
        if (!ext4_group_has_super(g)) continue;
        uint32_t base = g * blocks_per_group;
        uint8_t sb_copy[1024];
        sf_memcpy(sb_copy, sb, 1024);
        wr16(sb_copy + 90, (uint16_t)g);
        wr32(sb_copy + 1020, crc32c_update(0xFFFFFFFFu, sb_copy, 1020));
        sf_memset(blk, 0, bs);
        sf_memcpy(blk, sb_copy, 1024);
        if (dev.write(dev.ctx, (uint64_t)base * spb, spb, blk) != 0)
            goto io_fail;
        for (uint32_t i = 0; i < gdt_blocks; i++) {
            if (dev.write(dev.ctx, (uint64_t)(base + 1u + i) * spb, spb,
                          gdt + (size_t)i * bs) != 0)
                goto io_fail;
        }
    }
    sf_free(blk);
    sf_free(sb);
    sf_free(gdt);
    return SK_E_OK;
io_fail:
    sf_free(blk);
    sf_free(sb);
    sf_free(gdt);
    return -SK_E_IO;
}