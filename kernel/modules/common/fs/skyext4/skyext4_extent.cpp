// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

/*
 * extent 树（深度 0/1/2）与经典直接/间接块映射、块释放。
 * （按职责从 skyext4_core.cpp 拆分出来，行为保持不变。）
 */
#include "skyext4_internal.h"


void extent_root_init(uint8_t root[60])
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


void extent_entry_set(uint8_t *p, uint32_t logical, uint64_t phys,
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


int map_logical(SkyExt4Mount *mp, uint32_t inode_flags,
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


int extent_append(SkyExt4Mount *mp, uint8_t root[60], uint32_t logical,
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


int extent_trim_node(SkyExt4Mount *mp, uint8_t *node, uint16_t depth,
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


void free_classic_blocks(SkyExt4Mount *mp, const uint8_t root[60])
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
