// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/make_modules_saf.c —— 把所有内核 .ko 打进一个 SAF 归档
 * ============================================================================
 * 内核由 SkylineBoot 的单个模块（SBP v1）引导：
 *     module_path: boot():/boot/modules.saf
 * 本工具递归扫描输入目录，收集每个 *.ko，写出一个扁平的 SAF 根文件夹，
 * 其子节点全是文件节点。内核解析器（kernel/src/arch/x86_64/kmod/saf.cpp）
 * 只认根 + 文件节点。
 *
 * SAF 布局（https://aterminus.github.io/docs/skylinesystem/saf-format ）：
 *   header = <QQ256sQ>  (magic, len, name, flags)
 *   folder = header + Q num_children + Q children[]
 *   file   = header + Q size + Q addr
 * 所有偏移都从归档起点算起，文件数据紧跟其节点。
 *
 * 用法：make_modules_saf <input_dir> <output>
 * ==========================================================================*/
#include "skytool.h"

#define SAF_MAGIC       0x766863726C706D73ull
#define SAF_FLAG_FOLDER 1ull
#define SAF_HDR         280u   /* 8 + 8 + 256 + 8 */
#define SAF_FOLDER_PRE  8u     /* num_children */
#define SAF_FILE_PRE    16u    /* size + addr */

static void put_u64(unsigned char *p, uint64_t v)
{
    for (int i = 0; i < 8; i++) p[i] = (unsigned char)(v >> (8 * i));
}

/* 写一个 256 字节零填充的名字字段。 */
static void put_name(unsigned char *p, const char *name)
{
    memset(p, 0, 256);
    size_t n = strlen(name);
    if (n > 255) sky_die("SAF node name too long: %s", name);
    memcpy(p, name, n);
}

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
    sky_strlist_sort(&files);
    if (files.n == 0) {
        fprintf(stderr, "no .ko files under %s\n", in_dir);
        sky_strlist_free(&files);
        return 2;
    }

    /* 扁平根：basename 必须唯一（组件 + demo 满足）。 */
    void **blobs = (void **)sky_xcalloc(files.n, sizeof(void *));
    size_t *sizes = (size_t *)sky_xcalloc(files.n, sizeof(size_t));
    for (size_t i = 0; i < files.n; i++) {
        const char *base = sky_basename(files.v[i]);
        for (size_t j = 0; j < i; j++) {
            if (!strcmp(base, sky_basename(files.v[j]))) {
                fprintf(stderr, "duplicate module basename: %s\n", base);
                return 2;
            }
        }
        if (sky_read_file(files.v[i], &blobs[i], &sizes[i]) != 0)
            sky_die("cannot read %s", files.v[i]);
    }

    size_t n = files.n;
    size_t root_len = SAF_HDR + SAF_FOLDER_PRE + n * 8u;
    size_t *offsets = (size_t *)sky_xmalloc(sizeof(size_t) * n);
    size_t cursor = root_len;
    for (size_t i = 0; i < n; i++) {
        offsets[i] = cursor;
        cursor += SAF_HDR + SAF_FILE_PRE + sizes[i];
    }

    unsigned char *out = (unsigned char *)sky_xcalloc(cursor ? cursor : 1, 1);

    /* 根文件夹节点 */
    put_u64(out + 0, SAF_MAGIC);
    put_u64(out + 8, (uint64_t)root_len);
    put_name(out + 16, "");
    put_u64(out + 16 + 256, SAF_FLAG_FOLDER);
    put_u64(out + SAF_HDR, (uint64_t)n);
    for (size_t i = 0; i < n; i++)
        put_u64(out + SAF_HDR + SAF_FOLDER_PRE + i * 8u, (uint64_t)offsets[i]);

    /* 文件节点 + 数据 */
    for (size_t i = 0; i < n; i++) {
        size_t off = offsets[i];
        put_u64(out + off + 0, SAF_MAGIC);
        put_u64(out + off + 8, (uint64_t)(SAF_HDR + SAF_FILE_PRE));
        put_name(out + off + 16, sky_basename(files.v[i]));
        put_u64(out + off + 16 + 256, 0);
        put_u64(out + off + SAF_HDR, (uint64_t)sizes[i]);
        size_t data_off = off + SAF_HDR + SAF_FILE_PRE;
        put_u64(out + off + SAF_HDR + 8, (uint64_t)data_off);
        if (sizes[i]) memcpy(out + data_off, blobs[i], sizes[i]);
    }

    if (sky_write_file(out_path, out, cursor) != 0)
        sky_die("cannot write %s", out_path);

    printf("SAF %s: %zu modules, %zu bytes\n", out_path, n, cursor);
    for (size_t i = 0; i < n; i++)
        printf("  %-48s %8zu\n", sky_basename(files.v[i]), sizes[i]);

    for (size_t i = 0; i < n; i++) free(blobs[i]);
    free(blobs);
    free(sizes);
    free(offsets);
    free(out);
    sky_strlist_free(&files);
    return 0;
}
