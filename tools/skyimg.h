// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/skyimg.h —— PPM(P6) 读 + PNG 写（替代 PIL + zlib.compress）
 * ============================================================================
 * 探针只需要两种图像能力：
 *   * 读 QEMU `screendump` 产出的 P6 PPM（带注释、带 maxval）
 *   * 把 RGBA 原始帧写成 PNG（raw2png 用）
 * PNG 侧自带一个 fixed-Huffman 的 deflate + zlib 封装，不依赖 zlib。
 * 帧缓冲这类数据有大片同色，LZ77 + fixed Huffman 能压到 1/10 以下；
 * 退一步用 stored block 也能出合法 PNG，但体积大十倍，不值得。
 * ==========================================================================*/
#ifndef _SKY_IMG_H_
#define _SKY_IMG_H_

#include <stdint.h>
#include <string.h>

/* ---- PPM ----------------------------------------------------------------- */

typedef struct {
    int            w, h;
    int            maxval;
    unsigned char *rgb;    /* w*h*3 */
} sky_ppm_t;

static void sky_ppm_free(sky_ppm_t *p) { free(p->rgb); p->rgb = NULL; }

/* 读 P6。成功返回 0。失败返回 -1。 */
int sky_ppm_read(const char *path, sky_ppm_t *out)
{
    void *blob;
    size_t n;
    if (sky_read_file(path, &blob, &n) != 0) return -1;
    const unsigned char *d = (const unsigned char *)blob;
    size_t i = 0;
    if (n < 2 || d[0] != 'P' || d[1] != '6') { free(blob); return -1; }
    i = 2;
    int fields[3];
    int nf = 0;
    while (nf < 3 && i < n) {
        while (i < n && (d[i] == ' ' || d[i] == '\t' || d[i] == '\n' ||
                         d[i] == '\r' || d[i] == '\f' || d[i] == '\v'))
            i++;
        if (i < n && d[i] == '#') {
            while (i < n && d[i] != '\n') i++;
            continue;
        }
        if (i >= n) break;
        int v = 0;
        int got = 0;
        while (i < n && d[i] >= '0' && d[i] <= '9') { v = v * 10 + (d[i] - '0'); i++; got = 1; }
        if (!got) { free(blob); return -1; }
        fields[nf++] = v;
    }
    if (nf < 3) { free(blob); return -1; }
    i++;   /* 头部最后一个空白 */
    out->w = fields[0];
    out->h = fields[1];
    out->maxval = fields[2];
    size_t need = (size_t)out->w * (size_t)out->h * 3u;
    if (i + need > n) { free(blob); return -1; }
    out->rgb = (unsigned char *)sky_xmalloc(need ? need : 1);
    memcpy(out->rgb, d + i, need);
    free(blob);
    return 0;
}

/* 由 PPM 头部推算完整文件应有的字节数（探针用它判断 screendump 是否写完）。
 * 头部未写完或不是 P6 时返回 0。 */
long long sky_ppm_expected_size(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char hdr[64];
    size_t got = fread(hdr, 1, sizeof hdr, f);
    fclose(f);
    if (got < 2 || hdr[0] != 'P' || hdr[1] != '6') return 0;

    size_t i = 2;
    int fields[3], nf = 0;
    while (nf < 3 && i < got) {
        while (i < got && (hdr[i] == ' ' || hdr[i] == '\t' || hdr[i] == '\n' ||
                           hdr[i] == '\r'))
            i++;
        if (i < got && hdr[i] == '#') {
            while (i < got && hdr[i] != '\n') i++;
            continue;
        }
        if (i >= got) break;
        int v = 0, any = 0;
        while (i < got && hdr[i] >= '0' && hdr[i] <= '9') { v = v * 10 + (hdr[i] - '0'); i++; any = 1; }
        if (!any) break;
        fields[nf++] = v;
    }
    if (nf < 3) return 0;
    /* 头部末尾恰好一个空白字节 */
    if (i >= got) return 0;
    return (long long)(i + 1) + 3LL * fields[0] * fields[1];
}

/* ---- 裁剪 / 亮度 / 差分 -------------------------------------------------- */

/* 裁剪出 (x0,y0,x1,y1) 的 RGB（越界自动钳）。返回 malloc 的 w*h*3。 */
unsigned char *sky_rgb_crop(const unsigned char *rgb, int w, int h,
                            int x0, int y0, int x1, int y1,
                            int *ow, int *oh)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    if (x1 <= x0 || y1 <= y0) { *ow = 0; *oh = 0; return (unsigned char *)sky_xmalloc(1); }
    *ow = x1 - x0;
    *oh = y1 - y0;
    unsigned char *o = (unsigned char *)sky_xmalloc((size_t)(*ow) * (size_t)(*oh) * 3u);
    for (int y = 0; y < *oh; y++)
        memcpy(o + (size_t)y * (size_t)(*ow) * 3u,
               rgb + ((size_t)(y0 + y) * (size_t)w + (size_t)x0) * 3u,
               (size_t)(*ow) * 3u);
    return o;
}

/* RGB -> 灰度（PIL "L" 的整数近似：L = R*299/1000 + G*587/1000 + B*114/1000）。
 * 探针只拿它和阈值比，不要求与 PIL 逐位相同。 */
void sky_rgb_to_gray(const unsigned char *rgb, size_t npix, unsigned char *out)
{
    for (size_t i = 0; i < npix; i++) {
        unsigned r = rgb[i * 3], g = rgb[i * 3 + 1], b = rgb[i * 3 + 2];
        out[i] = (unsigned char)((r * 299u + g * 587u + b * 114u) / 1000u);
    }
}

/* 两张同尺寸灰度图的逐像素差（|a-b|）。 */
void sky_gray_diff(const unsigned char *a, const unsigned char *b, size_t npix,
                   unsigned char *out)
{
    for (size_t i = 0; i < npix; i++) {
        int d = (int)a[i] - (int)b[i];
        out[i] = (unsigned char)(d < 0 ? -d : d);
    }
}

/* 阈值化：v < level -> 255，否则 0（对应 PIL .point(LUT)）。 */
void sky_gray_threshold_lt(const unsigned char *in, size_t n, int level,
                           unsigned char *out)
{
    for (size_t i = 0; i < n; i++) out[i] = (in[i] < level) ? 255 : 0;
}

void sky_gray_threshold_ge(const unsigned char *in, size_t n, int level,
                           unsigned char *out)
{
    for (size_t i = 0; i < n; i++) out[i] = (in[i] >= level) ? 255 : 0;
}

/* 灰度图里非零像素的包围盒。返回 1 = 找到了（box 填 x0,y0,x1,y1，
 * 与 PIL getbbox 一致：x1/y1 是不含的右/下界）。 */
int sky_gray_bbox(const unsigned char *g, int w, int h,
                  int *x0, int *y0, int *x1, int *y1)
{
    int bx0 = 1 << 30, by0 = 1 << 30, bx1 = -1, by1 = -1;
    for (int y = 0; y < h; y++) {
        const unsigned char *row = g + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            if (!row[x]) continue;
            if (x < bx0) bx0 = x;
            if (x > bx1) bx1 = x;
            if (y < by0) by0 = y;
            if (y > by1) by1 = y;
        }
    }
    if (bx1 < 0) return 0;
    *x0 = bx0; *y0 = by0; *x1 = bx1 + 1; *y1 = by1 + 1;
    return 1;
}

/* ---- PNG ----------------------------------------------------------------- */

/* 位写入器：deflate 是 LSB-first 的比特流。 */
typedef struct {
    sky_buf_t *out;
    uint32_t   acc;
    int        nbits;
} sky_bitw_t;

static void sky_bw_put(sky_bitw_t *w, uint32_t val, int nbits)
{
    w->acc |= (val & ((1u << nbits) - 1u)) << w->nbits;
    w->nbits += nbits;
    while (w->nbits >= 8) {
        sky_buf_putc(w->out, (int)(w->acc & 0xFFu));
        w->acc >>= 8;
        w->nbits -= 8;
    }
}

static void sky_bw_flush(sky_bitw_t *w)
{
    while (w->nbits > 0) {
        sky_buf_putc(w->out, (int)(w->acc & 0xFFu));
        w->acc >>= 8;
        w->nbits -= 8;
    }
    w->acc = 0;
    w->nbits = 0;
}

/* Huffman 码是 MSB-first 定义的，要反着写进 LSB-first 的流。 */
static uint32_t sky_rev_bits(uint32_t v, int n)
{
    uint32_t r = 0;
    for (int i = 0; i < n; i++) {
        r = (r << 1) | (v & 1u);
        v >>= 1;
    }
    return r;
}

static void sky_put_lit(sky_bitw_t *w, int lit)
{
    if (lit < 144)      sky_bw_put(w, sky_rev_bits(0x30u + (uint32_t)lit, 8), 8);
    else if (lit < 256) sky_bw_put(w, sky_rev_bits(0x190u + (uint32_t)(lit - 144), 9), 9);
    else if (lit < 280) sky_bw_put(w, sky_rev_bits((uint32_t)(lit - 256), 7), 7);
    else                sky_bw_put(w, sky_rev_bits(0xC0u + (uint32_t)(lit - 280), 8), 8);
}

static const int sky_len_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59,
    67, 83, 99, 115, 131, 163, 195, 227, 258
};
static const int sky_len_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
    4, 4, 4, 4, 5, 5, 5, 5, 0
};
static const int sky_dist_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513,
    769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};
static const int sky_dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8,
    9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

static void sky_put_match(sky_bitw_t *w, int len, int dist)
{
    int lc = 28;
    for (int i = 0; i < 29; i++) {
        if (len < sky_len_base[i] + (1 << sky_len_extra[i])) { lc = i; break; }
    }
    sky_put_lit(w, 257 + lc);
    if (sky_len_extra[lc])
        sky_bw_put(w, (uint32_t)(len - sky_len_base[lc]), sky_len_extra[lc]);

    int dc = 29;
    for (int i = 0; i < 30; i++) {
        if (dist < sky_dist_base[i] + (1 << sky_dist_extra[i])) { dc = i; break; }
    }
    sky_bw_put(w, sky_rev_bits((uint32_t)dc, 5), 5);
    if (sky_dist_extra[dc])
        sky_bw_put(w, (uint32_t)(dist - sky_dist_base[dc]), sky_dist_extra[dc]);
}

/* 贪心 LZ77 + fixed Huffman，产出一个 zlib 流（0x78 0x01 头 + deflate + adler32）。
 * 窗口 32 KiB，hash 表 4096 项。 */
void sky_zlib_compress(const unsigned char *src, size_t n, sky_buf_t *out)
{
    static const int HASH_BITS = 12;
    static const int HASH_SIZE = 1 << 12;
    int *head = (int *)sky_xmalloc(sizeof(int) * (size_t)HASH_SIZE);
    for (int i = 0; i < HASH_SIZE; i++) head[i] = -1;

    sky_buf_putc(out, 0x78);
    sky_buf_putc(out, 0x01);

    sky_bitw_t w;
    w.out = out; w.acc = 0; w.nbits = 0;
    sky_bw_put(&w, 1, 1);    /* BFINAL */
    sky_bw_put(&w, 1, 2);    /* BTYPE = fixed Huffman */

    size_t i = 0, anchor = 0;
    while (i + 3 <= n) {
        uint32_t h = ((uint32_t)src[i] << 16) ^ ((uint32_t)src[i + 1] << 8) ^ src[i + 2];
        h = (h * 2654435761u) >> (32 - HASH_BITS);
        int cand = head[h];
        head[h] = (int)i;

        int best_len = 0, best_dist = 0;
        if (cand >= 0 && (size_t)cand < i && i - (size_t)cand <= 32768u) {
            int maxlen = (int)(n - i);
            if (maxlen > 258) maxlen = 258;
            int l = 0;
            while (l < maxlen && src[cand + l] == src[i + l]) l++;
            if (l >= 3) { best_len = l; best_dist = (int)(i - (size_t)cand); }
        }

        if (best_len >= 3) {
            for (size_t k = anchor; k < i; k++) sky_put_lit(&w, src[k]);
            sky_put_match(&w, best_len, best_dist);
            /* 把跳过的位置也塞进 hash 表，否则长匹配之后会丢候选 */
            for (int k = 1; k < best_len && i + (size_t)k + 3 <= n; k++) {
                size_t p = i + (size_t)k;
                uint32_t h2 = ((uint32_t)src[p] << 16) ^ ((uint32_t)src[p + 1] << 8) ^ src[p + 2];
                h2 = (h2 * 2654435761u) >> (32 - HASH_BITS);
                head[h2] = (int)p;
            }
            i += (size_t)best_len;
            anchor = i;
            continue;
        }
        i++;
    }
    for (size_t k = anchor; k < n; k++) sky_put_lit(&w, src[k]);
    sky_put_lit(&w, 256);    /* end of block */
    sky_bw_flush(&w);

    uint32_t ad = sky_adler32(1u, src, n);
    sky_buf_putc(out, (int)((ad >> 24) & 0xFFu));
    sky_buf_putc(out, (int)((ad >> 16) & 0xFFu));
    sky_buf_putc(out, (int)((ad >> 8) & 0xFFu));
    sky_buf_putc(out, (int)(ad & 0xFFu));
    free(head);
}

static void sky_png_chunk(sky_buf_t *out, const char *type, const void *data,
                          size_t n)
{
    unsigned char be[4];
    be[0] = (unsigned char)((n >> 24) & 0xFF);
    be[1] = (unsigned char)((n >> 16) & 0xFF);
    be[2] = (unsigned char)((n >> 8) & 0xFF);
    be[3] = (unsigned char)(n & 0xFF);
    sky_buf_put(out, be, 4);
    sky_buf_put(out, type, 4);
    if (n) sky_buf_put(out, data, n);
    uint32_t crc = sky_crc32(0u, type, 4);
    if (n) crc = sky_crc32(crc, data, n);
    be[0] = (unsigned char)((crc >> 24) & 0xFF);
    be[1] = (unsigned char)((crc >> 16) & 0xFF);
    be[2] = (unsigned char)((crc >> 8) & 0xFF);
    be[3] = (unsigned char)(crc & 0xFF);
    sky_buf_put(out, be, 4);
}

/* 把 w*h 的 RGBA 原始帧写成 PNG（8bit、color type 6、filter 0）。 */
int sky_png_write_rgba(const char *path, int w, int h, const unsigned char *rgba)
{
    size_t stride = (size_t)w * 4u;
    unsigned char *raw = (unsigned char *)sky_xmalloc((stride + 1u) * (size_t)h);
    for (int y = 0; y < h; y++) {
        raw[(stride + 1u) * (size_t)y] = 0;   /* filter: None */
        memcpy(raw + (stride + 1u) * (size_t)y + 1u, rgba + stride * (size_t)y, stride);
    }

    sky_buf_t out;
    sky_buf_init(&out);
    static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    sky_buf_put(&out, sig, 8);

    unsigned char ihdr[13];
    ihdr[0] = (unsigned char)((w >> 24) & 0xFF);
    ihdr[1] = (unsigned char)((w >> 16) & 0xFF);
    ihdr[2] = (unsigned char)((w >> 8) & 0xFF);
    ihdr[3] = (unsigned char)(w & 0xFF);
    ihdr[4] = (unsigned char)((h >> 24) & 0xFF);
    ihdr[5] = (unsigned char)((h >> 16) & 0xFF);
    ihdr[6] = (unsigned char)((h >> 8) & 0xFF);
    ihdr[7] = (unsigned char)(h & 0xFF);
    ihdr[8] = 8;    /* bit depth */
    ihdr[9] = 6;    /* color type: RGBA */
    ihdr[10] = 0;   /* compression */
    ihdr[11] = 0;   /* filter */
    ihdr[12] = 0;   /* interlace */
    sky_png_chunk(&out, "IHDR", ihdr, sizeof ihdr);

    sky_buf_t z;
    sky_buf_init(&z);
    sky_zlib_compress(raw, (stride + 1u) * (size_t)h, &z);
    sky_png_chunk(&out, "IDAT", z.p, z.len);
    sky_buf_free(&z);
    sky_png_chunk(&out, "IEND", NULL, 0);

    int rc = sky_write_file(path, out.p, out.len);
    sky_buf_free(&out);
    free(raw);
    return rc;
}

#endif /* _SKY_IMG_H_ */
