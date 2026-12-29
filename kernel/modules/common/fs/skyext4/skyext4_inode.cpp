// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

/*
 * inode 表读写与块位图/inode 位图分配。
 * （按职责从 skyext4_core.cpp 拆分出来，行为保持不变。）
 */
#include "skyext4_internal.h"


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


int inode_read(SkyExt4Mount *mp, uint64_t ino, SkyInode *out)
{
    return inode_io(mp, ino, out, nullptr, false);
}


int inode_write(SkyExt4Mount *mp, uint64_t ino, const SkyInode *in,
                       bool full)
{
    return inode_io(mp, ino, nullptr, in, full);
}


uint8_t inode_type_from_mode(uint16_t mode)
{
    switch (mode & S_IFMT) {
        case S_IFREG: return SKY_EXT4_DE_REG_FILE;
        case S_IFDIR: return SKY_EXT4_DE_DIR;
        case S_IFLNK: return SKY_EXT4_DE_SYMLINK;
        default: return SKY_EXT4_DE_UNKNOWN;
    }
}


int inode_is_dir(const SkyInode *in)
{
    return in && (in->mode & S_IFMT) == S_IFDIR;
}


int inode_is_symlink(const SkyInode *in)
{
    return in && (in->mode & S_IFMT) == S_IFLNK;
}


static void zero_block(SkyExt4Mount *mp, uint64_t blk)
{
    uint8_t *z = (uint8_t *)sf_alloc(mp->block_size);
    if (!z) return;
    sf_memset(z, 0, mp->block_size);
    mb_write(mp, blk, 1, z);
    sf_free(z);
}


uint64_t alloc_block(SkyExt4Mount *mp, uint64_t hint_block)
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


void free_block(SkyExt4Mount *mp, uint64_t blk)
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


uint64_t alloc_inode(SkyExt4Mount *mp)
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


void free_inode(SkyExt4Mount *mp, uint64_t ino)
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
