// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/make_modules_saf.c —— 把所有内核 .ko 打进一个扁平 SAF v2 归档
 *
 * 内核由 SkylineBoot 的单个模块（SBP v1）引导：
 *     module_path: boot():/boot/modules.saf
 * 本工具递归扫描输入目录，收集每个 *.ko，basename 展平后写出扁平 v2 归档
 * （FNV-1a 哈希索引 + 开放寻址桶表）。内核解析器（kmod/saf.cpp）只按文件名
 * 查表取条目。布局契约见 res/saf/saf2.h。
 *
 * 用法：make_modules_saf <input_dir> <output>
 * 保留：确定性排序、重复 basename 检测、磁盘输出。
 * ==========================================================================*/
#include "skytool.h"
#include "saf2.h"

#include <stdio.h>

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: %s <input_dir> <output>\n", argv[0]);
        return 2;
    }
    const char *in_dir = argv[1];
    const char *out_path = argv[2];

    struct stat st;
    if (stat(in_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "input directory not found: %s\n", in_dir);
        return 2;
    }

    sky_strlist_t files;
    sky_strlist_init(&files);
    if (sky_walk_files(in_dir, ".ko", &files) < 0) {
        fprintf(stderr, "input directory not found: %s\n", in_dir);
        return 2;
    }
    if (files.n == 0) {
        fprintf(stderr, "no .ko files under %s\n", in_dir);
        sky_strlist_free(&files);
        return 2;
    }

    /* 扁平文件集合：basename 必须唯一。 */
    s2_flat_file_t *mods = (s2_flat_file_t *)calloc(files.n, sizeof(*mods));
    if (!mods) sky_die("out of memory");

    for (size_t i = 0; i < files.n; i++) {
        const char *base = sky_basename(files.v[i]);
        for (size_t j = 0; j < i; j++) {
            if (!strcmp(base, sky_basename(files.v[j]))) {
                fprintf(stderr, "duplicate module basename: %s\n", base);
                s2_flat_free(mods, i);
                sky_strlist_free(&files);
                return 2;
            }
        }
        void *blob = NULL; size_t size = 0;
        if (sky_read_file(files.v[i], &blob, &size) != 0)
            sky_die("cannot read %s", files.v[i]);
        mods[i].name = sky_xstrdup(base);
        mods[i].data = (uint8_t *)blob;
        mods[i].size = size;
    }

    int rc = s2_write_flat_file(mods, files.n, out_path);
    size_t count = files.n;
    s2_flat_free(mods, count);
    sky_strlist_free(&files);
    if (rc != S2_OK) {
        fprintf(stderr, "make_modules_saf: write rc=%d\n", rc);
        return 1;
    }

    printf("SAF %s: %zu modules\n", out_path, count);
    return 0;
}
