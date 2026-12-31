// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: MIT
/* ============================================================================
 * res/saf/saf-make.c —— 把宿主目录普通文件打成扁平 SAF v2 归档
 *
 * 用法：saf-make <folder> <archive> [-q]
 * 递归扫描子目录，文件名一律用 basename 展平；重名由核心在写入时按哈希 +
 * 精确名称拒绝。布局契约见 res/saf/saf2.h。
 * ==========================================================================*/
#include "saf2.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    const char *pos[2] = { NULL, "archive.saf" };
    int quiet = 0, npos = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-q")) { quiet = 1; }
        else if (npos < 2) { pos[npos++] = argv[i]; }
    }
    const char *input = pos[0];
    const char *output = pos[1];

    if (!input) {
        fprintf(stderr, "Usage: saf-make <folder> <archive> [-q]\n");
        return 2;
    }

    s2_flat_file_t *files = NULL;
    size_t n = 0;
    int rc = s2_collect_dir(input, 1, &files, &n);
    if (rc != S2_OK) {
        fprintf(stderr, "saf-make: cannot scan '%s' (rc=%d)\n", input, rc);
        return 1;
    }

    rc = s2_write_flat_file(files, n, output);
    s2_flat_free(files, n);
    if (rc != S2_OK) {
        fprintf(stderr, "saf-make: write rc=%d\n", rc);
        return 1;
    }

    if (!quiet) printf("saf-make: wrote %s (%zu files)\n", output, n);
    return 0;
}
