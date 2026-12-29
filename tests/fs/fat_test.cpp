// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* SkyFAT 宿主测试：覆盖 FAT12/16/32 格式化、挂载、读写、追加、截断、
 * 目录创建、大量目录项与重挂载。 */
#define SKYFS_HOST_TEST 1
#include <fs/skyfat_core.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct HostDev { int fd; };
static int hread(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
    HostDev *d = (HostDev *)ctx;
    ssize_t r = pread(d->fd, buf, (size_t)count * 512u,
                      (off_t)(lba * 512u));
    return r == (ssize_t)((size_t)count * 512u) ? 0 : -1;
}
static int hwrite(void *ctx, uint64_t lba, uint32_t count, const void *buf)
{
    HostDev *d = (HostDev *)ctx;
    ssize_t r = pwrite(d->fd, buf, (size_t)count * 512u,
                       (off_t)(lba * 512u));
    return r == (ssize_t)((size_t)count * 512u) ? 0 : -1;
}

static int fails = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL[%d]: %s (line %d)\n", bits, msg, __LINE__); fails++; } \
} while (0)

static int test_bits(int bits, uint32_t sectors)
{
    char path[] = "/tmp/skyfat_test_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp"); return 1; }
    unlink(path);
    if (ftruncate(fd, (off_t)sectors * 512u) != 0) { perror("ftruncate"); return 1; }
    HostDev hd = { fd };
    SkyBlkDev dev = { &hd, hread, hwrite, (uint64_t)sectors };
    CHECK(skyfat_format(dev, bits, sectors) == 0, "format");
    CHECK(skyfat_mount(dev, "/fat/", 0) == 0, "mount");
    CHECK(skyfat_dir_mk("/fat/system/apps") == 0, "mkdir recursive");
    CHECK(skyfat_dir_mk("/fat/system/apps") == 0, "mkdir idempotent");

    SkyFatDir dir;
    CHECK(skyfat_dir_open(&dir, "/fat/system") == 0, "dir open system");
    bool saw_apps = false;
    const SkyFatDirEntry *de;
    while ((de = skyfat_dir_next(&dir)) != nullptr) {
        if (de->attr & SKY_FAT_ATTR_DIRECTORY &&
            (strcasecmp(de->name, "apps") == 0 ||
             strcasecmp(de->short_name, "apps") == 0))
            saw_apps = true;
    }
    skyfat_dir_close(&dir);
    CHECK(saw_apps, "readdir finds apps");

    SkyFatFile f;
    CHECK(skyfat_open(&f, "/fat/system/apps/hello.txt",
                      O_WRONLY | O_CREAT | O_TRUNC) == 0, "create hello");
    uint8_t big[5000];
    for (size_t i = 0; i < sizeof(big); i++)
        big[i] = (uint8_t)((i * 29u + 7u) & 0xFFu);
    size_t wcnt = 0;
    CHECK(skyfat_write(&f, big, sizeof(big), &wcnt) == 0 &&
          wcnt == sizeof(big), "write 5000");
    CHECK(skyfat_fsize(&f) == sizeof(big), "fsize 5000");
    CHECK(skyfat_close(&f) == 0, "close write");

    CHECK(skyfat_open(&f, "/fat/system/apps/HELLO.TXT", O_RDONLY) == 0,
          "reopen case-insensitive");
    CHECK(skyfat_fsize(&f) == sizeof(big), "size persisted");
    uint8_t rb[5000];
    memset(rb, 0, sizeof(rb));
    size_t total = 0;
    while (total < sizeof(rb)) {
        size_t got = 0;
        int r = skyfat_read(&f, rb + total, sizeof(rb) - total, &got);
        if (r != 0 || got == 0) break;
        total += got;
    }
    CHECK(total == sizeof(big) && memcmp(rb, big, sizeof(big)) == 0,
          "read back 5000");
    CHECK(skyfat_seek(&f, 100, SKY_FAT_SEEK_SET) == 0, "seek");
    uint8_t tmp[64];
    size_t got = 0;
    CHECK(skyfat_read(&f, tmp, 64, &got) == 0 && got == 64, "read at 100");
    CHECK(memcmp(tmp, big + 100, 64) == 0, "data at 100");
    CHECK(skyfat_seek(&f, 0, SKY_FAT_SEEK_END) == 0, "seek end");
    CHECK(skyfat_close(&f) == 0, "close read");

    CHECK(skyfat_open(&f, "/fat/system/apps/hello.txt",
                      O_WRONLY | O_APPEND) == 0, "open append");
    const char *tail = "TAIL-APPEND-0123456789";
    CHECK(skyfat_write(&f, tail, strlen(tail), &wcnt) == 0 &&
          wcnt == strlen(tail), "append");
    CHECK(skyfat_close(&f) == 0, "close append");
    CHECK(skyfat_open(&f, "/fat/system/apps/hello.txt", O_RDONLY) == 0,
          "reopen appended");
    CHECK(skyfat_fsize(&f) == sizeof(big) + strlen(tail), "append size");
    CHECK(skyfat_close(&f) == 0, "close appended");

    CHECK(skyfat_open(&f, "/fat/system/apps/hello.txt",
                      O_WRONLY | O_CREAT | O_TRUNC) == 0, "open trunc");
    CHECK(skyfat_fsize(&f) == 0, "trunc size 0");
    const char *shortdata = "short-data";
    CHECK(skyfat_write(&f, shortdata, strlen(shortdata), &wcnt) == 0,
          "write short");
    CHECK(skyfat_close(&f) == 0, "close short");
    CHECK(skyfat_open(&f, "/fat/system/apps/hello.txt", O_RDONLY) == 0,
          "reopen short");
    char sbuf[32];
    memset(sbuf, 0, sizeof(sbuf));
    CHECK(skyfat_read(&f, sbuf, sizeof(sbuf), &got) == 0 &&
          got == strlen(shortdata) &&
          memcmp(sbuf, shortdata, strlen(shortdata)) == 0, "short content");
    CHECK(skyfat_read(&f, sbuf, sizeof(sbuf), &got) == 0 && got == 0,
          "eof read zero");
    CHECK(skyfat_close(&f) == 0, "close short");

    CHECK(skyfat_dir_mk("/fat/many") == 0, "mkdir many");
    for (int i = 0; i < 30; i++) {
        char name[64];
        snprintf(name, sizeof(name), "/fat/many/F%03d.TXT", i);
        CHECK(skyfat_open(&f, name, O_WRONLY | O_CREAT | O_TRUNC) == 0,
              "create many");
        if (i % 5 == 0) {
            char v[16];
            snprintf(v, sizeof(v), "val=%d", i);
            CHECK(skyfat_write(&f, v, strlen(v), &wcnt) == 0, "write many");
        }
        CHECK(skyfat_close(&f) == 0, "close many");
    }
    CHECK(skyfat_dir_open(&dir, "/fat/many") == 0, "dir open many");
    int count = 0;
    bool last_seen = false;
    while ((de = skyfat_dir_next(&dir)) != nullptr) {
        if (strcasecmp(de->short_name, ".") == 0 ||
            strcasecmp(de->short_name, "..") == 0)
            continue;
        count++;
        if (strcasecmp(de->short_name, "F029.TXT") == 0) last_seen = true;
    }
    skyfat_dir_close(&dir);
    CHECK(count == 30, "many count 30");
    CHECK(last_seen, "many last visible");

    CHECK(skyfat_umount("/fat/") == 0, "umount");
    CHECK(skyfat_mount(dev, "/fat/", 0) == 0, "remount");
    CHECK(skyfat_open(&f, "/fat/system/apps/hello.txt", O_RDONLY) == 0,
          "remount open");
    CHECK(skyfat_fsize(&f) == strlen(shortdata), "remount size");
    CHECK(skyfat_close(&f) == 0, "remount close");
    CHECK(skyfat_dir_open(&dir, "/fat/many") == 0, "remount dir");
    count = 0;
    while ((de = skyfat_dir_next(&dir)) != nullptr) {
        if (strcasecmp(de->short_name, ".") == 0 ||
            strcasecmp(de->short_name, "..") == 0)
            continue;
        count++;
    }
    skyfat_dir_close(&dir);
    CHECK(count == 30, "remount many count");
    CHECK(skyfat_umount("/fat") == 0, "umount final");
    close(fd);
    return 0;
}

static uint64_t g_test_now = 1700000000ULL;
static uint64_t test_clock(void) { return g_test_now; }
static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static bool raw_read(int fd, uint64_t off, void *buf, size_t n)
{
    return pread(fd, buf, n, (off_t)off) == (ssize_t)n;
}
static bool raw_write(int fd, uint64_t off, const void *buf, size_t n)
{
    return pwrite(fd, buf, n, (off_t)off) == (ssize_t)n;
}
static bool dir_find(const char *dirpath, const char *name,
                     SkyFatDirEntry *out, int *count_non_dot)
{
    SkyFatDir d;
    if (skyfat_dir_open(&d, dirpath) != 0) return false;
    bool found = false;
    int cnt = 0;
    const SkyFatDirEntry *de;
    while ((de = skyfat_dir_next(&d)) != nullptr) {
        bool dot = strcmp(de->name, ".") == 0 || strcmp(de->name, "..") == 0;
        if (!dot) cnt++;
        if (!dot && strcmp(de->name, name) == 0) {
            if (out) *out = *de;
            found = true;
        }
    }
    skyfat_dir_close(&d);
    if (count_non_dot) *count_non_dot = cnt;
    return found;
}

static void test_modern(int bits, uint32_t sectors)
{
    char path[] = "/tmp/skyfat_modern_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp"); fails++; return; }
    unlink(path);
    if (ftruncate(fd, (off_t)sectors * 512u) != 0) { perror("ftruncate"); fails++; return; }
    HostDev hd = { fd };
    SkyBlkDev dev = { &hd, hread, hwrite, (uint64_t)sectors };
    skyfat_set_clock(test_clock);
    g_test_now = 1700000000ULL;
    CHECK(skyfat_format(dev, bits, sectors) == 0, "modern format");
    CHECK(skyfat_mount(dev, "/mfat/", 0) == 0, "modern mount");

    SkyFatStats fs0;
    CHECK(skyfat_statfs("/mfat", &fs0) == 0, "statfs");
    CHECK(fs0.fat_bits == (uint32_t)bits, "statfs fat_bits");
    CHECK(strcmp(fs0.volume_label, "SKYFAT") == 0, "statfs volume label");
    CHECK(fs0.cluster_bytes == 512 && fs0.total_clusters > 0, "statfs geometry");
    CHECK(fs0.free_clusters > 0 && fs0.free_bytes ==
          (uint64_t)fs0.free_clusters * fs0.cluster_bytes, "statfs free");
    if (bits == 32)
        CHECK(fs0.free_clusters == fs0.total_clusters - 1, "fat32 root cluster used");
    else
        CHECK(fs0.free_clusters == fs0.total_clusters, "fat12/16 all data free");
    int root_items = -1;
    CHECK(!dir_find("/mfat", "SKYFAT", nullptr, &root_items) && root_items == 0,
          "volume label hidden from readdir");

    /* UTF-8 目录与长文件名。 */
    CHECK(skyfat_dir_mk("/mfat/文档/目录空间/test") == 0, "mkdir utf8 recursive");
    CHECK(skyfat_dir_mk("/mfat/文档/目录空间/test") == 0, "mkdir utf8 idempotent");
    const char *docdir = "/mfat/文档";
    {
        SkyFatDir dd;
        bool saw_dotdot = false;
        CHECK(skyfat_dir_open(&dd, docdir) == 0, "open utf8 dir raw");
        const SkyFatDirEntry *raw;
        while ((raw = skyfat_dir_next(&dd)) != nullptr) {
            if (strcmp(raw->name, "..") == 0) {
                saw_dotdot = true;
                CHECK(raw->first_cluster == 0, "dotdot of root child is zero");
            }
        }
        skyfat_dir_close(&dd);
        CHECK(saw_dotdot, "dotdot present");
        CHECK(skyfat_dir_open(&dd, "/mfat/文档/../文档") == 0,
              "path traversal via dotdot to root");
        skyfat_dir_close(&dd);
    }
    const char *longpath = "/mfat/文档/这是一个非常长的中文文件名测试文档.txt";
    SkyFatFile f;
    size_t wcnt = 0, rcnt = 0;
    const char *payload = "SKYFAT-LFN-UTF8-PAYLOAD";
    CHECK(skyfat_open(&f, longpath, O_WRONLY | O_CREAT | O_TRUNC) == 0,
          "create long utf8 path");
    CHECK(skyfat_write(&f, payload, strlen(payload), &wcnt) == 0 &&
          wcnt == strlen(payload), "write long utf8");
    CHECK(skyfat_close(&f) == 0, "close long utf8");
    CHECK(skyfat_open(&f, longpath, O_RDONLY) == 0, "open long utf8");
    char buf[128];
    memset(buf, 0, sizeof(buf));
    CHECK(skyfat_read(&f, buf, sizeof(buf), &rcnt) == 0 &&
          rcnt == strlen(payload) && memcmp(buf, payload, rcnt) == 0,
          "read long utf8");
    CHECK(skyfat_close(&f) == 0, "close read long utf8");
    SkyFatStat st;
    CHECK(skyfat_stat(longpath, &st) == 0, "stat long utf8");
    CHECK(!st.is_dir && st.size == strlen(payload), "stat size/type");
    CHECK(st.archive && !st.readonly && !st.hidden && !st.system, "stat attr");
    CHECK(st.mtime == 1700000000ULL && st.ctime == 1700000000ULL, "stat times");
    CHECK(st.atime == (1700000000ULL / 86400ULL) * 86400ULL, "stat atime date");
    CHECK(st.clusters == 1 && st.first_cluster >= 2, "stat clusters");
    /* 策略性固定映射：文件 root:root，0644 带 S_IFREG。 */
    CHECK(st.uid == 0 && st.gid == 0, "fat file fixed root:root");
    CHECK((st.mode & 07777u) == 0644u && (st.mode & 0xF000u) == 0x8000u,
          "fat file mode 0644 regular");
    SkyFatDirEntry de;
    int cnt = -1;
    CHECK(dir_find(docdir, "这是一个非常长的中文文件名测试文档.txt", &de, &cnt),
          "readdir long utf8 name");
    CHECK(cnt == 2 && strstr(de.short_name, "~") != nullptr,
          "readdir alias");
    CHECK(strcmp(de.name, "这是一个非常长的中文文件名测试文档.txt") == 0,
          "readdir preserves utf8 name");

    /* 短名冲突与混合大小写。 */
    const char *alpha = "/mfat/文档/longfilename_alpha.txt";
    const char *beta = "/mfat/文档/longfilename_beta.txt";
    CHECK(skyfat_open(&f, alpha, O_WRONLY | O_CREAT | O_TRUNC) == 0,
          "create alpha");
    CHECK(skyfat_write(&f, "ALPHA", 5, &wcnt) == 0 && wcnt == 5, "write alpha");
    CHECK(skyfat_close(&f) == 0, "close alpha");
    CHECK(skyfat_open(&f, beta, O_WRONLY | O_CREAT | O_TRUNC) == 0,
          "create beta");
    CHECK(skyfat_write(&f, "BETA", 4, &wcnt) == 0 && wcnt == 4, "write beta");
    CHECK(skyfat_close(&f) == 0, "close beta");
    SkyFatDirEntry dea, deb;
    CHECK(dir_find(docdir, "longfilename_alpha.txt", &dea, &cnt) && cnt == 4,
          "readdir alpha");
    CHECK(dir_find(docdir, "longfilename_beta.txt", &deb, &cnt),
          "readdir beta");
    CHECK(strstr(dea.short_name, "~") != nullptr &&
          strstr(deb.short_name, "~") != nullptr &&
          strcmp(dea.short_name, deb.short_name) != 0,
          "unique 8.3 aliases");
    const char *emoji = "/mfat/文档/表情😀文件.txt";
    CHECK(skyfat_open(&f, emoji, O_WRONLY | O_CREAT | O_TRUNC) == 0,
          "create emoji name");
    CHECK(skyfat_write(&f, "EMOJI", 5, &wcnt) == 0, "write emoji");
    CHECK(skyfat_close(&f) == 0, "close emoji");
    CHECK(dir_find(docdir, "表情😀文件.txt", &de, &cnt), "readdir emoji");
    const char *mixed = "/mfat/文档/MixedCase.Txt";
    CHECK(skyfat_open(&f, mixed, O_WRONLY | O_CREAT | O_TRUNC) == 0,
          "create mixed case");
    CHECK(skyfat_write(&f, "MIX", 3, &wcnt) == 0, "write mixed");
    CHECK(skyfat_close(&f) == 0, "close mixed");
    CHECK(dir_find(docdir, "MixedCase.Txt", &de, &cnt) &&
          strcmp(de.name, "MixedCase.Txt") == 0, "readdir mixed exact name");

    /* 属性。 */
    const char *attrpath = "/mfat/attr.txt";
    CHECK(skyfat_open(&f, attrpath, O_WRONLY | O_CREAT | O_TRUNC) == 0,
          "create attr file");
    CHECK(skyfat_write(&f, "ATTR", 4, &wcnt) == 0, "write attr file");
    CHECK(skyfat_close(&f) == 0, "close attr file");
    CHECK(skyfat_set_attr(attrpath, SKY_FAT_ATTR_READ_ONLY |
                          SKY_FAT_ATTR_HIDDEN) == 0, "set attr ro+hidden");
    CHECK(skyfat_stat(attrpath, &st) == 0 && st.readonly && st.hidden &&
          !st.archive, "stat attr ro+hidden");
    CHECK(skyfat_open(&f, attrpath, O_WRONLY) == 13, "open write denied");
    CHECK(skyfat_unlink(attrpath) == 13, "unlink ro denied");
    CHECK(skyfat_truncate(attrpath, 0) == 13, "truncate ro denied");
    CHECK(skyfat_set_attr(attrpath, SKY_FAT_ATTR_ARCHIVE) == 0,
          "clear attr ro");
    CHECK(skyfat_stat(attrpath, &st) == 0 && !st.readonly && !st.hidden &&
          st.archive, "stat attr archive");
    CHECK(skyfat_open(&f, attrpath, O_WRONLY | O_TRUNC) == 0,
          "open write after clear ro");
    CHECK(skyfat_close(&f) == 0, "close attr trunc");

    /* 时间戳。 */
    const char *times = "/mfat/times.txt";
    CHECK(skyfat_open(&f, times, O_WRONLY | O_CREAT | O_TRUNC) == 0,
          "create times");
    CHECK(skyfat_write(&f, "T", 1, &wcnt) == 0, "write times");
    CHECK(skyfat_close(&f) == 0, "close times");
    CHECK(skyfat_utime(times, 1609459200ULL, 1650000000ULL) == 0,
          "utime explicit");
    CHECK(skyfat_stat(times, &st) == 0 && st.mtime == 1650000000ULL &&
          st.atime == 1609459200ULL && st.ctime == 1700000000ULL,
          "stat utime explicit");
    g_test_now = 1710000000ULL;
    CHECK(skyfat_utime(times, SKY_FAT_TIME_NOW, SKY_FAT_TIME_NOW) == 0,
          "utime now sentinel");
    CHECK(skyfat_stat(times, &st) == 0 && st.mtime == 1710000000ULL &&
          st.atime == (1710000000ULL / 86400ULL) * 86400ULL,
          "stat utime now");

    /* 截断与簇回收/稀疏写。 */
    const char *datapath = "/mfat/data.bin";
    uint8_t pattern[3000];
    for (size_t i = 0; i < sizeof(pattern); i++)
        pattern[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
    SkyFatStats fsA, fsB, fsC, fsD, fsE;
    CHECK(skyfat_statfs("/mfat", &fsA) == 0, "statfs before data");
    CHECK(skyfat_open(&f, datapath, O_WRONLY | O_CREAT | O_TRUNC) == 0,
          "create data");
    CHECK(skyfat_write(&f, pattern, sizeof(pattern), &wcnt) == 0 &&
          wcnt == sizeof(pattern), "write 3000");
    CHECK(skyfat_close(&f) == 0, "close data");
    CHECK(skyfat_stat(datapath, &st) == 0 && st.size == 3000 &&
          st.clusters == 6, "stat data 3000");
    CHECK(skyfat_statfs("/mfat", &fsB) == 0 &&
          fsA.free_clusters - fsB.free_clusters == 6, "alloc 6 clusters");
    CHECK(skyfat_truncate(datapath, 1000) == 0, "truncate 1000");
    CHECK(skyfat_stat(datapath, &st) == 0 && st.size == 1000 &&
          st.clusters == 2, "stat trunc 1000");
    CHECK(skyfat_statfs("/mfat", &fsC) == 0 &&
          fsC.free_clusters - fsB.free_clusters == 4, "free 4 clusters");
    CHECK(skyfat_open(&f, datapath, O_RDONLY) == 0, "open trunc 1000");
    memset(buf, 0, sizeof(buf));
    uint8_t got1000[1000];
    CHECK(skyfat_read(&f, got1000, sizeof(got1000), &rcnt) == 0 &&
          rcnt == 1000 && memcmp(got1000, pattern, 1000) == 0,
          "read 1000 after shrink");
    CHECK(skyfat_read(&f, got1000, 16, &rcnt) == 0 && rcnt == 0,
          "eof after shrink");
    CHECK(skyfat_close(&f) == 0, "close trunc 1000");
    CHECK(skyfat_truncate(datapath, 2000) == 0, "truncate grow 2000");
    CHECK(skyfat_stat(datapath, &st) == 0 && st.size == 2000 &&
          st.clusters == 4, "stat trunc 2000");
    CHECK(skyfat_statfs("/mfat", &fsD) == 0 &&
          fsC.free_clusters - fsD.free_clusters == 2, "grow 2 clusters");
    CHECK(skyfat_open(&f, datapath, O_RDONLY) == 0, "open trunc 2000");
    uint8_t got2000[2000];
    memset(got2000, 0xAA, sizeof(got2000));
    size_t total = 0;
    while (total < sizeof(got2000)) {
        size_t g = 0;
        int r = skyfat_read(&f, got2000 + total, sizeof(got2000) - total, &g);
        if (r != 0 || g == 0) break;
        total += g;
    }
    CHECK(total == 2000 && memcmp(got2000, pattern, 1000) == 0,
          "read grown prefix");
    bool zero_tail = true;
    for (size_t i = 1000; i < 2000; i++)
        if (got2000[i] != 0) { zero_tail = false; break; }
    CHECK(zero_tail, "grown tail is zero");
    CHECK(skyfat_close(&f) == 0, "close trunc 2000");
    CHECK(skyfat_truncate(datapath, 0) == 0, "truncate zero");
    CHECK(skyfat_stat(datapath, &st) == 0 && st.size == 0 &&
          st.clusters == 0 && st.first_cluster == 0, "stat trunc 0");
    CHECK(skyfat_statfs("/mfat", &fsE) == 0 &&
          fsE.free_clusters == fsA.free_clusters, "truncate restores free");

    const char *sparse = "/mfat/sparse.bin";
    CHECK(skyfat_open(&f, sparse, O_WRONLY | O_CREAT | O_TRUNC) == 0,
          "create sparse");
    CHECK(skyfat_seek(&f, 2700, SKY_FAT_SEEK_SET) == 0, "seek beyond eof");
    CHECK(skyfat_write(&f, "XYZ", 3, &wcnt) == 0 && wcnt == 3,
          "write sparse tail");
    CHECK(skyfat_close(&f) == 0, "close sparse");
    CHECK(skyfat_stat(sparse, &st) == 0 && st.size == 2703 &&
          st.clusters == 6, "stat sparse 2703");
    uint8_t gotsparse[2703];
    memset(gotsparse, 0x55, sizeof(gotsparse));
    CHECK(skyfat_open(&f, sparse, O_RDONLY) == 0, "open sparse");
    total = 0;
    while (total < sizeof(gotsparse)) {
        size_t g = 0;
        int r = skyfat_read(&f, gotsparse + total,
                            sizeof(gotsparse) - total, &g);
        if (r != 0 || g == 0) break;
        total += g;
    }
    CHECK(total == 2703, "read sparse full");
    bool sparse_ok = true;
    for (size_t i = 0; i < 2700; i++)
        if (gotsparse[i] != 0) { sparse_ok = false; break; }
    CHECK(sparse_ok && memcmp(gotsparse + 2700, "XYZ", 3) == 0,
          "sparse hole zero");
    CHECK(skyfat_seek(&f, 3000, SKY_FAT_SEEK_SET) == 0, "seek past size");
    CHECK(skyfat_read(&f, gotsparse, 8, &rcnt) == 0 && rcnt == 0,
          "read past eof zero");
    CHECK(skyfat_close(&f) == 0, "close sparse");

    /* 目录操作：重命名、覆盖、移动目录、链环防护。 */
    CHECK(skyfat_dir_mk("/mfat/work/sub") == 0, "mkdir work/sub");
    const char *fa = "/mfat/work/a.txt";
    const char *fb = "/mfat/work/b.txt";
    CHECK(skyfat_open(&f, fa, O_WRONLY | O_CREAT | O_TRUNC) == 0,
          "create a");
    CHECK(skyfat_write(&f, "AAAAAAAA", 8, &wcnt) == 0, "write a");
    CHECK(skyfat_close(&f) == 0, "close a");
    CHECK(skyfat_open(&f, fb, O_WRONLY | O_CREAT | O_TRUNC) == 0,
          "create b");
    CHECK(skyfat_write(&f, "BBBBBBBBBBBB", 12, &wcnt) == 0, "write b");
    CHECK(skyfat_close(&f) == 0, "close b");
    CHECK(skyfat_rename(fa, "/mfat/work/c.txt") == 0, "rename a->c");
    CHECK(skyfat_open(&f, fa, O_RDONLY) == 2, "old a missing");
    CHECK(skyfat_open(&f, "/mfat/work/c.txt", O_RDONLY) == 0,
          "open renamed c");
    memset(buf, 0, sizeof(buf));
    CHECK(skyfat_read(&f, buf, 16, &rcnt) == 0 && rcnt == 8 &&
          memcmp(buf, "AAAAAAAA", 8) == 0, "read renamed c");
    CHECK(skyfat_close(&f) == 0, "close c");
    CHECK(skyfat_rename("/mfat/work/c.txt", fb) == 0, "rename overwrite b");
    CHECK(skyfat_open(&f, fb, O_RDONLY) == 0, "open overwritten b");
    memset(buf, 0, sizeof(buf));
    CHECK(skyfat_read(&f, buf, 16, &rcnt) == 0 && rcnt == 8 &&
          memcmp(buf, "AAAAAAAA", 8) == 0, "read overwritten b");
    CHECK(skyfat_close(&f) == 0, "close overwritten b");
    CHECK(skyfat_stat(fb, &st) == 0 && st.size == 8 && st.clusters == 1,
          "overwritten b size");
    CHECK(skyfat_rename("/mfat/文档/MixedCase.Txt",
                        "/mfat/文档/mixedcase.txt") == 0, "case rename");
    CHECK(skyfat_stat("/mfat/文档/mixedcase.txt", &st) == 0 && !st.is_dir,
          "case rename stat");
    CHECK(dir_find(docdir, "mixedcase.txt", &de, &cnt) &&
          strcmp(de.name, "mixedcase.txt") == 0, "case rename display");
    CHECK(skyfat_rename(alpha, "/mfat/文档/改名后的长文件名称.txt") == 0,
          "lfn rename");
    CHECK(skyfat_open(&f, alpha, O_RDONLY) == 2, "old lfn missing");
    CHECK(skyfat_open(&f, "/mfat/文档/改名后的长文件名称.txt",
                      O_RDONLY) == 0, "open renamed lfn");
    memset(buf, 0, sizeof(buf));
    CHECK(skyfat_read(&f, buf, 16, &rcnt) == 0 && rcnt == 5 &&
          memcmp(buf, "ALPHA", 5) == 0, "read renamed lfn");
    CHECK(skyfat_close(&f) == 0, "close renamed lfn");
    CHECK(skyfat_open(&f, "/mfat/work/sub/nested.txt",
                      O_WRONLY | O_CREAT | O_TRUNC) == 0, "create nested");
    CHECK(skyfat_write(&f, "N", 1, &wcnt) == 0, "write nested");
    CHECK(skyfat_close(&f) == 0, "close nested");
    SkyFatStat docst;
    CHECK(skyfat_stat(docdir, &docst) == 0 && docst.is_dir, "stat doc dir");
    /* 策略性固定映射：目录 root:root，0755 带 S_IFDIR。 */
    CHECK(docst.uid == 0 && docst.gid == 0, "fat dir fixed root:root");
    CHECK((docst.mode & 07777u) == 0755u && (docst.mode & 0xF000u) == 0x4000u,
          "fat dir mode 0755 directory");
    CHECK(skyfat_rename("/mfat/work", "/mfat/文档/移动目录") == 0,
          "move dir across");
    CHECK(skyfat_open(&f, "/mfat/work/sub/nested.txt", O_RDONLY) == 2,
          "moved old path gone");
    CHECK(skyfat_open(&f, "/mfat/文档/移动目录/sub/nested.txt",
                      O_RDONLY) == 0, "open moved nested");
    memset(buf, 0, sizeof(buf));
    CHECK(skyfat_read(&f, buf, 16, &rcnt) == 0 && rcnt == 1 &&
          buf[0] == 'N', "read moved nested");
    CHECK(skyfat_close(&f) == 0, "close moved nested");
    {
        SkyFatDir dd;
        bool found_dd = false;
        uint32_t dotdot_cl = 0;
        CHECK(skyfat_dir_open(&dd, "/mfat/文档/移动目录") == 0,
              "open moved dir");
        const SkyFatDirEntry *e;
        while ((e = skyfat_dir_next(&dd)) != nullptr) {
            if (strcmp(e->name, "..") == 0) {
                found_dd = true;
                dotdot_cl = e->first_cluster;
            }
        }
        skyfat_dir_close(&dd);
        CHECK(found_dd && dotdot_cl == docst.first_cluster,
              "moved dir dotdot updated");
    }
    CHECK(skyfat_open(&f, "/mfat/文档/移动目录/file.txt",
                      O_WRONLY | O_CREAT | O_TRUNC) == 0, "create moved file");
    CHECK(skyfat_write(&f, "F", 1, &wcnt) == 0, "write moved file");
    CHECK(skyfat_close(&f) == 0, "close moved file");
    CHECK(skyfat_rename("/mfat/文档/移动目录",
                        "/mfat/文档/移动目录/sub/moved") == 22,
          "move dir into own subtree rejected");
    CHECK(skyfat_rename("/mfat/文档/移动目录/file.txt",
                        "/mfat/文档/移动目录/sub") == 21,
          "file onto dir rejected");
    CHECK(skyfat_rename("/mfat/文档/移动目录",
                        "/mfat/文档/移动目录/file.txt") == 20,
          "dir onto file rejected");
    CHECK(skyfat_rmdir("/mfat/文档/移动目录") == 39, "rmdir nonempty rejected");
    CHECK(skyfat_rmdir("/mfat/文档/移动目录/file.txt") == 20,
          "rmdir file rejected");
    CHECK(skyfat_unlink("/mfat/文档/移动目录") == 21,
          "unlink dir rejected");
    CHECK(skyfat_rmdir("/mfat/nope") == 2, "rmdir missing");
    CHECK(skyfat_unlink("/mfat/nope") == 2, "unlink missing");
    CHECK(skyfat_unlink("/mfat/文档/移动目录/b.txt") == 0, "unlink moved b");
    CHECK(skyfat_unlink("/mfat/文档/移动目录/file.txt") == 0,
          "unlink moved file");
    CHECK(skyfat_unlink("/mfat/文档/移动目录/sub/nested.txt") == 0,
          "unlink nested");
    CHECK(skyfat_rmdir("/mfat/文档/移动目录/sub") == 0, "rmdir sub");
    CHECK(skyfat_rmdir("/mfat/文档/移动目录") == 0, "rmdir moved");

    CHECK(skyfat_dir_mk("/mfat/emptysrc") == 0 &&
          skyfat_dir_mk("/mfat/emptydst") == 0, "mkdir empty dirs");
    CHECK(skyfat_rename("/mfat/emptysrc", "/mfat/emptydst") == 0,
          "rename over empty dir");
    CHECK(skyfat_stat("/mfat/emptysrc", &st) == 2, "old empty dir gone");
    CHECK(skyfat_stat("/mfat/emptydst", &st) == 0 && st.is_dir,
          "new empty dir exists");
    CHECK(skyfat_rmdir("/mfat/emptydst") == 0, "rmdir new empty dir");
    CHECK(skyfat_dir_mk("/mfat/fullsrc") == 0 &&
          skyfat_dir_mk("/mfat/fulltgt") == 0, "mkdir full dirs");
    CHECK(skyfat_open(&f, "/mfat/fulltgt/x", O_WRONLY | O_CREAT |
                      O_TRUNC) == 0, "create fulltgt x");
    CHECK(skyfat_close(&f) == 0, "close fulltgt x");
    CHECK(skyfat_rename("/mfat/fullsrc", "/mfat/fulltgt") == 39,
          "rename over nonempty dir rejected");
    CHECK(skyfat_unlink("/mfat/fulltgt/x") == 0, "unlink fulltgt x");
    CHECK(skyfat_rmdir("/mfat/fulltgt") == 0 &&
          skyfat_rmdir("/mfat/fullsrc") == 0, "rmdir full dirs");

    /* 大量长名目录：跨簇 LFN 槽位分配、读取、删除。 */
    CHECK(skyfat_dir_mk("/mfat/lots") == 0, "mkdir lots");
    for (int i = 0; i < 40; i++) {
        char p[160];
        snprintf(p, sizeof(p), "/mfat/lots/很长很长的文件名测试_%02d.txt", i);
        CHECK(skyfat_open(&f, p, O_WRONLY | O_CREAT | O_TRUNC) == 0,
              "create lots long");
        char v[24];
        int n = snprintf(v, sizeof(v), "v=%02d", i);
        CHECK(skyfat_write(&f, v, (size_t)n, &wcnt) == 0 &&
              wcnt == (size_t)n, "write lots long");
        CHECK(skyfat_close(&f) == 0, "close lots long");
    }
    CHECK(dir_find("/mfat/lots", "很长很长的文件名测试_39.txt", &de, &cnt) &&
          cnt == 40 && strcmp(de.name, "很长很长的文件名测试_39.txt") == 0,
          "lots count and last name");
    CHECK(skyfat_open(&f, "/mfat/lots/很长很长的文件名测试_39.txt",
                      O_RDONLY) == 0, "open lots last");
    memset(buf, 0, sizeof(buf));
    CHECK(skyfat_read(&f, buf, 16, &rcnt) == 0 && rcnt == 4 &&
          memcmp(buf, "v=39", 4) == 0, "read lots last");
    CHECK(skyfat_close(&f) == 0, "close lots last");
    CHECK(skyfat_rename("/mfat/lots/很长很长的文件名测试_39.txt",
                        "/mfat/lots/重命名后的最后长文件名.txt") == 0,
          "rename lots last");
    CHECK(skyfat_open(&f, "/mfat/lots/很长很长的文件名测试_39.txt",
                      O_RDONLY) == 2, "lots old last gone");
    for (int i = 0; i < 39; i++) {
        char p[160];
        snprintf(p, sizeof(p), "/mfat/lots/很长很长的文件名测试_%02d.txt", i);
        CHECK(skyfat_unlink(p) == 0, "unlink lots long");
    }
    CHECK(skyfat_unlink("/mfat/lots/重命名后的最后长文件名.txt") == 0,
          "unlink renamed lots last");
    CHECK(!dir_find("/mfat/lots", "不存在", nullptr, &cnt) && cnt == 0,
          "lots empty");
    CHECK(skyfat_rmdir("/mfat/lots") == 0, "rmdir lots");

    /* 一致性检查与重挂载持久化。 */
    uint32_t issues = 0xFFFFFFFFu;
    CHECK(skyfat_check("/mfat", 0, &issues) == 0 && issues == 0,
          "check clean");
    CHECK(skyfat_umount("/mfat") == 0, "umount modern");
    CHECK(skyfat_mount(dev, "/mfat/", 0) == 0, "remount modern");
    CHECK(skyfat_stat(longpath, &st) == 0 && st.size == strlen(payload),
          "remount stat lfn");
    CHECK(skyfat_open(&f, longpath, O_RDONLY) == 0, "remount open lfn");
    memset(buf, 0, sizeof(buf));
    CHECK(skyfat_read(&f, buf, sizeof(buf), &rcnt) == 0 &&
          rcnt == strlen(payload) && memcmp(buf, payload, rcnt) == 0,
          "remount read lfn");
    CHECK(skyfat_close(&f) == 0, "remount close lfn");
    CHECK(dir_find(docdir, "表情😀文件.txt", nullptr, &cnt) && cnt == 6,
          "remount doc dir count");
    CHECK(skyfat_statfs("/mfat", &fsA) == 0 && fsA.fat_bits == (uint32_t)bits,
          "remount statfs");
    issues = 0xFFFFFFFFu;
    CHECK(skyfat_check("/mfat", 0, &issues) == 0 && issues == 0,
          "check clean after remount");

    if (bits == 32) {
        uint8_t boot[512], bkb[512], fs1[512], fs7[512];
        CHECK(raw_read(fd, 0, boot, sizeof(boot)), "read boot");
        CHECK(raw_read(fd, 6 * 512ULL, bkb, sizeof(bkb)), "read backup boot");
        CHECK(memcmp(boot, bkb, 512) == 0, "backup boot matches");
        CHECK(raw_read(fd, 512ULL, fs1, sizeof(fs1)), "read fsinfo");
        CHECK(raw_read(fd, 7 * 512ULL, fs7, sizeof(fs7)),
              "read backup fsinfo");
        CHECK(memcmp(fs1, fs7, 512) == 0, "backup fsinfo matches");
        CHECK(le32(fs1) == 0x41615252u && le32(fs1 + 484) == 0x61417272u &&
              le32(fs1 + 508) == 0xAA550000u, "fsinfo signatures");
        SkyFatStats fst;
        CHECK(skyfat_statfs("/mfat", &fst) == 0 &&
              le32(fs1 + 488) == fst.free_clusters, "fsinfo free matches");
        uint32_t nxt = le32(fs1 + 492);
        CHECK(nxt >= 2 && nxt <= fst.total_clusters + 1, "fsinfo next valid");
        uint32_t wrong = fst.free_clusters == 0 ? 1 : fst.free_clusters - 1;
        put32(fs1 + 488, wrong);
        CHECK(raw_write(fd, 512ULL, fs1, sizeof(fs1)), "corrupt fsinfo");
        CHECK(skyfat_check("/mfat", 0, &issues) == 0 &&
              (issues & 0x02u) != 0, "check detects fsinfo");
        CHECK(skyfat_check("/mfat", 1, &issues) == 0, "repair fsinfo");
        CHECK(skyfat_check("/mfat", 0, &issues) == 0 && issues == 0,
              "check clean after fsinfo repair");
        CHECK(raw_read(fd, 512ULL, fs1, sizeof(fs1)) &&
              raw_read(fd, 7 * 512ULL, fs7, sizeof(fs7)) &&
              memcmp(fs1, fs7, 512) == 0, "fsinfo backup synced");
        uint32_t fat_sz = le32(boot + 36);
        uint32_t chosen = 0;
        bool found_free = false;
        for (uint32_t cl = fst.total_clusters + 1; cl >= 3; cl--) {
            uint8_t e[4];
            if (!raw_read(fd, 32ULL * 512ULL + (uint64_t)cl * 4u,
                          e, sizeof(e))) break;
            if (le32(e) == 0) { chosen = cl; found_free = true; break; }
        }
        CHECK(found_free, "find free cluster for orphan test");
        if (found_free) {
            uint8_t eoc[4];
            put32(eoc, 0x0FFFFFFFu);
            CHECK(raw_write(fd, 32ULL * 512ULL + (uint64_t)chosen * 4u,
                            eoc, sizeof(eoc)), "inject orphan fat0");
            CHECK(raw_write(fd, (32ULL + fat_sz) * 512ULL +
                            (uint64_t)chosen * 4u, eoc, sizeof(eoc)),
                  "inject orphan fat1");
            CHECK(skyfat_check("/mfat", 0, &issues) == 0 &&
                  (issues & 0x08u) != 0, "check detects orphan");
            CHECK(skyfat_check("/mfat", 1, &issues) == 0, "repair orphan");
            CHECK(skyfat_check("/mfat", 0, &issues) == 0 && issues == 0,
                  "check clean after orphan repair");
            uint8_t e[4];
            CHECK(raw_read(fd, 32ULL * 512ULL + (uint64_t)chosen * 4u,
                           e, sizeof(e)) && le32(e) == 0,
                  "orphan cluster cleared");
        }
        CHECK(raw_read(fd, 512ULL, fs1, sizeof(fs1)) &&
              raw_read(fd, 7 * 512ULL, fs7, sizeof(fs7)) &&
              memcmp(fs1, fs7, 512) == 0, "fsinfo remains synced");
        CHECK(raw_read(fd, 0, boot, sizeof(boot)) &&
              raw_read(fd, 6 * 512ULL, bkb, sizeof(bkb)) &&
              memcmp(boot, bkb, 512) == 0, "backup boot remains synced");
    }

    /* 只读挂载边界。 */
    CHECK(skyfat_umount("/mfat") == 0, "umount before ro");
    CHECK(skyfat_mount(dev, "/mfat_ro", 1) == 0, "mount ro");
    SkyFatStats ro;
    CHECK(skyfat_statfs("/mfat_ro", &ro) == 0 && ro.read_only == 1,
          "statfs ro");
    CHECK(skyfat_open(&f, "/mfat_ro/times.txt", O_RDONLY) == 0, "ro open");
    memset(buf, 0, sizeof(buf));
    CHECK(skyfat_read(&f, buf, 8, &rcnt) == 0 && rcnt == 1 && buf[0] == 'T',
          "ro read");
    CHECK(skyfat_close(&f) == 0, "ro close");
    CHECK(skyfat_open(&f, "/mfat_ro/new.txt", O_WRONLY | O_CREAT) == 30,
          "ro create rejected");
    CHECK(skyfat_unlink("/mfat_ro/times.txt") == 30, "ro unlink rejected");
    CHECK(skyfat_truncate("/mfat_ro/times.txt", 0) == 30,
          "ro truncate rejected");
    CHECK(skyfat_set_attr("/mfat_ro/times.txt", 0) == 30,
          "ro set_attr rejected");
    issues = 0;
    CHECK(skyfat_check("/mfat_ro", 1, &issues) == 30,
          "ro repair rejected");
    CHECK(skyfat_check("/mfat_ro", 0, &issues) == 0 && issues == 0,
          "ro check clean");
    CHECK(skyfat_umount("/mfat_ro") == 0, "umount ro");

    skyfat_set_clock(nullptr);
    close(fd);
}

int main(void)
{
    test_bits(12, 4096);
    test_bits(16, 10000);
    test_bits(32, 70000);
    test_modern(12, 4096);
    test_modern(16, 10000);
    test_modern(32, 70000);
    if (fails == 0) printf("SKYFAT HOST TEST PASS\n");
    else printf("SKYFAT HOST TEST FAIL: %d\n", fails);
    return fails == 0 ? 0 : 1;
}