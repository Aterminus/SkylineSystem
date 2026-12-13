// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/raw2png.c —— PureDOOM 宿主测试帧转储：原始 RGBA -> PNG
 * ============================================================================
 * 用法：raw2png <src.raw> <dst.png> <width> <height>
 *
 * 源格式：w*h*4 字节 RGBA（每像素 4 字节）。输出是 8 位 RGBA（PNG color
 * type 6）、filter 0、带 zlib 封装的 PNG。PNG 压缩用自带的 fixed-Huffman
 * deflate（skyimg.h），不依赖外部 zlib。
 * ==========================================================================*/
#include "skytool.h"
#include "skyhash.h"
#include "skyimg.h"

int main(int argc, char **argv)
{
    if (argc != 5) {
        fprintf(stderr, "usage: %s <src.raw> <dst.png> <width> <height>\n", argv[0]);
        return 2;
    }
    const char *src = argv[1], *dst = argv[2];
    int w = atoi(argv[3]), h = atoi(argv[4]);
    if (w <= 0 || h <= 0) { fprintf(stderr, "bad dimensions\n"); return 2; }

    void *data;
    size_t n;
    if (sky_read_file(src, &data, &n) != 0) {
        fprintf(stderr, "cannot read %s\n", src);
        return 2;
    }
    size_t want = (size_t)w * (size_t)h * 4u;
    if (n < want) {
        fprintf(stderr, "%s: %zu bytes, expected %zu\n", src, n, want);
        free(data);
        return 2;
    }

    /* sky_png_write_rgba 自己会在每行前面补 filter 字节（恒为 0），这里直接把
     * RGBA 原始帧交过去。 */
    if (sky_png_write_rgba(dst, w, h, (const unsigned char *)data) != 0) {
        fprintf(stderr, "cannot write %s\n", dst);
        free(data);
        return 2;
    }
    free(data);
    printf("wrote %s (%dx%d)\n", dst, w, h);
    return 0;
}
