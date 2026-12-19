/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only */
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include "fatwrite.h"

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s <out.img> <size_bytes> <fat12|fat16|fat32> [D <dir>] [F <dest> <src>]...\n", argv[0]);
        return 1;
    }
    const char *out = argv[1];
    uint64_t size = strtoull(argv[2], NULL, 0);
    int bits = !strcmp(argv[3], "fat12") ? 12 : !strcmp(argv[3], "fat16") ? 16 : !strcmp(argv[3], "fat32") ? 32 : 0;
    if (!bits || size < 512 || (size % 512) != 0) {
        fprintf(stderr, "mkfat: bad size or fat type\n");
        return 1;
    }
    FILE *fp = fopen(out, "wb+");
    if (!fp) { perror(out); return 1; }
    if (ftruncate(fileno(fp), (off_t)size) != 0) { perror("ftruncate"); return 1; }
    struct fat_writer fw;
    if (fw_init(&fw, fp, 0, (uint32_t)(size / 512), bits) != 0) {
        fprintf(stderr, "mkfat: fw_init failed\n");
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
            fprintf(stderr, "mkfat: bad argument %s\n", argv[i]);
            return 1;
        }
    }
    if (fw_finish(&fw) != 0) { fprintf(stderr, "mkfat: finish failed\n"); return 1; }
    fclose(fp);
    return 0;
}
