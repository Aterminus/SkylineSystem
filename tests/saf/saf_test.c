// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: MIT
/* ============================================================================
 * tests/saf/saf_test.c —— 扁平 SAF v2 host 回归测试
 * 覆盖：
 *   - 往返 / 空归档 / 空文件 / 长名字 / 多文件顺序遍历 / 哈希查找
 *   - 开放寻址：全部名字可查、未命中 NOTFOUND、哈希碰撞桶自然共存
 *   - 重复名拒绝；非法名（空 / 含 '/' / 超长）写入拒绝
 *   - 坏 magic / 版本 / 截断 / 越界 / CRC 损坏 / hash_count 非 2 的幂 /
 *     坏桶索引 / 记录顺序被破坏
 *   - 两次序列化字节确定性；extract 平铺输出
 * ==========================================================================*/
#include "saf2.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0;
static int g_checks = 0;

#define CHECK(cond, msg) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("FAIL: %s\n", msg); } \
} while (0)

/* 归档头字段偏移（与 saf2.h 一致）。 */
#define H_OFF_FILE_COUNT 24u
#define H_OFF_FILES_OFF  32u
#define H_OFF_HASH_OFF    40u
#define H_OFF_HASH_COUNT  48u
#define H_OFF_STR_OFF     56u
#define H_OFF_STR_SIZE    64u
#define H_OFF_DATA_OFF    72u
#define H_OFF_DATA_SIZE   80u

static uint64_t rd_u64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}
static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr_u32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static void wr_u64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}

/* ---- 内存文件集合 --------------------------------------------------------- */

typedef struct {
    s2_flat_file_t *f;
    size_t n, cap;
} bundle_t;

static void bundle_init(bundle_t *b) { b->f = NULL; b->n = 0; b->cap = 0; }
static void bundle_free(bundle_t *b)
{
    s2_flat_free(b->f, b->n);
    b->f = NULL; b->n = b->cap = 0;
}

static int bundle_add(bundle_t *b, const char *name, const char *data)
{
    if (b->n + 1u > b->cap) {
        size_t nc = b->cap ? b->cap * 2u : 8u;
        s2_flat_file_t *na = (s2_flat_file_t *)realloc(b->f, nc * sizeof(*na));
        if (!na) return S2_ERR_NOMEM;
        b->f = na; b->cap = nc;
    }
    size_t nl = strlen(name);
    size_t dl = data ? strlen(data) : 0;
    b->f[b->n].name = (char *)malloc(nl + 1u);
    if (!b->f[b->n].name) return S2_ERR_NOMEM;
    memcpy(b->f[b->n].name, name, nl + 1u);
    b->f[b->n].size = dl;
    if (dl) {
        b->f[b->n].data = (uint8_t *)malloc(dl);
        if (!b->f[b->n].data) return S2_ERR_NOMEM;
        memcpy(b->f[b->n].data, data, dl);
    } else {
        b->f[b->n].data = NULL;
    }
    b->n++;
    return S2_OK;
}

static int walk_collect(const s2_entry_view_t *v, void *ctx)
{
    bundle_t *out = (bundle_t *)ctx;
    return bundle_add(out, v->name, v->data ? (const char *)v->data : "");
}

/* ---- FNV 基本向量 --------------------------------------------------------- */

static void test_fnv(void)
{
    CHECK(s2_fnv1a((const uint8_t *)"", 0) == S2_FNV_OFFSET, "fnv empty = offset");
    /* 标准 FNV-1a 64-bit 已知向量："a" */
    CHECK(s2_fnv1a((const uint8_t *)"a", 1) == 0xaf63dc4c8601ec8cull, "fnv 'a' vector");
}

/* ---- 往返 + 查找 + 遍历 --------------------------------------------------- */

static void test_roundtrip(void)
{
    bundle_t b; bundle_init(&b);
    bundle_add(&b, "alpha.txt", "hello-alpha");
    bundle_add(&b, "beta.ko", "module-beta");
    bundle_add(&b, "empty.bin", "");
    bundle_add(&b, "dir-less.txt", "nested-flat");
    bundle_add(&b, "zeta.dat", "tail-data");

    uint8_t *buf = NULL; size_t len = 0;
    int rc = s2_write_flat_mem(b.f, b.n, &buf, &len);
    CHECK(rc == S2_OK, "write roundtrip");

    /* 头部字段检查。 */
    CHECK(rd_u64(buf + 0) == S2_MAGIC, "magic");
    CHECK(rd_u32(buf + 8) == S2_VERSION, "version");
    CHECK(rd_u32(buf + 12) == 0u, "flags");
    CHECK(rd_u64(buf + H_OFF_FILE_COUNT) == b.n, "file_count");
    uint64_t hc = rd_u64(buf + H_OFF_HASH_COUNT);
    CHECK(hc >= b.n * 2u && (hc & (hc - 1u)) == 0, "hash_count power two & >= 2n");

    s2_arch_t *a = NULL;
    rc = s2_arch_open(buf, len, &a);
    CHECK(rc == S2_OK, "open valid");
    CHECK(s2_arch_count(a) == b.n, "count matches");

    const uint8_t *data = NULL; size_t size = 0;
    rc = s2_arch_find_file(a, "alpha.txt", &data, &size);
    CHECK(rc == S2_OK && size == 11 && !memcmp(data, "hello-alpha", 11), "find alpha");
    rc = s2_arch_find_file(a, "beta.ko", &data, &size);
    CHECK(rc == S2_OK && size == 11, "find beta");
    rc = s2_arch_find_file(a, "empty.bin", &data, &size);
    CHECK(rc == S2_OK && size == 0 && data == NULL, "find empty");
    rc = s2_arch_find_file(a, "missing.txt", &data, &size);
    CHECK(rc == S2_ERR_NOTFOUND, "missing notfound");

    /* 遍历收集，条目数一致。 */
    bundle_t seen; bundle_init(&seen);
    rc = s2_arch_walk(a, walk_collect, &seen);
    CHECK(rc == S2_OK && seen.n == b.n, "walk collects all");

    /* at() 与 find 一致。 */
    for (size_t i = 0; i < seen.n; i++) {
        s2_entry_view_t v;
        CHECK(s2_arch_at(a, i, &v) == S2_OK, "at entry");
        const uint8_t *d = NULL; size_t s = 0;
        CHECK(s2_arch_find_file(a, v.name, &d, &s) == S2_OK, "find from at name");
        CHECK(s == v.size, "at/find size agree");
    }

    s2_arch_close(a);
    free(buf);
    bundle_free(&seen);
    bundle_free(&b);
}

/* ---- 空归档 --------------------------------------------------------------- */

static void test_empty_archive(void)
{
    uint8_t *buf = NULL; size_t len = 0;
    int rc = s2_write_flat_mem(NULL, 0, &buf, &len);
    CHECK(rc == S2_OK, "write empty");
    CHECK(rd_u64(buf + H_OFF_FILE_COUNT) == 0, "empty count 0");
    CHECK(rd_u64(buf + H_OFF_HASH_COUNT) == 1, "empty hash_count 1");

    s2_arch_t *a = NULL;
    rc = s2_arch_open(buf, len, &a);
    CHECK(rc == S2_OK, "open empty");
    CHECK(s2_arch_count(a) == 0, "empty count 0 after open");
    bundle_t seen; bundle_init(&seen);
    CHECK(s2_arch_walk(a, walk_collect, &seen) == S2_OK, "walk empty");
    CHECK(seen.n == 0, "empty walk none");
    s2_arch_close(a);
    free(buf);
    bundle_free(&seen);
}

/* ---- 长名字 --------------------------------------------------------------- */

static void test_long_name(void)
{
    char longname[S2_MAX_NAME + 1u];
    memset(longname, 'y', S2_MAX_NAME);
    longname[S2_MAX_NAME] = '\0';

    bundle_t b; bundle_init(&b);
    CHECK(bundle_add(&b, longname, "long-data") == S2_OK, "add 1023-char name");
    uint8_t *buf = NULL; size_t len = 0;
    CHECK(s2_write_flat_mem(b.f, b.n, &buf, &len) == S2_OK, "write long name");

    s2_arch_t *a = NULL;
    CHECK(s2_arch_open(buf, len, &a) == S2_OK, "open long name");
    const uint8_t *d = NULL; size_t s = 0;
    CHECK(s2_arch_find_file(a, longname, &d, &s) == S2_OK && s == 9, "find long name");
    s2_arch_close(a);
    free(buf);
    bundle_free(&b);

    /* 超长（1024 字符）写入拒绝。 */
    char too_long[S2_MAX_NAME + 2u];
    memset(too_long, 'z', S2_MAX_NAME + 1u);
    too_long[S2_MAX_NAME + 1u] = '\0';
    bundle_t b2; bundle_init(&b2);
    bundle_add(&b2, too_long, "x");
    uint8_t *x = NULL; size_t xl = 0;
    CHECK(s2_write_flat_mem(b2.f, b2.n, &x, &xl) == S2_ERR_BADNAME, "overlong rejected");
    free(x);
    bundle_free(&b2);
}

/* ---- 确定性 --------------------------------------------------------------- */

static void test_determinism(void)
{
    bundle_t b; bundle_init(&b);
    for (int i = 0; i < 16; i++) {
        char nm[32]; snprintf(nm, sizeof(nm), "file-%03d.ko", i);
        bundle_add(&b, nm, "payload-bytes");
    }
    uint8_t *b1 = NULL, *b2 = NULL; size_t l1 = 0, l2 = 0;
    CHECK(s2_write_flat_mem(b.f, b.n, &b1, &l1) == S2_OK, "det write 1");
    CHECK(s2_write_flat_mem(b.f, b.n, &b2, &l2) == S2_OK, "det write 2");
    CHECK(l1 == l2 && !memcmp(b1, b2, l1), "deterministic bytes");
    free(b1); free(b2);
    bundle_free(&b);
}

/* ---- 多文件哈希查找（碰撞桶共存） ---------------------------------------- */

static void test_lookup_many(void)
{
    bundle_t b; bundle_init(&b);
    for (int i = 0; i < 64; i++) {
        char nm[40]; snprintf(nm, sizeof(nm), "mod_%03d_demo.ko", i);
        char payload[24]; snprintf(payload, sizeof(payload), "p-%d", i);
        bundle_add(&b, nm, payload);
    }
    uint8_t *buf = NULL; size_t len = 0;
    CHECK(s2_write_flat_mem(b.f, b.n, &buf, &len) == S2_OK, "write many");

    s2_arch_t *a = NULL;
    CHECK(s2_arch_open(buf, len, &a) == S2_OK, "open many");
    CHECK(s2_arch_count(a) == b.n, "count many");

    /* 每个名字都能查到，内容匹配；未命中拒绝。 */
    for (size_t i = 0; i < b.n; i++) {
        const uint8_t *d = NULL; size_t s = 0;
        CHECK(s2_arch_find_file(a, b.f[i].name, &d, &s) == S2_OK, "find each");
        CHECK(s == b.f[i].size && !memcmp(d, b.f[i].data, s), "content each");
    }
    const uint8_t *d = NULL; size_t s = 0;
    CHECK(s2_arch_find_file(a, "nope.ko", &d, &s) == S2_ERR_NOTFOUND, "many notfound");
    s2_arch_close(a);
    free(buf);
    bundle_free(&b);
}

/* ---- 写入拒绝：重复 / 非法名 --------------------------------------------- */

static void test_writer_rejects(void)
{
    bundle_t b; bundle_init(&b);
    bundle_add(&b, "dup.ko", "one");
    bundle_add(&b, "dup.ko", "two");
    uint8_t *x = NULL; size_t xl = 0;
    CHECK(s2_write_flat_mem(b.f, b.n, &x, &xl) == S2_ERR_DUPLICATE, "duplicate rejected");
    free(x); bundle_free(&b);

    const char *bad[] = { "", "/slash", "a/b", "back\\slash" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        bundle_t c; bundle_init(&c);
        bundle_add(&c, bad[i], "x");
        uint8_t *p = NULL; size_t pl = 0;
        CHECK(s2_write_flat_mem(c.f, c.n, &p, &pl) == S2_ERR_BADNAME, "bad name rejected");
        free(p); bundle_free(&c);
    }
}

/* ---- 损坏归档拒绝 --------------------------------------------------------- */

static uint8_t *make_good(size_t *len)
{
    bundle_t b; bundle_init(&b);
    bundle_add(&b, "alpha.txt", "hello-alpha");
    bundle_add(&b, "beta.ko", "module-beta");
    bundle_add(&b, "gamma.bin", "third");
    uint8_t *buf = NULL;
    if (s2_write_flat_mem(b.f, b.n, &buf, len) != S2_OK) { bundle_free(&b); return NULL; }
    bundle_free(&b);
    return buf;
}

static void test_corruption(void)
{
    size_t good_len = 0;
    uint8_t *good = make_good(&good_len);
    CHECK(good != NULL, "corrupt base");

    /* 坏 magic */
    { uint8_t *b = malloc(good_len); memcpy(b, good, good_len); b[0] ^= 0xFF;
      s2_arch_t *a = NULL; CHECK(s2_arch_open(b, good_len, &a) == S2_ERR_MAGIC, "bad magic"); free(b); }

    /* 坏版本 */
    { uint8_t *b = malloc(good_len); memcpy(b, good, good_len); wr_u32(b + 8, 3);
      s2_arch_t *a = NULL; CHECK(s2_arch_open(b, good_len, &a) == S2_ERR_VERSION, "bad version"); free(b); }

    /* 截断 */
    { s2_arch_t *a = NULL; CHECK(s2_arch_open(good, good_len / 2, &a) != S2_OK, "truncated"); }

    /* 越界：str_size 改大 */
    { uint8_t *b = malloc(good_len); memcpy(b, good, good_len);
      wr_u64(b + H_OFF_STR_SIZE, 0xFFFFFFFFFFFFFFFFull);
      s2_arch_t *a = NULL; CHECK(s2_arch_open(b, good_len, &a) == S2_ERR_BOUNDS, "oob str_size"); free(b); }

    /* hash_count 非 2 的幂 */
    { uint8_t *b = malloc(good_len); memcpy(b, good, good_len);
      wr_u64(b + H_OFF_HASH_COUNT, 3);
      s2_arch_t *a = NULL; CHECK(s2_arch_open(b, good_len, &a) == S2_ERR_HASH, "non-power-two hash"); free(b); }

    /* 坏桶索引 */
    { uint8_t *b = malloc(good_len); memcpy(b, good, good_len);
      uint64_t hc = rd_u64(b + H_OFF_HASH_COUNT);
      wr_u32(b + rd_u64(b + H_OFF_HASH_OFF), (uint32_t)(rd_u64(b + H_OFF_FILE_COUNT) + 1));
      s2_arch_t *a = NULL; CHECK(s2_arch_open(b, good_len, &a) == S2_ERR_HASH, "bad bucket index");
      free(b); (void)hc; }

    /* CRC 损坏：翻转数据区字节 */
    { uint8_t *b = malloc(good_len); memcpy(b, good, good_len); b[good_len - 1] ^= 0x5A;
      s2_arch_t *a = NULL; CHECK(s2_arch_open(b, good_len, &a) == S2_ERR_CRC, "crc corrupt"); free(b); }

    /* 记录顺序被破坏：交换前两条 32B 记录（校验先于 CRC）。 */
    { uint8_t *b = malloc(good_len); memcpy(b, good, good_len);
      uint64_t fo = rd_u64(b + H_OFF_FILES_OFF);
      uint8_t tmp[S2_RECORD_SIZE];
      memcpy(tmp, b + fo, S2_RECORD_SIZE);
      memcpy(b + fo, b + fo + S2_RECORD_SIZE, S2_RECORD_SIZE);
      memcpy(b + fo + S2_RECORD_SIZE, tmp, S2_RECORD_SIZE);
      s2_arch_t *a = NULL;
      int rc = s2_arch_open(b, good_len, &a);
      CHECK(rc == S2_ERR_DUPLICATE || rc == S2_ERR_FORMAT, "order broken rejected");
      free(b); }

    free(good);
}

/* ---- extract 平铺输出 ----------------------------------------------------- */

static void test_extract(void)
{
    bundle_t b; bundle_init(&b);
    bundle_add(&b, "note.txt", "flat-extracted");
    bundle_add(&b, "mod.ko", "ko-bytes");
    uint8_t *buf = NULL; size_t len = 0;
    CHECK(s2_write_flat_mem(b.f, b.n, &buf, &len) == S2_OK, "extract write");

    s2_arch_t *a = NULL;
    CHECK(s2_arch_open(buf, len, &a) == S2_OK, "extract open");
    int rc = s2_arch_extract(a, "saf_test_out");
    CHECK(rc == S2_OK, "extract flat");

    FILE *f = fopen("saf_test_out/note.txt", "rb");
    CHECK(f != NULL, "extracted note exists");
    if (f) {
        char buf2[32] = {0};
        size_t r = fread(buf2, 1, sizeof(buf2) - 1, f);
        fclose(f);
        CHECK(r == 14 && !memcmp(buf2, "flat-extracted", 14), "extracted content");
    }
    s2_arch_close(a);
    free(buf);
    bundle_free(&b);
}

int main(void)
{
    test_fnv();
    test_roundtrip();
    test_empty_archive();
    test_long_name();
    test_determinism();
    test_lookup_many();
    test_writer_rejects();
    test_corruption();
    test_extract();

    printf("saf_test: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
