// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

/*
 * 挂载/卸载/统计与 skyext4_format 现代卷格式化。
 * （按职责从 skyext4_core.cpp 拆分出来，行为保持不变。）
 */
#include "skyext4_internal.h"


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
    /* 日志加载与断电恢复必须早于元数据校验：掉电可能停在 checkpoint 中途，
       盘上的位图/组描述符校验和来不及自洽，重放日志后才能重新对齐。 */
    (void)skyext4_journal_load(mp);
    if (!mp->read_only && mp->j_enabled) {
        /* 断电恢复：重放日志里已提交但未 checkpoint 的事务（幂等）。 */
        (void)skyext4_journal_recover(mp);
        /* 重放可能改写组描述符与超级块：重新读入内存副本。 */
        (void)mb_read(mp, mp->gdt_block, mp->gdt_blocks, mp->gdt);
        if (dev.read(dev.ctx, 2u, 2u, mp->sb) == 0) {
            mp->inodes_count = rd32(mp->sb + 0);
            mp->blocks_count = rd32(mp->sb + 4);
            mp->free_blocks_count = rd32(mp->sb + 12);
            mp->free_inodes_count = rd32(mp->sb + 16);
            if (mp->incompat & EXT4_INCOMPAT_64BIT) {
                mp->blocks_count |= (uint64_t)rd32(mp->sb + 336) << 32;
                mp->free_blocks_count |= (uint64_t)rd32(mp->sb + 344) << 32;
            }
        }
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
    if (!mp->read_only && mp->j_enabled) {
        if (mp->incompat & EXT4_INCOMPAT_RECOVER) {
            wr32(mp->sb + 96, mp->incompat & ~EXT4_INCOMPAT_RECOVER);
            mp->incompat &= ~EXT4_INCOMPAT_RECOVER;
            sync_sb(mp);
        }
        /* 新的读写会话：置 RECOVER，掉电后由下次挂载据此重放。 */
        wr32(mp->sb + 96, mp->incompat | EXT4_INCOMPAT_RECOVER);
        mp->incompat |= EXT4_INCOMPAT_RECOVER;
        sync_sb(mp);
    } else if (!mp->read_only && (mp->incompat & EXT4_INCOMPAT_RECOVER)) {
        /* 无日志卷（旧镜像/外来镜像）保持原行为：只清恢复标志。 */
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
    if (!mp->read_only && mp->j_enabled) {
        /* 正常卸载：日志头清成干净，再清掉 ext4 超级块的 RECOVER 位。 */
        skyext4_journal_cleanup(mp);
        if (mp->incompat & EXT4_INCOMPAT_RECOVER) {
            wr32(mp->sb + 96, mp->incompat & ~EXT4_INCOMPAT_RECOVER);
            mp->incompat &= ~EXT4_INCOMPAT_RECOVER;
            wr16(mp->sb + 58, 1);
            sync_sb(mp);
        }
    }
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
    /* 日志区大小：普通卷 128 块（512 KiB），极小卷 32 块。 */
    const uint32_t journal_blocks =
        blocks_count >= 2048u ? SKY_EXT4_JOURNAL_BLOCKS : 32u;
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
        uint32_t need = meta + 2u + itable_blocks + (g == 0 ? (1u + journal_blocks) : 0u);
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
    uint32_t journal_data = 0, jgen = 0;
    uint8_t *jp = nullptr;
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
    wr32(sb + 92, EXT4_COMPAT_HAS_JOURNAL); /* compat：卷带日志 */
    wr32(sb + 96, EXT4_INCOMPAT_FILETYPE | EXT4_INCOMPAT_EXTENTS |
                      EXT4_INCOMPAT_64BIT | EXT4_INCOMPAT_CSUM_SEED);
    wr32(sb + 100, EXT4_RO_COMPAT_SPARSE_SUPER | EXT4_RO_COMPAT_LARGE_FILE |
                       EXT4_RO_COMPAT_HUGE_FILE | EXT4_RO_COMPAT_DIR_NLINK |
                       EXT4_RO_COMPAT_EXTRA_ISIZE |
                       EXT4_RO_COMPAT_METADATA_CSUM);
    const char *vol = "skyext4-modern";
    for (int i = 0; vol[i] && i < 16; i++) sb[120 + i] = (uint8_t)vol[i];
    /* 内部日志：s_journal_inum = 8；s_journal_uuid 必须保持全零，
       e2fsck 看到非零的 s_journal_uuid 会当成外部日志设备。 */
    wr32(sb + 0xE0, SKY_EXT4_JOURNAL_INO);
    wr32(sb + 0xE4, 0);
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
        uint32_t used = meta + 2u + itable_blocks + (g == 0 ? (1u + journal_blocks) : 0u);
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
    journal_data = root_data + 1u;   /* 日志区紧跟在根目录数据块之后 */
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
    /* 日志 inode 8（组 0 inode 表第 8 项，与根 inode 同一块）：extent 覆盖整段日志区。 */
    jgen = make_inode_generation(SKY_EXT4_JOURNAL_INO, now);
    jp = blk + (uint64_t)(SKY_EXT4_JOURNAL_INO - 1u) * inode_size;
    wr16(jp + 0, (uint16_t)(S_IFREG | 0600));
    wr16(jp + 26, 1);                     /* i_links_count */
    wr32(jp + 4, journal_blocks * bs);    /* i_size */
    wr32(jp + 8, (uint32_t)now);
    wr32(jp + 12, (uint32_t)now);
    wr32(jp + 16, (uint32_t)now);
    wr32(jp + 28, journal_blocks * (bs / 512u)); /* i_blocks（512 字节扇区数） */
    wr32(jp + 32, EXT4_EXTENTS_FL);
    wr32(jp + 100, jgen);
    wr16(jp + 40 + 0, EXT4_EXTENT_MAGIC);
    wr16(jp + 40 + 2, 1);
    wr16(jp + 40 + 4, 4);
    wr16(jp + 40 + 6, 0);
    wr32(jp + 40 + 12 + 0, 0);
    wr16(jp + 40 + 12 + 4, (uint16_t)journal_blocks);
    wr16(jp + 40 + 12 + 6, 0);
    wr32(jp + 40 + 12 + 8, journal_data);
    wr16(jp + 128, 32);                   /* extra_isize */
    wr32(jp + 132, (uint32_t)(now >> 32) & 3u);
    wr32(jp + 136, (uint32_t)(now >> 32) & 3u);
    wr32(jp + 140, (uint32_t)(now >> 32) & 3u);
    wr32(jp + 144, (uint32_t)now);
    wr32(jp + 148, (uint32_t)(now >> 32) & 3u);
    wr16(jp + 124, 0);
    wr16(jp + 130, 0);
    icrc = crc32c_update(inode_csum_seed_raw(seed, SKY_EXT4_JOURNAL_INO, jgen),
                         jp, inode_size);
    wr16(jp + 124, (uint16_t)(icrc & 0xFFFFu));
    wr16(jp + 130, (uint16_t)(icrc >> 16));
    if (dev.write(dev.ctx, (uint64_t)itable0 * spb, spb, blk) != 0)
        goto io_fail;
    /* 日志超级块：写在日志区首块（jbd2 超级块 v2 头布局，大端序）。 */
    sf_memset(blk, 0, bs);
    skyext4_journal_format_sb(blk, bs, journal_blocks, sb + 104);
    if (dev.write(dev.ctx, (uint64_t)journal_data * spb, spb, blk) != 0)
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
