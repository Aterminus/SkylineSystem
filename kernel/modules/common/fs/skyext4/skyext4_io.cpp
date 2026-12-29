// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

/*
 * 底层 I/O 与公共基础：内核/宿主内存与字符串桩、端序读写、CRC32C 校验种子、块设备读写与日志钩子、组描述符与超级块字段访问。
 * （按职责从 skyext4_core.cpp 拆分出来，行为保持不变。）
 */
#include "skyext4_internal.h"

#ifdef SKYFS_HOST_TEST
#include <stdlib.h>
#include <string.h>
void *sf_alloc(size_t n) { return calloc(1, n); }
void sf_free(void *p) { free(p); }
void *sf_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *sf_memset(void *d, int c, size_t n) { return memset(d, c, n); }
int sf_memcmp(const void *a, const void *b, size_t n) { return memcmp(a, b, n); }
size_t sf_strlen_local(const char *s) { return strlen(s); }
#else
extern "C" void *kmalloc(uint64_t size);
extern "C" void kfree(void *p);
void *sf_alloc(size_t n) { return kmalloc((uint64_t)n); }
void sf_free(void *p) { kfree(p); }
void *sf_memcpy(void *d, const void *s, size_t n)
{
    uint8_t *dp = (uint8_t *)d;
    const uint8_t *sp = (const uint8_t *)s;
    for (size_t i = 0; i < n; i++) dp[i] = sp[i];
    return d;
}
void *sf_memset(void *d, int c, size_t n)
{
    uint8_t *dp = (uint8_t *)d;
    for (size_t i = 0; i < n; i++) dp[i] = (uint8_t)c;
    return d;
}
int sf_memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    }
    return 0;
}
size_t sf_strlen_local(const char *s)
{
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}
#endif

SkyExt4Mount g_mounts[SKY_EXT4_MAX_MOUNTS];
uint64_t (*g_clock_fn)(void) = nullptr;


uint64_t ext4_now(void)
{
    return g_clock_fn ? g_clock_fn() : 0u;
}


uint32_t make_inode_generation(uint32_t ino, uint64_t now)
{
    uint32_t g = (uint32_t)(now ^ (now >> 32)) ^ (ino * 2654435761u) ^
                 0x9E3779B9u;
    return g ? g : 1u;
}


uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}


uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}


void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}


void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)(v >> 24);
}


uint32_t align4(uint32_t v) { return (v + 3u) & ~3u; }


uint32_t crc32c_update(uint32_t crc, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
    }
    return crc;
}


uint32_t inode_csum_seed_raw(uint32_t seed, uint32_t ino, uint32_t gen)
{
    uint8_t raw[4];
    wr32(raw, ino);
    uint32_t crc = crc32c_update(seed, raw, 4);
    wr32(raw, gen);
    return crc32c_update(crc, raw, 4);
}


uint32_t inode_csum_seed(SkyExt4Mount *mp, uint32_t ino, uint32_t gen)
{
    return inode_csum_seed_raw(mp->csum_seed, ino, gen);
}


uint32_t inode_block_seed(SkyExt4Mount *mp, uint32_t ino, uint32_t gen)
{
    return mp->metadata_csum ? inode_csum_seed(mp, ino, gen) : 0u;
}


int mb_rw(SkyExt4Mount *mp, uint64_t blk, uint32_t count, void *buf,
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


int mb_read(SkyExt4Mount *mp, uint64_t blk, uint32_t count, void *buf)
{
    int rc = mb_rw(mp, blk, count, buf, false);
    if (rc != SK_E_OK) return rc;
    /* 事务内读己所写：已经暂存在日志缓冲里的块以暂存副本为准，
       否则同一事务里后再读盘会拿到旧内容，再把旧内容盖回暂存。 */
    if (mp && mp->j_depth > 0 && mp->j_enabled && mp->j_count > 0) {
        uint8_t *out = (uint8_t *)buf;
        for (uint32_t i = 0; i < count; i++) {
            for (uint32_t k = 0; k < mp->j_count; k++) {
                if (mp->j_entries[k].blk == blk + i) {
                    sf_memcpy(out + (size_t)i * mp->block_size,
                              mp->j_entries[k].data, mp->block_size);
                    break;
                }
            }
        }
    }
    return rc;
}


int mb_write(SkyExt4Mount *mp, uint64_t blk, uint32_t count,
                    const void *buf)
{
    /* 事务内的元数据写先进日志缓冲，由 skyext4_journal_commit_tx 统一落盘。 */
    if (mp && mp->j_depth > 0) {
        if (!mp->j_enabled)
            return mb_rw(mp, blk, count, (void *)buf, true);
        const uint8_t *p = (const uint8_t *)buf;
        for (uint32_t i = 0; i < count; i++) {
            int rc = skyext4_journal_stage(mp, blk + i,
                                           p + (size_t)i * mp->block_size);
            if (rc) return rc;
        }
        return SK_E_OK;
    }
    return mb_rw(mp, blk, count, (void *)buf, true);
}


int mb_write_data(SkyExt4Mount *mp, uint64_t blk, uint32_t count,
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


int sync_sb(SkyExt4Mount *mp)
{
    if (mp->metadata_csum)
        wr32(mp->sb + 1020, crc32c_update(0xFFFFFFFFu, mp->sb, 1020));
    /* 事务内更新超级块：把超级块所在整个块暂存进日志，随事务一起提交/重放。 */
    if (mp->j_depth > 0 && mp->j_enabled && mp->block_size >= 1024u &&
        mp->block_size <= 4096u) {
        uint64_t sb_blk = 1024u / mp->block_size;
        uint32_t sb_off = 1024u % mp->block_size;
        uint8_t *blk = (uint8_t *)sf_alloc(mp->block_size);
        if (!blk) return SK_E_NOMEM;
        int rc = mb_read(mp, sb_blk, 1, blk);
        if (rc == SK_E_OK) {
            sf_memcpy(blk + sb_off, mp->sb, 1024);
            rc = mb_write(mp, sb_blk, 1, blk);
        }
        sf_free(blk);
        return rc;
    }
    /* 主超级块固定在字节偏移 1024，占两个 512 字节扇区。 */
    return mp->dev.write(mp->dev.ctx, 2u, 2u, mp->sb) == 0 ? SK_E_OK
                                                          : SK_E_IO;
}


int sync_gdt(SkyExt4Mount *mp)
{
    if (!mp->gdt || !mp->gdt_blocks) return SK_E_IO;
    if (mp->metadata_csum)
        for (uint32_t g = 0; g < mp->group_count; g++) gd_update_csum(mp, g);
    return mb_write(mp, mp->gdt_block, mp->gdt_blocks, mp->gdt);
}


uint8_t *gd_ptr(SkyExt4Mount *mp, uint32_t group)
{
    if (group >= mp->group_count) return nullptr;
    return mp->gdt + (uint64_t)group * mp->desc_size;
}


uint64_t gd_block_bitmap(SkyExt4Mount *mp, uint32_t g)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return 0;
    uint64_t v = rd32(p + 0);
    if (mp->desc_size >= 64) v |= (uint64_t)rd32(p + 32) << 32;
    return v;
}


uint64_t gd_inode_bitmap(SkyExt4Mount *mp, uint32_t g)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return 0;
    uint64_t v = rd32(p + 4);
    if (mp->desc_size >= 64) v |= (uint64_t)rd32(p + 36) << 32;
    return v;
}


uint64_t gd_inode_table(SkyExt4Mount *mp, uint32_t g)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return 0;
    uint64_t v = rd32(p + 8);
    if (mp->desc_size >= 64) v |= (uint64_t)rd32(p + 40) << 32;
    return v;
}


uint32_t gd_free_blocks(SkyExt4Mount *mp, uint32_t g)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return 0;
    uint32_t v = rd16(p + 12);
    if (mp->desc_size >= 64) v |= (uint32_t)rd16(p + 44) << 16;
    return v;
}


void gd_set_free_blocks(SkyExt4Mount *mp, uint32_t g, uint32_t v)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return;
    wr16(p + 12, (uint16_t)(v & 0xFFFFu));
    if (mp->desc_size >= 64) wr16(p + 44, (uint16_t)(v >> 16));
}


uint32_t gd_free_inodes(SkyExt4Mount *mp, uint32_t g)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return 0;
    uint32_t v = rd16(p + 14);
    if (mp->desc_size >= 64) v |= (uint32_t)rd16(p + 46) << 16;
    return v;
}


void gd_set_free_inodes(SkyExt4Mount *mp, uint32_t g, uint32_t v)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return;
    wr16(p + 14, (uint16_t)(v & 0xFFFFu));
    if (mp->desc_size >= 64) wr16(p + 46, (uint16_t)(v >> 16));
}


uint32_t gd_used_dirs(SkyExt4Mount *mp, uint32_t g)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return 0;
    uint32_t v = rd16(p + 16);
    if (mp->desc_size >= 64) v |= (uint32_t)rd16(p + 48) << 16;
    return v;
}


void gd_set_used_dirs(SkyExt4Mount *mp, uint32_t g, uint32_t v)
{
    uint8_t *p = gd_ptr(mp, g);
    if (!p) return;
    wr16(p + 16, (uint16_t)(v & 0xFFFFu));
    if (mp->desc_size >= 64) wr16(p + 48, (uint16_t)(v >> 16));
}


void gd_set_bitmap_csum(SkyExt4Mount *mp, uint32_t g,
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


int gd_verify_bitmap_csum(SkyExt4Mount *mp, uint32_t g,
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


void sb_set_free_blocks(SkyExt4Mount *mp, uint64_t v)
{
    wr32(mp->sb + 12, (uint32_t)(v & 0xFFFFFFFFu));
    if (mp->desc_size >= 64) wr32(mp->sb + 344, (uint32_t)(v >> 32));
}


void sb_set_free_inodes(SkyExt4Mount *mp, uint64_t v)
{
    /* ext4 的 s_inodes_count/s_free_inodes_count 只有 32 位；
       64 位扩展区偏移 348 是 s_min_extra_isize，不能拿来存高 32 位。 */
    wr32(mp->sb + 16, (uint32_t)(v & 0xFFFFFFFFu));
}
