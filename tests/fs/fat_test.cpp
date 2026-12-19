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

int main(void)
{
    test_bits(12, 4096);
    test_bits(16, 10000);
    test_bits(32, 70000);
    if (fails == 0) printf("SKYFAT HOST TEST PASS\n");
    else printf("SKYFAT HOST TEST FAIL: %d\n", fails);
    return fails == 0 ? 0 : 1;
}