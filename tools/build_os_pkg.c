// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/build_os_pkg.c —— 生成 Setup 用的 SKYOS1 操作系统安装包
 * ============================================================================
 * 产物：programs/bin/os.pkg（根 Makefile 的 `make os-pkg` 再 e2cp 到
 * disk.img:/os.pkg）。
 *
 * 容器格式（全部小端；自包含、可审计）：
 *     header:
 *       char magic[8]      "SKYOS1\0\0"
 *       u32  version       1
 *       u32  entry_count
 *       u32  flags         bit0 = 含 data/doom.wad；其余保留 0
 *       u32  reserved      0
 *     每条 entry:
 *       u16  path_len      安装路径（相对 /mp/system/，"/" 分隔，不含 ".."）
 *       u16  reserved      0
 *       u32  method        0 = raw, 1 = LZ4 block
 *       u32  orig_size     解压后字节数
 *       u32  nblocks       块数
 *       char path[path_len]
 *     随后 nblocks 个 block:
 *       u32  orig_len      本块原始字节数（<= 64 KiB；最后一块可更小）
 *       u32  comp_len      本块压缩字节数（method=1）或 orig_len（method=0）
 *       u8   data[comp_len]
 *     method=0: nblocks 必须为 1，comp_len == orig_len。
 *     method=1: 每块是独立的 standard LZ4 block（无 frame 头、无校验和）；
 *               安装器按 64 KiB 块解压后 fwrite，不需要把整包/整文件读进内存。
 *
 * 压缩：自带合法 LZ4 block 贪心编码（4 字节 hash 表 + 匹配扩展，遵守
 * "最后 5 字节必须是 literals / 最后一段 match 不得晚于 n-12 开始"）。
 * 某文件压缩后不比原文小则整文件回退 method=0（raw），避免安装器为已经
 * 不可压缩的数据白解压。
 *
 * 自检：内置独立 LZ4 block 解码器，生成后把每个 entry 解码并与源文件逐字节
 * 比较（roundtrip），失败即非 0 退出 —— 安装器 C 解码器与本编码器的格式
 * 一致性有构建期证据。
 *
 * 用法：
 *   build_os_pkg                       默认：不含 doom.wad
 *   build_os_pkg --with-doom-wad
 *   build_os_pkg --root <dir> --out /tmp/os.pkg
 * ==========================================================================*/
#include "skytool.h"

static const unsigned char MAGIC[8] = { 'S', 'K', 'Y', 'O', 'S', '1', 0, 0 };
#define PKG_VERSION   1u
#define PKG_BLOCK     (64u * 1024u)
#define PKG_FLAG_WAD  (1u << 0)
#define HEADER_SIZE   24u

typedef struct {
    char  *install_path;
    char  *src;
    size_t size;
} pkg_entry_t;

static pkg_entry_t *g_entries;
static size_t       g_nentries;

static const struct { const char *install_path; const char *rel; } FIXED_ENTRIES[] = {
    { "boot/kernel",                   "kernel/bin-x86_64/kernel" },
    { "lib/libsky.so",                 "lib/bin/libsky.so" },
    /* 桌面主题脚本的解释器（desktop.elf 的 DT_NEEDED 之一）。 */
    { "lib/luajit.so",                 "lib/bin/luajit.so" },
    { "config/desktop.lua",            "programs/desktop/desktop.lua" },
    { "boot/limine/limine.conf",       "res/limine.conf" },
    { "boot/limine/limine-bios.sys",   "limine-binary/limine-bios.sys" },
    { "boot/limine/BOOTX64.EFI",       "limine-binary/BOOTX64.EFI" },
    /* 单一内核模块归档（38 个组件 + demo/扩展）。与 ISO 的 Limine 配置一致。 */
    { "boot/modules.saf",              "kernel/bin-x86_64/modules.saf" },
    /* 16-bit DOS payloads for the DOSVM window（programs/dos 的构建产物）。
     * 缺失时跳过，不影响其它条目。 */
    { "dos/hello.com",                 "programs/bin/hello.com" },
    { "dos/filedemo.com",              "programs/bin/filedemo.com" },
};
#define N_FIXED (sizeof FIXED_ENTRIES / sizeof FIXED_ENTRIES[0])

static const char *PROGRAM_ELFS[] = {
    "desktop", "notepad", "settings", "installer", "doom",
    "explorer", "hw", "hw2", "dos"
};
#define N_PROGRAMS (sizeof PROGRAM_ELFS / sizeof PROGRAM_ELFS[0])

static const char *DOOM_WAD = "programs/PureDOOM/doom.wad";

/* ---- LZ4 block 压缩 ------------------------------------------------------ */

/* LZ4 长度扩展字节（15 已含在高 nibble 里，这里只写 remainder）。 */
static void lz4_emit_len(sky_buf_t *out, size_t value)
{
    while (value >= 255) { sky_buf_putc(out, 255); value -= 255; }
    sky_buf_putc(out, (int)value);
}

static uint32_t lz4_hash4(const unsigned char *p)
{
    uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                 ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    return (v * 2654435761u) >> 16;   /* 16 bit 索引 */
}

/* 编码一个独立的 LZ4 block（典型 0 <= len <= 64 KiB）。 */
static void lz4_compress_block(const unsigned char *src, size_t n, sky_buf_t *out)
{
    if (n == 0) {
        /* 空块：单个 literal-only sequence，literal 长度 0。 */
        sky_buf_putc(out, 0);
        return;
    }

    /* "The last match must start at least 12 bytes before the end of block.
     *  The last 5 bytes of input are always literals." —— LZ4 block 规范。 */
    long last_match_start = (long)n - 12;
    long last_match_end = (long)n - 5;

    int32_t *table = (int32_t *)sky_xmalloc(sizeof(int32_t) * 65536);
    for (int i = 0; i < 65536; i++) table[i] = -1;

    long i = 0, anchor = 0;
    while (i <= last_match_start) {
        uint32_t h = lz4_hash4(src + i);
        long hit = table[h];
        table[h] = (int32_t)i;

        /* 哈希会碰撞，所以必须逐字节核对前 4 字节（原实现用 dict 精确键，
         * 这里用哈希表就必须补这一步，否则会写出非法 match）。 */
        if (hit >= 0 && hit < i && (i - hit) <= 0xFFFF &&
            !memcmp(src + hit, src + i, 4)) {
            long max_len = last_match_end - i;
            if (max_len >= 4) {
                long mlen = 4;
                while (mlen < max_len && src[hit + mlen] == src[i + mlen]) mlen++;
                if (mlen >= 4) {
                    long lit_len = i - anchor;
                    int token_lit = (lit_len >= 15) ? 15 : (int)lit_len;
                    int token_ml = ((mlen - 4) >= 15) ? 15 : (int)(mlen - 4);
                    sky_buf_putc(out, (token_lit << 4) | token_ml);
                    if (lit_len >= 15) lz4_emit_len(out, (size_t)(lit_len - 15));
                    sky_buf_put(out, src + anchor, (size_t)lit_len);
                    sky_buf_putc(out, (int)((i - hit) & 0xFF));
                    sky_buf_putc(out, (int)(((i - hit) >> 8) & 0xFF));
                    if ((mlen - 4) >= 15) lz4_emit_len(out, (size_t)((mlen - 4) - 15));
                    i += mlen;
                    anchor = i;
                    continue;
                }
            }
        }
        i++;
    }

    /* 结尾 literals（必然包含最后 5 字节；若前面没有 match 则整块都是 literals）。 */
    long lit_len = (long)n - anchor;
    int token_lit = (lit_len >= 15) ? 15 : (int)lit_len;
    sky_buf_putc(out, token_lit << 4);
    if (lit_len >= 15) lz4_emit_len(out, (size_t)(lit_len - 15));
    sky_buf_put(out, src + anchor, (size_t)lit_len);

    free(table);
}

/* 独立的标准 LZ4 block 解码器（仅用于构建期 roundtrip 自检）。
 * 成功返回 0 并把解码结果追加到 out；格式错误返回 -1。 */
static int lz4_decompress_block(const unsigned char *src, size_t n,
                                size_t expected, sky_buf_t *out)
{
    size_t i = 0;
    size_t base = out->len;
    while (i < n) {
        int token = src[i++];
        size_t lit = (size_t)(token >> 4);
        if (lit == 15) {
            for (;;) {
                if (i >= n) return -1;
                int b = src[i++];
                lit += (size_t)b;
                if (b != 255) break;
            }
        }
        if (i + lit > n) return -1;
        sky_buf_put(out, src + i, lit);
        i += lit;
        if (i == n) break;      /* 最后一个 sequence 只有 literals */
        if (i + 2 > n) return -1;
        size_t off = (size_t)src[i] | ((size_t)src[i + 1] << 8);
        i += 2;
        size_t have = out->len - base;
        if (off == 0 || off > have) return -1;
        size_t mlen = (size_t)(token & 0x0F) + 4u;
        if ((token & 0x0F) == 15) {
            for (;;) {
                if (i >= n) return -1;
                int b = src[i++];
                mlen += (size_t)b;
                if (b != 255) break;
            }
        }
        /* 逐字节复制：match 区间允许与源区间重叠。 */
        size_t start = out->len - off;
        sky_buf_reserve(out, mlen);
        for (size_t k = 0; k < mlen; k++) {
            out->p[out->len] = out->p[start + k];
            out->len++;
        }
        out->p[out->len] = 0;
    }
    if (out->len - base != expected) return -1;
    return 0;
}

/* ---- 收集源文件 ---------------------------------------------------------- */

static void add_entry(const char *root, const char *install_path, const char *rel)
{
    if (install_path[0] == '/') sky_die("unsafe install path: %s", install_path);
    /* 不允许 ".." 段 */
    const char *p = install_path;
    while (*p) {
        const char *seg = p;
        while (*p && *p != '/') p++;
        if ((size_t)(p - seg) == 2 && seg[0] == '.' && seg[1] == '.')
            sky_die("unsafe install path: %s", install_path);
        if (*p) p++;
    }
    char *src = sky_path_join(root, rel);
    long long sz = sky_file_size(src);
    if (sz < 0) {
        printf("[os-pkg] skip missing: %s\n", rel);
        free(src);
        return;
    }
    g_entries = (pkg_entry_t *)sky_xrealloc(g_entries,
                                            sizeof(pkg_entry_t) * (g_nentries + 1));
    g_entries[g_nentries].install_path = sky_xstrdup(install_path);
    g_entries[g_nentries].src = src;
    g_entries[g_nentries].size = (size_t)sz;
    g_nentries++;
}

static int entry_cmp(const void *a, const void *b)
{
    const pkg_entry_t *x = (const pkg_entry_t *)a;
    const pkg_entry_t *y = (const pkg_entry_t *)b;
    return strcmp(x->install_path, y->install_path);
}

static void collect_entries(const char *root, int with_wad)
{
    for (size_t i = 0; i < N_FIXED; i++)
        add_entry(root, FIXED_ENTRIES[i].install_path, FIXED_ENTRIES[i].rel);
    for (size_t i = 0; i < N_PROGRAMS; i++) {
        char ip[128], rel[128];
        snprintf(ip, sizeof ip, "programs/%s.elf", PROGRAM_ELFS[i]);
        snprintf(rel, sizeof rel, "programs/bin/%s.elf", PROGRAM_ELFS[i]);
        add_entry(root, ip, rel);
    }
    if (with_wad) {
        add_entry(root, "data/doom.wad", DOOM_WAD);
    } else {
        char *p = sky_path_join(root, DOOM_WAD);
        if (sky_file_exists(p))
            printf("[os-pkg] note: %s present but excluded "
                   "(use --with-doom-wad to include; keeps QEMU install fast)\n",
                   DOOM_WAD);
        free(p);
    }
    if (g_nentries > 1) qsort(g_entries, g_nentries, sizeof(pkg_entry_t), entry_cmp);
}

/* ---- 打包 ---------------------------------------------------------------- */

static void put_u16(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
}

static void put_u32(unsigned char *p, uint32_t v)
{
    for (int i = 0; i < 4; i++) p[i] = (unsigned char)(v >> (8 * i));
}

typedef struct {
    const char *install_path;
    size_t      orig;
    size_t      stored;
    int         method;
    size_t      nblocks;
} pkg_index_t;

static void encode_entry(const pkg_entry_t *e, sky_buf_t *out, pkg_index_t *idx)
{
    void *data;
    size_t len;
    if (sky_read_file(e->src, &data, &len) != 0)
        sky_die("cannot read %s", e->src);
    if (len != e->size)
        sky_die("size changed while reading: %s", e->src);

    int method;
    sky_buf_t blocks;
    sky_buf_init(&blocks);
    size_t total_comp = 0;

    if (len == 0) {
        method = 1;
        sky_buf_t one;
        sky_buf_init(&one);
        lz4_compress_block((const unsigned char *)"", 0, &one);
        /* 一块：orig_len=0, comp_len=one.len */
        unsigned char hdr[8];
        put_u32(hdr, 0);
        put_u32(hdr + 4, (uint32_t)one.len);
        sky_buf_put(&blocks, hdr, 8);
        sky_buf_put(&blocks, one.p, one.len);
        sky_buf_free(&one);
        total_comp = 0;
    } else {
        for (size_t off = 0; off < len; off += PKG_BLOCK) {
            size_t clen = (len - off < PKG_BLOCK) ? (len - off) : PKG_BLOCK;
            sky_buf_t one;
            sky_buf_init(&one);
            lz4_compress_block((const unsigned char *)data + off, clen, &one);
            unsigned char hdr[8];
            put_u32(hdr, (uint32_t)clen);
            put_u32(hdr + 4, (uint32_t)one.len);
            sky_buf_put(&blocks, hdr, 8);
            sky_buf_put(&blocks, one.p, one.len);
            total_comp += one.len;
            sky_buf_free(&one);
        }
        if (total_comp >= len) {
            method = 0;
            sky_buf_free(&blocks);
            sky_buf_init(&blocks);
            unsigned char hdr[8];
            put_u32(hdr, (uint32_t)len);
            put_u32(hdr + 4, (uint32_t)len);
            sky_buf_put(&blocks, hdr, 8);
            sky_buf_put(&blocks, data, len);
        } else {
            method = 1;
        }
    }

    size_t path_len = strlen(e->install_path);
    if (path_len > 0xFFFF) sky_die("install path too long: %s", e->install_path);

    unsigned char eh[16];
    put_u16(eh, (unsigned)path_len);
    put_u16(eh + 2, 0);
    put_u32(eh + 4, (uint32_t)method);
    put_u32(eh + 8, (uint32_t)len);
    size_t nblocks = 0;
    {
        /* 数一遍块数（blocks 里每块头 8 字节） */
        size_t p = 0;
        while (p + 8 <= blocks.len) {
            uint32_t ol, cl;
            memcpy(&ol, blocks.p + p, 4);
            memcpy(&cl, blocks.p + p + 4, 4);
            p += 8 + (size_t)cl;
            nblocks++;
        }
    }
    put_u32(eh + 12, (uint32_t)nblocks);
    sky_buf_put(out, eh, 16);
    sky_buf_put(out, e->install_path, path_len);
    sky_buf_put(out, blocks.p, blocks.len);

    idx->install_path = e->install_path;
    idx->orig = len;
    idx->stored = 16 + path_len + blocks.len;
    idx->method = method;
    idx->nblocks = nblocks;

    sky_buf_free(&blocks);
    free(data);
}

static void self_test(const char *pkg_path)
{
    double t0 = sky_mono_sec();
    void *blob;
    size_t n;
    if (sky_read_file(pkg_path, &blob, &n) != 0) sky_die("cannot read %s", pkg_path);
    const unsigned char *b = (const unsigned char *)blob;
    if (n < HEADER_SIZE || memcmp(b, MAGIC, 8))
        sky_die("[os-pkg] SELF-TEST FAIL: bad magic");
    uint32_t version, entry_count;
    memcpy(&version, b + 8, 4);
    memcpy(&entry_count, b + 12, 4);
    if (version != PKG_VERSION)
        sky_die("[os-pkg] SELF-TEST FAIL: version %u", version);
    if (entry_count != g_nentries)
        sky_die("[os-pkg] SELF-TEST FAIL: entry_count %u != %zu",
                entry_count, g_nentries);

    size_t off = HEADER_SIZE;
    size_t checked = 0, decoded_bytes = 0;
    for (uint32_t e = 0; e < entry_count; e++) {
        if (off + 16 > n) sky_die("[os-pkg] SELF-TEST FAIL: truncated entry header");
        uint32_t path_len = (uint32_t)b[off] | ((uint32_t)b[off + 1] << 8);
        uint32_t method, orig_size, nblocks;
        memcpy(&method, b + off + 4, 4);
        memcpy(&orig_size, b + off + 8, 4);
        memcpy(&nblocks, b + off + 12, 4);
        off += 16;
        if (off + path_len > n) sky_die("[os-pkg] SELF-TEST FAIL: truncated path");
        char *path = sky_xstrndup((const char *)b + off, path_len);
        off += path_len;

        sky_buf_t data;
        sky_buf_init(&data);
        for (uint32_t bi = 0; bi < nblocks; bi++) {
            if (off + 8 > n) sky_die("[os-pkg] SELF-TEST FAIL: truncated block header");
            uint32_t orig_len, comp_len;
            memcpy(&orig_len, b + off, 4);
            memcpy(&comp_len, b + off + 4, 4);
            off += 8;
            if (off + comp_len > n) sky_die("[os-pkg] SELF-TEST FAIL: truncated block");
            const unsigned char *comp = b + off;
            off += comp_len;
            if (method == 0) {
                if (comp_len != orig_len || nblocks != 1)
                    sky_die("[os-pkg] SELF-TEST FAIL: bad raw block %s", path);
                sky_buf_put(&data, comp, comp_len);
            } else {
                if (lz4_decompress_block(comp, comp_len, orig_len, &data) != 0)
                    sky_die("[os-pkg] SELF-TEST FAIL: %s block %u decode error",
                            path, bi);
            }
        }
        if (data.len != orig_size)
            sky_die("[os-pkg] SELF-TEST FAIL: %s size %zu != %u",
                    path, data.len, orig_size);

        const char *src = NULL;
        for (size_t i = 0; i < g_nentries; i++)
            if (!strcmp(g_entries[i].install_path, path)) { src = g_entries[i].src; break; }
        if (!src) sky_die("[os-pkg] SELF-TEST FAIL: unknown path %s", path);
        void *want;
        size_t wn;
        if (sky_read_file(src, &want, &wn) != 0)
            sky_die("[os-pkg] SELF-TEST FAIL: cannot reread %s", src);
        if (wn != data.len || memcmp(want, data.p, wn))
            sky_die("[os-pkg] SELF-TEST FAIL: %s content mismatch", path);
        free(want);

        checked++;
        decoded_bytes += data.len;
        sky_buf_free(&data);
        free(path);
    }
    if (off != n)
        sky_die("[os-pkg] SELF-TEST FAIL: %zu trailing bytes", n - off);
    printf("[os-pkg] LZ4 roundtrip self-test OK: %zu entries, %zu B decoded (%.2f s)\n",
           checked, decoded_bytes, sky_mono_sec() - t0);
    free(blob);
}

int main(int argc, char **argv)
{
    char *root_arg = NULL, *out_arg = NULL;
    int with_wad = 0, no_self_test = 0;
    sky_args_t a;
    sky_args_init(&a);
    sky_args_opt(&a, "--root", &root_arg, NULL);
    sky_args_opt(&a, "--out", &out_arg, NULL);
    sky_args_opt(&a, "--with-doom-wad", NULL, &with_wad);
    sky_args_opt(&a, "--no-self-test", NULL, &no_self_test);
    sky_args_parse(&a, argc, argv);

    char *root;
    if (root_arg) {
        root = sky_abspath(root_arg);
    } else {
        /* 可执行文件在 <root>/tools/bin/，仓库根要往上退**两**级。
         * （Python 原版在 res/scripts/，只退一级。） */
        char *exe = sky_abspath(argv[0]);
        char *dir = sky_dirname(exe);
        char *up2 = sky_path_join(dir, "../..");
        root = sky_path_normalize(up2);
        free(up2);
        free(exe);
        free(dir);
    }
    char *out_path;
    if (out_arg) out_path = sky_xstrdup(out_arg);
    else {
        char *p = sky_path_join(root, "programs");
        out_path = sky_path_join(p, "bin/os.pkg");
        free(p);
    }

    double t0 = sky_mono_sec();
    collect_entries(root, with_wad);
    if (g_nentries == 0) {
        fprintf(stderr, "[os-pkg] ERROR: no source files found under %s\n", root);
        return 1;
    }

    sky_buf_t body;
    sky_buf_init(&body);
    pkg_index_t *index = (pkg_index_t *)sky_xcalloc(g_nentries, sizeof(pkg_index_t));
    size_t raw_total = 0, n_blocks_total = 0;
    size_t lz4_files = 0, raw_files = 0;
    for (size_t i = 0; i < g_nentries; i++) {
        encode_entry(&g_entries[i], &body, &index[i]);
        raw_total += index[i].orig;
        n_blocks_total += index[i].nblocks;
        if (index[i].method == 1) lz4_files++; else raw_files++;
    }

    uint32_t flags = 0;
    if (with_wad) {
        for (size_t i = 0; i < g_nentries; i++)
            if (!strcmp(g_entries[i].install_path, "data/doom.wad")) flags |= PKG_FLAG_WAD;
    }

    unsigned char header[HEADER_SIZE];
    memcpy(header, MAGIC, 8);
    put_u32(header + 8, PKG_VERSION);
    put_u32(header + 12, (uint32_t)g_nentries);
    put_u32(header + 16, flags);
    put_u32(header + 20, 0);

    char *outdir = sky_dirname(out_path);
    if (outdir && *outdir && strcmp(outdir, ".")) sky_mkdir_p(outdir);
    free(outdir);

    sky_buf_t pkg;
    sky_buf_init(&pkg);
    sky_buf_put(&pkg, header, HEADER_SIZE);
    sky_buf_put(&pkg, body.p, body.len);
    if (sky_write_file(out_path, pkg.p, pkg.len) != 0)
        sky_die("cannot write %s", out_path);
    size_t pkg_size = pkg.len;

    printf("[os-pkg] entries=%zu files (lz4=%zu, raw=%zu), blocks=%zu\n",
           g_nentries, lz4_files, raw_files, n_blocks_total);
    printf("[os-pkg] raw=%zu B payload=%zu B (ratio %.3f)\n",
           raw_total, pkg_size - HEADER_SIZE,
           raw_total ? (double)(pkg_size - HEADER_SIZE) / (double)raw_total : 1.0);
    for (size_t i = 0; i < g_nentries; i++)
        printf("[os-pkg]   %-36s orig=%-9zu stored=%-9zu method=%s blocks=%zu\n",
               index[i].install_path, index[i].orig, index[i].stored,
               index[i].method ? "lz4" : "raw", index[i].nblocks);
    printf("[os-pkg] wrote %s (%zu B, header %u B)\n", out_path, pkg_size, HEADER_SIZE);
    printf("[os-pkg] build time: %.2f s\n", sky_mono_sec() - t0);

    if (!no_self_test) self_test(out_path);
    printf("[os-pkg] OK: %s (%zu B; raw %zu B)\n", out_path, pkg_size, raw_total);

    sky_buf_free(&pkg);
    sky_buf_free(&body);
    free(index);
    for (size_t i = 0; i < g_nentries; i++) {
        free(g_entries[i].install_path);
        free(g_entries[i].src);
    }
    free(g_entries);
    free(root);
    free(out_path);
    sky_args_free(&a);
    return 0;
}
