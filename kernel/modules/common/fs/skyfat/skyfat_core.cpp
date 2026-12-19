// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/*
 * 原创 FAT12/16/32 文件系统核心实现（SkyFAT）。
 * 不依赖 FatFs：BPB 解析、FAT 表读写、簇链、VFAT 长名、目录事务、
 * 时间戳/属性、FAT32 FSInfo/备份引导同步和镜像检查都在本文件内独立实现。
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
#define SK_E_BUSY     16
#define SK_E_EXIST    17
#define SK_E_XDEV     18
#define SK_E_NOTDIR   20
#define SK_E_ISDIR    21
#define SK_E_INVAL    22
#define SK_E_FBIG     27
#define SK_E_NOSPC    28
#define SK_E_ROFS     30
#define SK_E_NAMETOOLONG 36
#define SK_E_NOTEMPTY 39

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
    uint16_t fsinfo_sec;
    uint16_t backup_boot_sec;
    uint32_t free_clusters;
    uint32_t alloc_hint;
    bool fsinfo_valid;
    char volume_label[12];
    uint8_t boot_sec[512];
};

static SkyFatVol g_fat_mounts[SKY_FAT_MAX_MOUNTS];
static uint64_t (*g_fat_clock_fn)(void) = nullptr;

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
static char ch_lo(char c)
{
    if (c >= 'A' && c <= 'Z') return (char)(c + 32);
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
/* 时间：DOS 日期时间与 Unix 秒                                          */
/* ------------------------------------------------------------------ */
static int64_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}
static void civil_from_days(int64_t z, int *y, int *m, int *d)
{
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int yy = (int)yoe + (int)era * 400;
    const unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const unsigned mp = (5u * doy + 2u) / 153u;
    const unsigned dd = doy - (153u * mp + 2u) / 5u + 1u;
    const int mm = (int)mp + (mp < 10u ? 3 : -9);
    yy += (mm <= 2);
    *y = yy; *m = mm; *d = (int)dd;
}
static uint64_t dos_to_unix(uint16_t date, uint16_t time)
{
    if (date == 0) return 0;
    int y = 1980 + (int)((date >> 9) & 0x7Fu);
    int m = (int)((date >> 5) & 0x0Fu);
    int d = (int)(date & 0x1Fu);
    if (m < 1 || m > 12 || d < 1 || d > 31) return 0;
    int hh = (int)((time >> 11) & 0x1Fu);
    int mm = (int)((time >> 5) & 0x3Fu);
    int ss = (int)(time & 0x1Fu) * 2;
    int64_t days = days_from_civil(y, m, d);
    int64_t sec = days * 86400 + hh * 3600 + mm * 60 + ss;
    if (sec <= 0) return 0;
    return (uint64_t)sec;
}
static void unix_to_dos(uint64_t t, uint16_t *date, uint16_t *time)
{
    if (!date || !time) return;
    if (t == 0) { *date = 0; *time = 0; return; }
    const uint64_t lo = 315532800ULL;  /* 1980-01-01 */
    const uint64_t hi = 4354819198ULL; /* 2107-12-31 23:59:58 */
    if (t < lo) t = lo;
    if (t > hi) t = hi;
    int64_t days = (int64_t)(t / 86400u);
    uint32_t rem = (uint32_t)(t % 86400u);
    int y, m, d;
    civil_from_days(days, &y, &m, &d);
    uint32_t hh = rem / 3600u;
    rem %= 3600u;
    uint32_t mm = rem / 60u;
    uint32_t ss = (rem % 60u) & ~1u;
    if (y < 1980) y = 1980;
    if (y > 2107) y = 2107;
    *date = (uint16_t)(((uint32_t)(y - 1980) << 9) |
                       ((uint32_t)m << 5) | (uint32_t)d);
    *time = (uint16_t)((hh << 11) | (mm << 5) | (ss / 2u));
}
static uint64_t fat_now(void)
{
    return g_fat_clock_fn ? g_fat_clock_fn() : 0;
}
void skyfat_set_clock(uint64_t (*clock_fn)(void))
{
    g_fat_clock_fn = clock_fn;
}

/* ------------------------------------------------------------------ */
/* UTF-8 / UTF-16 文件名转换                                            */
/* ------------------------------------------------------------------ */
static int utf8_decode(const char *s, uint16_t *out, size_t cap, size_t *units)
{
    if (!s || !out) return SK_E_INVAL;
    size_t n = 0;
    const uint8_t *p = (const uint8_t *)s;
    while (*p) {
        uint32_t cp;
        uint8_t c = *p++;
        if (c < 0x80u) {
            cp = c;
        } else if ((c & 0xE0u) == 0xC0u) {
            if ((p[0] & 0xC0u) != 0x80u) return SK_E_INVAL;
            cp = ((uint32_t)(c & 0x1Fu) << 6) | (uint32_t)(p[0] & 0x3Fu);
            if (cp < 0x80u) return SK_E_INVAL;
            p += 1;
        } else if ((c & 0xF0u) == 0xE0u) {
            if ((p[0] & 0xC0u) != 0x80u || (p[1] & 0xC0u) != 0x80u)
                return SK_E_INVAL;
            cp = ((uint32_t)(c & 0x0Fu) << 12) |
                 ((uint32_t)(p[0] & 0x3Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
            if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu))
                return SK_E_INVAL;
            p += 2;
        } else if ((c & 0xF8u) == 0xF0u) {
            if ((p[0] & 0xC0u) != 0x80u || (p[1] & 0xC0u) != 0x80u ||
                (p[2] & 0xC0u) != 0x80u)
                return SK_E_INVAL;
            cp = ((uint32_t)(c & 0x07u) << 18) |
                 ((uint32_t)(p[0] & 0x3Fu) << 12) |
                 ((uint32_t)(p[1] & 0x3Fu) << 6) | (uint32_t)(p[2] & 0x3Fu);
            if (cp < 0x10000u || cp > 0x10FFFFu) return SK_E_INVAL;
            p += 3;
        } else {
            return SK_E_INVAL;
        }
        if (cp == 0) return SK_E_INVAL;
        if (cp <= 0xFFFFu) {
            if (n >= cap) return SK_E_NAMETOOLONG;
            out[n++] = (uint16_t)cp;
        } else {
            if (n + 2u > cap) return SK_E_NAMETOOLONG;
            uint32_t v = cp - 0x10000u;
            out[n++] = (uint16_t)(0xD800u + (v >> 10));
            out[n++] = (uint16_t)(0xDC00u + (v & 0x3FFu));
        }
    }
    if (units) *units = n;
    return SK_E_OK;
}
static size_t utf16_to_utf8(const uint16_t *u, size_t n, char *out, size_t cap)
{
    if (!out || cap == 0) return 0;
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        uint16_t c = u[i];
        if (c == 0x0000u || c == 0xFFFFu) break;
        uint32_t cp;
        if (c >= 0xD800u && c <= 0xDBFFu) {
            if (i + 1 < n && u[i + 1] >= 0xDC00u && u[i + 1] <= 0xDFFFu) {
                cp = 0x10000u + (((uint32_t)(c - 0xD800u) << 10) |
                                 (uint32_t)(u[i + 1] - 0xDC00u));
                i++;
            } else {
                cp = 0xFFFDu;
            }
        } else if (c >= 0xDC00u && c <= 0xDFFFu) {
            cp = 0xFFFDu;
        } else {
            cp = c;
        }
        uint8_t tmp[4];
        size_t need;
        if (cp < 0x80u) {
            tmp[0] = (uint8_t)cp; need = 1;
        } else if (cp < 0x800u) {
            tmp[0] = (uint8_t)(0xC0u | (cp >> 6));
            tmp[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
            need = 2;
        } else if (cp < 0x10000u) {
            tmp[0] = (uint8_t)(0xE0u | (cp >> 12));
            tmp[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
            tmp[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
            need = 3;
        } else {
            tmp[0] = (uint8_t)(0xF0u | (cp >> 18));
            tmp[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
            tmp[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
            tmp[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
            need = 4;
        }
        if (o + need + 1u > cap) break;
        for (size_t k = 0; k < need; k++) out[o++] = (char)tmp[k];
    }
    out[o] = '\0';
    return o;
}
static int name_char_allowed_ascii(uint8_t c)
{
    if (c <= 0x20u || c >= 0x7Fu) return 0;
    switch (c) {
    case '"': case '*': case '+': case ',': case '/': case ':':
    case ';': case '<': case '=': case '>': case '?': case '[':
    case '\\': case ']': case '|':
        return 0;
    default:
        return 1;
    }
}
static uint8_t sfn_checksum(const uint8_t sfn[11])
{
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++) {
        sum = (uint8_t)(((sum & 1u) ? 0x80u : 0u) + (sum >> 1) + sfn[i]);
    }
    return sum;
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
static uint32_t fat_mask_val(SkyFatVol *v, uint32_t val)
{
    if (v->fat_bits == 12) return val & 0x0FFFu;
    if (v->fat_bits == 16) return val & 0xFFFFu;
    return val & 0x0FFFFFFFu;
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

/* 无分配地顺序扫描 FAT 表空闲簇（用于挂载和检查阶段）。 */
struct FatRawScan {
    uint8_t sec[512];
    uint32_t cached_lba;
    int valid;
};
static int fat_raw_byte(SkyFatVol *v, FatRawScan *sc, uint64_t byte_off,
                        uint8_t *out)
{
    uint64_t abs = (uint64_t)v->reserved * v->bps + byte_off;
    uint32_t lba = (uint32_t)(abs / 512u);
    uint32_t in = (uint32_t)(abs % 512u);
    if (!sc->valid || sc->cached_lba != lba) {
        int r = vol_read_secs(v, lba, 1, sc->sec);
        if (r) return r;
        sc->cached_lba = lba;
        sc->valid = 1;
    }
    *out = sc->sec[in];
    return SK_E_OK;
}
static int fat_raw_entry(SkyFatVol *v, FatRawScan *sc, uint32_t cl,
                         uint32_t *out)
{
    uint64_t boff;
    if (v->fat_bits == 12) boff = cl + (cl / 2u);
    else if (v->fat_bits == 16) boff = (uint64_t)cl * 2u;
    else boff = (uint64_t)cl * 4u;
    if (v->fat_bits == 12) {
        uint8_t b0, b1;
        int r = fat_raw_byte(v, sc, boff, &b0);
        if (r) return r;
        r = fat_raw_byte(v, sc, boff + 1u, &b1);
        if (r) return r;
        uint32_t w = (uint32_t)b0 | ((uint32_t)b1 << 8);
        *out = (cl & 1u) ? (w >> 4) : (w & 0x0FFFu);
        return SK_E_OK;
    }
    if (v->fat_bits == 16) {
        uint8_t b[2];
        for (int i = 0; i < 2; i++) {
            int r = fat_raw_byte(v, sc, boff + (uint64_t)i, &b[i]);
            if (r) return r;
        }
        *out = rd16(b);
        return SK_E_OK;
    }
    uint8_t b[4];
    for (int i = 0; i < 4; i++) {
        int r = fat_raw_byte(v, sc, boff + (uint64_t)i, &b[i]);
        if (r) return r;
    }
    *out = rd32(b) & 0x0FFFFFFFu;
    return SK_E_OK;
}
static int fat_scan_free(SkyFatVol *v, uint32_t *free_out, uint32_t *first_out)
{
    FatRawScan sc;
    sc.valid = 0;
    sc.cached_lba = 0;
    uint32_t free_n = 0, first = 0;
    for (uint32_t cl = 2; cl <= v->max_cluster; cl++) {
        uint32_t val = 0;
        int r = fat_raw_entry(v, &sc, cl, &val);
        if (r) return r;
        if (val == 0) {
            free_n++;
            if (first == 0) first = cl;
        }
    }
    if (free_out) *free_out = free_n;
    if (first_out) *first_out = first;
    return SK_E_OK;
}

static void fsinfo_fill(SkyFatVol *v, uint8_t sec[512])
{
    sf_memset(sec, 0, 512);
    wr32(sec + 0, 0x41615252u);
    wr32(sec + 484, 0x61417272u);
    wr32(sec + 488, v->free_clusters);
    uint32_t nxt = 0xFFFFFFFFu;
    if (v->alloc_hint >= 2 && v->alloc_hint <= v->max_cluster)
        nxt = v->alloc_hint;
    wr32(sec + 492, nxt);
    wr32(sec + 508, 0xAA550000u);
}
static int fsinfo_check_sec(const uint8_t sec[512], uint32_t *free_out,
                            uint32_t *next_out)
{
    if (rd32(sec + 0) != 0x41615252u || rd32(sec + 484) != 0x61417272u ||
        rd32(sec + 508) != 0xAA550000u)
        return 0;
    if (free_out) *free_out = rd32(sec + 488);
    if (next_out) *next_out = rd32(sec + 492);
    return 1;
}
static int fsinfo_sync(SkyFatVol *v)
{
    if (v->fat_bits != 32 || v->read_only || !v->fsinfo_sec) return SK_E_OK;
    uint8_t sec[512];
    fsinfo_fill(v, sec);
    int r = vol_write_secs(v, v->fsinfo_sec, 1, sec);
    if (r) return r;
    if (v->backup_boot_sec >= 1 &&
        (uint32_t)v->backup_boot_sec + 1u < v->reserved) {
        r = vol_write_secs(v, (uint64_t)v->backup_boot_sec + 1u, 1, sec);
        if (r) return r;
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
    if (v->max_cluster < 2) return SK_E_NOSPC;
    uint32_t start = v->alloc_hint;
    if (start < 2 || start > v->max_cluster) start = 2;
    for (uint32_t pass = 0; pass < 2; pass++) {
        uint32_t lo = pass == 0 ? start : 2u;
        uint32_t hi = pass == 0 ? v->max_cluster : start - 1u;
        for (uint32_t cl = lo; cl <= hi; cl++) {
            uint32_t val = 0;
            int r = fat_get(v, cl, &val);
            if (r) return r;
            if (val != 0) continue;
            uint32_t eoc = fat_eoc_val(v);
            r = fat_set(v, cl, eoc);
            if (r) return r;
            r = zero_cluster(v, cl);
            if (r) return r;
            if (v->free_clusters > 0) v->free_clusters--;
            v->alloc_hint = (cl >= v->max_cluster) ? 2u : cl + 1u;
            r = fsinfo_sync(v);
            if (r) return r;
            *out = cl;
            return SK_E_OK;
        }
    }
    return SK_E_NOSPC;
}
static void free_chain(SkyFatVol *v, uint32_t start)
{
    if (start < 2 || start > v->max_cluster) return;
    uint32_t cl = start;
    uint32_t guard = 0;
    uint32_t freed = 0;
    while (cl >= 2 && cl <= v->max_cluster && guard++ <= v->clusters) {
        uint32_t next = 0;
        if (fat_get(v, cl, &next)) break;
        if (next == 0) break;
        if (fat_set(v, cl, 0)) break;
        freed++;
        if (fat_is_eoc(v, next) || fat_is_bad(v, next) || next < 2) break;
        cl = next;
    }
    if (freed) {
        v->free_clusters += freed;
        if (v->free_clusters > v->clusters) v->free_clusters = v->clusters;
        if (cl < v->alloc_hint) v->alloc_hint = cl;
        fsinfo_sync(v);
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
    int lbase = (ent[12] & 0x08u) != 0;
    int lext = (ent[12] & 0x10u) != 0;
    int k = 0;
    for (int i = 0; i < bl; i++) {
        uint8_t c = ent[i];
        if (i == 0 && c == 0x05) c = 0xE5;
        char ch = (char)c;
        if (lbase) ch = ch_lo(ch);
        base[k++] = ch;
    }
    base[k] = '\0';
    k = 0;
    for (int i = 0; i < el; i++) {
        char ch = (char)ent[8 + i];
        if (lext) ch = ch_lo(ch);
        ext[k++] = ch;
    }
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
            if (it->cur_cluster < 2 || it->cur_cluster > v->max_cluster) {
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
            it->lfn_have = 0;
            it->lfn_len = 0;
            continue;
        }
        uint8_t attr = ent[11];
        if (attr == 0x0F) {
            uint8_t seq = (uint8_t)(ent[0] & 0x1Fu);
            if (seq == 0 || seq > 20) continue;
            if (ent[0] & 0x40u) {
                sf_memset(it->lfn16, 0, sizeof(it->lfn16));
                it->lfn_len = 0;
                it->lfn_active = 1;
                it->lfn_have = 1;
                it->lfn_checksum = ent[13];
            }
            if (!it->lfn_active) continue;
            if (ent[13] != it->lfn_checksum) {
                it->lfn_active = 0;
                continue;
            }
            uint16_t idxbase = (uint16_t)((seq - 1u) * 13u);
            for (int i = 0; i < 13; i++) {
                uint32_t po;
                if (i < 5) po = 1u + (uint32_t)i * 2u;
                else if (i < 11) po = 14u + (uint32_t)(i - 5) * 2u;
                else po = 28u + (uint32_t)(i - 11) * 2u;
                uint16_t cp = rd16(ent + po);
                uint16_t idx = (uint16_t)(idxbase + i);
                if (idx >= 260u) continue;
                it->lfn16[idx] = cp;
                if (cp != 0x0000u && cp != 0xFFFFu) {
                    if ((uint16_t)(idx + 1u) > it->lfn_len)
                        it->lfn_len = (uint16_t)(idx + 1u);
                }
            }
            continue;
        }
        if (attr & 0x08u) {
            it->lfn_active = 0;
            it->lfn_have = 0;
            it->lfn_len = 0;
            continue;
        }
        sf_memset(&it->de, 0, sizeof(it->de));
        format_short_name(ent, it->de.short_name);
        int use_lfn = 0;
        if (it->lfn_active && it->lfn_have &&
            it->lfn_checksum == sfn_checksum(ent)) {
            size_t n = it->lfn_len;
            if (n > 255u) n = 255u;
            size_t outn = utf16_to_utf8(it->lfn16, n, it->lfn, sizeof(it->lfn));
            if (outn > 0) {
                copy_str(it->de.name, it->lfn, sizeof(it->de.name));
                use_lfn = 1;
            }
        }
        if (!use_lfn) copy_str(it->de.name, it->de.short_name, sizeof(it->de.name));
        it->lfn_active = 0;
        it->lfn_have = 0;
        it->lfn_len = 0;
        it->de.name_length = (uint8_t)sf_strlen(it->de.name);
        it->de.attr = attr;
        uint32_t hi = (v->fat_bits == 32)
                          ? ((uint32_t)rd16(ent + 20) << 16)
                          : 0u;
        it->de.first_cluster = hi | (uint32_t)rd16(ent + 26);
        it->de.size = rd32(ent + 28);
        it->de.slot_offset = off;
        uint16_t crt_date = rd16(ent + 16);
        uint16_t crt_time = rd16(ent + 14);
        uint16_t mod_date = rd16(ent + 24);
        uint16_t mod_time = rd16(ent + 22);
        uint16_t acc_date = rd16(ent + 18);
        it->de.ctime = dos_to_unix(crt_date, crt_time);
        it->de.mtime = dos_to_unix(mod_date, mod_time);
        it->de.atime = dos_to_unix(acc_date, 0);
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

/* 分配 need 个连续目录槽位；非固定根目录空间不足时追加簇。 */
static int dir_alloc_slots(SkyFatVol *v, uint32_t start, int fixed,
                           uint32_t need, uint64_t out[21])
{
    if (need == 0 || need > 21) return SK_E_INVAL;
    uint64_t run[21];
    uint32_t got = 0;
    if (fixed) {
        for (uint32_t i = 0; i < v->root_ent_cnt; i++) {
            uint64_t off = v->root_start_sec * v->bps + (uint64_t)i * 32u;
            uint8_t b = 0;
            int r = vol_read_bytes(v, off, 1, &b);
            if (r) return r;
            if (b == 0x00 || b == 0xE5) {
                run[got++] = off;
                if (got == need) {
                    for (uint32_t k = 0; k < need; k++) out[k] = run[k];
                    return SK_E_OK;
                }
            } else {
                got = 0;
            }
        }
        return SK_E_NOSPC;
    }
    if (start < 2 || start > v->max_cluster) return SK_E_IO;
    uint32_t cl = start;
    uint32_t entries_per_cluster = v->cluster_bytes / 32u;
    uint32_t guard = 0;
    for (;;) {
        if (cl < 2 || cl > v->max_cluster || guard++ > v->clusters)
            return SK_E_IO;
        uint64_t base = cluster_to_byte(v, cl);
        for (uint32_t i = 0; i < entries_per_cluster; i++) {
            uint64_t off = base + (uint64_t)i * 32u;
            uint8_t b = 0;
            int r = vol_read_bytes(v, off, 1, &b);
            if (r) return r;
            if (b == 0x00 || b == 0xE5) {
                run[got++] = off;
                if (got == need) {
                    for (uint32_t k = 0; k < need; k++) out[k] = run[k];
                    return SK_E_OK;
                }
            } else {
                got = 0;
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
            if (r) { free_chain(v, nc); return r; }
            cl = nc;
            continue;
        }
        cl = next;
    }
}

/* 尝试生成无需 LFN 的精确 8.3 短名；返回 1 表示可以，0 表示需要长名。 */
static int try_exact_sfn(const char *name, uint8_t out11[11], uint8_t *ntflags)
{
    size_t len = sf_strlen(name);
    if (len == 0 || len > 12) return 0;
    int dot = -1;
    for (size_t i = 0; i < len; i++) {
        if (name[i] == '.') {
            if (dot >= 0 || i == 0 || i + 1u == len) return 0;
            dot = (int)i;
        }
    }
    size_t blen = dot >= 0 ? (size_t)dot : len;
    size_t elen = dot >= 0 ? len - (size_t)dot - 1u : 0u;
    if (blen == 0 || blen > 8 || elen > 3) return 0;
    int bup = 0, blo = 0, eup = 0, elo = 0;
    for (size_t i = 0; i < blen; i++) {
        uint8_t c = (uint8_t)name[i];
        if (!name_char_allowed_ascii(c) || c == '.') return 0;
        if (c >= 'A' && c <= 'Z') bup = 1;
        if (c >= 'a' && c <= 'z') blo = 1;
    }
    for (size_t i = 0; i < elen; i++) {
        uint8_t c = (uint8_t)name[(size_t)dot + 1u + i];
        if (!name_char_allowed_ascii(c) || c == '.') return 0;
        if (c >= 'A' && c <= 'Z') eup = 1;
        if (c >= 'a' && c <= 'z') elo = 1;
    }
    if ((bup && blo) || (eup && elo)) return 0;
    uint8_t flags = 0;
    if (blo) flags |= 0x08u;
    if (elo) flags |= 0x10u;
    sf_memset(out11, ' ', 11);
    for (size_t i = 0; i < blen; i++)
        out11[i] = (uint8_t)ch_up(name[i]);
    for (size_t i = 0; i < elen; i++)
        out11[8 + i] = (uint8_t)ch_up(name[(size_t)dot + 1u + i]);
    if (ntflags) *ntflags = flags;
    return 1;
}
static int make_unique_sfn(SkyFatVol *v, uint32_t start, int fixed,
                           const char *name, uint8_t attr,
                           uint8_t out11[11], uint8_t *need_lfn)
{
    uint8_t flags = 0;
    if (try_exact_sfn(name, out11, &flags)) {
        if (need_lfn) *need_lfn = 0;
        return SK_E_OK;
    }
    size_t len = sf_strlen(name);
    int last_dot = -1;
    for (size_t i = 0; i < len; i++)
        if (name[i] == '.') last_dot = (int)i;
    size_t base_end = last_dot > 0 ? (size_t)last_dot : len;
    char prefix[8];
    int pn = 0;
    for (size_t i = 0; i < base_end && pn < 6; i++) {
        uint8_t c = (uint8_t)name[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9')) {
            prefix[pn++] = ch_up((char)c);
        } else if (c == '_' || c == '-' || c == '$' || c == '%' ||
                   c == '#' || c == '@' || c == '!' || c == '~') {
            prefix[pn++] = (char)c;
        }
    }
    if (pn == 0) {
        const char *def = (attr & SKY_FAT_ATTR_DIRECTORY) ? "DIR" : "FILE";
        while (def[pn] && pn < 6) { prefix[pn] = def[pn]; pn++; }
    }
    char ext[4];
    int en = 0;
    if (last_dot > 0 && (size_t)last_dot + 1u < len) {
        size_t startext = (size_t)last_dot + 1u;
        size_t elen = len - startext;
        if (elen >= 1 && elen <= 3) {
            int ok = 1;
            for (size_t i = 0; i < elen; i++) {
                uint8_t c = (uint8_t)name[startext + i];
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9'))) { ok = 0; break; }
            }
            if (ok) {
                for (size_t i = 0; i < elen; i++)
                    ext[en++] = ch_up(name[startext + i]);
            }
        }
    }
    for (int suffix = 1; suffix <= 999; suffix++) {
        char num[8];
        int nn = 0;
        int x = suffix;
        char rev[8];
        int rn = 0;
        while (x > 0) { rev[rn++] = (char)('0' + (x % 10)); x /= 10; }
        for (int i = rn - 1; i >= 0; i--) num[nn++] = rev[i];
        num[nn] = '\0';
        int maxpre = 8 - 1 - nn;
        if (maxpre < 1) continue;
        uint8_t sfn[11];
        sf_memset(sfn, ' ', 11);
        int k = 0;
        for (int i = 0; i < pn && i < maxpre; i++) sfn[k++] = (uint8_t)prefix[i];
        if (k == 0) sfn[k++] = 'F';
        sfn[k++] = '~';
        for (int i = 0; i < nn && k < 8; i++) sfn[k++] = (uint8_t)num[i];
        for (int i = 0; i < en && i < 3; i++) sfn[8 + i] = (uint8_t)ext[i];
        char cand[13];
        int cn = 0;
        int bl = 8;
        while (bl > 0 && sfn[bl - 1] == ' ') bl--;
        for (int i = 0; i < bl; i++) cand[cn++] = (char)sfn[i];
        int el = en;
        if (el > 0) {
            cand[cn++] = '.';
            for (int i = 0; i < el; i++) cand[cn++] = (char)sfn[8 + i];
        }
        cand[cn] = '\0';
        SkyFatDirEntry tmp;
        int r = dir_lookup(v, start, fixed, cand, &tmp);
        if (r == SK_E_NOENT) {
            sf_memcpy(out11, sfn, 11);
            if (need_lfn) *need_lfn = 1;
            return SK_E_OK;
        }
        if (r != SK_E_OK) return r;
    }
    return SK_E_EXIST;
}

static void build_sfn_entry(uint8_t ent[32], const uint8_t name11[11],
                            uint8_t attr, uint8_t ntflags, uint32_t first_cluster,
                            uint32_t size, uint64_t ctime, uint64_t mtime,
                            uint64_t atime)
{
    sf_memset(ent, 0, 32);
    sf_memcpy(ent, name11, 11);
    ent[11] = attr;
    ent[12] = ntflags;
    ent[13] = 0;
    uint16_t d, t;
    unix_to_dos(ctime, &d, &t);
    wr16(ent + 14, t);
    wr16(ent + 16, d);
    unix_to_dos(atime, &d, &t);
    wr16(ent + 18, d);
    wr16(ent + 20, (uint16_t)(first_cluster >> 16));
    unix_to_dos(mtime, &d, &t);
    wr16(ent + 22, t);
    wr16(ent + 24, d);
    wr16(ent + 26, (uint16_t)(first_cluster & 0xFFFFu));
    wr32(ent + 28, size);
}
static int write_dir_entry_at(SkyFatVol *v, uint64_t slot_off,
                              const uint8_t ent[32])
{
    return vol_write_bytes(v, slot_off, 32, ent);
}
static int dir_create_entry(SkyFatVol *v, uint32_t pstart, int pfixed,
                            const char *name, uint8_t attr, uint32_t cluster,
                            uint32_t size, uint64_t ctime, uint64_t mtime,
                            uint64_t atime, uint64_t *slot_out)
{
    if (v->read_only) return SK_E_ROFS;
    size_t nlen = sf_strlen(name);
    if (nlen == 0 || nlen > SKY_FAT_NAME_MAX) return SK_E_NAMETOOLONG;
    if (str_eq(name, ".") || str_eq(name, "..")) return SK_E_INVAL;
    uint16_t u16[256];
    size_t units = 0;
    int r = utf8_decode(name, u16, 256, &units);
    if (r) return r;
    if (units == 0 || units > 255) return SK_E_NAMETOOLONG;
    uint8_t sfn[11];
    uint8_t need_lfn = 0, ntflags = 0;
    uint8_t chk = 0;
    r = make_unique_sfn(v, pstart, pfixed, name, attr, sfn, &need_lfn);
    if (r) return r;
    if (!need_lfn) {
        /* 重新取精确短名的 NT 大小写标志。 */
        try_exact_sfn(name, sfn, &ntflags);
    }
    uint32_t lfn_entries = 0;
    if (need_lfn) lfn_entries = (uint32_t)((units + 12u) / 13u);
    if (lfn_entries > 20) return SK_E_NAMETOOLONG;
    uint32_t need = lfn_entries + 1u;
    uint64_t slots[21];
    r = dir_alloc_slots(v, pstart, pfixed, need, slots);
    if (r) return r;
    if (need_lfn) {
        chk = sfn_checksum(sfn);
        for (uint32_t k = 0; k < lfn_entries; k++) {
            uint32_t seq = lfn_entries - k;
            uint8_t ent[32];
            sf_memset(ent, 0, 32);
            ent[0] = (uint8_t)(seq | (k == 0 ? 0x40u : 0u));
            ent[11] = SKY_FAT_ATTR_LFN;
            ent[12] = 0;
            ent[13] = chk;
            ent[26] = 0;
            ent[27] = 0;
            uint32_t base = (seq - 1u) * 13u;
            for (uint32_t i = 0; i < 13; i++) {
                uint32_t idx = base + i;
                uint16_t cp;
                if (idx < units) cp = u16[idx];
                else if (idx == units) cp = 0x0000u;
                else cp = 0xFFFFu;
                uint32_t po;
                if (i < 5) po = 1u + i * 2u;
                else if (i < 11) po = 14u + (i - 5u) * 2u;
                else po = 28u + (i - 11u) * 2u;
                wr16(ent + po, cp);
            }
            r = write_dir_entry_at(v, slots[k], ent);
            if (r) return r;
        }
    }
    uint8_t ent[32];
    build_sfn_entry(ent, sfn, attr, ntflags, cluster, size, ctime, mtime, atime);
    r = write_dir_entry_at(v, slots[lfn_entries], ent);
    if (r) return r;
    if (slot_out) *slot_out = slots[lfn_entries];
    return SK_E_OK;
}
static int mark_slot_deleted(SkyFatVol *v, uint64_t off)
{
    uint8_t ent[32];
    sf_memset(ent, 0, 32);
    ent[0] = 0xE5;
    return write_dir_entry_at(v, off, ent);
}
static int dir_delete_entry(SkyFatVol *v, uint32_t start, int fixed,
                            uint64_t target_off)
{
    if (v->read_only) return SK_E_ROFS;
    uint64_t pending[20];
    uint32_t pn = 0;
    uint64_t cur_off = 0;
    uint32_t cl = start;
    uint32_t idx = 0;
    uint32_t guard = 0;
    uint32_t per_cluster = v->cluster_bytes / 32u;
    for (;;) {
        int have = 0;
        if (fixed) {
            if (idx < v->root_ent_cnt) {
                cur_off = v->root_start_sec * v->bps + (uint64_t)idx * 32u;
                idx++;
                have = 1;
            }
        } else {
            if (cl < 2 || cl > v->max_cluster || guard++ > v->clusters)
                break;
            if (idx >= per_cluster) {
                uint32_t next = 0;
                if (fat_get(v, cl, &next)) break;
                if (fat_is_eoc(v, next) || fat_is_bad(v, next) ||
                    next < 2 || next > v->max_cluster)
                    break;
                cl = next;
                idx = 0;
            }
            cur_off = cluster_to_byte(v, cl) + (uint64_t)idx * 32u;
            idx++;
            have = 1;
        }
        if (!have) break;
        uint8_t ent[32];
        if (vol_read_bytes(v, cur_off, 32, ent)) return SK_E_IO;
        if (ent[0] == 0x00) break;
        if (ent[0] == 0xE5) { pn = 0; continue; }
        uint8_t attr = ent[11];
        if (attr == 0x0F) {
            if (pn < 20) pending[pn++] = cur_off;
            continue;
        }
        if (attr & 0x08u) { pn = 0; continue; }
        if (cur_off == target_off) {
            for (uint32_t i = 0; i < pn; i++) {
                int r = mark_slot_deleted(v, pending[i]);
                if (r) return r;
            }
            return mark_slot_deleted(v, target_off);
        }
        pn = 0;
    }
    return SK_E_NOENT;
}
static int update_entry_cluster_size(SkyFatVol *v, uint64_t slot_off,
                                     uint32_t first_cluster, uint32_t size)
{
    uint8_t ent[32];
    int r = vol_read_bytes(v, slot_off, 32, ent);
    if (r) return r;
    wr16(ent + 20, (v->fat_bits == 32) ? (uint16_t)(first_cluster >> 16) : 0u);
    wr16(ent + 26, (uint16_t)(first_cluster & 0xFFFFu));
    wr32(ent + 28, size);
    return write_dir_entry_at(v, slot_off, ent);
}
static int update_entry_size_only(SkyFatVol *v, uint64_t slot_off,
                                  uint32_t size)
{
    uint8_t ent[32];
    int r = vol_read_bytes(v, slot_off, 32, ent);
    if (r) return r;
    wr32(ent + 28, size);
    return write_dir_entry_at(v, slot_off, ent);
}
static int update_entry_attrs(SkyFatVol *v, uint64_t slot_off, uint8_t attr)
{
    uint8_t ent[32];
    int r = vol_read_bytes(v, slot_off, 32, ent);
    if (r) return r;
    ent[11] = attr;
    return write_dir_entry_at(v, slot_off, ent);
}
static int update_entry_times(SkyFatVol *v, uint64_t slot_off,
                              int set_ctime, uint64_t ctime,
                              int set_mtime, uint64_t mtime,
                              int set_atime, uint64_t atime)
{
    uint8_t ent[32];
    int r = vol_read_bytes(v, slot_off, 32, ent);
    if (r) return r;
    uint16_t d, t;
    if (set_ctime) {
        ent[13] = 0;
        unix_to_dos(ctime, &d, &t);
        wr16(ent + 14, t);
        wr16(ent + 16, d);
    }
    if (set_atime) {
        unix_to_dos(atime, &d, &t);
        wr16(ent + 18, d);
    }
    if (set_mtime) {
        unix_to_dos(mtime, &d, &t);
        wr16(ent + 22, t);
        wr16(ent + 24, d);
    }
    return write_dir_entry_at(v, slot_off, ent);
}
static int update_entry_cluster_only(SkyFatVol *v, uint64_t slot_off,
                                     uint32_t first_cluster)
{
    uint8_t ent[32];
    int r = vol_read_bytes(v, slot_off, 32, ent);
    if (r) return r;
    wr16(ent + 20, (v->fat_bits == 32) ? (uint16_t)(first_cluster >> 16) : 0u);
    wr16(ent + 26, (uint16_t)(first_cluster & 0xFFFFu));
    return write_dir_entry_at(v, slot_off, ent);
}
static int update_file_entry(SkyFatVol *v, SkyFatFile *f)
{
    int r = update_entry_cluster_size(v, f->slot_offset, f->first_cluster,
                                      f->size);
    if (r) return r;
    uint64_t now = fat_now();
    if (now) {
        r = update_entry_times(v, f->slot_offset, 0, 0, 1, now, 1, now);
    }
    return r;
}
static int read_entry_attr(SkyFatVol *v, uint64_t slot_off, uint8_t *attr)
{
    uint8_t ent[32];
    int r = vol_read_bytes(v, slot_off, 32, ent);
    if (r) return r;
    *attr = ent[11];
    return SK_E_OK;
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
        if (str_eq(comp, ".")) continue;
        if (str_eq(comp, "..")) {
            if (fixed) continue;
            uint32_t root = root_start_cluster(v);
            if (v->fat_bits == 32 && start == root) continue;
            SkyFatDirEntry dd;
            int r = dir_lookup(v, start, fixed, "..", &dd);
            if (r) return r;
            if (dd.first_cluster < 2) {
                if (v->fat_bits == 32) {
                    start = root;
                    fixed = 0;
                } else {
                    start = 0;
                    fixed = 1;
                }
            } else {
                start = dd.first_cluster;
                fixed = 0;
            }
            continue;
        }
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
static int resolve_entry(SkyFatVol *v, const char *path, uint32_t *pstart_out,
                         int *pfixed_out, char base[SKY_FAT_NAME_MAX + 1],
                         SkyFatDirEntry *de_out)
{
    char parent_rel[SKY_FAT_PATH_MAX];
    char base_tmp[SKY_FAT_NAME_MAX + 1];
    int r = split_parent(v, path, parent_rel, base_tmp);
    if (r) return r;
    uint32_t pstart = 0;
    int pfixed = 0;
    r = resolve_dir_rel(v, parent_rel, &pstart, &pfixed);
    if (r) return r;
    SkyFatDirEntry de;
    r = dir_lookup(v, pstart, pfixed, base_tmp, &de);
    if (r) return r;
    if (pstart_out) *pstart_out = pstart;
    if (pfixed_out) *pfixed_out = pfixed;
    if (base) copy_str(base, base_tmp, SKY_FAT_NAME_MAX + 1);
    if (de_out) *de_out = de;
    return SK_E_OK;
}

static int dir_is_empty(SkyFatVol *v, uint32_t cluster)
{
    SkyFatDir it;
    dir_iter_init(&it, v, cluster, 0);
    for (;;) {
        int r = dir_iter_next_raw(v, &it);
        if (r < 0) return -r;
        if (r > 0) return 1;
        if (str_eq(it.de.name, ".") || str_eq(it.de.name, "..")) continue;
        return 0;
    }
}
static int dir_create_dir_cluster(SkyFatVol *v, uint32_t pstart, int pfixed,
                                  const char *name, uint32_t *new_cluster,
                                  uint64_t *slot_out)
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
    uint32_t parent_cl = 0u;
    if (!pfixed && !(v->fat_bits == 32 && pstart == v->root_cluster))
        parent_cl = pstart;
    build_sfn_entry(dots, n1, SKY_FAT_ATTR_DIRECTORY, 0, nc, 0, 0, 0, 0);
    build_sfn_entry(dots + 32, n2, SKY_FAT_ATTR_DIRECTORY, 0, parent_cl, 0,
                    0, 0, 0);
    r = vol_write_bytes(v, cluster_to_byte(v, nc), 64, dots);
    if (r) { free_chain(v, nc); return r; }
    uint64_t now = fat_now();
    uint64_t slot = 0;
    r = dir_create_entry(v, pstart, pfixed, name, SKY_FAT_ATTR_DIRECTORY,
                         nc, 0, now, now, now, &slot);
    if (r) { free_chain(v, nc); return r; }
    if (new_cluster) *new_cluster = nc;
    if (slot_out) *slot_out = slot;
    return SK_E_OK;
}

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
        if (fat_is_eoc(v, next) || fat_is_bad(v, next) || next < 2 ||
            next > v->max_cluster) {
            if (!create) return 1;
            uint32_t nc = 0;
            r = alloc_cluster(v, &nc);
            if (r) return r;
            r = fat_set(v, cur, nc);
            if (r) { free_chain(v, nc); return r; }
            cur = nc;
        } else {
            cur = next;
        }
        i++;
    }
    *out = cur;
    return 0;
}
static int file_cluster_at_public(SkyFatVol *v, uint32_t idx, int create,
                                  uint32_t *first_io, uint32_t *out)
{
    SkyFatFile tmp;
    sf_memset(&tmp, 0, sizeof(tmp));
    tmp.vol = v;
    tmp.first_cluster = *first_io;
    int r = file_cluster_at(v, &tmp, idx, create, out);
    *first_io = tmp.first_cluster;
    return r;
}
static int zero_cluster_part(SkyFatVol *v, uint32_t cl, uint32_t off,
                             uint32_t len)
{
    uint8_t zeros[512];
    sf_memset(zeros, 0, sizeof(zeros));
    uint64_t base = cluster_to_byte(v, cl) + off;
    while (len > 0) {
        uint32_t chunk = len > 512u ? 512u : len;
        int r = vol_write_bytes(v, base, chunk, zeros);
        if (r) return r;
        base += chunk;
        len -= chunk;
    }
    return SK_E_OK;
}
static int zero_file_range(SkyFatVol *v, uint32_t *first_io, uint32_t from,
                           uint32_t to)
{
    uint8_t zeros[512];
    sf_memset(zeros, 0, sizeof(zeros));
    uint32_t pos = from;
    while (pos < to) {
        uint32_t ci = pos / v->cluster_bytes;
        uint32_t off = pos % v->cluster_bytes;
        uint32_t chunk = v->cluster_bytes - off;
        if (chunk > to - pos) chunk = to - pos;
        uint32_t cl = 0;
        int r = file_cluster_at_public(v, ci, 1, first_io, &cl);
        if (r) return r;
        uint64_t base = cluster_to_byte(v, cl) + off;
        uint32_t left = chunk;
        while (left > 0) {
            uint32_t w = left > 512u ? 512u : left;
            r = vol_write_bytes(v, base, w, zeros);
            if (r) return r;
            base += w;
            left -= w;
        }
        pos += chunk;
    }
    return SK_E_OK;
}

/* 按新大小调整文件簇链；成功时更新 first_io/size，并在需要时清零尾部。 */
static int adjust_file_chain(SkyFatVol *v, uint32_t *first_io,
                             uint32_t old_size, uint32_t new_size)
{
    uint32_t first = *first_io;
    uint32_t cb = v->cluster_bytes;
    if (new_size > old_size) {
        uint32_t desired = (new_size + cb - 1u) / cb;
        uint32_t have = 0;
        uint32_t last = 0;
        if (first >= 2) {
            uint32_t cur = first;
            for (;;) {
                have++;
                last = cur;
                uint32_t next = 0;
                int r = fat_get(v, cur, &next);
                if (r) return r;
                if (fat_is_eoc(v, next) || fat_is_bad(v, next) ||
                    next < 2 || next > v->max_cluster)
                    break;
                cur = next;
                if (have > v->clusters) return SK_E_IO;
            }
        }
        while (have < desired) {
            uint32_t nc = 0;
            int r = alloc_cluster(v, &nc);
            if (r) return r;
            if (first < 2) {
                first = nc;
            } else {
                r = fat_set(v, last, nc);
                if (r) { free_chain(v, nc); return r; }
            }
            last = nc;
            have++;
        }
        if (old_size == 0 && first >= 2 && new_size > 0) {
            uint32_t cl = 0;
            int r = file_cluster_at_public(v, 0, 0, &first, &cl);
            if (r == 0) {
                uint32_t len = new_size < cb ? new_size : cb;
                r = zero_cluster_part(v, cl, 0, len);
                if (r) return r;
            }
        } else if (old_size > 0 && first >= 2) {
            uint32_t idx = (old_size - 1u) / cb;
            uint32_t off = old_size % cb;
            if (off != 0) {
                uint32_t cl = 0;
                int r = file_cluster_at_public(v, idx, 0, &first, &cl);
                if (r == 0) {
                    uint32_t len = cb - off;
                    if (len > new_size - old_size) len = new_size - old_size;
                    r = zero_cluster_part(v, cl, off, len);
                    if (r) return r;
                }
            }
        }
    } else if (new_size < old_size) {
        uint32_t desired = (new_size + cb - 1u) / cb;
        if (desired == 0) {
            free_chain(v, first);
            first = 0;
        } else if (first >= 2) {
            uint32_t cur = first;
            for (uint32_t i = 1; i < desired; i++) {
                uint32_t next = 0;
                int r = fat_get(v, cur, &next);
                if (r) return r;
                if (fat_is_eoc(v, next) || fat_is_bad(v, next) ||
                    next < 2 || next > v->max_cluster)
                    break;
                cur = next;
            }
            uint32_t next = 0;
            int r = fat_get(v, cur, &next);
            if (r) return r;
            if (!fat_is_eoc(v, next) && !fat_is_bad(v, next) &&
                next >= 2 && next <= v->max_cluster) {
                r = fat_set(v, cur, fat_eoc_val(v));
                if (r) return r;
                free_chain(v, next);
            }
            uint32_t tail = new_size % cb;
            if (tail != 0) {
                r = zero_cluster_part(v, cur, tail, cb - tail);
                if (r) return r;
            }
        }
    }
    *first_io = first;
    return SK_E_OK;
}

/* ------------------------------------------------------------------ */
/* 文件操作                                                             */
/* ------------------------------------------------------------------ */
int skyfat_open(SkyFatFile *f, const char *path, int flags)
{
    if (!f || !path) return SK_E_INVAL;
    sf_memset(f, 0, sizeof(*f));
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    int acc = flags & 3;
    if (v->read_only && (acc != O_RDONLY || (flags & (O_CREAT | O_TRUNC))))
        return SK_E_ROFS;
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
        if (acc != O_RDONLY && (de.attr & SKY_FAT_ATTR_READ_ONLY))
            return SK_E_ACCES;
        uint32_t fst = de.first_cluster;
        uint32_t fsz = de.size;
        uint64_t now = fat_now();
        if ((flags & O_TRUNC) && acc != O_RDONLY) {
            uint64_t nct = de.ctime;
            rc = adjust_file_chain(v, &fst, fsz, 0);
            if (rc) return rc;
            fsz = 0;
            rc = update_entry_cluster_size(v, de.slot_offset, fst, fsz);
            if (rc) return rc;
            if (now) {
                rc = update_entry_times(v, de.slot_offset, 0, 0, 1, now,
                                        1, now);
                if (rc) return rc;
            }
            (void)nct;
        } else if (now && !v->read_only) {
            update_entry_times(v, de.slot_offset, 0, 0, 0, 0, 1, now);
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
    if (v->read_only) return SK_E_ROFS;
    uint64_t slot = 0;
    uint64_t now = fat_now();
    rc = dir_create_entry(v, pstart, pfixed, base, SKY_FAT_ATTR_ARCHIVE,
                          0, 0, now, now, now, &slot);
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
    uint8_t attr = 0;
    int r = read_entry_attr(v, f->slot_offset, &attr);
    if (r) return r;
    if (attr & SKY_FAT_ATTR_READ_ONLY) return SK_E_ACCES;
    if (f->open_flags & O_APPEND) f->pos = f->size;
    if (f->pos > f->size) {
        r = zero_file_range(v, &f->first_cluster, f->size, f->pos);
        if (r) return r;
        f->size = f->pos;
    }
    if ((uint64_t)f->pos + (uint64_t)size > 0xFFFFFFFFULL) return SK_E_FBIG;
    uint32_t done = 0;
    int err = SK_E_OK;
    while (done < size) {
        uint32_t pos = f->pos + done;
        uint32_t ci = pos / v->cluster_bytes;
        uint32_t off = pos % v->cluster_bytes;
        uint32_t chunk = v->cluster_bytes - off;
        if (chunk > size - done) chunk = (uint32_t)(size - done);
        uint32_t cl = 0;
        r = file_cluster_at(v, f, ci, 1, &cl);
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
    if (np > 0xFFFFFFFFULL) return SK_E_INVAL;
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
        uint32_t nc = 0;
        r = dir_create_dir_cluster(v, cur, cur_fixed, start, &nc, nullptr);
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
/* 路径级元数据与目录操作                                                */
/* ------------------------------------------------------------------ */
int skyfat_stat(const char *path, SkyFatStat *out)
{
    if (!path || !out) return SK_E_INVAL;
    sf_memset(out, 0, sizeof(*out));
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    if (!*rel) {
        out->is_dir = 1;
        out->attr = SKY_FAT_ATTR_DIRECTORY;
        out->first_cluster = root_start_cluster(v);
        out->clusters = v->fat_bits == 32 ? 1u : 0u;
        if (v->fat_bits == 32) {
            uint32_t cl = v->root_cluster;
            uint32_t count = 0, guard = 0;
            while (cl >= 2 && cl <= v->max_cluster && guard++ <= v->clusters) {
                count++;
                uint32_t next = 0;
                if (fat_get(v, cl, &next)) break;
                if (fat_is_eoc(v, next) || fat_is_bad(v, next) ||
                    next < 2 || next > v->max_cluster)
                    break;
                cl = next;
            }
            out->clusters = count;
        }
        return SK_E_OK;
    }
    SkyFatDirEntry de;
    int r = resolve_entry(v, path, nullptr, nullptr, nullptr, &de);
    if (r) return r;
    out->is_dir = (de.attr & SKY_FAT_ATTR_DIRECTORY) ? 1 : 0;
    out->attr = de.attr;
    out->readonly = (de.attr & SKY_FAT_ATTR_READ_ONLY) ? 1 : 0;
    out->hidden = (de.attr & SKY_FAT_ATTR_HIDDEN) ? 1 : 0;
    out->system = (de.attr & SKY_FAT_ATTR_SYSTEM) ? 1 : 0;
    out->archive = (de.attr & SKY_FAT_ATTR_ARCHIVE) ? 1 : 0;
    out->first_cluster = de.first_cluster;
    out->size = de.size;
    out->ctime = de.ctime;
    out->mtime = de.mtime;
    out->atime = de.atime;
    uint32_t cl = de.first_cluster;
    uint32_t count = 0, guard = 0;
    while (cl >= 2 && cl <= v->max_cluster && guard++ <= v->clusters) {
        count++;
        uint32_t next = 0;
        if (fat_get(v, cl, &next)) break;
        if (fat_is_eoc(v, next) || fat_is_bad(v, next) ||
            next < 2 || next > v->max_cluster)
            break;
        cl = next;
    }
    out->clusters = count;
    return SK_E_OK;
}

int skyfat_statfs(const char *mount_point, SkyFatStats *out)
{
    if (!mount_point || !out) return SK_E_INVAL;
    SkyFatVol *v = find_fat_mount_name(mount_point);
    if (!v) return SK_E_NOENT;
    sf_memset(out, 0, sizeof(*out));
    out->fat_bits = v->fat_bits;
    out->bytes_per_sector = v->bps;
    out->sectors_per_cluster = v->spc;
    out->cluster_bytes = v->cluster_bytes;
    out->total_clusters = v->clusters;
    out->free_clusters = v->free_clusters;
    out->total_sectors = v->tot_sec;
    out->root_cluster = v->root_cluster;
    out->read_only = v->read_only ? 1u : 0u;
    out->free_bytes = (uint64_t)v->free_clusters * v->cluster_bytes;
    copy_str(out->volume_label, v->volume_label, sizeof(out->volume_label));
    return SK_E_OK;
}

int skyfat_truncate(const char *path, uint32_t size)
{
    if (!path) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    if (v->read_only) return SK_E_ROFS;
    SkyFatDirEntry de;
    int r = resolve_entry(v, path, nullptr, nullptr, nullptr, &de);
    if (r) return r;
    if (de.attr & SKY_FAT_ATTR_DIRECTORY) return SK_E_ISDIR;
    if (de.attr & SKY_FAT_ATTR_READ_ONLY) return SK_E_ACCES;
    uint32_t old_size = de.size;
    uint32_t first = de.first_cluster;
    r = adjust_file_chain(v, &first, old_size, size);
    if (r) return r;
    r = update_entry_cluster_size(v, de.slot_offset, first, size);
    if (r) return r;
    uint64_t now = fat_now();
    if (now) update_entry_times(v, de.slot_offset, 0, 0, 1, now, 1, now);
    return SK_E_OK;
}

int skyfat_unlink(const char *path)
{
    if (!path) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    if (v->read_only) return SK_E_ROFS;
    if (!*rel) return SK_E_ISDIR;
    SkyFatDirEntry de;
    uint32_t pstart = 0;
    int pfixed = 0;
    int r = resolve_entry(v, path, &pstart, &pfixed, nullptr, &de);
    if (r) return r;
    if (de.attr & SKY_FAT_ATTR_DIRECTORY) return SK_E_ISDIR;
    if (de.attr & SKY_FAT_ATTR_READ_ONLY) return SK_E_ACCES;
    r = dir_delete_entry(v, pstart, pfixed, de.slot_offset);
    if (r) return r;
    if (de.first_cluster >= 2) free_chain(v, de.first_cluster);
    return SK_E_OK;
}

int skyfat_rmdir(const char *path)
{
    if (!path) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    if (v->read_only) return SK_E_ROFS;
    if (!*rel) return SK_E_BUSY;
    SkyFatDirEntry de;
    uint32_t pstart = 0;
    int pfixed = 0;
    int r = resolve_entry(v, path, &pstart, &pfixed, nullptr, &de);
    if (r) return r;
    if (!(de.attr & SKY_FAT_ATTR_DIRECTORY)) return SK_E_NOTDIR;
    if (de.attr & SKY_FAT_ATTR_READ_ONLY) return SK_E_ACCES;
    int empty = dir_is_empty(v, de.first_cluster);
    if (empty < 0) return -empty;
    if (!empty) return SK_E_NOTEMPTY;
    r = dir_delete_entry(v, pstart, pfixed, de.slot_offset);
    if (r) return r;
    if (de.first_cluster >= 2) free_chain(v, de.first_cluster);
    return SK_E_OK;
}

static int dir_is_descendant(SkyFatVol *v, uint32_t ancestor,
                             uint32_t cand_start, int cand_fixed)
{
    if (cand_fixed) return 0;
    uint32_t cur = cand_start;
    uint32_t guard = 0;
    uint32_t root = root_start_cluster(v);
    while (cur >= 2 && cur <= v->max_cluster && guard++ <= v->clusters) {
        if (cur == ancestor) return 1;
        if (v->fat_bits == 32 && cur == root) return 0;
        SkyFatDirEntry dd;
        int r = dir_lookup(v, cur, 0, "..", &dd);
        if (r) return 0;
        uint32_t parent = dd.first_cluster;
        if (parent == cur || parent < 2) return 0;
        cur = parent;
    }
    return 0;
}
static int update_dotdot(SkyFatVol *v, uint32_t dir_cluster,
                         uint32_t new_parent)
{
    SkyFatDirEntry dd;
    int r = dir_lookup(v, dir_cluster, 0, "..", &dd);
    if (r) return r;
    return update_entry_cluster_only(v, dd.slot_offset, new_parent);
}

int skyfat_rename(const char *old_path, const char *new_path)
{
    if (!old_path || !new_path) return SK_E_INVAL;
    const char *orel = nullptr, *nrel = nullptr;
    SkyFatVol *v = find_fat_mount_path(old_path, &orel);
    if (!v) return SK_E_INVAL;
    SkyFatVol *nv = find_fat_mount_path(new_path, &nrel);
    if (!nv) return SK_E_INVAL;
    if (nv != v) return SK_E_XDEV;
    if (v->read_only) return SK_E_ROFS;
    if (!*orel || !*nrel) return SK_E_BUSY;
    SkyFatDirEntry ode;
    uint32_t ost = 0;
    int ofx = 0;
    char obase[SKY_FAT_NAME_MAX + 1];
    char nbase[SKY_FAT_NAME_MAX + 1];
    char nparent_rel[SKY_FAT_PATH_MAX];
    int r = resolve_entry(v, old_path, &ost, &ofx, obase, &ode);
    if (r) return r;
    r = split_parent(v, new_path, nparent_rel, nbase);
    if (r) return r;
    if (str_eq(nbase, ".") || str_eq(nbase, "..")) return SK_E_INVAL;
    uint32_t nst = 0;
    int nfx = 0;
    r = resolve_dir_rel(v, nparent_rel, &nst, &nfx);
    if (r) return r;
    int same_parent = ((ost == nst) && (ofx == nfx));
    if (same_parent && str_eq(obase, nbase)) return SK_E_OK;
    SkyFatDirEntry nde;
    int tr = dir_lookup(v, nst, nfx, nbase, &nde);
    if (tr != SK_E_OK && tr != SK_E_NOENT) return tr;
    int same_entry = (tr == SK_E_OK && nde.slot_offset == ode.slot_offset);
    if (tr == SK_E_OK && !same_entry) {
        if (ode.attr & SKY_FAT_ATTR_DIRECTORY) {
            if (!(nde.attr & SKY_FAT_ATTR_DIRECTORY)) return SK_E_NOTDIR;
            int empty = dir_is_empty(v, nde.first_cluster);
            if (empty < 0) return -empty;
            if (!empty) return SK_E_NOTEMPTY;
        } else if (nde.attr & SKY_FAT_ATTR_DIRECTORY) {
            return SK_E_ISDIR;
        }
    }
    if (ode.attr & SKY_FAT_ATTR_DIRECTORY) {
        if (dir_is_descendant(v, ode.first_cluster, nst, nfx))
            return SK_E_INVAL;
    }
    uint8_t old_attr = ode.attr;
    uint32_t old_cluster = ode.first_cluster;
    uint32_t old_size = ode.size;
    uint64_t oct = ode.ctime, omt = ode.mtime, oat = ode.atime;
    if (tr == SK_E_OK && !same_entry) {
        r = dir_delete_entry(v, nst, nfx, nde.slot_offset);
        if (r) return r;
        if (nde.first_cluster >= 2) free_chain(v, nde.first_cluster);
    }
    if (same_entry) {
        r = dir_delete_entry(v, ost, ofx, ode.slot_offset);
        if (r) return r;
        r = dir_create_entry(v, nst, nfx, nbase, old_attr, old_cluster,
                             old_size, oct, omt, oat, nullptr);
        if (r) {
            dir_create_entry(v, ost, ofx, obase, old_attr, old_cluster,
                             old_size, oct, omt, oat, nullptr);
            return r;
        }
    } else {
        uint64_t newslot = 0;
        r = dir_create_entry(v, nst, nfx, nbase, old_attr, old_cluster,
                             old_size, oct, omt, oat, &newslot);
        if (r) return r;
        r = dir_delete_entry(v, ost, ofx, ode.slot_offset);
        if (r) return r;
    }
    if (old_attr & SKY_FAT_ATTR_DIRECTORY) {
        uint32_t want_parent = 0u;
        if (!nfx && !(v->fat_bits == 32 && nst == v->root_cluster))
            want_parent = nst;
        r = update_dotdot(v, old_cluster, want_parent);
        if (r) return r;
    }
    return SK_E_OK;
}

int skyfat_set_attr(const char *path, uint8_t attr)
{
    if (!path) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    if (v->read_only) return SK_E_ROFS;
    if (!*rel) return SK_E_INVAL;
    if (attr & (uint8_t)(0xC0u | SKY_FAT_ATTR_VOLUME_ID)) return SK_E_INVAL;
    if (attr & SKY_FAT_ATTR_DIRECTORY) return SK_E_INVAL;
    SkyFatDirEntry de;
    int r = resolve_entry(v, path, nullptr, nullptr, nullptr, &de);
    if (r) return r;
    uint8_t nv = (uint8_t)(de.attr & SKY_FAT_ATTR_DIRECTORY);
    nv |= (uint8_t)(attr & (SKY_FAT_ATTR_READ_ONLY | SKY_FAT_ATTR_HIDDEN |
                            SKY_FAT_ATTR_SYSTEM | SKY_FAT_ATTR_ARCHIVE));
    return update_entry_attrs(v, de.slot_offset, nv);
}

int skyfat_utime(const char *path, uint64_t atime, uint64_t mtime)
{
    if (!path) return SK_E_INVAL;
    const char *rel = nullptr;
    SkyFatVol *v = find_fat_mount_path(path, &rel);
    if (!v) return SK_E_INVAL;
    if (v->read_only) return SK_E_ROFS;
    if (!*rel) return SK_E_INVAL;
    SkyFatDirEntry de;
    int r = resolve_entry(v, path, nullptr, nullptr, nullptr, &de);
    if (r) return r;
    uint64_t now = fat_now();
    if (atime == SKY_FAT_TIME_NOW) atime = now;
    if (mtime == SKY_FAT_TIME_NOW) mtime = now;
    return update_entry_times(v, de.slot_offset, 0, 0, 1, mtime, 1, atime);
}

/* ------------------------------------------------------------------ */
/* 镜像一致性检查/修复                                                   */
/* ------------------------------------------------------------------ */
struct FatCheckCtx {
    SkyFatVol *v;
    uint8_t *seen;
    uint32_t issues;
    int repair;
};

static int seen_test(const struct FatCheckCtx *ctx, uint32_t cl)
{
    return (ctx->seen[cl >> 3] >> (cl & 7u)) & 1u;
}
static void seen_set(struct FatCheckCtx *ctx, uint32_t cl)
{
    ctx->seen[cl >> 3] |= (uint8_t)(1u << (cl & 7u));
}
static int check_mark_chain(struct FatCheckCtx *ctx, uint32_t start,
                            uint32_t *count_out)
{
    SkyFatVol *v = ctx->v;
    uint32_t cl = start;
    uint32_t count = 0;
    uint32_t guard = 0;
    while (cl >= 2 && cl <= v->max_cluster && guard++ <= v->clusters) {
        if (seen_test(ctx, cl)) {
            ctx->issues |= SKY_FAT_CHK_CROSSLINK;
            break;
        }
        seen_set(ctx, cl);
        count++;
        uint32_t next = 0;
        int r = fat_get(v, cl, &next);
        if (r) { ctx->issues |= SKY_FAT_CHK_CHAIN; break; }
        next = fat_mask_val(v, next);
        if (next == 0) {
            ctx->issues |= SKY_FAT_CHK_CHAIN;
            break;
        }
        if (fat_is_eoc(v, next)) break;
        if (fat_is_bad(v, next)) {
            ctx->issues |= SKY_FAT_CHK_BAD_CLUSTER;
            break;
        }
        if (next < 2 || next > v->max_cluster) {
            ctx->issues |= SKY_FAT_CHK_CHAIN;
            break;
        }
        cl = next;
    }
    if (guard > v->clusters) ctx->issues |= SKY_FAT_CHK_CHAIN;
    if (count_out) *count_out = count;
    return SK_E_OK;
}
static int check_walk_dir(struct FatCheckCtx *ctx, uint32_t start, int fixed,
                          int depth)
{
    SkyFatVol *v = ctx->v;
    if (depth > 48) {
        ctx->issues |= SKY_FAT_CHK_CHAIN;
        return SK_E_OK;
    }
    SkyFatDir *it = (SkyFatDir *)sf_alloc(sizeof(SkyFatDir));
    if (!it) return SK_E_NOMEM;
    dir_iter_init(it, v, start, fixed);
    for (;;) {
        int r = dir_iter_next_raw(v, it);
        if (r < 0) { ctx->issues |= SKY_FAT_CHK_CHAIN; break; }
        if (r > 0) break;
        SkyFatDirEntry *de = &it->de;
        if (str_eq(de->name, ".") || str_eq(de->name, "..")) continue;
        uint32_t cl = de->first_cluster;
        if (de->attr & SKY_FAT_ATTR_DIRECTORY) {
            if (cl < 2 || cl > v->max_cluster) {
                ctx->issues |= SKY_FAT_CHK_BAD_CLUSTER;
                continue;
            }
            if (seen_test(ctx, cl)) {
                ctx->issues |= SKY_FAT_CHK_CROSSLINK;
                continue;
            }
            check_mark_chain(ctx, cl, nullptr);
            check_walk_dir(ctx, cl, 0, depth + 1);
        } else {
            if (cl == 0) {
                if (de->size != 0) {
                    ctx->issues |= SKY_FAT_CHK_BAD_SIZE;
                    if (ctx->repair) update_entry_size_only(v, de->slot_offset, 0);
                }
                continue;
            }
            if (cl < 2 || cl > v->max_cluster) {
                ctx->issues |= SKY_FAT_CHK_BAD_CLUSTER;
                continue;
            }
            if (seen_test(ctx, cl)) {
                ctx->issues |= SKY_FAT_CHK_CROSSLINK;
            } else {
                uint32_t count = 0;
                check_mark_chain(ctx, cl, &count);
                uint64_t cap = (uint64_t)count * v->cluster_bytes;
                if ((uint64_t)de->size > cap) {
                    ctx->issues |= SKY_FAT_CHK_BAD_SIZE;
                    if (ctx->repair) {
                        uint32_t ns = cap > 0xFFFFFFFFULL ? 0xFFFFFFFFu
                                                          : (uint32_t)cap;
                        update_entry_size_only(v, de->slot_offset, ns);
                    }
                }
            }
        }
    }
    sf_free(it);
    return SK_E_OK;
}

int skyfat_check(const char *mount_point, int repair, uint32_t *issues)
{
    if (issues) *issues = 0;
    if (!mount_point) return SK_E_INVAL;
    SkyFatVol *v = find_fat_mount_name(mount_point);
    if (!v) return SK_E_NOENT;
    if (repair && v->read_only) return SK_E_ROFS;
    uint32_t nbytes = (v->max_cluster + 8u) / 8u + 1u;
    if (nbytes == 0) nbytes = 1;
    uint8_t *seen = (uint8_t *)sf_alloc(nbytes);
    if (!seen) return SK_E_NOMEM;
    sf_memset(seen, 0, nbytes);
    struct FatCheckCtx ctx;
    ctx.v = v;
    ctx.seen = seen;
    ctx.issues = 0;
    ctx.repair = repair ? 1 : 0;
    uint32_t root = root_start_cluster(v);
    int root_fixed = root_is_fixed(v);
    if (!root_fixed) {
        if (root < 2 || root > v->max_cluster) {
            ctx.issues |= SKY_FAT_CHK_BAD_CLUSTER;
        } else {
            check_mark_chain(&ctx, root, nullptr);
            check_walk_dir(&ctx, root, 0, 0);
        }
    } else {
        check_walk_dir(&ctx, 0, 1, 0);
    }
    uint32_t actual_free = 0;
    uint32_t first_free = 0;
    for (uint32_t cl = 2; cl <= v->max_cluster; cl++) {
        uint32_t val = 0;
        int r = fat_get(v, cl, &val);
        if (r) { ctx.issues |= SKY_FAT_CHK_CHAIN; break; }
        val = fat_mask_val(v, val);
        if (val == 0) {
            actual_free++;
            if (first_free == 0) first_free = cl;
            continue;
        }
        if (fat_is_bad(v, val)) continue;
        if (!seen_test(&ctx, cl)) {
            ctx.issues |= SKY_FAT_CHK_ORPHAN;
            if (repair) {
                if (fat_set(v, cl, 0) == 0) {
                    actual_free++;
                    if (first_free == 0) first_free = cl;
                }
            }
        }
    }
    if (v->free_clusters != actual_free) {
        ctx.issues |= SKY_FAT_CHK_FREE_COUNT;
        if (repair) {
            v->free_clusters = actual_free;
            if (first_free) v->alloc_hint = first_free;
        }
    }
    if (v->fat_bits == 32) {
        if (!v->fsinfo_sec || v->fsinfo_sec >= v->reserved) {
            ctx.issues |= SKY_FAT_CHK_FSINFO;
            if (repair) {
                v->fsinfo_sec = 1;
                if (!v->backup_boot_sec) v->backup_boot_sec = 6;
            }
        } else {
            uint8_t sec[512];
            if (vol_read_secs(v, v->fsinfo_sec, 1, sec) == 0) {
                uint32_t ff = 0, fn = 0;
                if (!fsinfo_check_sec(sec, &ff, &fn) ||
                    ff != actual_free) {
                    ctx.issues |= SKY_FAT_CHK_FSINFO;
                }
            } else {
                ctx.issues |= SKY_FAT_CHK_FSINFO;
            }
        }
        if (repair) fsinfo_sync(v);
    }
    if (issues) *issues = ctx.issues;
    sf_free(seen);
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
    if (boot[510] != 0x55 || boot[511] != 0xAA) return -SK_E_INVAL;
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
    uint16_t fsi_sec = rd16(boot + 48);
    uint16_t bkb_sec = rd16(boot + 50);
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
    sf_memcpy(v->boot_sec, boot, 512);
    if (bits == 32) {
        v->fsinfo_sec = (fsi_sec && fsi_sec < rsvd) ? fsi_sec : 1u;
        v->backup_boot_sec = (bkb_sec && bkb_sec < rsvd) ? bkb_sec : 0u;
    }
    const uint8_t *lbl = (bits == 32) ? (boot + 71) : (boot + 43);
    int ln = 0;
    for (int i = 0; i < 11; i++) {
        char c = (char)lbl[i];
        if (c == '\0') break;
        v->volume_label[ln++] = c;
    }
    while (ln > 0 && v->volume_label[ln - 1] == ' ') ln--;
    v->volume_label[ln] = '\0';
    uint32_t free_n = 0, first_free = 0;
    int have_free = 0;
    uint32_t alloc_hint = 0;
    if (bits == 32 && v->fsinfo_sec) {
        uint8_t fsi[512];
        if (vol_read_secs(v, v->fsinfo_sec, 1, fsi) == 0) {
            uint32_t ff = 0, fn = 0;
            if (fsinfo_check_sec(fsi, &ff, &fn)) {
                v->fsinfo_valid = true;
                if (ff != 0xFFFFFFFFu && ff <= clusters) {
                    free_n = ff;
                    have_free = 1;
                }
                if (fn >= 2 && fn <= v->max_cluster) alloc_hint = fn;
            }
        }
    }
    if (!have_free) {
        int r = fat_scan_free(v, &free_n, &first_free);
        if (r) { sf_memset(v, 0, sizeof(*v)); return -r; }
    }
    if (!alloc_hint) {
        if (first_free) alloc_hint = first_free;
        else if (have_free) alloc_hint = 2;
        else {
            int r = fat_scan_free(v, nullptr, &first_free);
            if (r) { sf_memset(v, 0, sizeof(*v)); return -r; }
            alloc_hint = first_free ? first_free : 2u;
        }
    }
    v->free_clusters = free_n;
    v->alloc_hint = alloc_hint;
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
    if (!dev.read || !dev.write) return SK_E_INVAL;
    if (fat_bits != 12 && fat_bits != 16 && fat_bits != 32)
        return SK_E_INVAL;
    if (total_sectors == 0) {
        if (dev.sectors == 0 || dev.sectors > 0xFFFFFFFFULL)
            return SK_E_INVAL;
        total_sectors = (uint32_t)dev.sectors;
    }
    const uint32_t bps = 512u;
    const uint32_t spc = 1u;
    uint32_t reserved = (fat_bits == 32) ? 32u : 1u;
    uint32_t num_fats = 2u;
    uint32_t root_ent = (fat_bits == 32) ? 0u
                      : (fat_bits == 12) ? 224u : 512u;
    uint32_t root_sec = (root_ent * 32u + bps - 1u) / bps;
    if ((uint64_t)total_sectors * bps > dev.sectors * 512u)
        return SK_E_NOMEM;
    uint32_t fatsz = 1;
    uint32_t clusters = 0;
    for (int it = 0; it < 32; it++) {
        uint32_t meta = reserved + num_fats * fatsz + root_sec;
        if (total_sectors <= meta) return SK_E_INVAL;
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
    if (clusters == 0) return SK_E_INVAL;
    if (fat_bits == 12 && clusters >= 4085u) return SK_E_INVAL;
    if (fat_bits == 16 && (clusters < 4085u || clusters >= 65525u))
        return SK_E_INVAL;
    if (fat_bits == 32 && clusters < 65525u) return SK_E_INVAL;
    if (total_sectors > 0xFFFFFFFFu) return SK_E_INVAL;

    uint8_t boot[512];
    sf_memset(boot, 0, sizeof(boot));
    boot[0] = 0xEB; boot[1] = 0x3C; boot[2] = 0x90;
    const char *oem = "SKYFAT  ";
    for (int i = 0; i < 8; i++) boot[3 + i] = (uint8_t)oem[i];
    wr16(boot + 11, (uint16_t)bps);
    boot[13] = (uint8_t)spc;
    wr16(boot + 14, (uint16_t)reserved);
    boot[16] = (uint8_t)num_fats;
    wr16(boot + 17, (uint16_t)root_ent);
    wr16(boot + 19, (fat_bits != 32 && total_sectors < 65536u)
                        ? (uint16_t)total_sectors : 0);
    boot[21] = 0xF8;
    wr16(boot + 22, fat_bits == 32 ? 0 : (uint16_t)fatsz);
    wr16(boot + 24, 63);
    wr16(boot + 26, 16);
    wr32(boot + 28, 0);
    wr32(boot + 32, (fat_bits == 32 || total_sectors >= 65536u)
                        ? total_sectors : 0u);
    const char *label = "SKYFAT     ";
    const uint32_t volid = 0x534B5946u;
    if (fat_bits == 32) {
        wr32(boot + 36, fatsz);
        wr16(boot + 40, 0);
        wr16(boot + 42, 0);
        wr32(boot + 44, 2u);
        wr16(boot + 48, 1u);
        wr16(boot + 50, 6u);
        boot[64] = 0x80;
        boot[66] = 0x29;
        wr32(boot + 67, volid);
        for (int i = 0; i < 11; i++) boot[71 + i] = (uint8_t)label[i];
        const char *fst = "FAT32   ";
        for (int i = 0; i < 8; i++) boot[82 + i] = (uint8_t)fst[i];
    } else {
        boot[36] = 0x80;
        boot[38] = 0x29;
        wr32(boot + 39, volid);
        for (int i = 0; i < 11; i++) boot[43 + i] = (uint8_t)label[i];
        const char *fst = fat_bits == 12 ? "FAT12   " : "FAT16   ";
        for (int i = 0; i < 8; i++) boot[54 + i] = (uint8_t)fst[i];
    }
    boot[510] = 0x55; boot[511] = 0xAA;
    int r = dev_write_sec_raw(&dev, 0, 1, boot);
    if (r) return r;

    if (fat_bits == 32) {
        uint32_t free_clusters = clusters - 1u;
        uint32_t next_free = clusters >= 2u ? 3u : 0xFFFFFFFFu;
        uint8_t fsi[512];
        sf_memset(fsi, 0, sizeof(fsi));
        wr32(fsi + 0, 0x41615252u);
        wr32(fsi + 484, 0x61417272u);
        wr32(fsi + 488, free_clusters);
        wr32(fsi + 492, next_free);
        wr32(fsi + 508, 0xAA550000u);
        r = dev_write_sec_raw(&dev, 1, 1, fsi);
        if (r) return r;
        r = dev_write_sec_raw(&dev, 6, 1, boot);
        if (r) return r;
        r = dev_write_sec_raw(&dev, 7, 1, fsi);
        if (r) return r;
    }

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
    uint8_t zero[512];
    sf_memset(zero, 0, sizeof(zero));
    for (uint32_t f = 0; f < num_fats; f++) {
        uint64_t base = (uint64_t)(reserved + f * fatsz);
        for (uint32_t s = 0; s < fatsz; s++) {
            r = dev_write_sec_raw(&dev, base + s, 1,
                                  s == 0 ? (const void *)fat0
                                         : (const void *)zero);
            if (r) return r;
        }
    }
    uint8_t label11[11];
    sf_memcpy(label11, label, 11);
    uint8_t label_ent[32];
    build_sfn_entry(label_ent, label11, SKY_FAT_ATTR_VOLUME_ID, 0, 0, 0,
                    0, 0, 0);
    uint8_t root0[512];
    sf_memset(root0, 0, sizeof(root0));
    sf_memcpy(root0, label_ent, 32);
    if (fat_bits == 32) {
        uint64_t root_lba = reserved + (uint64_t)num_fats * fatsz;
        for (uint32_t i = 0; i < spc; i++) {
            r = dev_write_sec_raw(&dev, root_lba + i, 1,
                                  i == 0 ? (const void *)root0
                                         : (const void *)zero);
            if (r) return r;
        }
    } else {
        uint64_t root_lba = reserved + (uint64_t)num_fats * fatsz;
        for (uint32_t i = 0; i < root_sec; i++) {
            r = dev_write_sec_raw(&dev, root_lba + i, 1,
                                  i == 0 ? (const void *)root0
                                         : (const void *)zero);
            if (r) return r;
        }
    }
    return SK_E_OK;
}