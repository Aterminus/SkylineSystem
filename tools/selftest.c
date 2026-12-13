// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/selftest.c —— tools/ 公共头的自检
 * ============================================================================
 * 这些公共头全部是自带的替代实现（正则 / 哈希 / PNG / 进程 / RNG），一旦写错
 * 探针会**静默**给出错答案：正则匹配不上只会让门禁超时，哈希错只会让延迟判据
 * 失灵。所以每次 `make check` 都用公开的已知向量核一遍。
 *
 * 覆盖：
 *   1. crc32 / adler32 / md5 / sha256 的标准测试向量
 *   2. 正则：字面量、字符类、量词、交替、捕获组、(?i)、锚点外的最左匹配
 *   3. PPM 读写往返 + expected_size
 *   4. PNG 写出后回读 chunk 结构 / CRC / zlib 头 + adler32
 *   5. RNG 确定性 + 分布形状（均值/方差粗检）
 *   6. 动态缓冲 / 路径 / 字符串集合
 * ==========================================================================*/
#include "skytool.h"
#include "skyhash.h"
#include "skyrng.h"
#include "skyregex.h"
#include "skyimg.h"

static int fails = 0;
static int checks = 0;

static void ok(int cond, const char *what)
{
    checks++;
    if (!cond) { fails++; printf("  FAIL %s\n", what); }
}

static void ok_eq_str(const char *got, const char *want, const char *what)
{
    checks++;
    if (!got || strcmp(got, want)) {
        fails++;
        printf("  FAIL %s\n       got  %s\n       want %s\n",
               what, got ? got : "(null)", want);
    }
}

static void ok_eq_ll(long long got, long long want, const char *what)
{
    checks++;
    if (got != want) {
        fails++;
        printf("  FAIL %s: got %lld want %lld\n", what, got, want);
    }
}

/* ---- 1. 哈希 -------------------------------------------------------------- */

static void t_hash(void)
{
    const char *s = "123456789";
    ok(sky_crc32(0u, s, 9) == 0xCBF43926u, "crc32(\"123456789\") == 0xCBF43926");
    ok(sky_adler32(1u, s, 9) == 0x091E01DEu, "adler32(\"123456789\") == 0x091E01DE");
    ok(sky_adler32(1u, "", 0) == 1u, "adler32(\"\") == 1");

    char *m = sky_md5_hex("abc", 3);
    ok_eq_str(m, "900150983cd24fb0d6963f7d28e17f72", "md5(\"abc\")");
    free(m);
    m = sky_md5_hex("", 0);
    ok_eq_str(m, "d41d8cd98f00b204e9800998ecf8427e", "md5(\"\")");
    free(m);
    /* 56 字节：刚好跨过 448 bit 边界，走"补两个 block"分支 */
    const char *long56 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    m = sky_md5_hex(long56, strlen(long56));
    ok_eq_str(m, "8215ef0796a20bcaaae116d3876c664a", "md5(56-byte msg)");
    free(m);
    /* 64 字节整 block */
    const char *long64 = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    m = sky_md5_hex(long64, 64);
    ok_eq_str(m, "fe3a1ff59f3b89b2ad3d33f08984874b", "md5(64-byte msg)");
    free(m);

    char *h = sky_sha256_hex("abc", 3);
    ok_eq_str(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
              "sha256(\"abc\")");
    free(h);
    h = sky_sha256_hex("", 0);
    ok_eq_str(h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
              "sha256(\"\")");
    free(h);
    h = sky_sha256_hex(long56, strlen(long56));
    ok_eq_str(h, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
              "sha256(56-byte msg)");
    free(h);

    /* 分块喂入必须和一次性喂入一致 */
    sky_sha256_t c;
    unsigned char dg[32], dg2[32];
    sky_sha256_init(&c);
    sky_sha256_update(&c, "ab", 2);
    sky_sha256_update(&c, "c", 1);
    sky_sha256_final(&c, dg);
    sky_sha256_init(&c);
    sky_sha256_update(&c, "abc", 3);
    sky_sha256_final(&c, dg2);
    ok(!memcmp(dg, dg2, 32), "sha256 streaming == one-shot");

    sky_md5_t mc;
    unsigned char mg[16], mg2[16];
    sky_md5_init(&mc);
    sky_md5_update(&mc, "a", 1);
    sky_md5_update(&mc, "bc", 2);
    sky_md5_final(&mc, mg);
    sky_md5_init(&mc);
    sky_md5_update(&mc, "abc", 3);
    sky_md5_final(&mc, mg2);
    ok(!memcmp(mg, mg2, 16), "md5 streaming == one-shot");
}

/* ---- 2. 正则 -------------------------------------------------------------- */

static void t_regex(void)
{
    sky_rx_t *rx;
    sky_rx_match_t m;

    rx = sky_rx_compile("abc");
    ok(sky_rx_search(rx, "xxabcxx", &m), "literal matches");
    ok_eq_ll(m.start, 2, "literal start");
    ok_eq_ll(m.end, 5, "literal end");
    ok(!sky_rx_search(rx, "abXc", NULL), "literal rejects");
    sky_rx_free(rx);

    rx = sky_rx_compile("a.c");
    ok(sky_rx_search(rx, "abc", NULL), "dot matches");
    ok(!sky_rx_search(rx, "ac", NULL), "dot needs one char");
    sky_rx_free(rx);

    rx = sky_rx_compile("[0-9]+");
    ok(sky_rx_search(rx, "x=42;", &m), "class+ matches");
    ok_eq_ll(m.start, 2, "class+ start");
    ok_eq_ll(m.end, 4, "class+ greedy end");
    ok_eq_ll((long long)sky_rx_count(rx, "1 22 333"), 3, "class+ count");
    sky_rx_free(rx);

    rx = sky_rx_compile("[^abc]+");
    ok(sky_rx_search(rx, "abcd", &m), "negated class matches");
    /* "abcd" 里只有 'd' 不在集合内，最左匹配落在下标 3 */
    ok_eq_ll(m.start, 3, "negated class start");
    ok_eq_ll(m.end, 4, "negated class end");
    sky_rx_free(rx);

    rx = sky_rx_compile("\\d\\w\\s");
    ok(sky_rx_search(rx, "9a ", NULL), "\\d\\w\\s matches");
    ok(!sky_rx_search(rx, "9a", NULL), "\\d\\w\\s needs all three");
    sky_rx_free(rx);

    rx = sky_rx_compile("ab*c");
    ok(sky_rx_search(rx, "ac", NULL), "star zero");
    ok(sky_rx_search(rx, "abbbc", NULL), "star many");
    ok(!sky_rx_search(rx, "abbb", NULL), "star needs tail");
    sky_rx_free(rx);

    rx = sky_rx_compile("ab?c");
    ok(sky_rx_search(rx, "ac", NULL), "quest zero");
    ok(sky_rx_search(rx, "abc", NULL), "quest one");
    sky_rx_free(rx);

    rx = sky_rx_compile("a(b|c)d");
    ok(sky_rx_search(rx, "abd", &m), "alt left");
    char *g = sky_rx_group("abd", &m, 1);
    ok_eq_str(g, "b", "alt capture left");
    free(g);
    ok(sky_rx_search(rx, "acd", &m), "alt right");
    g = sky_rx_group("acd", &m, 1);
    ok_eq_str(g, "c", "alt capture right");
    free(g);
    sky_rx_free(rx);

    rx = sky_rx_compile("(?:ab)+c");
    ok(sky_rx_search(rx, "ababc", NULL), "non-capturing group +");
    ok(!sky_rx_search(rx, "c", NULL), "non-capturing group + needs one");
    sky_rx_free(rx);

    rx = sky_rx_compile("(?:ab)*c");
    ok(sky_rx_search(rx, "ababc", NULL), "non-capturing group * many");
    ok(sky_rx_search(rx, "c", NULL), "non-capturing group zero");
    sky_rx_free(rx);

    rx = sky_rx_compile("\\[dosvm\\] trip OK: cpu=([0-9]+) gen=([0-9]+)");
    const char *line = "[dosvm] trip OK: cpu=3 gen=12 trips=4";
    ok(sky_rx_search(rx, line, &m), "kernel-style pattern matches");
    ok_eq_ll(sky_rx_group_int(line, &m, 1, -1), 3, "group 1");
    ok_eq_ll(sky_rx_group_int(line, &m, 2, -1), 12, "group 2");
    sky_rx_free(rx);

    rx = sky_rx_compile("(?i)(panic|STALL)");
    ok(sky_rx_search(rx, "KERNEL PANIC", NULL), "(?i) uppercase");
    ok(sky_rx_search(rx, "stall watchdog", NULL), "(?i) lowercase");
    ok(!sky_rx_search(rx, "all good", NULL), "(?i) rejects");
    sky_rx_free(rx);

    /* 贪婪 + 回溯：a.*b 在 "aXbYb" 上应吃到最后一个 b */
    rx = sky_rx_compile("a.*b");
    ok(sky_rx_search(rx, "aXbYb", &m), "greedy backtrack matches");
    ok_eq_ll(m.end, 5, "greedy takes last b");
    sky_rx_free(rx);

    /* 捕获组未参与时返回 NULL */
    rx = sky_rx_compile("(a)|(b)");
    ok(sky_rx_search(rx, "a", &m), "alt capture alt-branch");
    ok(sky_rx_group("a", &m, 2) == NULL, "unparticipating group is NULL");
    sky_rx_free(rx);

    /* 语法错误要返回 NULL 而不是崩溃 */
    ok(sky_rx_compile("a(") == NULL, "unbalanced paren rejected");
    ok(sky_rx_compile("[abc") == NULL, "unterminated class rejected");
    ok(sky_rx_compile("a**") == NULL, "double star rejected");

    /* findall 语义：不重叠 */
    rx = sky_rx_compile("aa");
    ok_eq_ll((long long)sky_rx_count(rx, "aaaa"), 2, "non-overlapping count");
    sky_rx_free(rx);

    rx = sky_rx_compile("\\[notepad\\] len=([0-9]+) lines=([0-9]+)");
    const char *two = "[notepad] len=1 lines=1\n[notepad] len=61 lines=2\n";
    char *last = sky_rx_last_group(rx, two, 1);
    ok_eq_str(last, "61", "last group");
    free(last);
    last = sky_rx_last_group(rx, two, 2);
    ok_eq_str(last, "2", "last group 2");
    free(last);
    sky_rx_free(rx);
}

/* ---- 3. PPM --------------------------------------------------------------- */

static void t_ppm(void)
{
    char path[256];
    snprintf(path, sizeof path, ".sky_selftest_%d.ppm", (int)getpid());

    const int W = 7, H = 5;
    sky_buf_t b;
    sky_buf_init(&b);
    sky_buf_printf(&b, "P6\n# a comment\n%d %d\n255\n", W, H);
    for (int i = 0; i < W * H; i++) {
        unsigned char px[3] = { (unsigned char)(i * 3), (unsigned char)(i * 5),
                                (unsigned char)(i * 7) };
        sky_buf_put(&b, px, 3);
    }
    long long want = (long long)b.len;
    ok(sky_write_file(path, b.p, b.len) == 0, "ppm written");
    ok_eq_ll(sky_ppm_expected_size(path), want, "ppm_expected_size");

    sky_ppm_t img;
    ok(sky_ppm_read(path, &img) == 0, "ppm read");
    ok_eq_ll(img.w, W, "ppm w");
    ok_eq_ll(img.h, H, "ppm h");
    ok_eq_ll(img.maxval, 255, "ppm maxval");
    int same = 1;
    for (int i = 0; i < W * H && same; i++) {
        const unsigned char *px = (const unsigned char *)b.p + (b.len - (size_t)W * H * 3u)
                                  + (size_t)i * 3u;
        if (memcmp(img.rgb + (size_t)i * 3u, px, 3)) same = 0;
    }
    ok(same, "ppm payload round-trip");

    /* 裁剪 */
    int ow, oh;
    unsigned char *crop = sky_rgb_crop(img.rgb, W, H, 2, 1, 5, 4, &ow, &oh);
    ok_eq_ll(ow, 3, "crop w");
    ok_eq_ll(oh, 3, "crop h");
    const unsigned char *src = img.rgb + ((size_t)1 * W + 2) * 3u;
    ok(!memcmp(crop, src, 3), "crop first pixel");
    free(crop);

    /* 越界钳制 */
    crop = sky_rgb_crop(img.rgb, W, H, -5, -5, 999, 999, &ow, &oh);
    ok_eq_ll(ow, W, "crop clamp w");
    ok_eq_ll(oh, H, "crop clamp h");
    free(crop);

    /* 灰度 / 阈值 / 包围盒 */
    unsigned char gray[35], gray2[35], mask[35];
    sky_rgb_to_gray(img.rgb, (size_t)W * H, gray);
    ok(gray[0] == 0, "gray of black");
    sky_gray_diff(gray, gray, (size_t)W * H, gray2);
    ok_eq_ll(gray2[0], 0, "diff of identical");
    sky_gray_threshold_lt(gray, (size_t)W * H, 128, mask);
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    ok(sky_gray_bbox(mask, W, H, &x0, &y0, &x1, &y1), "bbox found");
    ok(x0 >= 0 && x1 <= W && y0 >= 0 && y1 <= H, "bbox in range");

    sky_ppm_free(&img);
    sky_buf_free(&b);
    remove(path);
}

/* ---- 4. PNG --------------------------------------------------------------- */

static void t_png(void)
{
    char path[256];
    snprintf(path, sizeof path, ".sky_selftest_%d.png", (int)getpid());

    const int W = 16, H = 8;
    unsigned char *rgba = (unsigned char *)sky_xmalloc((size_t)W * H * 4u);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            unsigned char *p = rgba + ((size_t)y * W + x) * 4u;
            /* 大片同色 + 一条对角线，顺带压一压 LZ77 */
            p[0] = (unsigned char)((x == y) ? 255 : 0);
            p[1] = 0x20;
            p[2] = (unsigned char)((y & 1) ? 0x40 : 0x10);
            p[3] = 0xFF;
        }
    ok(sky_png_write_rgba(path, W, H, rgba) == 0, "png written");

    void *blob;
    size_t n;
    ok(sky_read_file(path, &blob, &n) == 0, "png readable");
    const unsigned char *d = (const unsigned char *)blob;
    static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    ok(n > 8 && !memcmp(d, sig, 8), "png signature");

    /* 逐 chunk 走一遍：长度 / 类型 / CRC */
    size_t pos = 8;
    int saw_ihdr = 0, saw_idat = 0, saw_iend = 0;
    int idat_ok = 0;
    while (pos + 12 <= n) {
        uint32_t len = ((uint32_t)d[pos] << 24) | ((uint32_t)d[pos + 1] << 16) |
                       ((uint32_t)d[pos + 2] << 8) | (uint32_t)d[pos + 3];
        const char *type = (const char *)d + pos + 4;
        if (pos + 12 + len > n) break;
        uint32_t crc_want = ((uint32_t)d[pos + 8 + len] << 24) |
                            ((uint32_t)d[pos + 9 + len] << 16) |
                            ((uint32_t)d[pos + 10 + len] << 8) |
                            (uint32_t)d[pos + 11 + len];
        uint32_t crc = sky_crc32(0u, d + pos + 4, len + 4u);
        ok(crc == crc_want, "png chunk crc");
        if (!memcmp(type, "IHDR", 4)) {
            saw_ihdr = 1;
            uint32_t w = ((uint32_t)d[pos + 8] << 24) | ((uint32_t)d[pos + 9] << 16) |
                         ((uint32_t)d[pos + 10] << 8) | (uint32_t)d[pos + 11];
            uint32_t h = ((uint32_t)d[pos + 12] << 24) | ((uint32_t)d[pos + 13] << 16) |
                         ((uint32_t)d[pos + 14] << 8) | (uint32_t)d[pos + 15];
            ok_eq_ll(w, W, "ihdr w");
            ok_eq_ll(h, H, "ihdr h");
            ok(d[pos + 16] == 8, "ihdr bit depth 8");
            ok(d[pos + 17] == 6, "ihdr color type 6");
        } else if (!memcmp(type, "IDAT", 4)) {
            saw_idat = 1;
            const unsigned char *z = d + pos + 8;
            if (len >= 6) {
                ok(z[0] == 0x78, "zlib CMF");
                ok(((unsigned)z[0] * 256u + z[1]) % 31u == 0, "zlib header check");
                uint32_t ad = ((uint32_t)z[len - 4] << 24) | ((uint32_t)z[len - 3] << 16) |
                              ((uint32_t)z[len - 2] << 8) | (uint32_t)z[len - 1];
                uint32_t want_ad = sky_adler32(1u, NULL, 0);
                /* 用未压缩的原始 scanline 复算 adler32：每行 1 字节 filter + W*4 */
                sky_buf_t raw;
                sky_buf_init(&raw);
                for (int y = 0; y < H; y++) {
                    sky_buf_putc(&raw, 0);
                    sky_buf_put(&raw, rgba + (size_t)y * W * 4u, (size_t)W * 4u);
                }
                want_ad = sky_adler32(1u, raw.p, raw.len);
                sky_buf_free(&raw);
                ok(ad == want_ad, "zlib adler32 matches raw scanlines");
                idat_ok = 1;
            }
        } else if (!memcmp(type, "IEND", 4)) {
            saw_iend = 1;
        }
        pos += 12 + len;
    }
    ok(saw_ihdr, "IHDR present");
    ok(saw_idat, "IDAT present");
    ok(idat_ok, "IDAT zlib header sane");
    ok(saw_iend, "IEND present");
    ok_eq_ll((long long)pos, (long long)n, "png chunk chain covers file");

    free(blob);
    free(rgba);
    remove(path);
}

/* ---- 5. RNG --------------------------------------------------------------- */

static void t_rng(void)
{
    sky_rng_t a, b;
    sky_rng_seed(&a, 12345);
    sky_rng_seed(&b, 12345);
    int same = 1;
    for (int i = 0; i < 64; i++)
        if (sky_rng_next(&a) != sky_rng_next(&b)) same = 0;
    ok(same, "rng deterministic for same seed");

    sky_rng_seed(&a, 1);
    sky_rng_seed(&b, 2);
    ok(sky_rng_next(&a) != sky_rng_next(&b), "rng differs across seeds");

    /* uniform 落在 [0,1) */
    sky_rng_seed(&a, 7);
    int in_range = 1;
    double sum = 0;
    for (int i = 0; i < 20000; i++) {
        double u = sky_rng_uniform(&a);
        if (!(u >= 0.0 && u < 1.0)) in_range = 0;
        sum += u;
    }
    ok(in_range, "uniform in [0,1)");
    ok(sum / 20000.0 > 0.48 && sum / 20000.0 < 0.52, "uniform mean ~0.5");

    /* normal 均值 0、方差 1 */
    double m = 0, v = 0;
    for (int i = 0; i < 20000; i++) {
        double x = sky_rng_normal(&a);
        m += x;
        v += x * x;
    }
    m /= 20000.0;
    v = v / 20000.0 - m * m;
    ok(m > -0.05 && m < 0.05, "normal mean ~0");
    ok(v > 0.9 && v < 1.1, "normal var ~1");

    /* poisson 均值 ~ lambda（两条路径都测：Knuth 与正态近似） */
    double pm = 0;
    for (int i = 0; i < 20000; i++) pm += (double)sky_rng_poisson(&a, 4.0);
    pm /= 20000.0;
    ok(pm > 3.8 && pm < 4.2, "poisson(4) mean ~4");
    pm = 0;
    for (int i = 0; i < 20000; i++) pm += (double)sky_rng_poisson(&a, 60.0);
    pm /= 20000.0;
    ok(pm > 57.0 && pm < 63.0, "poisson(60) mean ~60");

    /* gamma(shape=2, scale=1) 均值 2 */
    double gm = 0;
    for (int i = 0; i < 20000; i++) gm += sky_rng_gamma(&a, 2.0, 1.0);
    gm /= 20000.0;
    ok(gm > 1.85 && gm < 2.15, "gamma(2,1) mean ~2");
    /* shape < 1 走提升分支 */
    gm = 0;
    for (int i = 0; i < 20000; i++) gm += sky_rng_gamma(&a, 0.5, 1.0);
    gm /= 20000.0;
    ok(gm > 0.42 && gm < 0.58, "gamma(0.5,1) mean ~0.5");

    /* 加权抽样 */
    {
        double w[3] = { 0.0, 1.0, 0.0 };
        int all1 = 1;
        for (int i = 0; i < 200; i++)
            if (sky_rng_choice(&a, w, 3) != 1) all1 = 0;
        ok(all1, "choice honours weights");
        double w2[3] = { 1.0, 0.0, 0.0 };
        int all0 = 1;
        for (int i = 0; i < 200; i++)
            if (sky_rng_choice(&a, w2, 3) != 0) all0 = 0;
        ok(all0, "choice picks first when only weight");
    }

    /* 洗牌是排列 */
    {
        int64_t v2[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };
        sky_rng_shuffle(&a, v2, 8);
        unsigned seen = 0;
        for (int i = 0; i < 8; i++) seen |= (1u << v2[i]);
        ok(seen == 0xFFu, "shuffle is a permutation");
    }

    /* sample 不放回 */
    {
        int64_t out[5];
        sky_rng_sample(&a, 20, 5, out);
        int64_t seen[20] = { 0 };
        int distinct = 1;
        for (int i = 0; i < 5; i++) {
            if (out[i] < 0 || out[i] >= 20) { distinct = 0; break; }
            if (seen[out[i]]) { distinct = 0; break; }
            seen[out[i]] = 1;
        }
        ok(distinct, "sample without replacement");
    }
}

/* ---- 6. 基础设施 ---------------------------------------------------------- */

static void t_misc(void)
{
    /* 动态缓冲 */
    sky_buf_t b;
    sky_buf_init(&b);
    for (int i = 0; i < 1000; i++) sky_buf_printf(&b, "%d,", i);
    ok(b.len > 2000, "buf grew");
    ok(b.p[b.len] == 0, "buf NUL terminated");
    sky_buf_free(&b);

    /* 路径 */
    char *j = sky_path_join("/a/b", "c");
    ok_eq_str(j, "/a/b/c", "path_join adds slash");
    free(j);
    j = sky_path_join("/a/b/", "c");
    ok_eq_str(j, "/a/b/c", "path_join no double slash");
    free(j);
    char *d = sky_dirname("/a/b/c.txt");
    ok_eq_str(d, "/a/b", "dirname");
    free(d);
    d = sky_dirname("c.txt");
    ok_eq_str(d, ".", "dirname of bare name");
    free(d);
    ok_eq_str(sky_basename("/a/b/c.txt"), "c.txt", "basename");
    j = sky_path_normalize("/a/./b/../c");
    ok_eq_str(j, "/a/c", "path_normalize");
    free(j);

    /* 字符串集合 */
    sky_strset_t s;
    sky_strset_init(&s);
    ok(sky_strset_add(&s, "b") == 1, "set add new");
    ok(sky_strset_add(&s, "a") == 1, "set add new 2");
    ok(sky_strset_add(&s, "b") == 0, "set add dup");
    ok(sky_strset_has(&s, "a"), "set has a");
    ok(!sky_strset_has(&s, "z"), "set lacks z");
    for (int i = 0; i < 200; i++) {
        char k[32];
        snprintf(k, sizeof k, "k%d", i);
        sky_strset_add(&s, k);
    }
    ok_eq_ll((long long)s.n, 202, "set count after bulk");
    ok(sky_strset_has(&s, "k199"), "set kept far key after growth");
    sky_strlist_t l;
    sky_strlist_init(&l);
    sky_strset_sorted(&s, &l);
    ok_eq_ll((long long)l.n, 202, "sorted export count");
    int sorted = 1;
    for (size_t i = 1; i < l.n; i++)
        if (strcmp(l.v[i - 1], l.v[i]) > 0) sorted = 0;
    ok(sorted, "sorted export is sorted");
    sky_strlist_free(&l);
    sky_strset_free(&s);

    /* 字符串小工具 */
    ok(sky_str_endswith("abc.txt", ".txt"), "endswith");
    ok(!sky_str_endswith("abc.txt", ".c"), "endswith neg");
    ok(sky_str_startswith("abc", "ab"), "startswith");
    ok_eq_ll((long long)sky_str_count("aaab", "a"), 3, "count");
    ok_eq_ll((long long)sky_str_count("aaaa", "aa"), 2, "count non-overlapping");
    ok(sky_stristr("ABCdef", "bcd") != NULL, "stristr");
    ok_eq_ll(sky_atoll("123", -1), 123, "atoll");
    ok_eq_ll(sky_atoll("abc", -1), -1, "atoll fallback");
    ok(sky_atof("1.5", 0.0) == 1.5, "atof");

    /* 文件往返 */
    char path[256];
    snprintf(path, sizeof path, ".sky_selftest_%d.txt", (int)getpid());
    ok(sky_write_file(path, "hello\n", 6) == 0, "write file");
    ok_eq_ll(sky_file_size(path), 6, "file size");
    char *t = sky_read_text(path);
    ok_eq_str(t, "hello\n", "read text");
    free(t);
    ok(sky_truncate(path) == 0, "truncate");
    ok_eq_ll(sky_file_size(path), 0, "truncated size");
    remove(path);

    /* asprintf */
    char *a = NULL;
    sky_asprintf(&a, "%s-%d", "x", 7);
    ok_eq_str(a, "x-7", "asprintf");
    free(a);

    /* 参数解析 */
    {
        char *val = NULL;
        int flag = 0;
        sky_args_t ar;
        sky_args_init(&ar);
        sky_args_opt(&ar, "--val", &val, NULL);
        sky_args_opt(&ar, "--flag", NULL, &flag);
        char *av[] = { (char *)"prog", (char *)"--flag", (char *)"--val",
                       (char *)"9", (char *)"pos" };
        sky_args_parse(&ar, 5, av);
        ok(flag == 1, "args flag");
        ok_eq_str(val, "9", "args value");
        ok_eq_ll((long long)sky_args_pos_count(&ar), 1, "args pos count");
        ok_eq_str(sky_args_pos(&ar, 0), "pos", "args pos");
        sky_args_free(&ar);
    }
    {
        char *val = NULL;
        sky_args_t ar;
        sky_args_init(&ar);
        sky_args_opt(&ar, "--val", &val, NULL);
        char *av[] = { (char *)"prog", (char *)"--val=7" };
        sky_args_parse(&ar, 2, av);
        ok_eq_str(val, "7", "args --key=value");
        sky_args_free(&ar);
    }
}

int main(void)
{
    printf("tools selftest\n");
    t_hash();
    t_regex();
    t_ppm();
    t_png();
    t_rng();
    t_misc();
    printf("  %d checks, %d failure(s)\n", checks, fails);
    return fails ? 1 : 0;
}
