// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* 对真实 ext4 镜像副本做只读/写入冒烟（手工测试，不修改原镜像）。 */
#define SKYFS_HOST_TEST 1
#include <fs/skyext4_core.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>

struct HostDev { int fd; };
static int hread(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
    HostDev *d = (HostDev *)ctx;
    size_t len = (size_t)count * 512u;
    ssize_t r = pread(d->fd, buf, len, (off_t)(lba * 512u));
    return r == (ssize_t)len ? 0 : -1;
}
static int hwrite(void *ctx, uint64_t lba, uint32_t count, const void *buf)
{
    HostDev *d = (HostDev *)ctx;
    size_t len = (size_t)count * 512u;
    ssize_t r = pwrite(d->fd, buf, len, (off_t)(lba * 512u));
    return r == (ssize_t)len ? 0 : -1;
}
int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s <copy.img>\n", argv[0]); return 2; }
    int fd = open(argv[1], O_RDWR);
    if (fd < 0) { perror("open"); return 2; }
    off_t sz = lseek(fd, 0, SEEK_END);
    HostDev hd = { fd };
    SkyBlkDev dev = { &hd, hread, hwrite, (uint64_t)(sz / 512) };
    int r = skyext4_mount(dev, "/mp/", 0);
    printf("mount=%d\n", r);
    if (r != 0) return 1;
    SkyExt4Stats st;
    r = skyext4_stats("/mp/", &st);
    printf("stats=%d blocks=%u free=%llu bs=%u groups=%u inodes=%u free_inodes=%u\n",
           r, st.block_size, (unsigned long long)st.free_blocks_count,
           st.blocks_count == 0 ? 0u : st.block_size, st.block_group_count,
           st.inodes_count, st.free_inodes_count);
    SkyExt4Dir dir;
    r = skyext4_dir_open(&dir, "/mp/");
    printf("dir_open=%d\n", r);
    if (r == 0) {
        const SkyExt4DirEntry *de;
        int n = 0;
        while ((de = skyext4_dir_next(&dir)) != nullptr && n < 40) {
            char name[256];
            size_t nl = de->name_length;
            if (nl > 255) nl = 255;
            memcpy(name, de->name, nl);
            name[nl] = '\0';
            printf("  %s inode=%u type=%u\n", name, de->inode, de->inode_type);
            if (strcmp(name, "system") == 0 && de->inode_type == SKY_EXT4_DE_DIR) {
                SkyExt4Dir sd;
                if (skyext4_dir_open(&sd, "/mp/system") == 0) {
                    const SkyExt4DirEntry *sde;
                    int sn = 0;
                    while ((sde = skyext4_dir_next(&sd)) != nullptr && sn < 30) {
                        char sname[256];
                        size_t snl = sde->name_length;
                        if (snl > 255) snl = 255;
                        memcpy(sname, sde->name, snl);
                        sname[snl] = '\0';
                        printf("    /system/%s inode=%u type=%u\n", sname, sde->inode, sde->inode_type);
                        sn++;
                    }
                    skyext4_dir_close(&sd);
                }
            }
            n++;
        }
        skyext4_dir_close(&dir);
    }
    r = skyext4_dir_mk("/mp/__skycheck");
    printf("mkdir=%d\n", r);
    const char *msg = "SkyExt4 real disk write check\n";
    SkyExt4File f;
    r = skyext4_open(&f, "/mp/__skycheck/probe.txt", O_WRONLY | O_CREAT | O_TRUNC);
    printf("create=%d\n", r);
    size_t wc = 0;
    if (r == 0) { r = skyext4_write(&f, msg, strlen(msg), &wc); printf("write=%d wc=%zu\n", r, wc); skyext4_close(&f); }
    r = skyext4_open(&f, "/mp/__skycheck/probe.txt", O_RDONLY);
    char rb[64]; size_t rc = 0; memset(rb, 0, sizeof(rb));
    if (r == 0) { r = skyext4_read(&f, rb, sizeof(rb), &rc); printf("read=%d rc=%zu data='%s'\n", r, rc, rb); skyext4_close(&f); }
    skyext4_umount("/mp/");
    close(fd);
    return 0;
}