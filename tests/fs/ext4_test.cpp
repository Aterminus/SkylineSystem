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

int main(void)
{
    char path[] = "/tmp/skyext4_test_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp"); return 2; }
    unlink(path);
    const uint32_t blocks = 2048;
    if (ftruncate(fd, (off_t)blocks * 4096u) != 0) { perror("ftruncate"); return 2; }
    HostDev hd = { fd };
    SkyBlkDev dev = { &hd, host_read, host_write, (uint64_t)blocks * 8u };

    CHECK(skyext4_format(dev, blocks) == 0, "format");
    CHECK(skyext4_mount(dev, "/mp/", 0) == 0, "mount");
    SkyExt4Stats st;
    CHECK(skyext4_stats("/mp/", &st) == 0, "stats");
    CHECK(st.block_size == 4096u, "block size 4096");
    CHECK(st.blocks_count == blocks, "blocks count");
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

    free(big);
    free(rb);
    close(fd);
    if (fails == 0)
        printf("SKYEXT4 HOST TEST PASS\n");
    else
        printf("SKYEXT4 HOST TEST FAIL: %d\n", fails);
    return fails == 0 ? 0 : 1;
}