// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: MIT
/* ============================================================================
 * res/saf/saf-extract.c —— 解包扁平 SAF v2 归档（平铺输出到目录）
 *
 * 用法：saf-extract <archive> [output-dir]
 * 布局契约见 res/saf/saf2.h。
 * ==========================================================================*/
#include "saf2.h"

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("Usage: saf-extract <archive> [output-dir]\n");
        return 2;
    }
    const char *input = argv[1];
    const char *output = (argc >= 3) ? argv[2] : "extracted-files";

    FILE *f = fopen(input, "rb");
    if (!f) {
        fprintf(stderr, "saf-extract: cannot open %s\n", input);
        return 1;
    }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len < 0) { fclose(f); return 1; }

    uint8_t *buf = (uint8_t *)malloc((size_t)len ? (size_t)len : 1u);
    if (!buf) { fclose(f); return 1; }
    if (len && fread(buf, 1, (size_t)len, f) != (size_t)len) {
        free(buf); fclose(f);
        fprintf(stderr, "saf-extract: truncated read\n");
        return 1;
    }
    fclose(f);

    s2_arch_t *a = NULL;
    int rc = s2_arch_open(buf, (size_t)len, &a);
    if (rc != S2_OK) {
        free(buf);
        fprintf(stderr, "saf-extract: invalid archive rc=%d\n", rc);
        return 1;
    }

    rc = s2_arch_extract(a, output);
    size_t count = s2_arch_count(a);
    s2_arch_close(a);
    free(buf);
    if (rc != S2_OK) {
        fprintf(stderr, "saf-extract: extract failed rc=%d\n", rc);
        return 1;
    }
    printf("saf-extract: extracted %zu files to %s\n", count, output);
    return 0;
}
