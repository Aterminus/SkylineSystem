// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

/*
 * 底层 I/O：宿主/内核内存与字符串桩、端序读写、扇区/字节读写、BPB 访问、FAT 表项读写与 FSInfo 同步。
 * （按职责从 skyfat_core.cpp 拆分出来，行为保持不变。）
 */
#include "skyfat_internal.h"

#ifdef SKYFS_HOST_TEST
#include <stdlib.h>
#include <string.h>
void *sf_alloc(size_t n) { return calloc(1, n); }
void sf_free(void *p) { free(p); }
void *sf_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *sf_memset(void *d, int c, size_t n) { return memset(d, c, n); }
size_t sf_strlen(const char *s) { return s ? strlen(s) : 0; }
int sf_memcmp(const void *a, const void *b, size_t n) { return memcmp(a, b, n); }
#else
extern "C" void *kmalloc(uint64_t size);
extern "C" void kfree(void *p);
void *sf_alloc(size_t n) { return kmalloc((uint64_t)n); }
void sf_free(void *p) { kfree(p); }
void *sf_memcpy(void *d, const void *s, size_t n)
{
    uint8_t *dp = (uint8_t *)d;
    const uint8_t *sp = (const uint8_t *)s;
    for (size_t i = 0; i < n; i++) dp[i] = sp[i];
    return d;
}
void *sf_memset(void *d, int c, size_t n)
{
    uint8_t *dp = (uint8_t *)d;
    for (size_t i = 0; i < n; i++) dp[i] = (uint8_t)c;
    return d;
}
int sf_memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; i++)
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}
size_t sf_strlen(const char *s)
{
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}
#endif

SkyFatVol g_fat_mounts[SKY_FAT_MAX_MOUNTS];
uint64_t (*g_fat_clock_fn)(void) = nullptr;


uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}


uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}


void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}


void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)(v >> 24);
}


int vol_read_secs(SkyFatVol *v, uint64_t lba, uint32_t count, void *buf)
{
    if (!v || !v->dev.read || lba + count > v->dev.sectors) return SK_E_IO;
    return v->dev.read(v->dev.ctx, lba, count, buf) == 0 ? SK_E_OK : SK_E_IO;
}


int vol_write_secs(SkyFatVol *v, uint64_t lba, uint32_t count,
                          const void *buf)
{
    if (!v || !v->dev.write || lba + count > v->dev.sectors) return SK_E_IO;
    return v->dev.write(v->dev.ctx, lba, count, buf) == 0 ? SK_E_OK : SK_E_IO;
}


int vol_read_bytes(SkyFatVol *v, uint64_t off, uint32_t len, void *buf)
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


int vol_write_bytes(SkyFatVol *v, uint64_t off, uint32_t len,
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


uint64_t cluster_to_byte(SkyFatVol *v, uint32_t cl)
{
    return (v->data_start_sec + (uint64_t)(cl - 2u) * v->spc) * v->bps;
}


int fat_is_eoc(SkyFatVol *v, uint32_t val)
{
    if (v->fat_bits == 12) return val >= 0xFF8u;
    if (v->fat_bits == 16) return val >= 0xFFF8u;
    return (val & 0x0FFFFFFFu) >= 0x0FFFFFF8u;
}


int fat_is_bad(SkyFatVol *v, uint32_t val)
{
    if (v->fat_bits == 12) return val == 0xFF7u;
    if (v->fat_bits == 16) return val == 0xFFF7u;
    return (val & 0x0FFFFFFFu) == 0x0FFFFFF7u;
}


uint32_t fat_eoc_val(SkyFatVol *v)
{
    if (v->fat_bits == 12) return 0xFFFu;
    if (v->fat_bits == 16) return 0xFFFFu;
    return 0x0FFFFFFFu;
}


uint32_t fat_mask_val(SkyFatVol *v, uint32_t val)
{
    if (v->fat_bits == 12) return val & 0x0FFFu;
    if (v->fat_bits == 16) return val & 0xFFFFu;
    return val & 0x0FFFFFFFu;
}


int fat_get(SkyFatVol *v, uint32_t cl, uint32_t *val)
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


int fat_set(SkyFatVol *v, uint32_t cl, uint32_t val)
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


int fat_scan_free(SkyFatVol *v, uint32_t *free_out, uint32_t *first_out)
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


int fsinfo_check_sec(const uint8_t sec[512], uint32_t *free_out,
                            uint32_t *next_out)
{
    if (rd32(sec + 0) != 0x41615252u || rd32(sec + 484) != 0x61417272u ||
        rd32(sec + 508) != 0xAA550000u)
        return 0;
    if (free_out) *free_out = rd32(sec + 488);
    if (next_out) *next_out = rd32(sec + 492);
    return 1;
}


int fsinfo_sync(SkyFatVol *v)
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
