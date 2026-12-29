// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* SkyExt4 宿主测试：在临时文件里构造卷，覆盖目录、文件、extent 扩展、
 * 追加、截断、重挂载持久性。 */
#define SKYFS_HOST_TEST 1
#include <fs/skyext4_core.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

struct HostDev {
    int fd;
};

static int host_read(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
    HostDev *d = (HostDev *)ctx;
    size_t off = (size_t)lba * 512u;
    size_t len = (size_t)count * 512u;
    ssize_t r = pread(d->fd, buf, len, (off_t)off);
    return r == (ssize_t)len ? 0 : -1;
}
static int host_write(void *ctx, uint64_t lba, uint32_t count, const void *buf)
{
    HostDev *d = (HostDev *)ctx;
    size_t off = (size_t)lba * 512u;
    size_t len = (size_t)count * 512u;
    ssize_t r = pwrite(d->fd, buf, len, (off_t)off);
    return r == (ssize_t)len ? 0 : -1;
}

static int fails = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } \
} while (0)

#define SK_E_NOENT 2
#define SK_E_EXIST 17
#define SK_E_INVAL 22
#define SK_E_NOTEMPTY 39
#define SK_E_LOOP 40

static uint64_t g_clock_val = 0;
static uint64_t test_clock(void) { return g_clock_val; }

/* 返回 -1 表示宿主没有 e2fsck，0 表示只读检查通过，1 表示有问题。 */
static int run_e2fsck(const char *image)
{
    if (system("command -v e2fsck >/dev/null 2>&1") != 0) return -1;
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "e2fsck -fn '%s' >/dev/null 2>&1", image);
    return system(cmd) == 0 ? 0 : 1;
}
static void poke_byte(int fd, off_t off, uint8_t mask)
{
    uint8_t b = 0;
    if (pread(fd, &b, 1, off) != 1) { fails++; return; }
    b ^= mask;
    if (pwrite(fd, &b, 1, off) != 1) fails++;
}

/* 构造一个没有 extra_isize、只在 inode 偏移 124 写低 16 位校验和的 inode，
   模拟 e2tools/libext2fs 直接灌盘时的产物。 */
static uint32_t test_crc32c(uint32_t crc, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
    }
    return crc;
}
static uint16_t test_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t test_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static int make_low_only_inode(int fd, uint32_t ino)
{
    uint8_t sb[1024], gd[64], buf[256];
    if (pread(fd, sb, sizeof(sb), 1024) != (ssize_t)sizeof(sb) ||
        pread(fd, gd, sizeof(gd), 4096) != (ssize_t)sizeof(gd))
        return -1;
    uint32_t inode_size = test_le16(sb + 88);
    uint64_t table = (uint64_t)test_le32(gd + 8);
    if ((test_le32(sb + 96) & 0x80u) != 0 && inode_size >= 256)
        table |= (uint64_t)test_le32(gd + 40) << 32;
    if (inode_size != 256 || table == 0 || ino == 0) return -1;
    off_t off = (off_t)(table * 4096u + (uint64_t)(ino - 1) * inode_size);
    if (pread(fd, buf, sizeof(buf), off) != (ssize_t)sizeof(buf)) return -1;
    buf[128] = 0;
    buf[129] = 0;
    memset(buf + 124, 0, 2);
    memset(buf + 130, 0, 2);
    uint32_t seed = test_le32(sb + 0x270);
    uint8_t raw[4];
    raw[0] = (uint8_t)(ino & 0xFFu);
    raw[1] = (uint8_t)((ino >> 8) & 0xFFu);
    raw[2] = (uint8_t)((ino >> 16) & 0xFFu);
    raw[3] = (uint8_t)((ino >> 24) & 0xFFu);
    uint32_t crc = test_crc32c(seed, raw, 4);
    uint32_t gen = test_le32(buf + 100);
    raw[0] = (uint8_t)(gen & 0xFFu);
    raw[1] = (uint8_t)((gen >> 8) & 0xFFu);
    raw[2] = (uint8_t)((gen >> 16) & 0xFFu);
    raw[3] = (uint8_t)((gen >> 24) & 0xFFu);
    crc = test_crc32c(crc, raw, 4);
    crc = test_crc32c(crc, buf, sizeof(buf));
    buf[124] = (uint8_t)(crc & 0xFFu);
    buf[125] = (uint8_t)((crc >> 8) & 0xFFu);
    return pwrite(fd, buf, sizeof(buf), off) == (ssize_t)sizeof(buf) ? 0 : -1;
}

/* 深度 2 extent 树、顺序写合并与截断回收。 */
static void extent_tree_test(void)
{
    char path[] = "/tmp/skyext4_tree_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp tree"); fails++; return; }
    const uint32_t blocks = 4096;
    if (ftruncate(fd, (off_t)blocks * 4096u) != 0) {
        perror("ftruncate tree");
        close(fd);
        fails++;
        return;
    }
    HostDev hd = { fd };
    SkyBlkDev dev = { &hd, host_read, host_write, (uint64_t)blocks * 8u };
    CHECK(skyext4_format(dev, blocks) == 0, "tree format");
    CHECK(skyext4_mount(dev, "/tree/", 0) == 0, "tree mount");
    SkyExt4Stats base;
    CHECK(skyext4_stats("/tree", &base) == 0, "tree base stats");
    uint64_t baseline_free = base.free_blocks_count;
    SkyExt4File f;

    /* 连续写合并：300 个块只消耗 300 个数据块，不分配 extent 树节点。 */
    uint8_t *seq = (uint8_t *)malloc(300u * 4096u);
    for (size_t i = 0; i < 300u * 4096u; i++) seq[i] = (uint8_t)(i * 31u + 17u);
    CHECK(skyext4_open(&f, "/tree/seq.bin",
                       O_RDWR | O_CREAT | O_TRUNC) == 0, "tree seq create");
    size_t wcnt = 0;
    CHECK(skyext4_write(&f, seq, 300u * 4096u, &wcnt) == 0 &&
          wcnt == 300u * 4096u, "tree seq write");
    CHECK(skyext4_close(&f) == 0, "tree seq close");
    SkyExt4Stat st;
    CHECK(skyext4_stat("/tree/seq.bin", &st, 1) == 0 &&
          st.size == 300u * 4096u && st.blocks512 == 300u * 8u,
          "tree seq stat");
    SkyExt4Stats after_seq;
    CHECK(skyext4_stats("/tree", &after_seq) == 0 &&
          after_seq.free_blocks_count == baseline_free - 300u,
          "extent merge allocates exact blocks");
    CHECK(skyext4_unlink("/tree/seq.bin") == 0, "tree seq unlink");
    CHECK(skyext4_stats("/tree", &after_seq) == 0 &&
          after_seq.free_blocks_count == baseline_free,
          "tree seq free blocks returned");
    free(seq);

    /* 1361 个不连续 extent 触发叶分裂和深度 2 根扩展。 */
    CHECK(skyext4_open(&f, "/tree/deep.bin",
                       O_RDWR | O_CREAT | O_TRUNC) == 0, "tree deep create");
    for (uint64_t i = 0; i < 1361; i++) {
        uint8_t v = (uint8_t)(i * 7u + 3u);
        CHECK(skyext4_seek(&f, i * 2u * 4096u, SKY_EXT4_SEEK_SET) == 0,
              "tree deep seek");
        CHECK(skyext4_write(&f, &v, 1, &wcnt) == 0 && wcnt == 1,
              "tree deep write");
    }
    CHECK(skyext4_close(&f) == 0, "tree deep close");
    CHECK(skyext4_stat("/tree/deep.bin", &st, 1) == 0 &&
          st.size == 1360u * 2u * 4096u + 1u &&
          st.blocks512 == (1361u + 9u) * 8u, "tree deep stat");
    SkyExt4Stats after_deep;
    CHECK(skyext4_stats("/tree", &after_deep) == 0, "tree deep stats");
    uint64_t deep_used = baseline_free - after_deep.free_blocks_count;
    CHECK(deep_used == 1361u + 9u,
          "depth2 extent tree uses 8 leaves + 1 index block");

    CHECK(skyext4_open(&f, "/tree/deep.bin", O_RDONLY) == 0,
          "tree deep open read");
    const uint64_t samples[] = {0, 1, 169, 170, 339, 340, 509, 510, 679, 680,
                                849, 850, 1019, 1020, 1189, 1190, 1359,
                                1360};
    for (size_t s = 0; s < sizeof(samples) / sizeof(samples[0]); s++) {
        uint64_t i = samples[s];
        uint8_t tmp = 0;
        size_t got = 0;
        CHECK(skyext4_seek(&f, i * 2u * 4096u, SKY_EXT4_SEEK_SET) == 0,
              "tree sample seek");
        CHECK(skyext4_read(&f, &tmp, 1, &got) == 0 && got == 1 &&
              tmp == (uint8_t)(i * 7u + 3u), "tree sample data");
        tmp = 0xFF;
        CHECK(skyext4_seek(&f, (i * 2u + 1u) * 4096u, SKY_EXT4_SEEK_SET) == 0,
              "tree hole seek");
        if (i < 1360) {
            CHECK(skyext4_read(&f, &tmp, 1, &got) == 0 && got == 1 &&
                  tmp == 0, "tree hole data zero");
        } else {
            CHECK(skyext4_read(&f, &tmp, 1, &got) == 0 && got == 0,
                  "tree read beyond eof zero");
        }
    }
    CHECK(skyext4_close(&f) == 0, "tree deep read close");

    CHECK(skyext4_truncate("/tree/deep.bin", 700u * 2u * 4096u) == 0,
          "tree deep truncate half");
    CHECK(skyext4_stat("/tree/deep.bin", &st, 1) == 0 &&
          st.size == 700u * 2u * 4096u &&
          st.blocks512 == (700u + 6u) * 8u,
          "tree deep truncate stat");
    CHECK(skyext4_open(&f, "/tree/deep.bin", O_RDONLY) == 0,
          "tree deep truncate open");
    uint8_t tailv = 0;
    size_t got = 0;
    CHECK(skyext4_seek(&f, 699u * 2u * 4096u, SKY_EXT4_SEEK_SET) == 0 &&
          skyext4_read(&f, &tailv, 1, &got) == 0 && got == 1 &&
          tailv == (uint8_t)(699u * 7u + 3u), "tree truncate keeps prefix");
    CHECK(skyext4_seek(&f, 700u * 2u * 4096u, SKY_EXT4_SEEK_SET) == 0 &&
          skyext4_read(&f, &tailv, 1, &got) == 0 && got == 0,
          "tree truncate drops suffix");
    CHECK(skyext4_close(&f) == 0, "tree deep truncate close");
    CHECK(skyext4_truncate("/tree/deep.bin", 0) == 0, "tree deep truncate zero");
    CHECK(skyext4_stat("/tree/deep.bin", &st, 1) == 0 &&
          st.size == 0 && st.blocks512 == 0, "tree deep zero stat");
    CHECK(skyext4_unlink("/tree/deep.bin") == 0, "tree deep unlink");
    CHECK(skyext4_stats("/tree", &after_deep) == 0 &&
          after_deep.free_blocks_count == baseline_free,
          "depth2 extent tree frees all blocks");
    CHECK(skyext4_umount("/tree/") == 0, "tree umount");
    int erc = run_e2fsck(path);
    CHECK(erc <= 0, "e2fsck clean on depth2 extent metadata_csum image");
    close(fd);
    unlink(path);
}

/* 多块组格式化与 64 位组描述符备份。 */
static void multigroup_test(void)
{
    char path[] = "/tmp/skyext4_mg_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp mg"); fails++; return; }
    const uint32_t blocks = 33000;
    if (ftruncate(fd, (off_t)blocks * 4096u) != 0) {
        perror("ftruncate mg");
        close(fd);
        fails++;
        return;
    }
    HostDev hd = { fd };
    SkyBlkDev dev = { &hd, host_read, host_write, (uint64_t)blocks * 8u };
    CHECK(skyext4_format(dev, blocks) == 0, "multigroup format");
    CHECK(skyext4_mount(dev, "/mg/", 0) == 0, "multigroup mount");
    SkyExt4Stats st;
    CHECK(skyext4_stats("/mg", &st) == 0 &&
          st.blocks_count == blocks && st.block_group_count == 2u &&
          st.inodes_count == 1024u && st.free_inodes_count == 1014u &&
          st.desc_size == 64u && st.free_blocks_count == 31903u,
          "multigroup stats");
    SkyExt4File f;
    size_t wcnt = 0;
    uint8_t data[9000];
    for (size_t i = 0; i < sizeof(data); i++) data[i] = (uint8_t)(i * 11u + 5u);
    CHECK(skyext4_open(&f, "/mg/file.bin",
                       O_RDWR | O_CREAT | O_TRUNC) == 0, "mg create");
    CHECK(skyext4_write(&f, data, sizeof(data), &wcnt) == 0 &&
          wcnt == sizeof(data), "mg write");
    CHECK(skyext4_close(&f) == 0, "mg close");
    CHECK(skyext4_open(&f, "/mg/file.bin", O_RDONLY) == 0, "mg open read");
    uint8_t back[sizeof(data)];
    uint8_t *p = back;
    size_t left = sizeof(back);
    while (left > 0) {
        size_t r = 0;
        int rr = skyext4_read(&f, p, left, &r);
        if (rr != 0 || r == 0) break;
        p += r;
        left -= r;
    }
    CHECK(left == 0 && memcmp(back, data, sizeof(data)) == 0,
          "mg read back");
    CHECK(skyext4_close(&f) == 0, "mg close read");
    CHECK(skyext4_unlink("/mg/file.bin") == 0, "mg unlink");
    CHECK(skyext4_stats("/mg", &st) == 0 &&
          st.free_blocks_count == 31903u, "mg free blocks restored");
    CHECK((st.features_ro_compat & 0x0400u) != 0 &&
          (st.features_incompat & 0x2000u) != 0,
          "mg metadata_csum features");
    CHECK(skyext4_umount("/mg/") == 0, "mg umount");
    int erc = run_e2fsck(path);
    CHECK(erc <= 0, "e2fsck clean on multigroup metadata_csum image");
    close(fd);
    unlink(path);
}

/* metadata_csum：校验和落盘、e2fsck 交叉验证、损坏拒绝。 */
static void metadata_csum_test(void)
{
    char path[] = "/tmp/skyext4_csum_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp csum"); fails++; return; }
    const uint32_t blocks = 4096;
    if (ftruncate(fd, (off_t)blocks * 4096u) != 0) {
        perror("ftruncate csum");
        close(fd);
        unlink(path);
        fails++;
        return;
    }
    HostDev hd = { fd };
    SkyBlkDev dev = { &hd, host_read, host_write, (uint64_t)blocks * 8u };
    CHECK(skyext4_format(dev, blocks) == 0, "csum format");
    CHECK(skyext4_mount(dev, "/cs/", 0) == 0, "csum mount");
    SkyExt4Stats st;
    CHECK(skyext4_stats("/cs", &st) == 0 &&
          (st.features_ro_compat & 0x0400u) != 0 &&
          (st.features_incompat & 0x2000u) != 0,
          "metadata_csum and csum_seed enabled by default");

    /* 常规文件、子目录、软链接、硬链接、重命名都写一遍。 */
    SkyExt4File f;
    size_t wcnt = 0, got = 0;
    uint8_t payload[5000];
    for (size_t i = 0; i < sizeof(payload); i++)
        payload[i] = (uint8_t)(i * 29u + 3u);
    CHECK(skyext4_open(&f, "/cs/a.bin",
                       O_RDWR | O_CREAT | O_TRUNC) == 0, "csum create file");
    CHECK(skyext4_write(&f, payload, sizeof(payload), &wcnt) == 0 &&
          wcnt == sizeof(payload), "csum write file");
    CHECK(skyext4_close(&f) == 0, "csum close file");
    CHECK(skyext4_dir_mk("/cs/sub") == 0, "csum mkdir");
    CHECK(skyext4_open(&f, "/cs/sub/note.txt",
                       O_RDWR | O_CREAT | O_TRUNC) == 0, "csum create note");
    CHECK(skyext4_write(&f, "csum-ok", 7, &wcnt) == 0 && wcnt == 7,
          "csum write note");
    CHECK(skyext4_close(&f) == 0, "csum close note");
    CHECK(skyext4_symlink("a.bin", "/cs/link") == 0, "csum symlink");
    CHECK(skyext4_link("/cs/a.bin", "/cs/a-hard.bin") == 0, "csum link");
    CHECK(skyext4_rename("/cs/sub/note.txt", "/cs/sub/renamed.txt") == 0,
          "csum rename");
    CHECK(skyext4_unlink("/cs/a-hard.bin") == 0, "csum unlink link");
    char target[64];
    size_t tlen = 0;
    CHECK(skyext4_readlink("/cs/link", target, sizeof(target), &tlen) == 0 &&
          tlen == 5 && memcmp(target, "a.bin", 5) == 0, "csum readlink");

    /* 350 个不连续 extent，强制生成外部 extent 叶块。 */
    CHECK(skyext4_open(&f, "/cs/deep.bin",
                       O_RDWR | O_CREAT | O_TRUNC) == 0, "csum create deep");
    for (uint64_t i = 0; i < 350; i++) {
        uint8_t v = (uint8_t)(i * 13u + 9u);
        CHECK(skyext4_seek(&f, i * 2u * 4096u, SKY_EXT4_SEEK_SET) == 0,
              "csum deep seek");
        CHECK(skyext4_write(&f, &v, 1, &wcnt) == 0 && wcnt == 1,
              "csum deep write");
    }
    CHECK(skyext4_close(&f) == 0, "csum close deep");

    /* 重挂并读回，确认 inode/dir/extent 校验和自洽。 */
    CHECK(skyext4_umount("/cs/") == 0, "csum umount");
    int erc = run_e2fsck(path);
    CHECK(erc <= 0, "e2fsck clean on metadata_csum image");
    CHECK(skyext4_mount(dev, "/cs/", 0) == 0, "csum remount");
    CHECK(skyext4_open(&f, "/cs/a.bin", O_RDONLY) == 0, "csum open read");
    uint8_t back[5000];
    CHECK(skyext4_read(&f, back, sizeof(back), &got) == 0 &&
          got == sizeof(back) && memcmp(back, payload, sizeof(back)) == 0,
          "csum read back after remount");
    CHECK(skyext4_close(&f) == 0, "csum close read");
    SkyExt4Dir dir;
    CHECK(skyext4_dir_open(&dir, "/cs/sub") == 0, "csum dir open");
    int subcount = 0;
    const SkyExt4DirEntry *de;
    while ((de = skyext4_dir_next(&dir)) != nullptr) {
        if (de->name_length == 1 && de->name[0] == '.') continue;
        if (de->name_length == 2 && de->name[0] == '.' && de->name[1] == '.')
            continue;
        if (de->name_length == 11 &&
            memcmp(de->name, "renamed.txt", 11) == 0)
            subcount++;
    }
    CHECK(subcount == 1, "csum dir tail not exposed as entry");
    CHECK(skyext4_dir_close(&dir) == 0, "csum dir close");
    CHECK(skyext4_truncate("/cs/deep.bin", 200u * 2u * 4096u) == 0,
          "csum partial truncate deep extents");
    SkyExt4Stat deepst;
    CHECK(skyext4_stat("/cs/deep.bin", &deepst, 1) == 0 &&
          deepst.size == 200u * 2u * 4096u &&
          deepst.blocks512 == (200u + 2u) * 8u,
          "csum partial truncate blocks and extent metadata");
    CHECK(skyext4_umount("/cs/") == 0, "csum umount after truncate");
    CHECK(run_e2fsck(path) <= 0,
          "e2fsck clean after partial truncate metadata_csum");

    /* 低 16 位校验和 inode：模拟 e2tools 灌盘后的文件仍可读。 */
    SkyExt4Stat lowst;
    CHECK(skyext4_mount(dev, "/cs/", 0) == 0, "csum mount for low-only inode");
    CHECK(skyext4_stat("/cs/a.bin", &lowst, 1) == 0 && lowst.inode != 0,
          "stat a.bin before low-only rewrite");
    CHECK(skyext4_umount("/cs/") == 0, "csum umount before low-only rewrite");
    CHECK(make_low_only_inode(fd, lowst.inode) == 0,
          "rewrite a.bin inode to low-only checksum");
    CHECK(run_e2fsck(path) <= 0, "e2fsck accepts low-only inode checksum");
    CHECK(skyext4_mount(dev, "/cs/", 0) == 0, "csum mount low-only inode");
    CHECK(skyext4_open(&f, "/cs/a.bin", O_RDONLY) == 0,
          "open low-only inode file");
    memset(back, 0, sizeof(back));
    CHECK(skyext4_read(&f, back, sizeof(back), &got) == 0 &&
          got == sizeof(back) && memcmp(back, payload, sizeof(back)) == 0,
          "read low-only inode file");
    CHECK(skyext4_close(&f) == 0, "close low-only inode file");
    CHECK(skyext4_umount("/cs/") == 0, "csum umount after low-only inode");

    /* 超级块校验损坏 -> 挂载拒绝。 */
    poke_byte(fd, 1024 + 12, 0x01);
    CHECK(skyext4_mount(dev, "/bad_sb/", 0) != 0,
          "corrupt superblock checksum rejected");
    poke_byte(fd, 1024 + 12, 0x01);
    /* 组描述符校验损坏 -> 挂载拒绝。 */
    poke_byte(fd, 4096 + 8, 0x01);
    CHECK(skyext4_mount(dev, "/bad_gd/", 0) != 0,
          "corrupt group desc checksum rejected");
    poke_byte(fd, 4096 + 8, 0x01);
    /* 块位图校验损坏 -> 挂载拒绝。 */
    poke_byte(fd, 2 * 4096 + 100, 0x01);
    CHECK(skyext4_mount(dev, "/bad_bm/", 0) != 0,
          "corrupt block bitmap checksum rejected");
    poke_byte(fd, 2 * 4096 + 100, 0x01);
    /* 根 inode 内容损坏 -> inode 校验拒绝。 */
    poke_byte(fd, 4 * 4096 + 256 + 16, 0x01);
    CHECK(skyext4_mount(dev, "/bad_ino/", 0) != 0,
          "corrupt root inode checksum rejected");
    poke_byte(fd, 4 * 4096 + 256 + 16, 0x01);

    CHECK(skyext4_mount(dev, "/cs/", 0) == 0, "csum mount for live corruption");
    /* 目录块损坏 -> 查目录项返回错误。 */
    poke_byte(fd, 36 * 4096 + 8, 0x01);
    SkyExt4Stat statbuf;
    CHECK(skyext4_stat("/cs/a.bin", &statbuf, 1) != 0,
          "corrupt directory checksum rejected");
    poke_byte(fd, 36 * 4096 + 8, 0x01);
    /* 外部 extent 叶块损坏 -> 读取返回错误。
       跳过 37..1060 的日志区（inode 8 的 1024 块）：日志数据块里留着历史
       元数据副本，同样带 extent 头，不能把日志副本当成在用的叶块。 */
    uint8_t blk[4096];
    uint64_t leaf_blk = 0;
    for (uint64_t b = 1061; b < blocks; b++) {
        if (pread(fd, blk, sizeof(blk), (off_t)b * 4096) != (ssize_t)sizeof(blk))
            break;
        if (blk[0] == 0x0A && blk[1] == 0xF3 && blk[4] == 0x54 &&
            blk[5] == 0x01 && blk[6] == 0 && blk[7] == 0) {
            leaf_blk = b;
            break;
        }
    }
    CHECK(leaf_blk != 0, "found external extent leaf block");
    if (leaf_blk != 0) {
        poke_byte(fd, (off_t)leaf_blk * 4096 + 16, 0x01);
        CHECK(skyext4_open(&f, "/cs/deep.bin", O_RDONLY) == 0,
              "open deep for corrupt read");
        uint8_t c = 0;
        size_t r = 0;
        CHECK(skyext4_read(&f, &c, 1, &r) != 0,
              "corrupt extent leaf checksum rejected");
        CHECK(skyext4_close(&f) == 0, "close deep after corrupt read");
        poke_byte(fd, (off_t)leaf_blk * 4096 + 16, 0x01);
    }
    CHECK(skyext4_umount("/cs/") == 0, "csum umount final");
    close(fd);
    unlink(path);
}

/* 真实 mkfs.ext4 镜像联调：由 CI 生成后通过 SKYEXT4_REAL_IMAGE 传入。 */
static void real_image_test(const char *path)
{
    int fd = open(path, O_RDWR);
    if (fd < 0) { perror("open real image"); fails++; return; }
    struct stat sb;
    if (fstat(fd, &sb) != 0 || sb.st_size < 4096) {
        CHECK(false, "stat real image");
        close(fd);
        return;
    }
    HostDev hd = { fd };
    SkyBlkDev dev = { &hd, host_read, host_write, (uint64_t)sb.st_size / 512u };
    CHECK(skyext4_mount(dev, "/real/", 0) == 0, "mount real mkfs image");
    SkyExt4Stats st;
    CHECK(skyext4_stats("/real", &st) == 0 &&
          (st.features_ro_compat & 0x0400u) != 0,
          "real image has metadata_csum");
    SkyExt4Dir dir;
    CHECK(skyext4_dir_open(&dir, "/real/") == 0, "real root dir open");
    bool saw_lost = false;
    const SkyExt4DirEntry *de;
    while ((de = skyext4_dir_next(&dir)) != nullptr) {
        if (de->name_length == 10 &&
            memcmp(de->name, "lost+found", 10) == 0)
            saw_lost = true;
    }
    CHECK(saw_lost, "real root contains lost+found");
    CHECK(skyext4_dir_close(&dir) == 0, "real root dir close");
    SkyExt4File f;
    size_t wcnt = 0, got = 0;
    uint8_t data[9000];
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)(i * 17u + 1u);
    CHECK(skyext4_open(&f, "/real/sky_probe.bin",
                       O_RDWR | O_CREAT | O_TRUNC) == 0,
          "real create probe file");
    CHECK(skyext4_write(&f, data, sizeof(data), &wcnt) == 0 &&
          wcnt == sizeof(data), "real write probe file");
    CHECK(skyext4_close(&f) == 0, "real close probe file");
    CHECK(skyext4_dir_mk("/real/sky_probe_dir") == 0, "real mkdir");
    CHECK(skyext4_rename("/real/sky_probe_dir", "/real/sky_renamed") == 0,
          "real rename dir");
    CHECK(skyext4_open(&f, "/real/sky_probe.bin", O_RDONLY) == 0,
          "real open probe read");
    uint8_t back[9000];
    CHECK(skyext4_read(&f, back, sizeof(back), &got) == 0 &&
          got == sizeof(back) && memcmp(back, data, sizeof(back)) == 0,
          "real read probe back");
    CHECK(skyext4_close(&f) == 0, "real close probe read");
    CHECK(skyext4_unlink("/real/sky_probe.bin") == 0, "real unlink probe");
    CHECK(skyext4_rmdir("/real/sky_renamed") == 0, "real rmdir probe");
    CHECK(skyext4_umount("/real/") == 0, "real umount");
    close(fd);
}

/* ------------------------------------------------------------------ */
/* 日志（journal）与断电恢复                                            */
/* ------------------------------------------------------------------ */
struct CrashDev {
    int fd;
    int crash_after; /* <0 不限；否则从第 crash_after 次写起全部丢弃 */
    int writes;      /* 已发生的写次数（含被丢弃的写） */
};
static int crash_read(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
    CrashDev *d = (CrashDev *)ctx;
    size_t off = (size_t)lba * 512u, len = (size_t)count * 512u;
    ssize_t r = pread(d->fd, buf, len, (off_t)off);
    return r == (ssize_t)len ? 0 : -1;
}
static int crash_write(void *ctx, uint64_t lba, uint32_t count, const void *buf)
{
    CrashDev *d = (CrashDev *)ctx;
    if (d->crash_after >= 0 && d->writes >= d->crash_after) {
        d->writes++; /* 掉电：写不落盘，调用方仍看到“成功” */
        return 0;
    }
    d->writes++;
    size_t off = (size_t)lba * 512u, len = (size_t)count * 512u;
    ssize_t r = pwrite(d->fd, buf, len, (off_t)off);
    return r == (ssize_t)len ? 0 : -1;
}

/* 断电恢复：对 mkdir 事务的写序列逐点注入掉电，重挂载后必须满足
   要么目录不存在（事务回滚）、要么目录完整可读（事务重放），且 e2fsck 干净。 */
static void journal_recovery_test(void)
{
    char path[] = "/tmp/skyext4_journal_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp journal"); fails++; return; }
    const uint32_t blocks = 4096;
    const size_t img_bytes = (size_t)blocks * 4096u;
    if (ftruncate(fd, (off_t)img_bytes) != 0) {
        perror("ftruncate journal");
        close(fd);
        unlink(path);
        fails++;
        return;
    }
    CrashDev cd = { fd, -1, 0 };
    SkyBlkDev dev = { &cd, crash_read, crash_write, (uint64_t)blocks * 8u };
    CHECK(skyext4_format(dev, blocks) == 0, "journal format");
    CHECK(run_e2fsck(path) <= 0, "e2fsck clean on fresh journal image");
    CHECK(skyext4_mount(dev, "/jr/", 0) == 0, "journal mount");
    SkyExt4Stats st;
    CHECK(skyext4_stats("/jr", &st) == 0 && (st.features_compat & 0x0004u) != 0,
          "has_journal compat bit");
    CHECK(skyext4_dir_mk("/jr/base") == 0, "journal base mkdir");
    CHECK(skyext4_umount("/jr/") == 0, "journal base umount");
    /* 快照：/jr/base 存在且卷干净的镜像。 */
    uint8_t *snap = (uint8_t *)malloc(img_bytes);
    CHECK(snap != NULL, "journal snapshot alloc");
    if (!snap) { close(fd); unlink(path); return; }
    CHECK(pread(fd, snap, img_bytes, 0) == (ssize_t)img_bytes,
          "journal snapshot read");
    CHECK(run_e2fsck(path) <= 0, "e2fsck clean on journal base image");

    /* 不注入故障的一次完整 mkdir：统计该事务的写次数（挂载本身不计）。 */
    CHECK(pwrite(fd, snap, img_bytes, 0) == (ssize_t)img_bytes,
          "journal restore warmup");
    cd.crash_after = -1;
    cd.writes = 0;
    CHECK(skyext4_mount(dev, "/jr/", 0) == 0, "journal warmup mount");
    cd.writes = 0;
    int rc_norm = skyext4_dir_mk("/jr/warm");
    int tx_writes = cd.writes;
    CHECK(rc_norm == 0 && tx_writes > 3, "journal warmup mkdir");
    CHECK(skyext4_umount("/jr/") == 0, "journal warmup umount");
    CHECK(run_e2fsck(path) <= 0, "e2fsck clean after journaled mkdir");

    /* 掉电矩阵：mkdir 事务的写序列在第 k 次写后中断，再“重启”挂载。 */
    int absent = 0, present = 0, bad = 0;
    for (int k = 0; k <= tx_writes; k++) {
        if (pwrite(fd, snap, img_bytes, 0) != (ssize_t)img_bytes) { bad++; continue; }
        cd.crash_after = -1;
        cd.writes = 0;
        if (skyext4_mount(dev, "/jr/", 0) != 0) { bad++; continue; }
        cd.writes = 0;
        cd.crash_after = k;
        (void)skyext4_dir_mk("/jr/crash");
        /* 掉电：之后的写全部丢弃；恢复供电后换一个挂载上下文（模拟重启）。 */
        cd.crash_after = -1;
        if (skyext4_mount(dev, "/jr2/", 0) != 0) { bad++; (void)skyext4_umount("/jr/"); continue; }
        SkyExt4Stat dst;
        int exists = (skyext4_stat("/jr2/crash", &dst, 1) == 0);
        if (exists) {
            present++;
            SkyExt4Dir d2;
            int de_count = 0;
            if (skyext4_dir_open(&d2, "/jr2/crash") != 0) {
                bad++;
            } else {
                const SkyExt4DirEntry *e;
                while ((e = skyext4_dir_next(&d2)) != nullptr) {
                    if (e->name_length == 1 && e->name[0] == '.') continue;
                    if (e->name_length == 2 && e->name[0] == '.' && e->name[1] == '.')
                        continue;
                    de_count++;
                }
                skyext4_dir_close(&d2);
            }
            if (de_count != 0) bad++;
        } else {
            absent++;
        }
        if (skyext4_umount("/jr2/") != 0) bad++;
        /* 此时卷应当是干净的：先查 e2fsck，再丢掉崩溃会话的陈旧挂载上下文。 */
        if (run_e2fsck(path) > 0) bad++;
        if (skyext4_umount("/jr/") != 0) bad++;
    }
    CHECK(bad == 0, "power-loss matrix: every crash point recovers cleanly");
    CHECK(absent > 0 && present > 0,
          "power-loss matrix covers rollback and replay");
    free(snap);
    close(fd);
    unlink(path);
}

int main(void)
{
    char path[] = "/tmp/skyext4_test_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp"); return 2; }
    const uint32_t blocks = 4096;
    if (ftruncate(fd, (off_t)blocks * 4096u) != 0) { perror("ftruncate"); return 2; }
    HostDev hd = { fd };
    SkyBlkDev dev = { &hd, host_read, host_write, (uint64_t)blocks * 8u };

    CHECK(skyext4_format(dev, blocks) == 0, "format");
    CHECK(skyext4_mount(dev, "/mp/", 0) == 0, "mount");
    SkyExt4Stats st;
    CHECK(skyext4_stats("/mp/", &st) == 0, "stats");
    CHECK(st.block_size == 4096u, "block size 4096");
    CHECK(st.blocks_count == blocks, "blocks count");
    CHECK((st.features_ro_compat & 0x0400u) != 0 &&
          (st.features_incompat & 0x2000u) != 0,
          "main image metadata_csum enabled");
    CHECK(skyext4_stats("/mp", &st) == 0, "stats without slash");

    CHECK(skyext4_dir_mk("/mp/system/apps") == 0, "mkdir recursive");
    CHECK(skyext4_dir_mk("/mp/system/apps") == 0, "mkdir idempotent");
    CHECK(skyext4_dir_mk("/mp/system") == 0, "mkdir existing");

    SkyExt4Dir dir;
    CHECK(skyext4_dir_open(&dir, "/mp/system") == 0, "dir open system");
    bool saw_apps = false;
    const SkyExt4DirEntry *de;
    while ((de = skyext4_dir_next(&dir)) != nullptr) {
        if (de->name_length == 4 && memcmp(de->name, "apps", 4) == 0 &&
            de->inode_type == SKY_EXT4_DE_DIR)
            saw_apps = true;
    }
    skyext4_dir_close(&dir);
    CHECK(saw_apps, "readdir finds apps");

    SkyExt4File f;
    int flags = O_WRONLY | O_CREAT | O_TRUNC;
    CHECK(skyext4_open(&f, "/mp/system/apps/hello.txt", flags) == 0, "create hello");
    uint8_t *big = (uint8_t *)malloc(70000);
    for (size_t i = 0; i < 70000; i++) big[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
    size_t wcnt = 0;
    CHECK(skyext4_write(&f, big, 70000, &wcnt) == 0 && wcnt == 70000, "write 70000");
    CHECK(skyext4_fsize(&f) == 70000, "fsize after write");
    CHECK(skyext4_close(&f) == 0, "close after write");
    CHECK(skyext4_open(&f, "/mp/system/apps/hello.txt", O_RDONLY) == 0, "reopen read");
    CHECK(skyext4_fsize(&f) == 70000, "size persisted");
    uint8_t *rb = (uint8_t *)calloc(1, 70000);
    size_t total = 0;
    while (total < 70000) {
        size_t got = 0;
        int r = skyext4_read(&f, rb + total, 70000 - total, &got);
        if (r != 0 || got == 0) break;
        total += got;
    }
    CHECK(total == 70000 && memcmp(rb, big, 70000) == 0, "read back 70000");
    CHECK(skyext4_seek(&f, 100, SKY_EXT4_SEEK_SET) == 0, "seek set");
    uint8_t tmp[64];
    size_t got = 0;
    CHECK(skyext4_read(&f, tmp, 64, &got) == 0 && got == 64, "read at 100");
    CHECK(memcmp(tmp, big + 100, 64) == 0, "data at 100");
    CHECK(skyext4_seek(&f, 0, SKY_EXT4_SEEK_END) == 0, "seek end");
    CHECK(skyext4_close(&f) == 0, "close read");

    /* 追加模式：O_APPEND 必须从文件尾写入。 */
    CHECK(skyext4_open(&f, "/mp/system/apps/hello.txt",
                       O_WRONLY | O_APPEND) == 0, "open append");
    const char *tail = "TAIL-DATA-1234567890";
    CHECK(skyext4_write(&f, tail, strlen(tail), &wcnt) == 0 &&
          wcnt == strlen(tail), "append");
    CHECK(skyext4_close(&f) == 0, "close append");
    CHECK(skyext4_open(&f, "/mp/system/apps/hello.txt", O_RDONLY) == 0, "reopen tail");
    CHECK(skyext4_fsize(&f) == 70000 + strlen(tail), "append size");
    CHECK(skyext4_close(&f) == 0, "close tail");

    /* 截断重写。 */
    CHECK(skyext4_open(&f, "/mp/system/apps/hello.txt",
                       O_WRONLY | O_CREAT | O_TRUNC) == 0, "open trunc");
    CHECK(skyext4_fsize(&f) == 0, "trunc size 0");
    const char *small = "short-file";
    CHECK(skyext4_write(&f, small, strlen(small), &wcnt) == 0 &&
          wcnt == strlen(small), "write short");
    CHECK(skyext4_close(&f) == 0, "close short");
    CHECK(skyext4_open(&f, "/mp/system/apps/hello.txt", O_RDONLY) == 0, "reopen short");
    char sbuf[64];
    memset(sbuf, 0, sizeof(sbuf));
    CHECK(skyext4_read(&f, sbuf, sizeof(sbuf), &got) == 0 &&
          got == strlen(small) && memcmp(sbuf, small, strlen(small)) == 0,
          "short content");
    CHECK(skyext4_read(&f, sbuf, sizeof(sbuf), &got) == 0 && got == 0,
          "eof read is zero");
    CHECK(skyext4_close(&f) == 0, "close short");

    /* 大量目录项：迫使目录追加第二个数据块。 */
    CHECK(skyext4_dir_mk("/mp/many") == 0, "mkdir many");
    for (int i = 0; i < 180; i++) {
        char name[64];
        snprintf(name, sizeof(name), "/mp/many/entry_long_name_%04d.txt", i);
        CHECK(skyext4_open(&f, name, O_WRONLY | O_CREAT | O_TRUNC) == 0,
              "create many");
        if (i % 7 == 0) {
            char v[8];
            snprintf(v, sizeof(v), "v%d", i);
            CHECK(skyext4_write(&f, v, strlen(v), &wcnt) == 0, "write many");
        }
        CHECK(skyext4_close(&f) == 0, "close many");
    }
    CHECK(skyext4_dir_open(&dir, "/mp/many") == 0, "dir open many");
    int count = 0;
    bool last_seen = false;
    while ((de = skyext4_dir_next(&dir)) != nullptr) {
        if (de->inode == 0 || de->name_length == 0) continue;
        if (de->name_length == 1 && de->name[0] == '.') continue;
        if (de->name_length == 2 && de->name[0] == '.' && de->name[1] == '.')
            continue;
        count++;
        if (strstr((const char *)de->name, "0164.txt") != nullptr)
            last_seen = true;
    }
    skyext4_dir_close(&dir);
    CHECK(count == 180, "many entry count 180");
    CHECK(last_seen, "many last entry visible");

    /* 现代特性：64 位组描述符、元数据、软硬链接、重命名、截断与稀疏写。 */
    skyext4_set_clock(test_clock);
    g_clock_val = 1700000000ULL;
    SkyExt4Stats mst;
    CHECK(skyext4_stats("/mp", &mst) == 0, "modern stats");
    CHECK(mst.desc_size == 64u, "modern desc_size 64");
    CHECK((mst.features_incompat & 0x00C2u) == 0x00C2u,
          "modern incompat filetype/extents/64bit");
    CHECK((mst.features_ro_compat & 0x006Bu) == 0x006Bu,
          "modern ro_compat flags");
    CHECK(mst.read_only == 0, "modern rw flag");

    CHECK(skyext4_open(&f, "/mp/modern.txt",
                       O_RDWR | O_CREAT | O_TRUNC) == 0, "create modern");
    CHECK(skyext4_write(&f, "modern", 6, &wcnt) == 0 && wcnt == 6,
          "write modern");
    CHECK(skyext4_close(&f) == 0, "close modern");
    SkyExt4Stat s1;
    CHECK(skyext4_stat("/mp/modern.txt", &s1, 1) == 0, "stat modern");
    CHECK(s1.file_type == SKY_EXT4_DE_REG_FILE && s1.links == 1 &&
          s1.size == 6 && s1.mtime == g_clock_val &&
          s1.crtime == g_clock_val && s1.uid == 0 && s1.gid == 0,
          "stat modern fields");
    CHECK(skyext4_chmod("/mp/modern.txt", 0600) == 0, "chmod modern");
    CHECK(skyext4_chown("/mp/modern.txt", 1000, 1001) == 0, "chown modern");
    CHECK(skyext4_utimens("/mp/modern.txt", 0x123456789ULL,
                          0x23456789AULL) == 0, "utimens modern");
    CHECK(skyext4_stat("/mp/modern.txt", &s1, 1) == 0 &&
          (s1.mode & 07777) == 0600 && s1.uid == 1000 && s1.gid == 1001 &&
          s1.atime == 0x123456789ULL && s1.mtime == 0x23456789AULL,
          "stat metadata after chmod/chown/utimens");
    g_clock_val = 1700000100ULL;
    CHECK(skyext4_utimens("/mp/modern.txt", SKY_EXT4_TIME_NOW,
                          SKY_EXT4_TIME_NOW) == 0, "utimens now sentinel");
    CHECK(skyext4_stat("/mp/modern.txt", &s1, 1) == 0 &&
          s1.atime == 1700000100ULL && s1.mtime == 1700000100ULL &&
          s1.ctime == 1700000100ULL, "utimens now values");

    /* ---- 属主/权限元数据贯通：core 层持久化语义（宿主测试不链接 perm.cpp） ---- */
    {
        /* chmod 保留文件类型位，只改 07777。 */
        SkyExt4File fa;
        CHECK(skyext4_open(&fa, "/mp/perm_meta.txt",
                            O_RDWR | O_CREAT | O_TRUNC) == 0, "create perm_meta");
        CHECK(skyext4_close(&fa) == 0, "close perm_meta");
        CHECK(skyext4_chmod("/mp/perm_meta.txt", 0600) == 0, "chmod 0600 perm");
        SkyExt4Stat ma;
        CHECK(skyext4_stat("/mp/perm_meta.txt", &ma, 1) == 0, "stat perm_meta");
        CHECK((ma.mode & 0xF000u) == 0x8000u, "chmod keeps regular type");
        CHECK((ma.mode & 07777u) == 0600u, "chmod low bits 0600");

        /* chown 透传 SKY_INVALID_ID：对应 uid/gid 保持不变。 */
        CHECK(skyext4_chown("/mp/perm_meta.txt", 1000, 1001) == 0,
              "chown before passthrough");
        CHECK(skyext4_chown("/mp/perm_meta.txt", 0xFFFFFFFFu, 0xFFFFFFFFu) == 0,
              "chown passthrough invalid id");
        CHECK(skyext4_stat("/mp/perm_meta.txt", &ma, 1) == 0 &&
              ma.uid == 1000 && ma.gid == 1001,
              "chown invalid id keeps uid/gid");

        /* chown 成功后清除 suid/sgid 位并落盘。 */
        CHECK(skyext4_chmod("/mp/perm_meta.txt", 04755) == 0, "chmod suid 4755");
        CHECK(skyext4_chown("/mp/perm_meta.txt", 2000, 2001) == 0,
              "chown clears special");
        CHECK(skyext4_stat("/mp/perm_meta.txt", &ma, 1) == 0 &&
              ma.uid == 2000 && ma.gid == 2001 &&
              (ma.mode & (04000u | 02000u)) == 0, "chown drops suid/sgid");

        /* setgid 目录：新建文件继承目录属组；子目录继承属组与 setgid 位。 */
        CHECK(skyext4_dir_mk("/mp/perm_dir") == 0, "mkdir perm_dir");
        CHECK(skyext4_chown("/mp/perm_dir", 0, 3000) == 0, "perm_dir chown gid 3000");
        CHECK(skyext4_chmod("/mp/perm_dir", 02755) == 0, "perm_dir setgid 2755");
        SkyExt4File fc;
        CHECK(skyext4_open(&fc, "/mp/perm_dir/child.txt",
                           O_RDWR | O_CREAT | O_TRUNC) == 0,
              "create child in setgid dir");
        CHECK(skyext4_close(&fc) == 0, "close child");
        SkyExt4Stat mc;
        CHECK(skyext4_stat("/mp/perm_dir/child.txt", &mc, 1) == 0 &&
              mc.gid == 3000 && (mc.mode & 02000u) == 0,
              "child inherits setgid dir gid, no sgid bit");
        CHECK(skyext4_dir_mk("/mp/perm_dir/grand") == 0,
              "mkdir grand in setgid");
        SkyExt4Stat mg;
        CHECK(skyext4_stat("/mp/perm_dir/grand", &mg, 1) == 0 &&
              mg.gid == 3000 && (mg.mode & 02000u) != 0,
              "grandchild inherits gid and sgid bit");

        /* sticky 位持久化：01000 落盘可读回。 */
        CHECK(skyext4_chmod("/mp/perm_dir", 01755) == 0, "perm_dir sticky 1755");
        CHECK(skyext4_stat("/mp/perm_dir", &mg, 1) == 0 &&
              (mg.mode & 01000u) != 0, "sticky bit persisted");

        /* stat 字段完整性：inode/size/blocks512/nlink/mtime 可读回。 */
        CHECK(mc.inode != 0 && mc.size == 0 && mc.blocks512 == 0 &&
              mc.links == 1 && mc.mtime == g_clock_val,
              "stat fields complete");
    }


    CHECK(skyext4_link("/mp/modern.txt", "/mp/modern_hard.txt") == 0,
          "hard link create");
    CHECK(skyext4_link("/mp/modern.txt", "/mp/modern_hard.txt") ==
              SK_E_EXIST, "hard link existing fails");
    SkyExt4Stat sh;
    CHECK(skyext4_stat("/mp/modern_hard.txt", &sh, 1) == 0 &&
          sh.inode == s1.inode && sh.links == 2, "hard link stat");
    CHECK(skyext4_unlink("/mp/modern.txt") == 0, "unlink one hard link");
    CHECK(skyext4_stat("/mp/modern_hard.txt", &sh, 1) == 0 &&
          sh.links == 1, "hard link links after unlink");
    CHECK(skyext4_open(&f, "/mp/modern_hard.txt", O_RDONLY) == 0,
          "open remaining hard link");
    char mbuf[16];
    memset(mbuf, 0, sizeof(mbuf));
    CHECK(skyext4_read(&f, mbuf, sizeof(mbuf), &got) == 0 && got == 6 &&
          memcmp(mbuf, "modern", 6) == 0, "hard link content");
    CHECK(skyext4_close(&f) == 0, "close hard link");
    CHECK(skyext4_unlink("/mp/modern_hard.txt") == 0, "unlink last hard link");
    CHECK(skyext4_stat("/mp/modern_hard.txt", &sh, 1) == SK_E_NOENT,
          "hard link gone");

    CHECK(skyext4_dir_mk("/mp/links") == 0, "mkdir links");
    CHECK(skyext4_symlink("/mp/system/apps/hello.txt", "/mp/links/fast") == 0,
          "symlink fast create");
    char lbuf[256];
    size_t llen = 0;
    CHECK(skyext4_readlink("/mp/links/fast", lbuf, sizeof(lbuf), &llen) == 0 &&
          llen == strlen("/mp/system/apps/hello.txt") &&
          memcmp(lbuf, "/mp/system/apps/hello.txt", llen) == 0,
          "readlink fast");
    SkyExt4Stat sl, slf;
    CHECK(skyext4_stat("/mp/links/fast", &slf, 0) == 0 &&
          slf.file_type == SKY_EXT4_DE_SYMLINK &&
          (slf.mode & 0170000) == 0120000, "lstat fast symlink");
    CHECK(skyext4_stat("/mp/links/fast", &sl, 1) == 0 &&
          sl.file_type == SKY_EXT4_DE_REG_FILE && sl.size == strlen(small),
          "stat follows fast symlink");
    CHECK(skyext4_open(&f, "/mp/links/fast", O_RDONLY) == 0,
          "open through symlink");
    memset(sbuf, 0, sizeof(sbuf));
    CHECK(skyext4_read(&f, sbuf, sizeof(sbuf), &got) == 0 &&
          got == strlen(small) && memcmp(sbuf, small, strlen(small)) == 0,
          "read through symlink");
    CHECK(skyext4_close(&f) == 0, "close through symlink");

    CHECK(skyext4_symlink("/mp/absent-target", "/mp/links/broken") == 0,
          "symlink broken create");
    CHECK(skyext4_stat("/mp/links/broken", &sl, 1) == SK_E_NOENT,
          "stat broken symlink fails");
    CHECK(skyext4_stat("/mp/links/broken", &sl, 0) == 0 &&
          sl.file_type == SKY_EXT4_DE_SYMLINK, "lstat broken symlink");
    CHECK(skyext4_symlink("/mp/links/loop_b", "/mp/links/loop_a") == 0 &&
          skyext4_symlink("/mp/links/loop_a", "/mp/links/loop_b") == 0,
          "symlink loop create");
    CHECK(skyext4_stat("/mp/links/loop_a", &sl, 1) == SK_E_LOOP,
          "symlink loop detected");

    char longname[96];
    memset(longname, 't', 70);
    longname[0] = 'l';
    memcpy(longname + 70, ".txt", 4);
    longname[74] = '\0';
    char longpath[160];
    snprintf(longpath, sizeof(longpath), "/mp/links/%s", longname);
    CHECK(skyext4_open(&f, longpath,
                       O_WRONLY | O_CREAT | O_TRUNC) == 0,
          "create long target");
    CHECK(skyext4_write(&f, "slow", 4, &wcnt) == 0, "write long target");
    CHECK(skyext4_close(&f) == 0, "close long target");
    CHECK(skyext4_symlink(longpath, "/mp/links/slow") == 0,
          "symlink slow create");
    CHECK(skyext4_readlink("/mp/links/slow", lbuf, sizeof(lbuf), &llen) == 0 &&
          llen == strlen(longpath) && memcmp(lbuf, longpath, llen) == 0,
          "readlink slow");
    CHECK(skyext4_stat("/mp/links/slow", &sl, 1) == 0 && sl.size == 4,
          "stat follows slow symlink");
    CHECK(skyext4_open(&f, "/mp/links/slow", O_RDONLY) == 0,
          "open slow symlink");
    memset(mbuf, 0, sizeof(mbuf));
    CHECK(skyext4_read(&f, mbuf, sizeof(mbuf), &got) == 0 && got == 4 &&
          memcmp(mbuf, "slow", 4) == 0, "read slow symlink");
    CHECK(skyext4_close(&f) == 0, "close slow symlink");
    CHECK(skyext4_unlink("/mp/links/fast") == 0 &&
          skyext4_unlink("/mp/links/broken") == 0 &&
          skyext4_unlink("/mp/links/loop_a") == 0 &&
          skyext4_unlink("/mp/links/loop_b") == 0 &&
          skyext4_unlink("/mp/links/slow") == 0 &&
          skyext4_unlink(longpath) == 0, "cleanup symlinks");
    CHECK(skyext4_rmdir("/mp/links") == 0, "rmdir links");

    CHECK(skyext4_dir_mk("/mp/ren_a") == 0 &&
          skyext4_dir_mk("/mp/ren_b") == 0 &&
          skyext4_dir_mk("/mp/ren_a/sub") == 0, "mkdir rename dirs");
    CHECK(skyext4_open(&f, "/mp/ren_a/f.txt",
                       O_WRONLY | O_CREAT | O_TRUNC) == 0,
          "create rename file");
    CHECK(skyext4_write(&f, "REN", 3, &wcnt) == 0, "write rename file");
    CHECK(skyext4_close(&f) == 0, "close rename file");
    CHECK(skyext4_rename("/mp/ren_a/f.txt", "/mp/ren_b/g.txt") == 0,
          "rename file across dir");
    CHECK(skyext4_stat("/mp/ren_a/f.txt", &s1, 1) == SK_E_NOENT,
          "rename old gone");
    CHECK(skyext4_stat("/mp/ren_b/g.txt", &s1, 1) == 0 && s1.size == 3,
          "rename new present");
    CHECK(skyext4_open(&f, "/mp/ren_b/other.txt",
                       O_WRONLY | O_CREAT | O_TRUNC) == 0,
          "create replace target");
    CHECK(skyext4_write(&f, "OLD", 3, &wcnt) == 0, "write replace target");
    CHECK(skyext4_close(&f) == 0, "close replace target");
    uint32_t moved_ino = s1.inode;
    CHECK(skyext4_rename("/mp/ren_b/g.txt", "/mp/ren_b/other.txt") == 0,
          "rename replace file");
    CHECK(skyext4_stat("/mp/ren_b/other.txt", &s1, 1) == 0 &&
          s1.inode == moved_ino && s1.size == 3 && s1.links == 1,
          "rename replace stat");
    CHECK(skyext4_rename("/mp/ren_b/other.txt", "/mp/ren_b/other.txt") == 0,
          "rename same path noop");
    CHECK(skyext4_rename("/mp/ren_a/sub", "/mp/ren_b/sub2") == 0,
          "rename dir across dir");
    CHECK(skyext4_dir_open(&dir, "/mp/ren_b/sub2") == 0, "open moved dir");
    bool saw_dot = false, saw_dotdot = false;
    while ((de = skyext4_dir_next(&dir)) != nullptr) {
        if (de->name_length == 1 && de->name[0] == '.') saw_dot = true;
        if (de->name_length == 2 && de->name[0] == '.' &&
            de->name[1] == '.') saw_dotdot = true;
    }
    CHECK(saw_dot && saw_dotdot, "moved dir has . and ..");
    skyext4_dir_close(&dir);
    CHECK(skyext4_open(&f, "/mp/ren_b/sub2/x.txt",
                       O_WRONLY | O_CREAT | O_TRUNC) == 0,
          "create file in moved dir");
    CHECK(skyext4_write(&f, "MOVE", 4, &wcnt) == 0, "write moved file");
    CHECK(skyext4_close(&f) == 0, "close moved file");
    CHECK(skyext4_stat("/mp/ren_a/sub/x.txt", &s1, 1) == SK_E_NOENT,
          "old dir path gone");
    CHECK(skyext4_dir_mk("/mp/ren_b/sub2/inner") == 0, "mkdir cycle inner");
    CHECK(skyext4_rename("/mp/ren_b/sub2", "/mp/ren_b/sub2/inner/sub3") ==
              SK_E_INVAL, "rename dir into own subtree rejected");
    CHECK(skyext4_rmdir("/mp/ren_b") == SK_E_NOTEMPTY,
          "rmdir nonempty rejected");
    CHECK(skyext4_rmdir("/mp/ren_b/sub2") == SK_E_NOTEMPTY,
          "rmdir nonempty dir rejected");
    CHECK(skyext4_unlink("/mp/ren_b/other.txt") == 0 &&
          skyext4_unlink("/mp/ren_b/sub2/x.txt") == 0 &&
          skyext4_rmdir("/mp/ren_b/sub2/inner") == 0 &&
          skyext4_rmdir("/mp/ren_b/sub2") == 0 &&
          skyext4_rmdir("/mp/ren_b") == 0 &&
          skyext4_rmdir("/mp/ren_a") == 0, "cleanup rename dirs");

    CHECK(skyext4_open(&f, "/mp/trunc.bin",
                       O_RDWR | O_CREAT | O_TRUNC) == 0, "create trunc");
    uint8_t tbuf[3 * 4096 + 100];
    for (size_t i = 0; i < sizeof(tbuf); i++)
        tbuf[i] = (uint8_t)(i * 13u + 7u);
    CHECK(skyext4_write(&f, tbuf, sizeof(tbuf), &wcnt) == 0 &&
          wcnt == sizeof(tbuf), "write trunc initial");
    CHECK(skyext4_close(&f) == 0, "close trunc initial");
    CHECK(skyext4_stat("/mp/trunc.bin", &s1, 1) == 0 &&
          s1.size == sizeof(tbuf) && s1.blocks512 == 4u * 8u,
          "trunc initial stat");
    CHECK(skyext4_truncate("/mp/trunc.bin", 2 * 4096 + 2048) == 0,
          "truncate shrink");
    CHECK(skyext4_stat("/mp/trunc.bin", &s1, 1) == 0 &&
          s1.size == 2 * 4096 + 2048 && s1.blocks512 == 3u * 8u,
          "truncate shrink stat");
    CHECK(skyext4_truncate("/mp/trunc.bin", 5 * 4096) == 0,
          "truncate grow sparse");
    CHECK(skyext4_stat("/mp/trunc.bin", &s1, 1) == 0 &&
          s1.size == 5 * 4096 && s1.blocks512 == 3u * 8u,
          "truncate grow stat");
    CHECK(skyext4_open(&f, "/mp/trunc.bin", O_RDWR) == 0,
          "open trunc sparse");
    uint8_t hole[32];
    CHECK(skyext4_seek(&f, 3 * 4096, SKY_EXT4_SEEK_SET) == 0,
          "seek into hole");
    memset(hole, 0xFF, sizeof(hole));
    CHECK(skyext4_read(&f, hole, sizeof(hole), &got) == 0 &&
          got == sizeof(hole), "read sparse hole");
    bool hole_zero = true;
    for (size_t i = 0; i < sizeof(hole); i++)
        if (hole[i] != 0) hole_zero = false;
    CHECK(hole_zero, "sparse hole reads zero");
    CHECK(skyext4_seek(&f, 3 * 4096 + 10, SKY_EXT4_SEEK_SET) == 0,
          "seek write hole");
    CHECK(skyext4_write(&f, "HOLE", 4, &wcnt) == 0 && wcnt == 4,
          "write into sparse hole");
    CHECK(skyext4_close(&f) == 0, "close trunc sparse");
    CHECK(skyext4_stat("/mp/trunc.bin", &s1, 1) == 0 &&
          s1.size == 5 * 4096 && s1.blocks512 == 4u * 8u,
          "sparse write stat");
    CHECK(skyext4_open(&f, "/mp/trunc.bin", O_RDONLY) == 0,
          "open trunc verify");
    uint8_t verify_block[20];
    CHECK(skyext4_seek(&f, 3 * 4096, SKY_EXT4_SEEK_SET) == 0,
          "seek verify hole");
    CHECK(skyext4_read(&f, verify_block, sizeof(verify_block), &got) == 0 &&
          got == sizeof(verify_block), "read verify hole");
    bool hole_prefix = true;
    for (int i = 0; i < 10; i++)
        if (verify_block[i] != 0) hole_prefix = false;
    CHECK(hole_prefix && memcmp(verify_block + 10, "HOLE", 4) == 0,
          "hole write content");
    CHECK(skyext4_close(&f) == 0, "close trunc verify");
    CHECK(skyext4_unlink("/mp/trunc.bin") == 0, "unlink trunc");

    /* 截断到半块再增长：原块尾部必须清零。 */
    CHECK(skyext4_open(&f, "/mp/zero_tail.bin",
                       O_RDWR | O_CREAT | O_TRUNC) == 0,
          "create zero tail");
    uint8_t ablk[4096];
    memset(ablk, 'A', sizeof(ablk));
    CHECK(skyext4_write(&f, ablk, sizeof(ablk), &wcnt) == 0,
          "write zero tail");
    CHECK(skyext4_close(&f) == 0, "close zero tail");
    CHECK(skyext4_truncate("/mp/zero_tail.bin", 1000) == 0 &&
          skyext4_truncate("/mp/zero_tail.bin", 4096) == 0,
          "truncate half then regrow");
    CHECK(skyext4_open(&f, "/mp/zero_tail.bin", O_RDONLY) == 0,
          "open zero tail");
    uint8_t rblk[4096];
    CHECK(skyext4_read(&f, rblk, sizeof(rblk), &got) == 0 && got == 4096,
          "read zero tail");
    bool tail_zero = true;
    for (int i = 0; i < 1000; i++)
        if (rblk[i] != 'A') tail_zero = false;
    for (int i = 1000; i < 4096; i++)
        if (rblk[i] != 0) tail_zero = false;
    CHECK(tail_zero, "truncate zeroed block tail");
    CHECK(skyext4_close(&f) == 0, "close zero tail");
    CHECK(skyext4_unlink("/mp/zero_tail.bin") == 0, "unlink zero tail");
    skyext4_set_clock(nullptr);

    /* 卸载后重挂，验证数据落盘且统计一致。 */
    uint64_t free_before = 0;
    SkyExt4Stats st2;
    CHECK(skyext4_stats("/mp/", &st2) == 0, "stats before umount");
    free_before = st2.free_blocks_count;
    CHECK(skyext4_umount("/mp/") == 0, "umount");
    CHECK(skyext4_mount(dev, "/mp/", 0) == 0, "remount");
    CHECK(skyext4_open(&f, "/mp/system/apps/hello.txt", O_RDONLY) == 0,
          "remount open");
    CHECK(skyext4_fsize(&f) == strlen(small), "remount size");
    CHECK(skyext4_close(&f) == 0, "remount close");
    CHECK(skyext4_dir_open(&dir, "/mp/many") == 0, "remount dir");
    count = 0;
    while ((de = skyext4_dir_next(&dir)) != nullptr) {
        if (de->name_length == 1 && de->name[0] == '.') continue;
        if (de->name_length == 2 && de->name[0] == '.' && de->name[1] == '.')
            continue;
        count++;
    }
    skyext4_dir_close(&dir);
    CHECK(count == 180, "remount many count");
    SkyExt4Stats st3;
    CHECK(skyext4_stats("/mp/", &st3) == 0 && st3.free_blocks_count == free_before,
          "free block count stable after remount");
    CHECK(skyext4_umount("/mp/") == 0, "umount final");
    int erc = run_e2fsck(path);
    CHECK(erc <= 0, "e2fsck clean on full metadata_csum workload");
    extent_tree_test();
    multigroup_test();
    metadata_csum_test();
    journal_recovery_test();
    const char *real_img = getenv("SKYEXT4_REAL_IMAGE");
    if (real_img && real_img[0]) real_image_test(real_img);

    free(big);
    free(rb);
    close(fd);
    unlink(path);
    if (fails == 0)
        printf("SKYEXT4 HOST TEST PASS\n");
    else
        printf("SKYEXT4 HOST TEST FAIL: %d\n", fails);
    return fails == 0 ? 0 : 1;
}