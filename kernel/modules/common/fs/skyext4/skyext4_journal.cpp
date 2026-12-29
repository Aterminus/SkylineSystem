// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/*
 * SkyExt4 日志（SkyJournal）：断电恢复用的写前日志。
 *
 * 磁盘位置
 *   日志区挂在 ext4 约定的 8 号 inode 上，是一个普通 extent 文件；格式化时
 *   在组 0 尾部连续分配 SKY_EXT4_JOURNAL_BLOCKS 块，inode 8 的 extent 覆盖
 *   整段。日志区的逻辑块 0 是日志超级块，块 1 起是事务区。
 *
 * 日志超级块（大端序，头部布局与 jbd2 超级块 v2 对齐，e2fsck 只读校验）
 *   0x00 magic = 0xC03B3998   0x04 blocktype = 4 (V2)   0x08 h_sequence = 0
 *   0x0C s_blocksize          0x10 s_maxlen（日志区总块数） 0x14 s_first = 1
 *   0x18 s_sequence（下一个事务序号） 0x1C s_start（未 checkpoint 的事务起点，0=干净）
 *   0x20 s_errno  0x24/0x28/0x2C feature_compat/incompat/ro_compat（均为 0）
 *   0x30 s_uuid（复制卷 UUID） 0x40 s_nr_users = 1
 *   其余字段清零；本实现不使用日志校验和特性，e2fsck 也不要求。
 *
 * 事务块（大端序，16 字节头）
 *   描述符块：magic | type=1 | seq | count | count × { home_blk:u32, flags:u32 }
 *   数据块  ：紧随描述符之后的 count 个日志块，按描述符标签顺序存放
 *   提交块  ：magic | type=2 | seq | crc32c（描述符块 + 全部数据块）
 *
 * 写前顺序（崩溃点任意）
 *   1. 日志超级块写 s_start=1、s_sequence=当前序号；
 *   2. 描述符块 -> 数据块 -> 提交块；
 *   3. checkpoint：把数据块写回 home 位置；
 *   4. 日志超级块写 s_start=0、s_sequence+1。
 *   1-2 之间掉电：提交块不完整，重放时校验失败直接丢弃，home 未被改动；
 *   3   之间掉电：提交块有效，挂载时按描述符把数据块重放到 home（幂等）；
 *   4   之后掉电：s_start=0，无事务需要重放。
 *
 * 挂载流程：skyext4_mount 调 skyext4_journal_load 定位日志区并读日志超级块；
 * 读写挂载时调 skyext4_journal_recover 重放，并在 ext4 超级块置
 * EXT4_INCOMPAT_RECOVER；skyext4_umount 调 skyext4_journal_cleanup 把日志头
 * 清成干净并清掉 RECOVER 位。
 *
 * 事务内写路径：skyext4_io.cpp 的 mb_write 在 j_depth>0 时把元数据块暂存到
 * j_entries（同一块后写覆盖先写）；文件数据走 mb_write_data 直写（ordered）。
 */
#include "skyext4_internal.h"

/* ---- 大端序读写（日志磁盘结构统一大端，与 ext4 自身的小端相反）---- */
static uint32_t jb_rd32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static void jb_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

#define J_TYPE_DESC   1u
#define J_TYPE_COMMIT 2u
#define J_TYPE_SB_V2  4u
#define J_HDR_BYTES   16u
#define J_TAG_BYTES   8u

/* 日志超级块字段偏移。 */
#define J_OFF_TYPE     4u
#define J_OFF_BLOCKSIZE 0x0Cu
#define J_OFF_MAXLEN   0x10u
#define J_OFF_FIRST    0x14u
#define J_OFF_SEQ      0x18u
#define J_OFF_START    0x1Cu
#define J_OFF_UUID     0x30u
#define J_OFF_NRUSERS  0x40u

static void j_write_jsb(SkyExt4Mount *mp, uint32_t start, uint32_t seq)
{
    uint8_t *blk = (uint8_t *)sf_alloc(mp->block_size);
    if (!blk) return;
    sf_memset(blk, 0, mp->block_size);
    jb_wr32(blk + 0, SKY_EXT4_JOURNAL_MAGIC);
    jb_wr32(blk + J_OFF_TYPE, J_TYPE_SB_V2);
    jb_wr32(blk + 8, 0);                       /* h_sequence 未用 */
    jb_wr32(blk + J_OFF_BLOCKSIZE, mp->block_size);
    jb_wr32(blk + J_OFF_MAXLEN, mp->j_blocks);
    jb_wr32(blk + J_OFF_FIRST, 1u);
    jb_wr32(blk + J_OFF_SEQ, seq);
    jb_wr32(blk + J_OFF_START, start);
    sf_memcpy(blk + J_OFF_UUID, mp->sb + 104, 16);
    jb_wr32(blk + J_OFF_NRUSERS, 1u);
    mb_rw(mp, mp->j_phys[0], 1, blk, true);
    sf_free(blk);
}

/* 事务区环形下标：块 1 .. j_blocks-1。 */
static uint32_t j_ring(SkyExt4Mount *mp, uint32_t idx)
{
    uint32_t n = mp->j_blocks - 1u;
    if (n == 0) return 1u;
    return 1u + ((idx - 1u) % n);
}

static void j_clear_entries(SkyExt4Mount *mp)
{
    for (uint32_t i = 0; i < mp->j_count; i++) {
        if (mp->j_entries[i].data) sf_free(mp->j_entries[i].data);
        mp->j_entries[i].data = nullptr;
        mp->j_entries[i].blk = 0;
    }
    mp->j_count = 0;
}

/* ------------------------------------------------------------------ */
/* 事务守卫与暂存                                                       */
/* ------------------------------------------------------------------ */
void skyext4_journal_begin(SkyExt4Mount *mp)
{
    if (!mp || mp->read_only) return;
    if (mp->j_depth == 0) mp->j_count = 0;
    mp->j_depth++;
}

void skyext4_journal_end(SkyExt4Mount *mp)
{
    if (!mp || mp->read_only) return;
    if (mp->j_depth <= 0) return;
    mp->j_depth--;
    if (mp->j_depth == 0) skyext4_journal_commit_tx(mp);
}

SkyExt4TxGuard::SkyExt4TxGuard(SkyExt4Mount *m) : mp(m)
{
    skyext4_journal_begin(m);
}

SkyExt4TxGuard::~SkyExt4TxGuard()
{
    skyext4_journal_end(mp);
}

int skyext4_journal_stage(SkyExt4Mount *mp, uint64_t blk, const uint8_t *data)
{
    if (!mp->j_enabled) return mb_rw(mp, blk, 1, (void *)data, true);
    for (uint32_t i = 0; i < mp->j_count; i++) {
        if (mp->j_entries[i].blk == blk) {
            sf_memcpy(mp->j_entries[i].data, data, mp->block_size);
            return SK_E_OK;
        }
    }
    /* 暂存满了先提交当前事务再继续（同一 API 调用内拆成多个事务）。 */
    if (mp->j_count >= SKY_EXT4_JOURNAL_MAX_TX ||
        mp->j_count + 3u > mp->j_blocks) {
        int rc = skyext4_journal_commit_tx(mp);
        if (rc) return rc;
    }
    uint8_t *copy = (uint8_t *)sf_alloc(mp->block_size);
    if (!copy) return SK_E_NOMEM;
    sf_memcpy(copy, data, mp->block_size);
    mp->j_entries[mp->j_count].blk = blk;
    mp->j_entries[mp->j_count].data = copy;
    mp->j_count++;
    return SK_E_OK;
}

/* ------------------------------------------------------------------ */
/* 提交：写日志 -> 提交块 -> checkpoint 回 home -> 清日志头               */
/* ------------------------------------------------------------------ */
int skyext4_journal_commit_tx(SkyExt4Mount *mp)
{
    if (!mp || mp->j_count == 0) return SK_E_OK;
    uint32_t bs = mp->block_size;
    uint32_t count = mp->j_count;
    int rc = SK_E_OK;
    if (!mp->j_enabled) {
        for (uint32_t i = 0; i < count; i++) {
            if (rc == SK_E_OK)
                rc = mb_rw(mp, mp->j_entries[i].blk, 1,
                           mp->j_entries[i].data, true);
        }
        j_clear_entries(mp);
        return rc;
    }
    uint8_t *desc = (uint8_t *)sf_alloc(bs);
    uint8_t *commit = (uint8_t *)sf_alloc(bs);
    if (!desc || !commit) {
        if (desc) sf_free(desc);
        if (commit) sf_free(commit);
        return SK_E_NOMEM;
    }
    sf_memset(desc, 0, bs);
    jb_wr32(desc + 0, SKY_EXT4_JOURNAL_MAGIC);
    jb_wr32(desc + 4, J_TYPE_DESC);
    jb_wr32(desc + 8, mp->j_seq);
    jb_wr32(desc + 12, count);
    for (uint32_t i = 0; i < count; i++) {
        jb_wr32(desc + J_HDR_BYTES + i * J_TAG_BYTES, (uint32_t)mp->j_entries[i].blk);
        jb_wr32(desc + J_HDR_BYTES + i * J_TAG_BYTES + 4, 0u);
    }
    uint32_t crc = crc32c_update(0xFFFFFFFFu, desc, bs);
    for (uint32_t i = 0; i < count; i++)
        crc = crc32c_update(crc, mp->j_entries[i].data, bs);
    sf_memset(commit, 0, bs);
    jb_wr32(commit + 0, SKY_EXT4_JOURNAL_MAGIC);
    jb_wr32(commit + 4, J_TYPE_COMMIT);
    jb_wr32(commit + 8, mp->j_seq);
    jb_wr32(commit + 12, crc);

    /* 1) 日志头先声明“有事务进行中”。 */
    j_write_jsb(mp, 1u, mp->j_seq);
    /* 2) 描述符 -> 数据块 -> 提交块。 */
    rc = mb_rw(mp, mp->j_phys[1], 1, desc, true);
    for (uint32_t i = 0; i < count && rc == SK_E_OK; i++)
        rc = mb_rw(mp, mp->j_phys[2u + i], 1, mp->j_entries[i].data, true);
    if (rc == SK_E_OK)
        rc = mb_rw(mp, mp->j_phys[2u + count], 1, commit, true);
    /* 3) checkpoint：写回 home 位置。 */
    if (rc == SK_E_OK) {
        for (uint32_t i = 0; i < count; i++) {
            if (mb_rw(mp, mp->j_entries[i].blk, 1,
                      mp->j_entries[i].data, true)) {
                rc = SK_E_IO;
                break;
            }
        }
    }
    /* 4) 日志头回归干净状态。 */
    if (rc == SK_E_OK) {
        mp->j_seq++;
        j_write_jsb(mp, 0u, mp->j_seq);
    }
    sf_free(desc);
    sf_free(commit);
    j_clear_entries(mp);
    return rc;
}

/* ------------------------------------------------------------------ */
/* 挂载：定位日志区、读日志超级块                                        */
/* ------------------------------------------------------------------ */
int skyext4_journal_load(SkyExt4Mount *mp)
{
    if (!mp) return SK_E_INVAL;
    mp->j_enabled = false;
    mp->j_blocks = 0;
    mp->j_seq = 1;
    mp->j_depth = 0;
    mp->j_count = 0;
    if (!mp->block_size) return SK_E_INVAL;
    SkyInode jin;
    if (inode_read(mp, SKY_EXT4_JOURNAL_INO, &jin) != SK_E_OK)
        return SK_E_NOENT;
    if ((jin.mode & S_IFMT) != S_IFREG) return SK_E_NOENT;
    uint64_t blocks64 = jin.size / mp->block_size;
    if (blocks64 > SKY_EXT4_JOURNAL_BLOCKS) blocks64 = SKY_EXT4_JOURNAL_BLOCKS;
    if (blocks64 < 4u) return SK_E_NOENT;
    uint32_t jb = (uint32_t)blocks64;
    for (uint32_t lb = 0; lb < jb; lb++) {
        uint64_t phys = 0;
        int unw = 0;
        int mr = map_logical(mp, jin.flags, jin.block, lb, &phys, &unw,
                             inode_block_seed(mp, SKY_EXT4_JOURNAL_INO,
                                              jin.generation));
        if (mr != 0 || phys == 0 || unw) return SK_E_IO;
        mp->j_phys[lb] = phys;
    }
    uint8_t *blk = (uint8_t *)sf_alloc(mp->block_size);
    if (!blk) return SK_E_NOMEM;
    int rc = mb_rw(mp, mp->j_phys[0], 1, blk, false);
    if (rc == SK_E_OK) {
        if (jb_rd32(blk + 0) != SKY_EXT4_JOURNAL_MAGIC ||
            jb_rd32(blk + J_OFF_TYPE) != J_TYPE_SB_V2 ||
            jb_rd32(blk + J_OFF_BLOCKSIZE) != mp->block_size ||
            jb_rd32(blk + J_OFF_MAXLEN) != jb ||
            jb_rd32(blk + J_OFF_FIRST) != 1u)
            rc = SK_E_INVAL;
    }
    if (rc == SK_E_OK) {
        mp->j_blocks = jb;
        mp->j_seq = jb_rd32(blk + J_OFF_SEQ);
        if (mp->j_seq == 0) mp->j_seq = 1;
        mp->j_enabled = true;
    }
    sf_free(blk);
    return rc;
}

/* ------------------------------------------------------------------ */
/* 挂载恢复：重放日志里已提交但尚未 checkpoint 的事务                      */
/* ------------------------------------------------------------------ */
int skyext4_journal_recover(SkyExt4Mount *mp)
{
    if (!mp || !mp->j_enabled) return SK_E_OK;
    uint32_t bs = mp->block_size;
    uint8_t *jsb = (uint8_t *)sf_alloc(bs);
    uint8_t *desc = (uint8_t *)sf_alloc(bs);
    uint8_t *data = (uint8_t *)sf_alloc(bs);
    uint8_t *commit = (uint8_t *)sf_alloc(bs);
    if (!jsb || !desc || !data || !commit) {
        if (jsb) sf_free(jsb);
        if (desc) sf_free(desc);
        if (data) sf_free(data);
        if (commit) sf_free(commit);
        return SK_E_NOMEM;
    }
    int rc = mb_rw(mp, mp->j_phys[0], 1, jsb, false);
    if (rc != SK_E_OK) goto out;
    {
    uint32_t start = jb_rd32(jsb + J_OFF_START);
    uint32_t seq = jb_rd32(jsb + J_OFF_SEQ);
    if (seq == 0) seq = 1;
    if (start == 0) {
        mp->j_seq = seq;
        goto out;
    }
    uint32_t max_tags = (bs - J_HDR_BYTES) / J_TAG_BYTES;
    uint32_t cur = start;
    uint32_t expect = seq;
    for (;;) {
        if (cur < 1u || cur >= mp->j_blocks) break;
        if (mb_rw(mp, mp->j_phys[cur], 1, desc, false)) break;
        if (jb_rd32(desc + 0) != SKY_EXT4_JOURNAL_MAGIC ||
            jb_rd32(desc + 4) != J_TYPE_DESC ||
            jb_rd32(desc + 8) != expect) break;
        uint32_t count = jb_rd32(desc + 12);
        if (count == 0 || count > max_tags ||
            count + 2u > mp->j_blocks - 1u) break;
        uint32_t crc = crc32c_update(0xFFFFFFFFu, desc, bs);
        bool ok = true;
        for (uint32_t i = 0; i < count && ok; i++) {
            uint32_t di = j_ring(mp, cur + 1u + i);
            if (mb_rw(mp, mp->j_phys[di], 1, data, false)) { ok = false; break; }
            crc = crc32c_update(crc, data, bs);
        }
        if (!ok) break;
        uint32_t ci = j_ring(mp, cur + 1u + count);
        if (mb_rw(mp, mp->j_phys[ci], 1, commit, false)) break;
        if (jb_rd32(commit + 0) != SKY_EXT4_JOURNAL_MAGIC ||
            jb_rd32(commit + 4) != J_TYPE_COMMIT ||
            jb_rd32(commit + 8) != expect ||
            jb_rd32(commit + 12) != crc) break;
        /* 提交块完整有效：按描述符把数据块重放回 home（幂等）。 */
        for (uint32_t i = 0; i < count; i++) {
            uint64_t home = (uint64_t)jb_rd32(desc + J_HDR_BYTES + i * J_TAG_BYTES);
            if (home >= mp->blocks_count) continue;
            uint32_t di = j_ring(mp, cur + 1u + i);
            if (mb_rw(mp, mp->j_phys[di], 1, data, false)) { ok = false; break; }
            if (mb_rw(mp, home, 1, data, true)) { ok = false; break; }
        }
        if (!ok) break;
        expect++;
        cur = j_ring(mp, ci + 1u);
    }
    mp->j_seq = expect;
    /* 重放完成（或遇到不完整事务丢弃）：日志头恢复干净。 */
    j_write_jsb(mp, 0u, mp->j_seq);
    }
out:
    sf_free(jsb);
    sf_free(desc);
    sf_free(data);
    sf_free(commit);
    return rc;
}

/* 卸载：日志头清成干净、释放暂存缓冲。 */
void skyext4_journal_cleanup(SkyExt4Mount *mp)
{
    if (!mp) return;
    if (mp->j_enabled) j_write_jsb(mp, 0u, mp->j_seq);
    j_clear_entries(mp);
    mp->j_enabled = false;
    mp->j_depth = 0;
}

/* 格式化时构造日志超级块（jbd2 超级块 v2 头布局，大端序）。 */
void skyext4_journal_format_sb(uint8_t *blk, uint32_t block_size,
                               uint32_t maxlen, const uint8_t uuid[16])
{
    sf_memset(blk, 0, block_size);
    jb_wr32(blk + 0, SKY_EXT4_JOURNAL_MAGIC);
    jb_wr32(blk + J_OFF_TYPE, J_TYPE_SB_V2);
    jb_wr32(blk + 8, 0);
    jb_wr32(blk + J_OFF_BLOCKSIZE, block_size);
    jb_wr32(blk + J_OFF_MAXLEN, maxlen);
    jb_wr32(blk + J_OFF_FIRST, 1u);
    jb_wr32(blk + J_OFF_SEQ, 1u);
    jb_wr32(blk + J_OFF_START, 0u);
    jb_wr32(blk + J_OFF_NRUSERS, 1u);
    for (int i = 0; i < 16; i++) blk[J_OFF_UUID + (uint32_t)i] = uuid[i];
}