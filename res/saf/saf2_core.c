// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: MIT
/* ============================================================================
 * res/saf/saf2_core.c —— SAF v2 扁平归档 host 侧读写实现（libc only）
 * 布局契约见 saf2.h。本文件不依赖仓库内其它工具头，供 host 工具与 host 测试
 * 直接编译；内核侧镜像同一套二进制解码，不引用本文件。
 * ==========================================================================*/
#include "saf2.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* -------------------------------------------------------------------------- */
/* 编码 / CRC / 哈希                                                          */
/* -------------------------------------------------------------------------- */

uint32_t s2_rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

uint64_t s2_rd_u64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

void s2_wr_u32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

void s2_wr_u64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

uint64_t s2_fnv1a(const uint8_t *s, size_t len)
{
    uint64_t h = S2_FNV_OFFSET;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)s[i];
        h *= S2_FNV_PRIME;
    }
    return h;
}

uint32_t s2_crc32_block(uint32_t crc, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : (crc >> 1);
    }
    return crc;
}

static uint64_t align8(uint64_t v) { return (v + 7u) & ~(uint64_t)7u; }

static int is_power_of_two(uint64_t v) { return v != 0 && (v & (v - 1u)) == 0; }

static int name_is_valid(const char *name, size_t *len_out)
{
    if (!name || !*name) return 0;
    size_t n = 0;
    while (n < S2_MAX_NAME && name[n] != '\0') {
        if (name[n] == '/' || name[n] == '\\') return 0;
        n++;
    }
    if (name[n] != '\0') return 0; /* 超长 */
    *len_out = n;
    return 1;
}

/* -------------------------------------------------------------------------- */
/* host 文件集合                                                              */
/* -------------------------------------------------------------------------- */

static const char *flat_basename(const char *p)
{
    const char *s = strrchr(p, '/');
    const char *b = strrchr(p, '\\');
    if (b > s) s = b;
    return s ? s + 1 : p;
}

static int flat_push(s2_flat_file_t **arr, size_t *n, size_t *cap,
                     const char *name, const uint8_t *data, size_t size)
{
    if (*n + 1u > *cap) {
        size_t nc = *cap ? *cap * 2u : 16u;
        s2_flat_file_t *na = (s2_flat_file_t *)realloc(*arr, nc * sizeof(*na));
        if (!na) return S2_ERR_NOMEM;
        *arr = na;
        *cap = nc;
    }
    s2_flat_file_t *f = &(*arr)[*n];
    f->name = NULL; f->data = NULL; f->size = size;
    f->name = strdup(name);
    if (!f->name) return S2_ERR_NOMEM;
    if (size) {
        f->data = (uint8_t *)malloc(size);
        if (!f->data) { free(f->name); return S2_ERR_NOMEM; }
        memcpy(f->data, data, size);
    }
    (*n)++;
    return S2_OK;
}

static int collect_rec(const char *dir, s2_flat_file_t **arr, size_t *n, size_t *cap)
{
    DIR *d = opendir(dir);
    if (!d) return S2_ERR_IO;
    struct dirent *e;
    int rc = S2_OK;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        size_t dl = strlen(dir), nl = strlen(e->d_name);
        char *p = (char *)malloc(dl + 1u + nl + 1u);
        if (!p) { rc = S2_ERR_NOMEM; break; }
        memcpy(p, dir, dl); p[dl] = '/'; memcpy(p + dl + 1, e->d_name, nl + 1);

        struct stat st;
        if (stat(p, &st) != 0) { free(p); continue; }
        if (S_ISDIR(st.st_mode)) {
            int sub = collect_rec(p, arr, n, cap);
            free(p);
            if (sub != S2_OK) { rc = sub; break; }
            continue;
        }
        if (!S_ISREG(st.st_mode)) { free(p); continue; }

        FILE *f = fopen(p, "rb");
        if (!f) { free(p); continue; }
        if (fseek(f, 0, SEEK_END) != 0) { fclose(f); free(p); continue; }
        long sz = ftell(f);
        rewind(f);
        if (sz < 0) { fclose(f); free(p); continue; }
        uint8_t *buf = NULL;
        size_t got = 0;
        if (sz) {
            buf = (uint8_t *)malloc((size_t)sz);
            if (!buf) { fclose(f); free(p); rc = S2_ERR_NOMEM; break; }
            got = fread(buf, 1, (size_t)sz, f);
        }
        fclose(f);
        const char *base = flat_basename(p);
        int pr = flat_push(arr, n, cap, base, buf, got);
        free(buf); free(p);
        if (pr != S2_OK) { rc = pr; break; }
    }
    closedir(d);
    return rc;
}

int s2_collect_dir(const char *dir, int recursive,
                   s2_flat_file_t **out_files, size_t *out_n)
{
    *out_files = NULL; *out_n = 0;
    if (!dir || !*dir) return S2_ERR_FORMAT;
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return S2_ERR_FORMAT;

    s2_flat_file_t *arr = NULL;
    size_t n = 0, cap = 0;
    int rc;
    if (recursive) {
        rc = collect_rec(dir, &arr, &n, &cap);
    } else {
        DIR *d = opendir(dir);
        if (!d) return S2_ERR_IO;
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            size_t dl = strlen(dir), nl = strlen(e->d_name);
            char *p = (char *)malloc(dl + 1u + nl + 1);
            if (!p) { closedir(d); rc = S2_ERR_NOMEM; goto out; }
            memcpy(p, dir, dl); p[dl] = '/'; memcpy(p + dl + 1, e->d_name, nl + 1);
            if (stat(p, &st) != 0) { free(p); continue; }
            if (!S_ISREG(st.st_mode)) { free(p); continue; }
            FILE *f = fopen(p, "rb");
            if (!f) { free(p); continue; }
            if (fseek(f, 0, SEEK_END) != 0) { fclose(f); free(p); continue; }
            long sz = ftell(f); rewind(f);
            if (sz < 0) { fclose(f); free(p); continue; }
            uint8_t *buf = NULL; size_t got = 0;
            if (sz) {
                buf = (uint8_t *)malloc((size_t)sz);
                if (!buf) { fclose(f); free(p); rc = S2_ERR_NOMEM; goto out; }
                got = fread(buf, 1, (size_t)sz, f);
            }
            fclose(f);
            int pr = flat_push(&arr, &n, &cap, flat_basename(p), buf, got);
            free(buf); free(p);
            if (pr != S2_OK) { closedir(d); rc = pr; goto out; }
        }
        closedir(d);
        rc = S2_OK;
    }
out:
    if (rc != S2_OK) { s2_flat_free(arr, n); return rc; }
    *out_files = arr; *out_n = n;
    return S2_OK;
}

void s2_flat_free(s2_flat_file_t *files, size_t n)
{
    if (!files) return;
    for (size_t i = 0; i < n; i++) {
        free(files[i].name);
        free(files[i].data);
    }
    free(files);
}

/* -------------------------------------------------------------------------- */
/* 写入                                                                       */
/* -------------------------------------------------------------------------- */

static int flat_cmp(const void *a, const void *b)
{
    const s2_flat_file_t *x = (const s2_flat_file_t *)a;
    const s2_flat_file_t *y = (const s2_flat_file_t *)b;
    return strcmp(x->name, y->name);
}

static uint64_t flat_hash_count(uint64_t n)
{
    if (n == 0) return 1u;
    uint64_t need = n * 2u;
    uint64_t c = 1u;
    while (c < need) c <<= 1;
    return c;
}

int s2_write_flat_mem(const s2_flat_file_t *files, size_t n,
                      uint8_t **out, size_t *out_len)
{
    *out = NULL; *out_len = 0;
    if (n > S2_MAX_FILES) return S2_ERR_FORMAT;

    /* 校验名字并构造可排序副本（写路径会排序，不改动调用方原集合）。 */
    s2_flat_file_t *s = NULL;
    if (n) {
        s = (s2_flat_file_t *)calloc(n, sizeof(*s));
        if (!s) return S2_ERR_NOMEM;
    }
    for (size_t i = 0; i < n; i++) {
        size_t nl;
        if (!name_is_valid(files[i].name, &nl)) { s2_flat_free(s, n); return S2_ERR_BADNAME; }
        s[i].name = files[i].name;
        s[i].data = files[i].data;
        s[i].size = files[i].size;
    }
    if (n > 1) qsort(s, n, sizeof(*s), flat_cmp);

    /* 重复 basename：排序后相邻精确比较。 */
    for (size_t i = 1; i < n; i++) {
        if (!strcmp(s[i - 1].name, s[i].name)) {
            free(s); return S2_ERR_DUPLICATE;
        }
    }

    uint64_t hash_count = flat_hash_count(n);
    if (hash_count > S2_MAX_HASH) { free(s); return S2_ERR_FORMAT; }

    /* 名字表长度 + 数据区对齐长度。 */
    uint64_t str_size = 0;
    for (size_t i = 0; i < n; i++)
        str_size += strlen(s[i].name) + 1u;

    uint64_t files_off = S2_HDR_SIZE;
    uint64_t hash_off  = align8(files_off + n * S2_RECORD_SIZE);
    uint64_t str_off   = align8(hash_off + hash_count * 4u);
    uint64_t data_off  = align8(str_off + str_size);

    uint64_t data_cursor = data_off;
    for (size_t i = 0; i < n; i++)
        data_cursor = align8(data_cursor + s[i].size);
    uint64_t data_size = data_cursor - data_off;
    uint64_t total = data_cursor;

    uint8_t *buf = (uint8_t *)calloc(total ? total : 1u, 1u);
    if (!buf) { free(s); return S2_ERR_NOMEM; }

    /* 记录名字偏移 / 数据偏移。 */
    uint32_t *name_off = (uint32_t *)calloc(n ? n : 1u, sizeof(uint32_t));
    uint64_t *data_off_rec = (uint64_t *)calloc(n ? n : 1u, sizeof(uint64_t));
    uint64_t *hash_rec = (uint64_t *)calloc(n ? n : 1u, sizeof(uint64_t));
    if (!name_off || !data_off_rec || !hash_rec) {
        free(name_off); free(data_off_rec); free(hash_rec); free(buf); free(s);
        return S2_ERR_NOMEM;
    }

    uint64_t str_cursor = 0;
    uint64_t data_c = data_off;
    for (size_t i = 0; i < n; i++) {
        size_t nl = strlen(s[i].name);
        name_off[i] = (uint32_t)str_cursor;
        memcpy(buf + str_off + str_cursor, s[i].name, nl + 1u);
        str_cursor += nl + 1u;

        hash_rec[i] = s2_fnv1a((const uint8_t *)s[i].name, nl);
        if (s[i].size) {
            data_off_rec[i] = data_c;
            memcpy(buf + data_c, s[i].data, s[i].size);
            data_c = align8(data_c + s[i].size);
        } else {
            data_off_rec[i] = 0;
        }
    }

    /* 记录数组（排序顺序）。 */
    for (size_t i = 0; i < n; i++) {
        uint64_t off = files_off + i * S2_RECORD_SIZE;
        s2_wr_u32(buf + off + 0, name_off[i]);
        s2_wr_u32(buf + off + 4, 0u);
        s2_wr_u64(buf + off + 8, hash_rec[i]);
        s2_wr_u64(buf + off + 16, data_off_rec[i]);
        s2_wr_u64(buf + off + 24, s[i].size);
    }

    /* 哈希桶表：线性开放寻址，存下标+1。 */
    for (size_t i = 0; i < n; i++) {
        uint64_t bucket = hash_rec[i] & (hash_count - 1u);
        while (s2_rd_u32(buf + hash_off + bucket * 4u) != 0u)
            bucket = (bucket + 1u) & (hash_count - 1u);
        s2_wr_u32(buf + hash_off + bucket * 4u, (uint32_t)(i + 1u));
    }

    /* 归档头。 */
    s2_wr_u64(buf + 0, S2_MAGIC);
    s2_wr_u32(buf + 8, S2_VERSION);
    s2_wr_u32(buf + 12, 0u);
    s2_wr_u64(buf + 16, total);
    s2_wr_u64(buf + 24, n);
    s2_wr_u64(buf + 32, files_off);
    s2_wr_u64(buf + 40, hash_off);
    s2_wr_u64(buf + 48, hash_count);
    s2_wr_u64(buf + 56, str_off);
    s2_wr_u64(buf + 64, str_size);
    s2_wr_u64(buf + 72, data_off);
    s2_wr_u64(buf + 80, data_size);
    /* crc 在末尾回填，字段先按 0 */

    /* CRC32：覆盖 [0,88) 与 [92,total)。 */
    uint32_t crc = 0xFFFFFFFFu;
    crc = s2_crc32_block(crc, buf, 88u);
    crc = s2_crc32_block(crc, buf + 92u, (size_t)(total - 92u));
    crc = s2_crc32_final(crc);
    s2_wr_u32(buf + 88, crc);

    free(name_off); free(data_off_rec); free(hash_rec); free(s);
    *out = buf; *out_len = (size_t)total;
    return S2_OK;
}

int s2_write_flat_file(const s2_flat_file_t *files, size_t n, const char *path)
{
    uint8_t *buf = NULL; size_t len = 0;
    int rc = s2_write_flat_mem(files, n, &buf, &len);
    if (rc != S2_OK) return rc;
    FILE *f = fopen(path, "wb");
    if (!f) { free(buf); return S2_ERR_IO; }
    size_t w = fwrite(buf, 1, len, f);
    fclose(f);
    free(buf);
    return w == len ? S2_OK : S2_ERR_IO;
}

/* -------------------------------------------------------------------------- */
/* 只读归档                                                                   */
/* -------------------------------------------------------------------------- */

struct s2_arch {
    const uint8_t *data;
    size_t len;
    uint64_t file_count;
    uint64_t files_off, hash_off, hash_count;
    uint64_t str_off, str_size, data_off, data_size;
    char last_name[S2_MAX_NAME + 1u];
};

static int bounds_ok(const s2_arch_t *a, uint64_t off, uint64_t len)
{
    return off <= a->len && len <= a->len - off;
}

static int record_name(const s2_arch_t *a, uint64_t rec_off,
                       char *buf, size_t bufsz)
{
    uint32_t name_off = s2_rd_u32(a->data + rec_off + 0);
    uint64_t abs = a->str_off + name_off;
    if (!bounds_ok(a, abs, 1u)) return S2_ERR_BOUNDS;
    size_t avail = (size_t)(a->str_off + a->str_size - abs);
    size_t i = 0;
    while (i < avail && i + 1u < bufsz) {
        buf[i] = (char)a->data[abs + i];
        if (buf[i] == '\0') break;
        i++;
    }
    buf[i] = '\0';
    if (i >= avail) return S2_ERR_BADNAME; /* 名字表内未 NUL 收尾 */
    return S2_OK;
}

static int v2_validate(const s2_arch_t *a)
{
    /* 区间越界。 */
    if (!bounds_ok(a, a->files_off, a->file_count * S2_RECORD_SIZE))
        return S2_ERR_BOUNDS;
    if (!bounds_ok(a, a->hash_off, a->hash_count * 4u))
        return S2_ERR_BOUNDS;
    if (!bounds_ok(a, a->str_off, a->str_size))
        return S2_ERR_BOUNDS;
    if (!bounds_ok(a, a->data_off, a->data_size))
        return S2_ERR_BOUNDS;

    /* 桶表：2 的幂 + 下界 + 上限。 */
    if (!is_power_of_two(a->hash_count)) return S2_ERR_HASH;
    if (a->hash_count > S2_MAX_HASH) return S2_ERR_HASH;
    if (a->file_count == 0) {
        if (a->hash_count != 1u) return S2_ERR_HASH;
    } else if (a->hash_count < a->file_count * 2u) {
        return S2_ERR_HASH;
    }

    /* 逐记录校验：名字合法、哈希一致、严格升序、无重复；数据边界。 */
    char prev[S2_MAX_NAME + 1u]; prev[0] = '\0';
    int have_prev = 0;
    for (uint64_t i = 0; i < a->file_count; i++) {
        uint64_t off = a->files_off + i * S2_RECORD_SIZE;
        uint64_t hash = s2_rd_u64(a->data + off + 8);
        uint64_t size = s2_rd_u64(a->data + off + 24);
        uint64_t data = s2_rd_u64(a->data + off + 16);

        char nm[S2_MAX_NAME + 1u];
        int rc = record_name(a, off, nm, sizeof(nm));
        if (rc != S2_OK) return rc;

        size_t nl = strlen(nm);
        if (nl == 0 || nl > S2_MAX_NAME) return S2_ERR_BADNAME;
        for (size_t k = 0; k < nl; k++)
            if (nm[k] == '/' || nm[k] == '\\') return S2_ERR_BADNAME;

        if (s2_fnv1a((const uint8_t *)nm, nl) != hash) return S2_ERR_HASH;

        if (have_prev) {
            int c = strcmp(prev, nm);
            if (c >= 0) return S2_ERR_DUPLICATE; /* 非严格升序或重复 */
        }
        memcpy(prev, nm, nl + 1u);
        have_prev = 1;

        if (size == 0) {
            if (data != 0u) return S2_ERR_BOUNDS;
        } else if (!bounds_ok(a, data, size)) {
            return S2_ERR_BOUNDS;
        }
    }

    /* 桶表一致性：非空桶数 == file_count，索引全部合法。 */
    uint64_t used = 0;
    for (uint64_t b = 0; b < a->hash_count; b++) {
        uint32_t v = s2_rd_u32(a->data + a->hash_off + b * 4u);
        if (v == 0u) continue;
        if (v > a->file_count) return S2_ERR_HASH;
        used++;
    }
    if (used != a->file_count) return S2_ERR_HASH;

    return S2_OK;
}

int s2_arch_open(const uint8_t *data, size_t len, s2_arch_t **out)
{
    *out = NULL;
    if (!data || len < 8u) return S2_ERR_TRUNCATED;

    uint64_t magic = s2_rd_u64(data + 0);
    if (magic != S2_MAGIC) return S2_ERR_MAGIC;
    if (len < S2_HDR_SIZE) return S2_ERR_TRUNCATED;

    uint32_t version = s2_rd_u32(data + 8);
    if (version != S2_VERSION) return S2_ERR_VERSION;
    uint32_t flags = s2_rd_u32(data + 12);
    if (flags != 0u) return S2_ERR_FORMAT;

    s2_arch_t *a = (s2_arch_t *)calloc(1, sizeof(*a));
    if (!a) return S2_ERR_NOMEM;
    a->data = data; a->len = len;

    uint64_t total = s2_rd_u64(data + 16);
    if (total > len || total < S2_HDR_SIZE) { free(a); return S2_ERR_TRUNCATED; }

    a->file_count  = s2_rd_u64(data + 24);
    a->files_off   = s2_rd_u64(data + 32);
    a->hash_off    = s2_rd_u64(data + 40);
    a->hash_count  = s2_rd_u64(data + 48);
    a->str_off     = s2_rd_u64(data + 56);
    a->str_size    = s2_rd_u64(data + 64);
    a->data_off    = s2_rd_u64(data + 72);
    a->data_size   = s2_rd_u64(data + 80);

    if (a->file_count > S2_MAX_FILES) { free(a); return S2_ERR_FORMAT; }

    int rc = v2_validate(a);
    if (rc != S2_OK) { free(a); return rc; }

    /* CRC32 最后校验（字段按 0 计）。 */
    uint32_t crc = 0xFFFFFFFFu;
    crc = s2_crc32_block(crc, data, 88u);
    crc = s2_crc32_block(crc, data + 92u, (size_t)(total - 92u));
    crc = s2_crc32_final(crc);
    if (crc != s2_rd_u32(data + 88)) { free(a); return S2_ERR_CRC; }

    *out = a;
    return S2_OK;
}

void s2_arch_close(s2_arch_t *a) { free(a); }

size_t s2_arch_count(s2_arch_t *a)
{
    return a ? (size_t)a->file_count : 0;
}

static int arch_record_at(s2_arch_t *a, uint64_t idx, s2_entry_view_t *v)
{
    if (idx >= a->file_count) return S2_ERR_NOTFOUND;
    uint64_t off = a->files_off + idx * S2_RECORD_SIZE;
    char nm[S2_MAX_NAME + 1u];
    int rc = record_name(a, off, nm, sizeof(nm));
    if (rc != S2_OK) return rc;
    memcpy(a->last_name, nm, strlen(nm) + 1u);
    v->name = a->last_name;
    v->name_hash = s2_rd_u64(a->data + off + 8);
    v->size = (size_t)s2_rd_u64(a->data + off + 24);
    uint64_t data = s2_rd_u64(a->data + off + 16);
    v->data = v->size ? (a->data + data) : NULL;
    return S2_OK;
}

int s2_arch_at(s2_arch_t *a, size_t idx, s2_entry_view_t *view)
{
    if (!a || !view) return S2_ERR_FORMAT;
    return arch_record_at(a, (uint64_t)idx, view);
}

int s2_arch_find_file(s2_arch_t *a, const char *name,
                      const uint8_t **data, size_t *size)
{
    if (!a || !name) return S2_ERR_FORMAT;
    size_t nl = strlen(name);
    if (nl == 0 || nl > S2_MAX_NAME) return S2_ERR_BADNAME;
    for (size_t k = 0; k < nl; k++)
        if (name[k] == '/' || name[k] == '\\') return S2_ERR_BADNAME;

    uint64_t hash = s2_fnv1a((const uint8_t *)name, nl);
    uint64_t mask = a->hash_count - 1u;
    for (uint64_t i = 0; i < a->hash_count; i++) {
        uint64_t bucket = (hash + i) & mask;
        uint32_t v = s2_rd_u32(a->data + a->hash_off + bucket * 4u);
        if (v == 0u) return S2_ERR_NOTFOUND;
        uint64_t idx = v - 1u;
        uint64_t off = a->files_off + idx * S2_RECORD_SIZE;
        uint64_t rhash = s2_rd_u64(a->data + off + 8);
        if (rhash != hash) continue; /* 哈希碰撞：继续探测 */
        char nm[S2_MAX_NAME + 1u];
        int rc = record_name(a, off, nm, sizeof(nm));
        if (rc != S2_OK) return rc;
        if (!strcmp(nm, name)) {
            *size = (size_t)s2_rd_u64(a->data + off + 24);
            uint64_t addr = s2_rd_u64(a->data + off + 16);
            *data = *size ? (a->data + addr) : NULL;
            return S2_OK;
        }
    }
    return S2_ERR_NOTFOUND;
}

int s2_arch_walk(s2_arch_t *a, s2_walk_cb cb, void *ctx)
{
    if (!a || !cb) return S2_ERR_FORMAT;
    for (uint64_t i = 0; i < a->file_count; i++) {
        s2_entry_view_t v;
        int rc = arch_record_at(a, i, &v);
        if (rc != S2_OK) return rc;
        if (cb(&v, ctx) != 0) return S2_OK;
    }
    return S2_OK;
}

static int extract_cb(const s2_entry_view_t *v, void *ctx)
{
    const char *out_dir = (const char *)ctx;
    size_t dl = strlen(out_dir), nl = strlen(v->name);
    char *path = (char *)malloc(dl + 1u + nl + 1u);
    if (!path) return 1;
    memcpy(path, out_dir, dl); path[dl] = '/'; memcpy(path + dl + 1, v->name, nl + 1);

    FILE *f = fopen(path, "wb");
    if (!f) { free(path); return 1; }
    if (v->size && v->data) fwrite(v->data, 1, v->size, f);
    fclose(f);
    free(path);
    return 0;
}

int s2_arch_extract(s2_arch_t *a, const char *out_dir)
{
    if (!a || !out_dir) return S2_ERR_FORMAT;
#ifdef _WIN32
    mkdir(out_dir);
#else
    mkdir(out_dir, 0700);
#endif
    return s2_arch_walk(a, extract_cb, (void *)out_dir);
}
