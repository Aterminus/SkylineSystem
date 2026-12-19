// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/*
 * 原创 FAT12/16/32 文件系统核心实现（SkyFAT）。
 * 不依赖 FatFs：BPB 解析、FAT 表读写、簇链、8.3/VFAT 长名目录项、
 * 文件读写/截断与目录创建都在本文件内独立实现。
 */
#include <fs/skyfat_core.h>

#ifdef SKYFS_HOST_TEST
#include <stdlib.h>
#include <string.h>
static void *sf_alloc(size_t n) { return calloc(1, n); }
static void sf_free(void *p) { free(p); }
#define sf_memcpy memcpy
#define sf_memset memset
static size_t sf_strlen(const char *s) { return s ? strlen(s) : 0; }
static int sf_memcmp(const void *a, const void *b, size_t n)
{
    return memcmp(a, b, n);
}
#else
extern "C" void *kmalloc(uint64_t size);
extern "C" void kfree(void *p);
static void *sf_alloc(size_t n) { return kmalloc((uint64_t)n); }
static void sf_free(void *p) { kfree(p); }
static void *sf_memcpy(void *d, const void *s, size_t n)
{
    uint8_t *dp = (uint8_t *)d;
    const uint8_t *sp = (const uint8_t *)s;
    for (size_t i = 0; i < n; i++) dp[i] = sp[i];
    return d;
}
static void *sf_memset(void *d, int c, size_t n)
{
    uint8_t *dp = (uint8_t *)d;
    for (size_t i = 0; i < n; i++) dp[i] = (uint8_t)c;
    return d;
}
static int sf_memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; i++)
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}
static size_t sf_strlen(const char *s)
{
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}
#endif

#define SK_E_OK       0
#define SK_E_NOENT    2
#define SK_E_IO       5
#define SK_E_NOMEM    12
#define SK_E_ACCES    13
#define SK_E_EXIST    17
#define SK_E_NOTDIR   20
#define SK_E_ISDIR    21
#define SK_E_INVAL    22
#define SK_E_NOSPC    28
#define SK_E_ROFS     30
#define SK_E_NAMETOOLONG 36

#define SKY_FAT_MAX_MOUNTS 4
#define SKY_FAT_PATH_MAX 512
#define SKY_FAT_NAME_MAX 255

#ifndef O_RDONLY
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR   2
#endif
#ifndef O_CREAT
#define O_CREAT  0100
#define O_EXCL   0200
#define O_TRUNC  01000
#define O_APPEND 02000
#endif

struct SkyFatVol {
    bool used;
    bool read_only;
    SkyBlkDev dev;
    char name[64];
    uint32_t bps;
    uint32_t spc;
    uint32_t reserved;
    uint32_t num_fats;
    uint32_t root_ent_cnt;
    uint32_t fat_sz;
    uint32_t tot_sec;
    uint64_t root_start_sec;
    uint64_t data_start_sec;
    uint32_t clusters;
    uint32_t max_cluster;
    uint32_t cluster_bytes;
    uint32_t root_cluster;
    uint8_t fat_bits;
};

static SkyFatVol g_fat_mounts[SKY_FAT_MAX_MOUNTS];

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}
static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)(v >> 24);
}
static char ch_up(char c)
{
    if (c >= 'a' && c <= 'z') return (char)(c - 32);
    return c;
}
static int name_eq_ci(const char *a, const char *b)
{
    while (*a && *b) {
        if (ch_up(*a) != ch_up(*b)) return 0;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}
static int str_eq(const char *a, const char *b)
{
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == '\0' && *b == '\0';
}
static void copy_str(char *dst, const char *src, size_t cap)
{
    if (cap == 0) return;
    size_t i = 0;
    while (src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}
static void normalize_mount_name(const char *src, char *dst, size_t cap)
{
    size_t n = sf_strlen(src);
    while (n > 1 && src[n - 1] == '/') n--;
    if (n >= cap) n = cap - 1;
    sf_memcpy(dst, src, n);
    dst[n] = '\0';
}

/* ------------------------------------------------------------------ */
/* 扇区/字节 I/O                                                        */
/* ------------------------------------------------------------------ */
static int vol_read_secs(SkyFatVol *v, uint64_t lba, uint32_t count, void *buf)
{
    if (!v || !v->dev.read || lba + count > v->dev.sectors) return SK_E_IO;
    return v->dev.read(v->dev.ctx, lba, count, buf) == 0 ? SK_E_OK : SK_E_IO;
}
static int vol_write_secs(SkyFatVol *v, uint64_t lba, uint32_t count,
                          const void *buf)
{
    if (!v || !v->dev.write || lba + count > v->dev.sectors) return SK_E_IO;
    return v->dev.write(v->dev.ctx, lba, count, buf) == 0 ? SK_E_OK : SK_E_IO;
}
static int vol_read_bytes(SkyFatVol *v, uint64_t off, uint32_t len, void *buf)
{
    uint8_t *dst = (uint8_t *)buf;
    uint8_t sec[512];
    while (len > 0) {
        uint64_t lba = off / 512u;
        uint32_t in = (uint32_t)(off % 512u);
        uint32_t chunk = 512u - in;
        if (chunk > len) chunk = len;
        if (in == 0 && chunk == 512u) {
            int r = vol_read_secs(v, lba, 1, dst);
            if (r) return r;
        } else {
            int r = vol_read_secs(v, lba, 1, sec);
            if (r) return r;
            sf_memcpy(dst, sec + in, chunk);
        }
        dst += chunk;
        off += chunk;
        len -= chunk;
    }
    return SK_E_OK;
}
static int vol_write_bytes(SkyFatVol *v, uint64_t off, uint32_t len,
                           const void *buf)
{
    const uint8_t *src = (const uint8_t *)buf;
    uint8_t sec[512];
    while (len > 0) {
        uint64_t lba = off / 512u;
        uint32_t in = (uint32_t)(off % 512u);
        uint32_t chunk = 512u - in;
        if (chunk > len) chunk = len;
        if (in == 0 && chunk == 512u) {
            int r = vol_write_secs(v, lba, 1, src);
            if (r) return r;
        } else {
            int r = vol_read_secs(v, lba, 1, sec);
            if (r) return r;
            sf_memcpy(sec + in, src, chunk);
            r = vol_write_secs(v, lba, 1, sec);
            if (r) return r;
        }
        src += chunk;
        off += chunk;
        len -= chunk;
    }
    return SK_E_OK;
}

static uint64_t cluster_to_byte(SkyFatVol *v, uint32_t cl)
{
    return (v->data_start_sec + (uint64_t)(cl - 2u) * v->spc) * v->bps;
}
static int fat_is_eoc(SkyFatVol *v, uint32_t val)
{
    if (v->fat_bits == 12) return val >= 0xFF8u;
    if (v->fat_bits == 16) return val >= 0xFFF8u;
    return (val & 0x0FFFFFFFu) >= 0x0FFFFFF8u;
}
static int fat_is_bad(SkyFatVol *v, uint32_t val)
{
    if (v->fat_bits == 12) return val == 0xFF7u;
    if (v->fat_bits == 16) return val == 0xFFF7u;
    return (val & 0x0FFFFFFFu) == 0x0FFFFFF7u;
}
static uint32_t fat_eoc_val(SkyFatVol *v)
{
    if (v->fat_bits == 12) return 0xFFFu;
    if (v->fat_bits == 16) return 0xFFFFu;
    return 0x0FFFFFFFu;
}

static int fat_get(SkyFatVol *v, uint32_t cl, uint32_t *val)
{
    if (cl < 2 || cl > v->max_cluster) return SK_E_IO;
    uint64_t fat_base = (uint64_t)v->reserved * v->bps;
    uint8_t b[4];
    int r;
    if (v->fat_bits == 12) {
        uint64_t off = fat_base + cl + (cl / 2u);
        r = vol_read_bytes(v, off, 2, b);
        if (r) return r;
        uint32_t w = rd16(b);
        *val = (cl & 1u) ? (w >> 4) : (w & 0x0FFFu);
    } else if (v->fat_bits == 16) {
        r = vol_read_bytes(v, fat_base + (uint64_t)cl * 2u, 2, b);
        if (r) return r;
        *val = rd16(b);
    } else {
        r = vol_read_bytes(v, fat_base + (uint64_t)cl * 4u, 4, b);
        if (r) return r;
        *val = rd32(b) & 0x0FFFFFFFu;
    }
    return SK_E_OK;
}
static int fat_set(SkyFatVol *v, uint32_t cl, uint32_t val)
{
    if (v->read_only) return SK_E_ROFS;
    if (cl < 2 || cl > v->max_cluster) return SK_E_IO;
    for (uint32_t f = 0; f < v->num_fats; f++) {
        uint64_t base = (uint64_t)(v->reserved + f * v->fat_sz) * v->bps;
        uint8_t b[4];
        int r;
        if (v->fat_bits == 12) {
            uint64_t off = base + cl + (cl / 2u);
            r = vol_read_bytes(v, off, 2, b);
            if (r) return r;
            uint32_t w = rd16(b);
            if (cl & 1u)
                w = (w & 0x000Fu) | ((val & 0x0FFFu) << 4);
            else
                w = (w & 0xF000u) | (val & 0x0FFFu);
            wr16(b, (uint16_t)w);
            r = vol_write_bytes(v, off, 2, b);
            if (r) return r;
        } else if (v->fat_bits == 16) {
            uint64_t off = base + (uint64_t)cl * 2u;
            wr16(b, (uint16_t)val);
            r = vol_write_bytes(v, off, 2, b);
            if (r) return r;
        } else {
            uint64_t off = base + (uint64_t)cl * 4u;
            r = vol_read_bytes(v, off, 4, b);
            if (r) return r;
            uint32_t old = rd32(b);
            wr32(b, (old & 0xF0000000u) | (val & 0x0FFFFFFFu));
            r = vol_write_bytes(v, off, 4, b);
            if (r) return r;
        }
    }
    return SK_E_OK;
}

static int zero_cluster(SkyFatVol *v, uint32_t cl)
{
    uint8_t zeros[512];
    sf_memset(zeros, 0, sizeof(zeros));
    uint64_t off = cluster_to_byte(v, cl);
    uint32_t secs = v->cluster_bytes / 512u;
    for (uint32_t i = 0; i < secs; i++) {
        int r = vol_write_secs(v, off / 512u + i, 1, zeros);
        if (r) return r;
    }
    return SK_E_OK;
}
static int alloc_cluster(SkyFatVol *v, uint32_t *out)
{
    if (v->read_only) return SK_E_ROFS;
    for (uint32_t cl = 2; cl <= v->max_cluster; cl++) {
        uint32_t val = 0;
        int r = fat_get(v, cl, &val);
        if (r) return r;
        if (val != 0) continue;
        uint32_t eoc = fat_eoc_val(v);
        r = fat_set(v, cl, eoc);
        if (r) return r;
        r = zero_cluster(v, cl);
        if (r) return r;
        *out = cl;
        return SK_E_OK;
    }
    return SK_E_NOSPC;
}
static void free_chain(SkyFatVol *v, uint32_t start)
{
    uint32_t cl = start;
    uint32_t guard = 0;
    while (cl >= 2 && cl <= v->max_cluster && guard++ <= v->clusters) {
        uint32_t next = 0;
        if (fat_get(v, cl, &next)) break;
        fat_set(v, cl, 0);
        if (fat_is_eoc(v, next) || fat_is_bad(v, next) || next < 2) break;
        cl = next;
    }
}

/* ------------------------------------------------------------------ */
/* 目录项解析                                                           */
/* ------------------------------------------------------------------ */
static void format_short_name(const uint8_t ent[32], char out[13])
{
    char base[9], ext[4];
    int bl = 8, el = 3;
    while (bl > 0 && ent[bl - 1] == ' ') bl--;
    while (el > 0 && ent[8 + el - 1] == ' ') el--;
    int k = 0;
    for (int i = 0; i < bl; i++) {
        uint8_t c = ent[i];
        if (i == 0 && c == 0x05) c = 0xE5;
        base[k++] = (char)c;
    }
    base[k] = '\0';
    k = 0;
    for (int i = 0; i < el; i++) ext[k++] = (char)ent[8 + i];
    ext[k] = '\0';
    int pos = 0;
    for (int i = 0; base[i] && pos < 12; i++) out[pos++] = base[i];
    if (ext[0] && pos < 11) {
        out[pos++] = '.';
        for (int i = 0; ext[i] && pos < 12; i++) out[pos++] = ext[i];
    }
    out[pos] = '\0';
}
static void dir_iter_init(SkyFatDir *it, SkyFatVol *v, uint32_t start_cluster,
                          int fixed_root)
{
    sf_memset(it, 0, sizeof(*it));
    it->vol = v;
    it->is_fixed_root = fixed_root ? 1 : 0;
    it->start_cluster = start_cluster;
    it->cur_cluster = start_cluster;
    it->entry_idx = 0;
    if (!fixed_root && (start_cluster < 2 || start_cluster > v->max_cluster))
        it->done = 1;
}
/* 返回 0=取到一项，1=目录结束，负值=读盘错误。 */
static int dir_iter_next_raw(SkyFatVol *v, SkyFatDir *it)
{
    uint32_t entries_per_cluster = v->cluster_bytes / 32u;
    for (;;) {
        if (it->done) return 1;
        uint64_t off;
        if (it->is_fixed_root) {
            if (it->entry_idx >= v->root_ent_cnt) {
                it->done = 1;
                return 1;
            }
            off = v->root_start_sec * v->bps + (uint64_t)it->entry_idx * 32u;
            it->entry_idx++;
        } else {
            if (it->cur_cluster < 2 || it->cur_cluster > v->max_cluster ||
                fat_is_eoc(v, it->cur_cluster) ||
                fat_is_bad(v, it->cur_cluster)) {
                it->done = 1;
                return 1;
            }
            if (it->entry_idx >= entries_per_cluster) {
                uint32_t next = 0;
                int r = fat_get(v, it->cur_cluster, &next);
                if (r) return -r;
                if (fat_is_eoc(v, next) || fat_is_bad(v, next) || next < 2 ||
                    next > v->max_cluster) {
                    it->done = 1;
                    return 1;
                }
                it->cur_cluster = next;
                it->entry_idx = 0;
                continue;
            }
            off = cluster_to_byte(v, it->cur_cluster) +
                  (uint64_t)it->entry_idx * 32u;
            it->entry_idx++;
        }
        uint8_t ent[32];
        int r = vol_read_bytes(v, off, 32, ent);
        if (r) return -r;
        if (ent[0] == 0x00) {
            it->done = 1;
            return 1;
        }
        if (ent[0] == 0xE5) {
            it->lfn_active = 0;
            it->lfn_len = 0;
            continue;
        }
        uint8_t attr = ent[11];
        if (attr == 0x0F) {
            uint8_t seq = (uint8_t)(ent[0] & 0x1Fu);
            if (seq == 0 || seq > 20) continue;
            if (ent[0] & 0x40u) {
                sf_memset(it->lfn, 0, sizeof(it->lfn));
                it->lfn_len = 0;
                it->lfn_active = 1;
            }
            if (!it->lfn_active) {
                sf_memset(it->lfn, 0, sizeof(it->lfn));
                it->lfn_len = 0;
                it->lfn_active = 1;
            }
            uint16_t idxbase = (uint16_t)((seq - 1u) * 13u);
            for (int i = 0; i < 13; i++) {
                uint32_t po;
                if (i < 5) po = 1u + (uint32_t)i * 2u;
                else if (i < 11) po = 14u + (uint32_t)(i - 5) * 2u;
                else po = 28u + (uint32_t)(i - 11) * 2u;
                uint16_t cp = rd16(ent + po);
                uint16_t idx = (uint16_t)(idxbase + i);
                if (idx >= sizeof(it->lfn) - 1u) continue;
                if (cp == 0x0000u || cp == 0xFFFFu) it->lfn[idx] = '\0';
                else it->lfn[idx] = (cp < 0x80u) ? (char)cp : '?';
                if ((uint16_t)(idx + 1u) > it->lfn_len)
                    it->lfn_len = (uint16_t)(idx + 1u);
            }
            continue;
        }
        if (attr & 0x08u) {
            it->lfn_active = 0;
            it->lfn_len = 0;
            continue;
        }
        sf_memset(&it->de, 0, sizeof(it->de));
        format_short_name(ent, it->de.short_name);
        if (it->lfn_active && it->lfn_len > 0 && it->lfn[0] != '\0') {
            if (it->lfn_len > sizeof(it->lfn) - 1u)
                it->lfn_len = (uint16_t)(sizeof(it->lfn) - 1u);
            it->lfn[it->lfn_len] = '\0';
            copy_str(it->de.name, it->lfn, sizeof(it->de.name));
        } else {
            copy_str(it->de.name, it->de.short_name, sizeof(it->de.name));
        }
        it->lfn_active = 0;
        it->lfn_len = 0;
        it->de.name_length = (uint8_t)sf_strlen(it->de.name);
        it->de.attr = attr;
        uint32_t hi = (v->fat_bits == 32)
                          ? ((uint32_t)rd16(ent + 20) << 16)
                          : 0u;
        it->de.first_cluster = hi | (uint32_t)rd16(ent + 26);
        it->de.size = rd32(ent + 28);
        it->de.slot_offset = off;
        return 0;
    }
}

static uint32_t root_start_cluster(SkyFatVol *v)
{
    return v->fat_bits == 32 ? v->root_cluster : 0u;
}
static int root_is_fixed(SkyFatVol *v)
{
    return v->fat_bits != 32;
}

/* 0=找到，SK_E_NOENT=没找到，其他=错误。 */
static int dir_lookup(SkyFatVol *v, uint32_t start, int fixed,
                      const char *name, SkyFatDirEntry *out)
{
    SkyFatDir it;
    dir_iter_init(&it, v, start, fixed);
    for (;;) {
        int r = dir_iter_next_raw(v, &it);
        if (r < 0) return -r;
        if (r > 0) return SK_E_NOENT;
        if (name_eq_ci(it.de.name, name) ||
            name_eq_ci(it.de.short_name, name)) {
            if (out) *out = it.de;
            return SK_E_OK;
        }
    }
}

/* 在目录里找空闲槽位；没有则给非固定根目录追加一个簇。 */
static int dir_alloc_slot(SkyFatVol *v, uint32_t start, int fixed,
                          uint64_t *slot_off)
{
    uint32_t entries_per_cluster = v->cluster_bytes / 32u;
    if (fixed) {
        for (uint32_t i = 0; i < v->root_ent_cnt; i++) {
            uint64_t off = v->root_start_sec * v->bps + (uint64_t)i * 32u;
            uint8_t ent[32];
            int r = vol_read_bytes(v, off, 32, ent);
            if (r) return r;
            if (ent[0] == 0x00 || ent[0] == 0xE5) {
                *slot_off = off;
                return SK_E_OK;
            }
        }
        return SK_E_NOSPC;
    }
    if (start < 2 || start > v->max_cluster) return SK_E_IO;
    uint32_t cl = start;
    uint32_t guard = 0;
    while (cl >= 2 && cl <= v->max_cluster && guard++ <= v->clusters) {
        uint64_t base = cluster_to_byte(v, cl);
        for (uint32_t i = 0; i < entries_per_cluster; i++) {
            uint64_t off = base + (uint64_t)i * 32u;
            uint8_t ent[32];
            int r = vol_read_bytes(v, off, 32, ent);
            if (r) return r;
            if (ent[0] == 0x00 || ent[0] == 0xE5) {
                *slot_off = off;
                return SK_E_OK;
            }
        }
        uint32_t next = 0;
        int r = fat_get(v, cl, &next);
        if (r) return r;
        if (fat_is_eoc(v, next) || fat_is_bad(v, next) ||
            next < 2 || next > v->max_cluster) {
            if (v->read_only) return SK_E_ROFS;
            uint32_t nc = 0;
            r = alloc_cluster(v, &nc);
            if (r) return r;
            r = fat_set(v, cl, nc);
            if (r) return r;
            *slot_off = cluster_to_byte(v, nc);
            return SK_E_OK;
        }
        cl = next;
    }
    return SK_E_NOSPC;
}

static int make_sfn_name(const char *name, uint8_t out11[11])
{
    size_t len = sf_strlen(name);
    if (len == 0 || len > 12) return SK_E_NAMETOOLONG;
    int dot = -1;
    for (size_t i = 0; i < len; i++) {
        if (name[i] == '.') {
            if (dot >= 0) return SK_E_NAMETOOLONG;
            dot = (int)i;
        }
    }
    size_t blen = dot >= 0 ? (size_t)dot : len;
    size_t elen = dot >= 0 ? len - (size_t)dot - 1u : 0u;
    if (blen == 0 || blen > 8 || elen > 3) return SK_E_NAMETOOLONG;
    sf_memset(out11, ' ', 11);
    for (size_t i = 0; i < blen; i++) {
        char c = ch_up(name[i]);
        if (c <= ' ' || c == '.') return SK_E_INVAL;
        out11[i] = (uint8_t)c;
    }
    for (size_t i = 0; i < elen; i++) {
        char c = ch_up(name[(size_t)dot + 1u + i]);
        if (c <= ' ' || c == '.') return SK_E_INVAL;
        out11[8 + i] = (uint8_t)c;
    }
    return SK_E_OK;
}
static void build_sfn_entry(uint8_t ent[32], const uint8_t name11[11],
                            uint8_t attr, uint32_t first_cluster, uint32_t size)
{
    sf_memset(ent, 0, 32);
    sf_memcpy(ent, name11, 11);
    ent[11] = attr;
    wr16(ent + 20, (uint16_t)(first_cluster >> 16));
    wr16(ent + 26, (uint16_t)(first_cluster & 0xFFFFu));
    wr32(ent + 28, size);
}
static int write_dir_entry_at(SkyFatVol *v, uint64_t slot_off,
                              const uint8_t ent[32])
{
    return vol_write_bytes(v, slot_off, 32, ent);
}
static int update_file_entry(SkyFatVol *v, SkyFatFile *f)
{
    uint8_t ent[32];
    int r = vol_read_bytes(v, f->slot_offset, 32, ent);
    if (r) return r;
    uint32_t cl = f->first_cluster;
    wr16(ent + 20, (v->fat_bits == 32) ? (uint16_t)(cl >> 16) : 0u);
    wr16(ent + 26, (uint16_t)(cl & 0xFFFFu));
    wr32(ent + 28, f->size);
    return write_dir_entry_at(v, f->slot_offset, ent);
}

/* ------------------------------------------------------------------ */
/* 挂载点与路径                                                         */
/* ------------------------------------------------------------------ */
static SkyFatVol *find_fat_mount_path(const char *path, const char **rel)
{
    if (!path || path[0] != '/') return nullptr;
    SkyFatVol *best = nullptr;
    const char *best_rel = nullptr;
    size_t best_len = 0;
    for (int i = 0; i < SKY_FAT_MAX_MOUNTS; i++) {
        SkyFatVol *v = &g_fat_mounts[i];
        if (!v->used) continue;
        size_t n = sf_strlen(v->name);
        if (n == 1 && v->name[0] == '/') {
            if (!best) { best = v; best_rel = path; best_len = 1; }
            continue;
        }
        if (sf_strlen(path) < n) continue;
        int eq = 1;
        for (size_t j = 0; j < n; j++)
            if (path[j] != v->name[j]) { eq = 0; break; }
        if (!eq) continue;
        if (path[n] != '\0' && path[n] != '/') continue;
        if (n > best_len) {
            best = v;
            best_rel = path + n;
            best_len = n;
        }
    }
    if (best && rel) {
        const char *p = best_rel ? best_rel : path;
        while (*p == '/') p++;
        *rel = p;
    }
    return best;
}
static SkyFatVol *find_fat_mount_name(const char *name)
{
    char norm[64];
    if (!name) return nullptr;
    normalize_mount_name(name, norm, sizeof(norm));
    for (int i = 0; i < SKY_FAT_MAX_MOUNTS; i++) {
        if (g_fat_mounts[i].used && str_eq(g_fat_mounts[i].name, norm))
            return &g_fat_mounts[i];
    }
    return nullptr;
}

/* 解析目录路径；返回 0 并填 start/fixed。 */
static int resolve_dir_rel(SkyFatVol *v, const char *rel, uint32_t *start_out,
                           int *fixed_out)
{
    uint32_t start = root_start_cluster(v);
    int fixed = root_is_fixed(v);
    while (*rel) {
        while (*rel == '/') rel++;
        if (!*rel) break;
        const char *p = rel;
        while (*rel && *rel != '/') rel++;
        size_t len = (size_t)(rel - p);
        if (len > SKY_FAT_NAME_MAX) return SK_E_NAMETOOLONG;
        char comp[SKY_FAT_NAME_MAX + 1];
        sf_memcpy(comp, p, len);
        comp[len] = '\0';
        SkyFatDirEntry de;
        int r = dir_lookup(v, start, fixed, comp, &de);
        if (r) return r;
        if (!(de.attr & SKY_FAT_ATTR_DIRECTORY)) return SK_E_NOTDIR;
        start = de.first_cluster;
        fixed = 0;
        if (start < 2) return SK_E_NOENT;
    }
    if (start_out) *start_out = start;
    if (fixed_out) *fixed_out = fixed;
    return SK_E_OK;
}
static int split_parent(SkyFatVol *v, const char *path,
                        char parent_rel[SKY_FAT_PATH_MAX],
                        char base[SKY_FAT_NAME_MAX + 1])
{
    const char *rel = nullptr;
    if (find_fat_mount_path(path, &rel) != v) return SK_E_INVAL;
    size_t len = sf_strlen(rel);
    while (len > 0 && rel[len - 1] == '/') len--;
    if (len == 0) return SK_E_ISDIR;
    if (len >= SKY_FAT_PATH_MAX) return SK_E_NAMETOOLONG;
    char work[SKY_FAT_PATH_MAX];
    sf_memcpy(work, rel, len);
    work[len] = '\0';
    int slash = -1;
    for (int i = (int)len - 1; i >= 0; i--)
        if (work[i] == '/') { slash = i; break; }
    const char *b = slash >= 0 ? work + slash + 1 : work;
    size_t blen = sf_strlen(b);
    if (blen == 0) return SK_E_ISDIR;
    if (blen > SKY_FAT_NAME_MAX) return SK_E_NAMETOOLONG;
    sf_memcpy(base, b, blen + 1);
    if (slash < 0) parent_rel[0] = '\0';
    else {
        sf_memcpy(parent_rel, work, (size_t)slash);
        parent_rel[slash] = '\0';
    }
    return SK_E_OK;
}

static int create_dir_in_dir(SkyFatVol *v, uint32_t parent_start,
                             int parent_fixed, const uint8_t name11[11],
                             uint32_t *new_cluster_out)
{
    if (v->read_only) return SK_E_ROFS;
    uint32_t nc = 0;
    int r = alloc_cluster(v, &nc);
    if (r) return r;
    uint8_t dots[64];
    uint8_t n1[11], n2[11];
    sf_memset(n1, ' ', 11);
    n1[0] = '.';
    sf_memset(n2, ' ', 11);
    n2[0] = '.'; n2[1] = '.';
    uint32_t parent_cl = parent_fixed ? 0u : parent_start;
    build_sfn_entry(dots, n1, SKY_FAT_ATTR_DIRECTORY, nc, 0);
    build_sfn_entry(dots + 32, n2, SKY_FAT_ATTR_DIRECTORY, parent_cl, 0);
    r = vol_write_bytes(v, cluster_to_byte(v, nc), 64, dots);
    if (r) { free_chain(v, nc); return r; }
    uint64_t slot = 0;
    r = dir_alloc_slot(v, parent_start, parent_fixed, &slot);
    if (r) { free_chain(v, nc); return r; }
    uint8_t ent[32];
    build_sfn_entry(ent, name11, SKY_FAT_ATTR_DIRECTORY, nc, 0);
    r = write_dir_entry_at(v, slot, ent);
    if (r) { free_chain(v, nc); return r; }
    if (new_cluster_out) *new_cluster_out = nc;
    return SK_E_OK;
}

/* ------------------------------------------------------------------ */
/* 文件操作                                                             */
/* ------------------------------------------------------------------ */
/* 取文件第 idx 个簇；create=0 时不存在返回 1，存在返回 0。 */
static int file_cluster_at(SkyFatVol *v, SkyFatFile *f, uint32_t idx,
                           int create, uint32_t *out)
{
    if (f->first_cluster == 0) {
        if (!create) return 1;
        uint32_t nc = 0;
        int r = alloc_cluster(v, &nc);
        if (r) return r;
        f->first_cluster = nc;
    }
    uint32_t cur = f->first_cluster;
    uint32_t i = 0;
    while (i < idx) {
        uint32_t next = 0;
        int r = fat_get(v, cur, &next);
        if (r) return r;
        if (fat_is_eoc(v, next) || fat_is_bad(v, next) || next < 2) {
            if (!create) return 1;
            uint32_t nc = 0;
            r = alloc_cluster(v, &nc);
            if (r) return r;
            r = fat_set(v, cur, nc);
            if (r) return r;
            cur = nc;
        } else {
            cur = next;
        }
        i++;
    }
    *out = cur;
    return 0;
}

int skyfat_open(SkyFatFile *f, const char *path, int flags)
{
    if (!f || !path) return SK_E_INVAL;
    sf_memset(f, 0, sizeof(*f));
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    int acc = flags & 3;
    if (acc != O_RDONLY && v->read_only) return SK_E_ROFS;
    char parent_rel[SKY_FAT_PATH_MAX];
    char base[SKY_FAT_NAME_MAX + 1];
    int rc = split_parent(v, path, parent_rel, base);
    if (rc) return rc;
    uint32_t pstart = 0;
    int pfixed = 0;
    rc = resolve_dir_rel(v, parent_rel, &pstart, &pfixed);
    if (rc) return rc;
    SkyFatDirEntry de;
    rc = dir_lookup(v, pstart, pfixed, base, &de);
    if (rc == SK_E_OK) {
        if (de.attr & SKY_FAT_ATTR_DIRECTORY) return SK_E_ISDIR;
        if ((flags & O_CREAT) && (flags & O_EXCL)) return SK_E_EXIST;
        uint32_t fst = de.first_cluster;
        uint32_t fsz = de.size;
        if ((flags & O_TRUNC) && acc != O_RDONLY) {
            if (fst >= 2) free_chain(v, fst);
            fst = 0;
            fsz = 0;
            uint8_t ent[32];
            rc = vol_read_bytes(v, de.slot_offset, 32, ent);
            if (rc) return rc;
            wr16(ent + 20, 0);
            wr16(ent + 26, 0);
            wr32(ent + 28, 0);
            rc = write_dir_entry_at(v, de.slot_offset, ent);
            if (rc) return rc;
        }
        f->vol = v;
        f->first_cluster = fst;
        f->size = fsz;
        f->pos = (flags & O_APPEND) ? fsz : 0u;
        f->open_flags = (uint32_t)flags;
        f->parent_cluster = pstart;
        f->parent_fixed_root = (uint8_t)pfixed;
        f->slot_offset = de.slot_offset;
        f->valid = 1;
        f->is_dir = 0;
        return SK_E_OK;
    }
    if (rc != SK_E_NOENT) return rc;
    if (!(flags & O_CREAT)) return SK_E_NOENT;
    uint8_t name11[11];
    rc = make_sfn_name(base, name11);
    if (rc) return rc;
    uint64_t slot = 0;
    rc = dir_alloc_slot(v, pstart, pfixed, &slot);
    if (rc) return rc;
    uint8_t ent[32];
    build_sfn_entry(ent, name11, SKY_FAT_ATTR_ARCHIVE, 0, 0);
    rc = write_dir_entry_at(v, slot, ent);
    if (rc) return rc;
    f->vol = v;
    f->first_cluster = 0;
    f->size = 0;
    f->pos = 0;
    f->open_flags = (uint32_t)flags;
    f->parent_cluster = pstart;
    f->parent_fixed_root = (uint8_t)pfixed;
    f->slot_offset = slot;
    f->valid = 1;
    f->is_dir = 0;
    return SK_E_OK;
}

int skyfat_read(SkyFatFile *f, void *buf, size_t size, size_t *rcnt)
{
    if (rcnt) *rcnt = 0;
    if (!f || !f->vol || !f->valid) return SK_E_INVAL;
    if (size == 0) return SK_E_OK;
    if (!buf) return SK_E_INVAL;
    SkyFatVol *v = f->vol;
    if (f->pos >= f->size) return SK_E_OK;
    uint32_t avail = f->size - f->pos;
    uint32_t want = (uint32_t)size;
    if (want > avail) want = avail;
    uint32_t done = 0;
    int err = SK_E_OK;
    while (done < want) {
        uint32_t pos = f->pos + done;
        uint32_t ci = pos / v->cluster_bytes;
        uint32_t off = pos % v->cluster_bytes;
        uint32_t chunk = v->cluster_bytes - off;
        if (chunk > want - done) chunk = want - done;
        uint32_t cl = 0;
        int r = file_cluster_at(v, f, ci, 0, &cl);
        if (r < 0) { err = -r; break; }
        if (r == 1) break;
        r = vol_read_bytes(v, cluster_to_byte(v, cl) + off, chunk,
                           (uint8_t *)buf + done);
        if (r) { err = r; break; }
        done += chunk;
    }
    f->pos += done;
    if (rcnt) *rcnt = done;
    return err;
}

int skyfat_write(SkyFatFile *f, const void *buf, size_t size, size_t *wcnt)
{
    if (wcnt) *wcnt = 0;
    if (!f || !f->vol || !f->valid) return SK_E_INVAL;
    SkyFatVol *v = f->vol;
    if (v->read_only) return SK_E_ROFS;
    if ((f->open_flags & 3) == O_RDONLY) return SK_E_ACCES;
    if (f->is_dir) return SK_E_ISDIR;
    if (size == 0) return SK_E_OK;
    if (!buf) return SK_E_INVAL;
    if (f->open_flags & O_APPEND) f->pos = f->size;
    uint32_t done = 0;
    int err = SK_E_OK;
    while (done < size) {
        uint32_t pos = f->pos + done;
        uint32_t ci = pos / v->cluster_bytes;
        uint32_t off = pos % v->cluster_bytes;
        uint32_t chunk = v->cluster_bytes - off;
        if (chunk > size - done) chunk = (uint32_t)(size - done);
        uint32_t cl = 0;
        int r = file_cluster_at(v, f, ci, 1, &cl);
        if (r) { err = r; break; }
        r = vol_write_bytes(v, cluster_to_byte(v, cl) + off, chunk,
                            (const uint8_t *)buf + done);
        if (r) { err = r; break; }
        done += chunk;
        uint32_t end = pos + chunk;
        if (end > f->size) f->size = end;
    }
    if (done > 0) {
        f->pos += done;
        int ur = update_file_entry(v, f);
        if (ur && err == SK_E_OK) err = ur;
    }
    if (wcnt) *wcnt = done;
    return err;
}

int skyfat_seek(SkyFatFile *f, uint64_t offset, uint32_t whence)
{
    if (!f || !f->vol) return SK_E_INVAL;
    uint64_t base = 0;
    if (whence == SKY_FAT_SEEK_SET) base = 0;
    else if (whence == SKY_FAT_SEEK_CUR) base = f->pos;
    else if (whence == SKY_FAT_SEEK_END) base = f->size;
    else return SK_E_INVAL;
    if (offset > ~(uint64_t)0 - base) return SK_E_INVAL;
    uint64_t np = base + offset;
    if (np > f->size) np = f->size;
    f->pos = (uint32_t)np;
    return SK_E_OK;
}
int skyfat_close(SkyFatFile *f)
{
    if (!f) return SK_E_INVAL;
    f->valid = 0;
    f->vol = nullptr;
    return SK_E_OK;
}
uint64_t skyfat_fsize(SkyFatFile *f)
{
    return (f && f->vol) ? f->size : 0;
}

/* ------------------------------------------------------------------ */
/* 目录 API                                                             */
/* ------------------------------------------------------------------ */
int skyfat_dir_mk(const char *path)
{
    if (!path || path[0] != '/') return SK_E_INVAL;
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    if (v->read_only) return SK_E_ROFS;
    if (!*rel) return SK_E_OK;
    char work[SKY_FAT_PATH_MAX];
    size_t len = sf_strlen(rel);
    if (len >= sizeof(work)) return SK_E_NAMETOOLONG;
    sf_memcpy(work, rel, len + 1);
    uint32_t cur = root_start_cluster(v);
    int cur_fixed = root_is_fixed(v);
    char *p = work;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char *start = p;
        while (*p && *p != '/') p++;
        if (*p) *p++ = '\0';
        size_t nlen = sf_strlen(start);
        if (nlen == 0) continue;
        SkyFatDirEntry de;
        int r = dir_lookup(v, cur, cur_fixed, start, &de);
        if (r == SK_E_OK) {
            if (!(de.attr & SKY_FAT_ATTR_DIRECTORY)) return SK_E_NOTDIR;
            cur = de.first_cluster;
            cur_fixed = 0;
            if (cur < 2) return SK_E_NOENT;
            continue;
        }
        if (r != SK_E_NOENT) return r;
        uint8_t name11[11];
        r = make_sfn_name(start, name11);
        if (r) return r;
        uint32_t nc = 0;
        r = create_dir_in_dir(v, cur, cur_fixed, name11, &nc);
        if (r) return r;
        cur = nc;
        cur_fixed = 0;
    }
    return SK_E_OK;
}

int skyfat_dir_open(SkyFatDir *dir, const char *path)
{
    if (!dir || !path) return SK_E_INVAL;
    sf_memset(dir, 0, sizeof(*dir));
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    uint32_t start = 0;
    int fixed = 0;
    int rc = resolve_dir_rel(v, rel, &start, &fixed);
    if (rc) return rc;
    dir_iter_init(dir, v, start, fixed);
    return SK_E_OK;
}
const SkyFatDirEntry *skyfat_dir_next(SkyFatDir *dir)
{
    if (!dir || !dir->vol) return nullptr;
    int r = dir_iter_next_raw(dir->vol, dir);
    if (r != 0) return nullptr;
    return &dir->de;
}
int skyfat_dir_close(SkyFatDir *dir)
{
    if (!dir) return SK_E_INVAL;
    dir->vol = nullptr;
    return SK_E_OK;
}

/* ------------------------------------------------------------------ */
/* 挂载/卸载/格式化                                                     */
/* ------------------------------------------------------------------ */
int skyfat_mount(SkyBlkDev dev, const char *mount_point, int read_only)
{
    if (!mount_point || !dev.read || !dev.write || dev.sectors < 16)
        return -SK_E_INVAL;
    char norm[64];
    normalize_mount_name(mount_point, norm, sizeof(norm));
    if (!norm[0]) return -SK_E_INVAL;
    SkyFatVol *v = nullptr;
    for (int i = 0; i < SKY_FAT_MAX_MOUNTS; i++) {
        if (!g_fat_mounts[i].used) {
            if (!v) v = &g_fat_mounts[i];
        } else if (str_eq(g_fat_mounts[i].name, norm)) {
            return -SK_E_EXIST;
        }
    }
    if (!v) return -SK_E_NOMEM;
    uint8_t boot[512];
    if (dev.read(dev.ctx, 0, 1, boot) != 0) return -SK_E_IO;
    uint16_t bps = rd16(boot + 11);
    uint8_t spc = boot[13];
    uint16_t rsvd = rd16(boot + 14);
    uint8_t nfats = boot[16];
    uint16_t root_ent = rd16(boot + 17);
    uint16_t tot16 = rd16(boot + 19);
    uint16_t fatsz16 = rd16(boot + 22);
    uint32_t tot32 = rd32(boot + 32);
    uint32_t fatsz32 = rd32(boot + 36);
    uint32_t root_clus = rd32(boot + 44);
    if (bps < 512 || bps > 4096 || (bps & (bps - 1u))) return -SK_E_INVAL;
    if (spc == 0 || (spc & (spc - 1u)) || spc > 128) return -SK_E_INVAL;
    if (rsvd == 0 || nfats < 1 || nfats > 2) return -SK_E_INVAL;
    uint32_t fatsz = fatsz16 ? fatsz16 : fatsz32;
    uint32_t totsec = tot16 ? tot16 : tot32;
    if (!fatsz || !totsec) return -SK_E_INVAL;
    if ((uint64_t)totsec * bps > dev.sectors * 512u) return -SK_E_INVAL;
    uint32_t root_sec = ((uint32_t)root_ent * 32u + bps - 1u) / bps;
    uint32_t data_start = (uint32_t)rsvd + (uint32_t)nfats * fatsz + root_sec;
    if (data_start >= totsec) return -SK_E_INVAL;
    uint32_t clusters = (totsec - data_start) / spc;
    if (clusters == 0 || clusters >= 0x0FFFFFF0u) return -SK_E_INVAL;
    uint8_t bits;
    if (clusters < 4085u) bits = 12;
    else if (clusters < 65525u) bits = 16;
    else bits = 32;
    uint64_t need_bytes;
    if (bits == 12)
        need_bytes = ((uint64_t)(clusters + 2u) * 3u + 1u) / 2u;
    else if (bits == 16)
        need_bytes = (uint64_t)(clusters + 2u) * 2u;
    else
        need_bytes = (uint64_t)(clusters + 2u) * 4u;
    if (need_bytes > (uint64_t)fatsz * bps) return -SK_E_INVAL;
    if (bits == 32 && (root_clus < 2 || root_clus > clusters + 1u))
        return -SK_E_INVAL;
    if (root_sec == 0 && bits != 32) return -SK_E_INVAL;
    sf_memset(v, 0, sizeof(*v));
    v->used = true;
    v->read_only = read_only != 0;
    v->dev = dev;
    copy_str(v->name, norm, sizeof(v->name));
    v->bps = bps;
    v->spc = spc;
    v->reserved = rsvd;
    v->num_fats = nfats;
    v->root_ent_cnt = root_ent;
    v->fat_sz = fatsz;
    v->tot_sec = totsec;
    v->root_start_sec = (uint64_t)rsvd + (uint64_t)nfats * fatsz;
    v->data_start_sec = data_start;
    v->clusters = clusters;
    v->max_cluster = clusters + 1u;
    v->cluster_bytes = (uint32_t)spc * bps;
    v->root_cluster = (bits == 32) ? root_clus : 0u;
    v->fat_bits = bits;
    return 0;
}

int skyfat_umount(const char *mount_point)
{
    SkyFatVol *v = find_fat_mount_name(mount_point);
    if (!v) return -SK_E_NOENT;
    sf_memset(v, 0, sizeof(*v));
    return 0;
}

static int dev_write_sec_raw(SkyBlkDev *dev, uint64_t lba, uint32_t count,
                             const void *buf)
{
    if (!dev || !dev->write || lba + count > dev->sectors) return SK_E_IO;
    return dev->write(dev->ctx, lba, count, buf) == 0 ? SK_E_OK : SK_E_IO;
}

int skyfat_format(SkyBlkDev dev, int fat_bits, uint32_t total_sectors)
{
    if (!dev.read || !dev.write) return -SK_E_INVAL;
    if (fat_bits != 12 && fat_bits != 16 && fat_bits != 32)
        return -SK_E_INVAL;
    const uint32_t bps = 512u;
    const uint32_t spc = 1u;
    uint32_t reserved = (fat_bits == 32) ? 32u : 1u;
    uint32_t num_fats = 2u;
    uint32_t root_ent = (fat_bits == 32) ? 0u
                      : (fat_bits == 12) ? 224u : 512u;
    uint32_t root_sec = (root_ent * 32u + bps - 1u) / bps;
    if ((uint64_t)total_sectors * bps > dev.sectors * 512u)
        return -SK_E_NOMEM;
    uint32_t fatsz = 1;
    uint32_t clusters = 0;
    for (int it = 0; it < 16; it++) {
        uint32_t meta = reserved + num_fats * fatsz + root_sec;
        if (total_sectors <= meta) return -SK_E_INVAL;
        clusters = (total_sectors - meta) / spc;
        uint64_t need;
        if (fat_bits == 12) need = ((uint64_t)(clusters + 2u) * 3u + 1u) / 2u;
        else if (fat_bits == 16) need = (uint64_t)(clusters + 2u) * 2u;
        else need = (uint64_t)(clusters + 2u) * 4u;
        uint32_t ns = (uint32_t)((need + bps - 1u) / bps);
        if (ns == 0) ns = 1;
        if (ns == fatsz) break;
        fatsz = ns;
    }
    if (clusters == 0) return -SK_E_INVAL;
    if (fat_bits == 12 && clusters >= 4085u) return -SK_E_INVAL;
    if (fat_bits == 16 && (clusters < 4085u || clusters >= 65525u))
        return -SK_E_INVAL;
    if (fat_bits == 32 && clusters < 65525u) return -SK_E_INVAL;
    if (total_sectors > 0xFFFFFFFFu) return -SK_E_INVAL;

    uint8_t sec[512];
    sf_memset(sec, 0, sizeof(sec));
    sec[0] = 0xEB; sec[1] = 0x3C; sec[2] = 0x90;
    const char *oem = "SKYFAT  ";
    for (int i = 0; i < 8; i++) sec[3 + i] = (uint8_t)oem[i];
    wr16(sec + 11, (uint16_t)bps);
    sec[13] = (uint8_t)spc;
    wr16(sec + 14, (uint16_t)reserved);
    sec[16] = (uint8_t)num_fats;
    wr16(sec + 17, (uint16_t)root_ent);
    wr16(sec + 19, total_sectors < 65536u ? (uint16_t)total_sectors : 0);
    sec[21] = 0xF8;
    wr16(sec + 22, fat_bits == 32 ? 0 : (uint16_t)fatsz);
    wr16(sec + 24, 63);
    wr16(sec + 26, 16);
    wr32(sec + 28, 0);
    wr32(sec + 32, (fat_bits == 32 || total_sectors >= 65536u)
                       ? total_sectors : 0u);
    wr32(sec + 36, fat_bits == 32 ? fatsz : 0u);
    wr16(sec + 40, 0);
    wr16(sec + 42, 0);
    wr32(sec + 44, fat_bits == 32 ? 2u : 0u);
    wr16(sec + 48, 0);
    wr16(sec + 50, fat_bits == 32 ? 1u : 0u);
    wr16(sec + 52, fat_bits == 32 ? 6u : 0u);
    sec[62] = 0x29;
    wr32(sec + 67, 0x534B5946u);
    const char *label = "SKYFAT     ";
    for (int i = 0; i < 11; i++) sec[71 + i] = (uint8_t)label[i];
    sec[510] = 0x55; sec[511] = 0xAA;
    int r = dev_write_sec_raw(&dev, 0, 1, sec);
    if (r) return r;

    uint8_t fat0[512];
    sf_memset(fat0, 0, sizeof(fat0));
    if (fat_bits == 12) {
        fat0[0] = 0xF8; fat0[1] = 0xFF; fat0[2] = 0xFF;
    } else if (fat_bits == 16) {
        fat0[0] = 0xF8; fat0[1] = 0xFF; fat0[2] = 0xFF; fat0[3] = 0xFF;
    } else {
        wr32(fat0 + 0, 0x0FFFFFF8u);
        wr32(fat0 + 4, 0x0FFFFFFFu);
        wr32(fat0 + 8, 0x0FFFFFFFu);
    }
    for (uint32_t f = 0; f < num_fats; f++) {
        uint64_t base = (uint64_t)(reserved + f * fatsz);
        for (uint32_t s = 0; s < fatsz; s++) {
            const void *src = (s == 0) ? (const void *)fat0 : (const void *)sec;
            if (s == 0) {
                uint8_t z[512];
                sf_memset(z, 0, sizeof(z));
                r = dev_write_sec_raw(&dev, base + s, 1,
                                       (s == 0) ? fat0 : z);
            } else {
                uint8_t z[512];
                sf_memset(z, 0, sizeof(z));
                r = dev_write_sec_raw(&dev, base + s, 1, z);
            }
            (void)src;
            if (r) return r;
        }
    }
    uint8_t z[512];
    sf_memset(z, 0, sizeof(z));
    if (fat_bits == 32) {
        uint64_t root_lba = reserved + (uint64_t)num_fats * fatsz;
        for (uint32_t i = 0; i < spc; i++) {
            r = dev_write_sec_raw(&dev, root_lba + i, 1, z);
            if (r) return r;
        }
    } else {
        uint64_t root_lba = reserved + (uint64_t)num_fats * fatsz;
        for (uint32_t i = 0; i < root_sec; i++) {
            r = dev_write_sec_raw(&dev, root_lba + i, 1, z);
            if (r) return r;
        }
    }
    return SK_E_OK;
}