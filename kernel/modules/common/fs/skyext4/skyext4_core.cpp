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
#define SK_E_NOTSUP    95

#define SKY_EXT4_MAX_MOUNTS 4
#define SKY_EXT4_PATH_MAX 512
#define SKY_EXT4_NAME_MAX 255

#define EXT4_INCOMPAT_FILETYPE  0x0002u
#define EXT4_INCOMPAT_RECOVER   0x0004u
#define EXT4_INCOMPAT_EXTENTS   0x0040u
#define EXT4_INCOMPAT_64BIT     0x0080u
#define EXT4_EXTENTS_FL         0x00080000u
#define EXT4_INDEX_FL           0x00001000u
#define EXT4_EXTENT_MAGIC       0xF30Au

#define S_IFMT   0xF000
#define S_IFDIR  0x4000
#define S_IFREG  0x8000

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
    uint64_t size;
    uint64_t blocks512;
    uint8_t block[60];
};

static SkyExt4Mount g_mounts[SKY_EXT4_MAX_MOUNTS];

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

static int sync_sb(SkyExt4Mount *mp)
{
    /* 主超级块固定在字节偏移 1024，占两个 512 字节扇区。 */
    return mp->dev.write(mp->dev.ctx, 2u, 2u, mp->sb) == 0 ? SK_E_OK
                                                          : SK_E_IO;
}
static int sync_gdt(SkyExt4Mount *mp)
{
    if (!mp->gdt || !mp->gdt_blocks) return SK_E_IO;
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
static void sb_set_free_blocks(SkyExt4Mount *mp, uint64_t v)
{
    wr32(mp->sb + 12, (uint32_t)(v & 0xFFFFFFFFu));
    if (mp->desc_size >= 64) wr32(mp->sb + 344, (uint32_t)(v >> 32));
}
static void sb_set_free_inodes(SkyExt4Mount *mp, uint64_t v)
{
    wr32(mp->sb + 16, (uint32_t)(v & 0xFFFFFFFFu));
    if (mp->desc_size >= 64) wr32(mp->sb + 348, (uint32_t)(v >> 32));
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
    if (in) {
        if (full) {
            uint32_t z = mp->inode_size;
            if (z > mp->block_size - off) z = mp->block_size - off;
            sf_memset(p, 0, z);
        }
        wr16(p + 0, in->mode);
        wr32(p + 2, in->uid);
        wr32(p + 24, in->gid);
        wr16(p + 26, in->links);
        wr32(p + 4, (uint32_t)(in->size & 0xFFFFFFFFu));
        wr32(p + 108, (uint32_t)(in->size >> 32));
        wr32(p + 28, (uint32_t)(in->blocks512 & 0xFFFFFFFFu));
        wr16(p + 116, (uint16_t)(in->blocks512 >> 32));
        wr32(p + 32, in->flags);
        sf_memcpy(p + 40, in->block, 60);
        rc = mb_write(mp, blk, 1, buf);
        sf_free(buf);
        return rc;
    }
    if (out) {
        sf_memset(out, 0, sizeof(*out));
        out->mode = rd16(p + 0);
        out->uid = rd32(p + 2);
        out->gid = rd32(p + 24);
        out->links = rd16(p + 26);
        out->flags = rd32(p + 32);
        out->size = (uint64_t)rd32(p + 4) | ((uint64_t)rd32(p + 108) << 32);
        out->blocks512 = (uint64_t)rd32(p + 28) |
                         ((uint64_t)rd16(p + 116) << 32);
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
        default: return SKY_EXT4_DE_UNKNOWN;
    }
}

/* ------------------------------------------------------------------ */
/* 块/inode 分配                                                        */
/* ------------------------------------------------------------------ */
static uint64_t alloc_block(SkyExt4Mount *mp, uint64_t hint_block)
{
    if (mp->read_only) return 0;
    uint8_t *bm = (uint8_t *)sf_alloc(mp->block_size);
    if (!bm) return 0;
    uint32_t start_g = 0;
    if (hint_block >= mp->first_data_block) {
        uint64_t g = (hint_block - mp->first_data_block) / mp->blocks_per_group;
        if (g < mp->group_count) start_g = (uint32_t)g;
    }
    for (uint32_t n = 0; n < mp->group_count; n++) {
        uint32_t g = (start_g + n) % mp->group_count;
        uint64_t first = mp->first_data_block +
                         (uint64_t)g * mp->blocks_per_group;
        uint64_t valid = mp->blocks_count - first;
        if (valid > mp->blocks_per_group) valid = mp->blocks_per_group;
        uint64_t bmap_blk = gd_block_bitmap(mp, g);
        if (!bmap_blk) continue;
        if (mb_read(mp, bmap_blk, 1, bm)) continue;
        for (uint64_t bit = 0; bit < valid; bit++) {
            if (bm[bit >> 3] & (uint8_t)(1u << (bit & 7))) continue;
            bm[bit >> 3] |= (uint8_t)(1u << (bit & 7));
            if (mb_write(mp, bmap_blk, 1, bm)) break;
            uint32_t fb = gd_free_blocks(mp, g);
            if (fb > 0) gd_set_free_blocks(mp, g, fb - 1);
            if (mp->free_blocks_count > 0) {
                mp->free_blocks_count--;
                sb_set_free_blocks(mp, mp->free_blocks_count);
            }
            sync_gdt(mp);
            sync_sb(mp);
            sf_free(bm);
            return first + bit;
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
                gd_set_free_blocks(mp, g, gd_free_blocks(mp, g) + 1);
                mp->free_blocks_count++;
                sb_set_free_blocks(mp, mp->free_blocks_count);
                sync_gdt(mp);
                sync_sb(mp);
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
        uint64_t imap = gd_inode_bitmap(mp, g);
        if (!imap) continue;
        if (mb_read(mp, imap, 1, bm)) continue;
        for (uint64_t bit = 0; bit < valid; bit++) {
            if (bm[bit >> 3] & (uint8_t)(1u << (bit & 7))) continue;
            bm[bit >> 3] |= (uint8_t)(1u << (bit & 7));
            if (mb_write(mp, imap, 1, bm)) break;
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

/* 返回 0=命中，1=空洞/未找到，负值=格式错误。 */
static int extent_lookup_node(SkyExt4Mount *mp, const uint8_t *node,
                              uint16_t depth, uint32_t logical,
                              uint64_t *phys_out, int *unwritten_out)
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
    if (hdr_depth != child_depth) {
        sf_free(buf);
        return -SK_E_IO;
    }
    int r = extent_lookup_node(mp, buf, child_depth, logical, phys_out,
                               unwritten_out);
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
                       uint64_t *phys_out, int *unwritten_out)
{
    *phys_out = 0;
    if (unwritten_out) *unwritten_out = 0;
    if (inode_flags & EXT4_EXTENTS_FL) {
        if (rd16(root) != EXT4_EXTENT_MAGIC) return -SK_E_IO;
        uint16_t depth = rd16(root + 6);
        if (depth > 5) return -SK_E_IO;
        if (depth == 0) {
            return extent_lookup_node(mp, root, 0, (uint32_t)logical,
                                      phys_out, unwritten_out);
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
        if (rd16(buf + 6) != (uint16_t)(depth - 1u)) {
            sf_free(buf);
            return -SK_E_IO;
        }
        int r = extent_lookup_node(mp, buf, (uint16_t)(depth - 1u),
                                   (uint32_t)logical, phys_out, unwritten_out);
        sf_free(buf);
        return r;
    }
    if (logical > 0xFFFFFFFFu) return 1;
    return classic_block_lookup(mp, root, (uint32_t)logical, phys_out);
}

static int extent_append(SkyExt4Mount *mp, uint8_t root[60], uint32_t logical,
                         uint64_t phys)
{
    if (rd16(root + 0) != EXT4_EXTENT_MAGIC) extent_root_init(root);
    uint16_t entries = rd16(root + 2);
    uint16_t max = rd16(root + 4);
    uint16_t depth = rd16(root + 6);
    if (depth == 0) {
        if (entries < max && entries < 4) {
            extent_entry_set(root + 12 + (uint32_t)entries * 12u, logical,
                             phys, 1);
            wr16(root + 2, (uint16_t)(entries + 1));
            return SK_E_OK;
        }
        if (entries >= 4 && max <= 4) {
            uint64_t leaf_blk = alloc_block(mp, 0);
            if (!leaf_blk) return SK_E_NOSPC;
            uint8_t *leaf = (uint8_t *)sf_alloc(mp->block_size);
            if (!leaf) { free_block(mp, leaf_blk); return SK_E_NOMEM; }
            uint16_t leaf_max = (uint16_t)((mp->block_size - 12u) / 12u);
            extent_hdr_init(leaf, leaf_max, 0);
            if (entries > 4) entries = 4;
            sf_memcpy(leaf + 12, root + 12, (size_t)entries * 12u);
            extent_entry_set(leaf + 12 + (uint32_t)entries * 12u, logical,
                             phys, 1);
            wr16(leaf + 2, (uint16_t)(entries + 1));
            int rc = mb_write(mp, leaf_blk, 1, leaf);
            if (rc) {
                sf_free(leaf);
                free_block(mp, leaf_blk);
                return rc;
            }
            uint32_t first_logical = extent_entry_logical(leaf + 12);
            uint8_t saved_first[4];
            sf_memcpy(saved_first, leaf + 12, 4);
            (void)saved_first;
            sf_free(leaf);
            extent_root_init(root);
            wr16(root + 2, 1);
            wr16(root + 6, 1);
            extent_index_set(root + 12, first_logical, leaf_blk);
            return SK_E_OK;
        }
        return SK_E_NOSPC;
    }
    if (depth == 1) {
        if (entries == 0 || entries > 4) return SK_E_IO;
        const uint8_t *idx = root + 12;
        int chosen = 0;
        for (uint16_t i = 0; i < entries; i++, idx += 12) {
            uint32_t start = rd32(idx);
            if (start <= logical) chosen = i;
            else break;
        }
        idx = root + 12 + (uint16_t)chosen * 12;
        uint64_t leaf_blk = (uint64_t)rd32(idx + 4) |
                            ((uint64_t)rd16(idx + 8) << 32);
        uint8_t *leaf = (uint8_t *)sf_alloc(mp->block_size);
        if (!leaf) return SK_E_NOMEM;
        int rc = mb_read(mp, leaf_blk, 1, leaf);
        if (rc) { sf_free(leaf); return rc; }
        if (rd16(leaf + 0) != EXT4_EXTENT_MAGIC || rd16(leaf + 6) != 0) {
            sf_free(leaf);
            return SK_E_IO;
        }
        uint16_t le = rd16(leaf + 2);
        uint16_t lm = rd16(leaf + 4);
        if (le < lm) {
            extent_entry_set(leaf + 12 + (uint32_t)le * 12u, logical, phys, 1);
            wr16(leaf + 2, (uint16_t)(le + 1));
            rc = mb_write(mp, leaf_blk, 1, leaf);
            sf_free(leaf);
            return rc;
        }
        sf_free(leaf);
        if (entries < max && entries < 4) {
            uint64_t new_leaf = alloc_block(mp, 0);
            if (!new_leaf) return SK_E_NOSPC;
            uint8_t *nb = (uint8_t *)sf_alloc(mp->block_size);
            if (!nb) { free_block(mp, new_leaf); return SK_E_NOMEM; }
            uint16_t leaf_max = (uint16_t)((mp->block_size - 12u) / 12u);
            extent_hdr_init(nb, leaf_max, 0);
            extent_entry_set(nb + 12, logical, phys, 1);
            wr16(nb + 2, 1);
            rc = mb_write(mp, new_leaf, 1, nb);
            sf_free(nb);
            if (rc) { free_block(mp, new_leaf); return rc; }
            extent_index_set(root + 12 + (uint32_t)entries * 12u, logical,
                             new_leaf);
            wr16(root + 2, (uint16_t)(entries + 1));
            return SK_E_OK;
        }
        return SK_E_NOSPC;
    }
    return SK_E_NOSPC;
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
static int resolve_rel(SkyExt4Mount *mp, const char *rel, uint32_t *ino_out,
                       SkyInode *inode_out)
{
    uint32_t cur = 2;
    SkyInode cur_in;
    int rc = inode_read(mp, cur, &cur_in);
    if (rc) return rc;
    if ((cur_in.mode & S_IFMT) != S_IFDIR) return SK_E_IO;
    while (*rel) {
        while (*rel == '/') rel++;
        if (!*rel) break;
        const char *start = rel;
        while (*rel && *rel != '/') rel++;
        size_t len = (size_t)(rel - start);
        if (len == 0) continue;
        if (len > SKY_EXT4_NAME_MAX) return SK_E_NAMETOOLONG;
        if ((cur_in.mode & S_IFMT) != S_IFDIR) return SK_E_NOTDIR;
        uint32_t next = 0;
        uint8_t ntype = 0;
        rc = dir_lookup(mp, cur, &cur_in, start, len, &next, &ntype);
        if (rc) return rc;
        SkyInode next_in;
        rc = inode_read(mp, next, &next_in);
        if (rc) return rc;
        cur = next;
        cur_in = next_in;
    }
    if (ino_out) *ino_out = cur;
    if (inode_out) *inode_out = cur_in;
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
    (void)dir_ino;
    for (uint64_t bi = 0; bi < blocks; bi++) {
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, dir->flags, dir->block, bi, &phys, &unw);
        if (mr < 0) { result = -mr; break; }
        if (mr != 0 || phys == 0 || unw) continue;
        if (mb_read(mp, phys, 1, buf)) { result = SK_E_IO; break; }
        uint32_t off = 0;
        while (off + 8u <= mp->block_size) {
            uint32_t eino = rd32(buf + off);
            uint16_t rec = rd16(buf + off + 4);
            uint8_t nlen = buf[off + 6];
            uint8_t ftype = buf[off + 7];
            if (rec < 8u || (rec & 3u) || off + rec > mp->block_size)
                break;
            if (eino != 0 && nlen == name_len && off + 8u + nlen <= mp->block_size &&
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
    for (uint64_t bi = 0; bi < blocks; bi++) {
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, dir->flags, dir->block, (uint32_t)bi, &phys,
                             &unw);
        if (mr < 0) { sf_free(buf); return -mr; }
        if (mr != 0 || phys == 0) continue;
        if (mb_read(mp, phys, 1, buf)) { sf_free(buf); return SK_E_IO; }
        uint32_t off = 0;
        while (off + 8u <= mp->block_size) {
            uint32_t eino = rd32(buf + off);
            uint16_t rec = rd16(buf + off + 4);
            uint8_t nlen = buf[off + 6];
            if (rec < 8u || (rec & 3u) || off + rec > mp->block_size)
                break;
            uint32_t actual = align4((uint32_t)8u + nlen);
            if (eino == 0) {
                if (rec >= need) {
                    wr32(buf + off, target_ino);
                    wr16(buf + off + 4, rec);
                    buf[off + 6] = (uint8_t)name_len;
                    buf[off + 7] = file_type;
                    sf_memcpy(buf + off + 8, name, name_len);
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
    wr16(buf + 4, (uint16_t)mp->block_size);
    buf[6] = (uint8_t)name_len;
    buf[7] = file_type;
    sf_memcpy(buf + 8, name, name_len);
    int rc = mb_write(mp, new_blk, 1, buf);
    if (rc) { free_block(mp, new_blk); sf_free(buf); return rc; }
    sf_free(buf);
    rc = extent_append(mp, dir->block, (uint32_t)blocks, new_blk);
    if (rc) { free_block(mp, new_blk); return rc; }
    dir->size = (blocks + 1u) * mp->block_size;
    dir->blocks512 += mp->block_size / 512u;
    dir->flags = (dir->flags | EXT4_EXTENTS_FL) & ~EXT4_INDEX_FL;
    return inode_write(mp, dir_ino, dir, false);
}

/* ------------------------------------------------------------------ */
/* 新建目录/文件                                                        */
/* ------------------------------------------------------------------ */
static int make_empty_dir_block(SkyExt4Mount *mp, uint64_t phys,
                                uint32_t self_ino, uint32_t parent_ino)
{
    uint8_t *buf = (uint8_t *)sf_alloc(mp->block_size);
    if (!buf) return SK_E_NOMEM;
    sf_memset(buf, 0, mp->block_size);
    wr32(buf + 0, self_ino);
    wr16(buf + 4, 12);
    buf[6] = 1;
    buf[7] = SKY_EXT4_DE_DIR;
    buf[8] = '.';
    wr32(buf + 12, parent_ino);
    wr16(buf + 16, (uint16_t)(mp->block_size - 12u));
    buf[18] = 2;
    buf[19] = SKY_EXT4_DE_DIR;
    buf[20] = '.';
    buf[21] = '.';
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
    int rc = make_empty_dir_block(mp, datablk, (uint32_t)ino, parent_ino);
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
    nd.size = mp->block_size;
    nd.blocks512 = mp->block_size / 512u;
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
    if (!*rel) return SK_E_OK;
    char work[SKY_EXT4_PATH_MAX];
    size_t len = sf_strlen(rel);
    if (len >= sizeof(work)) return SK_E_NAMETOOLONG;
    sf_memcpy(work, rel, len + 1);
    uint32_t cur = 2;
    SkyInode cur_in;
    int rc = inode_read(mp, cur, &cur_in);
    if (rc) return rc;
    char *p = work;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char *start = p;
        while (*p && *p != '/') p++;
        if (*p) *p++ = '\0';
        size_t nlen = sf_strlen(start);
        if (nlen == 0 || (nlen == 1 && start[0] == '.')) continue;
        if ((cur_in.mode & S_IFMT) != S_IFDIR) return SK_E_NOTDIR;
        uint32_t child = 0;
        uint8_t ctype = 0;
        rc = dir_lookup(mp, cur, &cur_in, start, nlen, &child, &ctype);
        if (rc == SK_E_OK) {
            SkyInode child_in;
            rc = inode_read(mp, child, &child_in);
            if (rc) return rc;
            if ((child_in.mode & S_IFMT) != S_IFDIR) return SK_E_NOTDIR;
            cur = child;
            cur_in = child_in;
            continue;
        }
        if (rc != SK_E_NOENT) return rc;
        rc = create_dir_in_parent(mp, cur, &cur_in, start, nlen, &child);
        if (rc) return rc;
        rc = inode_read(mp, child, &cur_in);
        if (rc) return rc;
        cur = child;
    }
    return SK_E_OK;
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
    return inode_write(mp, f->inode, &in, false);
}
static int inode_truncate_zero(SkyExt4Mount *mp, SkyInode *in)
{
    if (in->flags & EXT4_EXTENTS_FL) {
        if (rd16(in->block) == EXT4_EXTENT_MAGIC)
            free_extent_leaf_blocks(mp, in->block, rd16(in->block + 6));
    } else {
        free_classic_blocks(mp, in->block);
    }
    extent_root_init(in->block);
    in->flags |= EXT4_EXTENTS_FL;
    in->size = 0;
    in->blocks512 = 0;
    return SK_E_OK;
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
        if ((in.mode & S_IFMT) == S_IFDIR) return SK_E_ISDIR;
        if ((flags & O_CREAT) && (flags & O_EXCL)) return SK_E_EXIST;
        if ((flags & O_TRUNC) && acc != O_RDONLY) {
            rc = inode_truncate_zero(mp, &in);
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
        int mr = map_logical(mp, f->inode_flags, f->root, lb, &phys, &unw);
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
        int mr = map_logical(mp, f->inode_flags, f->root, lb, &phys, &unw);
        if (mr < 0) { err = -mr; break; }
        if (mr != 0 || phys == 0) {
            if (!(f->inode_flags & EXT4_EXTENTS_FL))
                extent_root_init(f->root);
            uint64_t nb = alloc_block(mp, 0);
            if (!nb) { err = SK_E_NOSPC; break; }
            int ar = extent_append(mp, f->root, (uint32_t)lb, nb);
            if (ar) {
                free_block(mp, nb);
                err = ar;
                break;
            }
            f->inode_flags |= EXT4_EXTENTS_FL;
            f->blocks512 += mp->block_size / 512u;
            phys = nb;
        }
        if (off == 0 && chunk == mp->block_size) {
            if (mb_write(mp, phys, 1, (const uint8_t *)buf + done)) {
                err = SK_E_IO;
                break;
            }
        } else {
            if (mb_read(mp, phys, 1, blk)) { err = SK_E_IO; break; }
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
    if (np > f->fsize) np = f->fsize;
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
    while (dir->next_off < dir->f.fsize) {
        uint64_t bi = dir->next_off / mp->block_size;
        uint32_t off = (uint32_t)(dir->next_off % mp->block_size);
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, dir->f.inode_flags, dir->f.root, bi, &phys,
                             &unw);
        if (mr < 0) break;
        if (mr != 0 || phys == 0 || unw) {
            dir->next_off = (bi + 1u) * mp->block_size;
            continue;
        }
        if (mb_read(mp, phys, 1, buf)) break;
        bool progressed = false;
        while (off + 8u <= mp->block_size) {
            uint32_t eino = rd32(buf + off);
            uint16_t rec = rd16(buf + off + 4);
            uint8_t nlen = buf[off + 6];
            uint8_t ftype = buf[off + 7];
            if (rec < 8u || (rec & 3u) || off + rec > mp->block_size)
                break;
            progressed = true;
            dir->next_off = bi * mp->block_size + off + rec;
            off += rec;
            if (eino == 0 || nlen == 0) continue;
            sf_memset(&dir->de, 0, sizeof(dir->de));
            dir->de.inode = eino;
            dir->de.entry_length = rec;
            dir->de.name_length = nlen;
            dir->de.inode_type = dir_entry_type_from_disk(mp, ftype, eino);
            sf_memcpy(dir->de.name, buf + off - rec + 8, nlen);
            dir->de.name[nlen] = '\0';
            sf_free(buf);
            return &dir->de;
        }
        if (!progressed || dir->next_off < bi * mp->block_size ||
            dir->next_off >= (bi + 1u) * mp->block_size) {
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
        mp->free_inodes_count |= (uint64_t)rd32(mp->sb + 348) << 32;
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
    return 0;
}

/* ------------------------------------------------------------------ */
/* 最小 ext4 格式化（宿主测试用，也用于自检）                           */
/* ------------------------------------------------------------------ */
int skyext4_format(SkyBlkDev dev, uint32_t blocks_count)
{
    if (!dev.read || !dev.write || blocks_count < 64u || blocks_count > 32768u)
        return -SK_E_INVAL;
    const uint32_t bs = 4096u;
    const uint32_t spb = bs / 512u;
    if (dev.sectors < (uint64_t)blocks_count * spb) return -SK_E_NOMEM;
    const uint32_t inodes_per_group = 512u;
    const uint32_t inode_size = 256u;
    const uint32_t itable_blocks = inodes_per_group * inode_size / bs;
    const uint32_t block_bitmap = 2u, inode_bitmap = 3u;
    const uint32_t itable = 4u;
    const uint32_t data_start = itable + itable_blocks;
    if (blocks_count <= data_start + 8u) return -SK_E_INVAL;
    uint8_t *blk = (uint8_t *)sf_alloc(bs);
    if (!blk) return -SK_E_NOMEM;
    /* 清零开头全部元数据块与一个根目录块。 */
    for (uint32_t b = 0; b <= data_start; b++) {
        sf_memset(blk, 0, bs);
        if (dev.write(dev.ctx, (uint64_t)b * spb, spb, blk) != 0) {
            sf_free(blk);
            return -SK_E_IO;
        }
    }
    /* 超级块（块 0 内偏移 1024）。 */
    sf_memset(blk, 0, bs);
    uint8_t *sb = blk + 1024;
    wr32(sb + 0, inodes_per_group);
    wr32(sb + 4, blocks_count);
    wr32(sb + 12, blocks_count - (data_start + 1u));
    wr32(sb + 16, inodes_per_group - 11u);
    wr32(sb + 20, 0);
    wr32(sb + 24, 2);            /* 4096 字节块 */
    wr32(sb + 28, 2);
    wr32(sb + 32, blocks_count);
    wr32(sb + 36, blocks_count);
    wr32(sb + 40, inodes_per_group);
    wr16(sb + 54, 0xFFFFu);      /* 不限制挂载次数 */
    wr16(sb + 56, 0xEF53u);
    wr16(sb + 58, 1);            /* 干净卷 */
    wr16(sb + 60, 1);
    wr32(sb + 76, 1);            /* 动态 rev */
    wr32(sb + 84, 11);           /* 首个非保留 inode */
    wr16(sb + 88, (uint16_t)inode_size);
    wr32(sb + 92, 0);            /* compat */
    wr32(sb + 96, EXT4_INCOMPAT_FILETYPE | EXT4_INCOMPAT_EXTENTS);
    wr32(sb + 100, 0);
    const char *vol = "skyext4-test";
    for (int i = 0; vol[i] && i < 16; i++) sb[120 + i] = (uint8_t)vol[i];
    if (dev.write(dev.ctx, 0, spb, blk) != 0) {
        sf_free(blk);
        return -SK_E_IO;
    }
    /* 组描述符（块 1）。 */
    sf_memset(blk, 0, bs);
    wr32(blk + 0, block_bitmap);
    wr32(blk + 4, inode_bitmap);
    wr32(blk + 8, itable);
    wr16(blk + 12, (uint16_t)(blocks_count - (data_start + 1u)));
    wr16(blk + 14, (uint16_t)(inodes_per_group - 11u));
    wr16(blk + 16, 1);           /* 一个目录（根） */
    if (dev.write(dev.ctx, 1u * spb, spb, blk) != 0) {
        sf_free(blk);
        return -SK_E_IO;
    }
    /* 块位图（块 2）：块 0..data_start 已占用。 */
    sf_memset(blk, 0, bs);
    for (uint32_t b = 0; b <= data_start; b++)
        blk[b >> 3] |= (uint8_t)(1u << (b & 7));
    if (dev.write(dev.ctx, (uint64_t)block_bitmap * spb, spb, blk) != 0) {
        sf_free(blk);
        return -SK_E_IO;
    }
    /* inode 位图（块 3）：inode 1..10 保留，其余空闲。 */
    sf_memset(blk, 0, bs);
    for (uint32_t i = 0; i < 11u; i++)
        blk[i >> 3] |= (uint8_t)(1u << (i & 7));
    if (dev.write(dev.ctx, (uint64_t)inode_bitmap * spb, spb, blk) != 0) {
        sf_free(blk);
        return -SK_E_IO;
    }
    /* inode 2（根目录）：位于 inode 表第二项。 */
    sf_memset(blk, 0, bs);
    uint8_t *ip = blk + (uint64_t)1 * inode_size;
    wr16(ip + 0, (uint16_t)(S_IFDIR | 0755));
    wr16(ip + 26, 2);
    wr32(ip + 4, bs);
    wr32(ip + 28, bs / 512u);
    wr32(ip + 32, EXT4_EXTENTS_FL);
    wr16(ip + 40 + 0, EXT4_EXTENT_MAGIC);
    wr16(ip + 40 + 2, 1);
    wr16(ip + 40 + 4, 4);
    wr16(ip + 40 + 6, 0);
    wr32(ip + 40 + 12 + 0, 0);
    wr16(ip + 40 + 12 + 4, 1);
    wr16(ip + 40 + 12 + 6, 0);
    wr32(ip + 40 + 12 + 8, data_start);
    if (dev.write(dev.ctx, (uint64_t)itable * spb, spb, blk) != 0) {
        sf_free(blk);
        return -SK_E_IO;
    }
    /* 根目录数据块。 */
    sf_memset(blk, 0, bs);
    wr32(blk + 0, 2);
    wr16(blk + 4, 12);
    blk[6] = 1;
    blk[7] = SKY_EXT4_DE_DIR;
    blk[8] = '.';
    wr32(blk + 12, 2);
    wr16(blk + 16, (uint16_t)(bs - 12u));
    blk[18] = 2;
    blk[19] = SKY_EXT4_DE_DIR;
    blk[20] = '.';
    blk[21] = '.';
    if (dev.write(dev.ctx, (uint64_t)data_start * spb, spb, blk) != 0) {
        sf_free(blk);
        return -SK_E_IO;
    }
    sf_free(blk);
    return SK_E_OK;
}