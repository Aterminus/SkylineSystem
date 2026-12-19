/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only */
#include "boot.h"

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = (uint8_t)c;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else if (d > s) {
        while (n--) d[n] = s[n];
    }
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    }
    return 0;
}

size_t strlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i] || !a[i]) return (unsigned char)a[i] - (unsigned char)b[i];
    }
    return 0;
}

static int lower(int c) {
    if (c >= 'A' && c <= 'Z') return c + ('a' - 'A');
    return c;
}

int strcasecmp(const char *a, const char *b) {
    while (*a && lower((unsigned char)*a) == lower((unsigned char)*b)) { a++; b++; }
    return lower((unsigned char)*a) - lower((unsigned char)*b);
}

int strncasecmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int ca = lower((unsigned char)a[i]);
        int cb = lower((unsigned char)b[i]);
        if (ca != cb || !ca) return ca - cb;
    }
    return 0;
}

char *strchr(const char *s, int c) {
    while (*s) {
        if (*s == (char)c) return (char *)s;
        s++;
    }
    return c == 0 ? (char *)s : NULL;
}

char *strcpy(char *dst, const char *src) {
    char *d = dst;
    while ((*d++ = *src++)) {}
    return dst;
}

char *strncpy(char *dst, const char *src, size_t n) {
    size_t i = 0;
    for (; i < n && src[i]; i++) dst[i] = src[i];
    for (; i < n; i++) dst[i] = 0;
    return dst;
}

char *strcat(char *dst, const char *src) {
    char *d = dst + strlen(dst);
    while ((*d++ = *src++)) {}
    return dst;
}


/* Freestanding 64-bit division helpers for 32-bit builds (no libgcc). */
uint64_t __udivmoddi4(uint64_t n, uint64_t d, uint64_t *rem) {
    if (!d) { if (rem) *rem = 0; return 0; }
    uint64_t q = 0, r = 0;
    for (int i = 63; i >= 0; i--) {
        r = (r << 1) | ((n >> i) & 1ULL);
        if (r >= d) { r -= d; q |= (1ULL << i); }
    }
    if (rem) *rem = r;
    return q;
}
uint64_t __udivdi3(uint64_t n, uint64_t d) { return __udivmoddi4(n, d, 0); }
uint64_t __umoddi3(uint64_t n, uint64_t d) {
    uint64_t r = 0;
    __udivmoddi4(n, d, &r);
    return r;
}
int64_t __divdi3(int64_t n, int64_t d) {
    int neg = 0;
    if (n < 0) { n = -n; neg ^= 1; }
    if (d < 0) { d = -d; neg ^= 1; }
    uint64_t q = __udivmoddi4((uint64_t)n, (uint64_t)d, 0);
    return neg ? -(int64_t)q : (int64_t)q;
}
int64_t __moddi3(int64_t n, int64_t d) {
    int neg = (n < 0);
    if (n < 0) n = -n;
    if (d < 0) d = -d;
    uint64_t r = 0;
    __udivmoddi4((uint64_t)n, (uint64_t)d, &r);
    return neg ? -(int64_t)r : (int64_t)r;
}

/* ---- minimal vsnprintf ---- */
struct outbuf {
    char *buf;
    size_t size;
    size_t pos;
};

static void put_ch(struct outbuf *o, char c) {
    if (o->size && o->pos + 1 < o->size) o->buf[o->pos] = c;
    o->pos++;
}

static void put_str(struct outbuf *o, const char *s, int width, int zero_pad) {
    size_t len = s ? strlen(s) : 6;
    if (!s) s = "(null)";
    while (width > (int)len) {
        put_ch(o, zero_pad ? '0' : ' ');
        width--;
    }
    while (*s) put_ch(o, *s++);
}

static void put_num(struct outbuf *o, unsigned long long v, int base, int upper,
                    int width, int zero_pad) {
    char tmp[32];
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    while (v && n < (int)sizeof(tmp)) {
        tmp[n++] = digits[v % (unsigned)base];
        v /= (unsigned)base;
    }
    while (width > n) {
        put_ch(o, zero_pad ? '0' : ' ');
        width--;
    }
    while (n) put_ch(o, tmp[--n]);
}

void boot_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap) {
    struct outbuf o = { buf, size, 0 };
    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            put_ch(&o, *fmt);
            continue;
        }
        fmt++;
        int zero = 0, left = 0, width = 0, is_long = 0;
        while (*fmt == '0' || *fmt == '-') {
            if (*fmt == '0') zero = 1;
            if (*fmt == '-') left = 1;
            fmt++;
        }
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt - '0');
            fmt++;
        }
        while (*fmt == 'l') { is_long++; fmt++; }
        if (*fmt == 'z') { is_long = 1; fmt++; }
        if (*fmt == 'h') { fmt++; if (*fmt == 'h') fmt++; }
        char c = *fmt;
        if (!c) break;
        switch (c) {
        case '%': put_ch(&o, '%'); break;
        case 'c': {
            char ch = (char)va_arg(ap, int);
            put_ch(&o, ch);
            break;
        }
        case 's': {
            const char *s = va_arg(ap, const char *);
            put_str(&o, s, left ? 0 : width, 0);
            break;
        }
        case 'd': case 'i': {
            long long v;
            if (is_long >= 2) v = va_arg(ap, long long);
            else if (is_long == 1) v = va_arg(ap, long);
            else v = va_arg(ap, int);
            if (v < 0) { put_ch(&o, '-'); v = -v; width--; }
            put_num(&o, (unsigned long long)v, 10, 0, left ? 0 : width, zero);
            break;
        }
        case 'u': case 'x': case 'X': {
            unsigned long long v;
            if (is_long >= 2) v = va_arg(ap, unsigned long long);
            else if (is_long == 1) v = va_arg(ap, unsigned long);
            else v = va_arg(ap, unsigned int);
            put_num(&o, v, c == 'u' ? 10 : 16, c == 'X', left ? 0 : width, zero);
            break;
        }
        case 'p': {
            uintptr_t v = (uintptr_t)va_arg(ap, void *);
            put_str(&o, "0x", 0, 0);
            put_num(&o, (unsigned long long)v, 16, 0, 16, 1);
            break;
        }
        default:
            put_ch(&o, '%');
            put_ch(&o, c);
            break;
        }
    }
    if (size) o.buf[o.pos < size ? o.pos : size - 1] = 0;
}

void boot_snprintf(char *buf, size_t size, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    boot_vsnprintf(buf, size, fmt, ap);
    va_end(ap);
}

void serial_init(void) {
    boot_outb(0x3F9, 0x00);
    boot_outb(0x3FB, 0x80);
    boot_outb(0x3F8, 0x01); /* 115200 baud */
    boot_outb(0x3F9, 0x00);
    boot_outb(0x3FB, 0x03);
    boot_outb(0x3FA, 0xC7);
    boot_outb(0x3FC, 0x0B);
}

void serial_putc(char c) {
    for (int i = 0; i < 100000; i++) {
        if (boot_inb(0x3FD) & 0x20) break;
    }
    boot_outb(0x3F8, (uint8_t)c);
}

static void serial_puts(const char *s) {
    while (*s) {
        if (*s == '\n') serial_putc('\r');
        serial_putc(*s++);
    }
}

void boot_log(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    boot_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    serial_puts(buf);
    if (g_console_ready) console_puts(buf);
}

void boot_printf(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    boot_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    serial_puts(buf);
    if (g_console_ready) console_puts(buf);
}

long strtol_simple(const char *s) {
    while (*s == ' ' || *s == '\t') s++;
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') s++;
    long v = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        while ((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f') || (*s >= 'A' && *s <= 'F')) {
            int d = (*s >= '0' && *s <= '9') ? *s - '0' : ((*s | 32) - 'a' + 10);
            v = v * 16 + d; s++;
        }
    } else {
        while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
    }
    return neg ? -v : v;
}
