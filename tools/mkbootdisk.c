/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only */
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "fatwrite.h"

#define PART_START_LBA 2048
#define PART_SECTORS   (64ULL * 1024ULL * 1024ULL / 512ULL)

static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint8_t *read_file(const char *path, size_t *sz_out) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return NULL; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return NULL; }
    uint8_t *b = malloc((size_t)sz ? (size_t)sz : 1);
    if (!b) { fclose(f); return NULL; }
    if (sz && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); fclose(f); return NULL; }
    fclose(f);
    *sz_out = (size_t)sz;
    return b;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "usage: %s <out.hdd> <stage1.bin> <stage2.bin> [D <dir>] [F <dest> <src>]...\n", argv[0]);
        return 1;
    }
    size_t s1sz = 0, s2sz = 0;
    uint8_t *s1 = read_file(argv[2], &s1sz);
    uint8_t *s2 = read_file(argv[3], &s2sz);
    if (!s1 || !s2 || s1sz != 512 || s2sz == 0) {
        fprintf(stderr, "mkbootdisk: invalid stage1 (%zu) or stage2 (%zu)\n", s1sz, s2sz);
        return 1;
    }
    if (s2sz > (PART_START_LBA - 1) * 512) {
        fprintf(stderr, "mkbootdisk: stage2 too large (%zu)\n", s2sz);
        return 1;
    }
    uint64_t total_sectors = PART_START_LBA + PART_SECTORS;
    uint64_t total_bytes = total_sectors * 512ULL;
    FILE *fp = fopen(argv[1], "wb+");
    if (!fp) { perror(argv[1]); return 1; }
    if (ftruncate(fileno(fp), (off_t)total_bytes) != 0) { perror("ftruncate"); return 1; }

    /* patch Boot Info Table for HDD mode */
    memcpy(s1 + 12, &(uint32_t){1}, 4);                 /* bi_file = LBA 1 */
    memcpy(s1 + 16, &(uint32_t){0}, 4);                  /* bi_length patched below */

    uint32_t s2len = (uint32_t)s2sz;
    wr32(s1 + 8, 0);                                     /* bi_pvd = 0 => HDD */
    wr32(s1 + 16, s2len);
    wr32(s1 + 20, 0);

    /* MBR partition table: one EFI System Partition starting at LBA 2048 */
    uint8_t *pe = s1 + 446;
    memset(pe, 0, 64);
    pe[0] = 0x80;
    pe[1] = 32; pe[2] = 33; pe[3] = 0;                   /* CHS start (dummy) */
    pe[4] = 0xEF;
    pe[5] = 0xFE; pe[6] = 0xFF; pe[7] = 0xFF;
    wr32(pe + 8, PART_START_LBA);
    wr32(pe + 12, (uint32_t)PART_SECTORS);
    s1[510] = 0x55; s1[511] = 0xAA;
    if (fseek(fp, 0, SEEK_SET) != 0 || fwrite(s1, 1, 512, fp) != 512) { perror("write mbr"); return 1; }
    if (fseek(fp, 512, SEEK_SET) != 0 || fwrite(s2, 1, s2sz, fp) != s2sz) { perror("write stage2"); return 1; }

    struct fat_writer fw;
    if (fw_init(&fw, fp, (uint64_t)PART_START_LBA * 512ULL, (uint32_t)PART_SECTORS, 32) != 0) {
        fprintf(stderr, "mkbootdisk: FAT32 format failed\n");
        return 1;
    }
    for (int i = 4; i < argc; ) {
        if (!strcmp(argv[i], "D") && i + 1 < argc) {
            if (fw_mkdir(&fw, argv[i + 1]) < 0) return 1;
            i += 2;
        } else if (!strcmp(argv[i], "F") && i + 2 < argc) {
            if (fw_add_file(&fw, argv[i + 1], argv[i + 2]) != 0) return 1;
            i += 3;
        } else {
            fprintf(stderr, "mkbootdisk: bad argument %s\n", argv[i]);
            return 1;
        }
    }
    if (fw_finish(&fw) != 0) { fprintf(stderr, "mkbootdisk: finish failed\n"); return 1; }
    fclose(fp);
    free(s1); free(s2);
    return 0;
}
