// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

/*
 * 名称与时间：DOS 时间转换、UTF-8/UTF-16 转换、8.3 短名生成与唯一性。
 * （按职责从 skyfat_core.cpp 拆分出来，行为保持不变。）
 */
#include "skyfat_internal.h"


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


int name_eq_ci(const char *a, const char *b)
{
    while (*a && *b) {
        if (ch_up(*a) != ch_up(*b)) return 0;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}


int str_eq(const char *a, const char *b)
{
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == '\0' && *b == '\0';
}


void copy_str(char *dst, const char *src, size_t cap)
{
    if (cap == 0) return;
    size_t i = 0;
    while (src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}


void normalize_mount_name(const char *src, char *dst, size_t cap)
{
    size_t n = sf_strlen(src);
    while (n > 1 && src[n - 1] == '/') n--;
    if (n >= cap) n = cap - 1;
    sf_memcpy(dst, src, n);
    dst[n] = '\0';
}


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


uint64_t dos_to_unix(uint16_t date, uint16_t time)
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


void unix_to_dos(uint64_t t, uint16_t *date, uint16_t *time)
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


uint64_t fat_now(void)
{
    return g_fat_clock_fn ? g_fat_clock_fn() : 0;
}


void skyfat_set_clock(uint64_t (*clock_fn)(void))
{
    g_fat_clock_fn = clock_fn;
}


int utf8_decode(const char *s, uint16_t *out, size_t cap, size_t *units)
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


size_t utf16_to_utf8(const uint16_t *u, size_t n, char *out, size_t cap)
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


uint8_t sfn_checksum(const uint8_t sfn[11])
{
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++) {
        sum = (uint8_t)(((sum & 1u) ? 0x80u : 0u) + (sum >> 1) + sfn[i]);
    }
    return sum;
}


void format_short_name(const uint8_t ent[32], char out[13])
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


int try_exact_sfn(const char *name, uint8_t out11[11], uint8_t *ntflags)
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


int make_unique_sfn(SkyFatVol *v, uint32_t start, int fixed,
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


void build_sfn_entry(uint8_t ent[32], const uint8_t name11[11],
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
