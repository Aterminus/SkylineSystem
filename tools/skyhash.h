// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/skyhash.h —— crc32 / adler32 / md5 / sha256（替代 zlib 与 hashlib）
 * ============================================================================
 * 工具脚本不能用第三方库，所以这几个哈希都自带一份标准实现。
 * 全部按公开规范逐字实现，与 zlib.crc32 / hashlib.md5 / hashlib.sha256 的
 * 输出一致（已在 tools/selftest 里用已知向量核对）。
 * ==========================================================================*/
#ifndef _SKY_HASH_H_
#define _SKY_HASH_H_

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ---- CRC-32 (IEEE 802.3, zlib 兼容) -------------------------------------- */

static uint32_t sky_crc32_tab[256];
static int      sky_crc32_ready = 0;

static void sky_crc32_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        sky_crc32_tab[i] = c;
    }
    sky_crc32_ready = 1;
}

uint32_t sky_crc32(uint32_t crc, const void *data, size_t n)
{
    if (!sky_crc32_ready) sky_crc32_init();
    const unsigned char *p = (const unsigned char *)data;
    uint32_t c = crc ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++)
        c = sky_crc32_tab[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* ---- Adler-32 (zlib 兼容) ------------------------------------------------ */

uint32_t sky_adler32(uint32_t adler, const void *data, size_t n)
{
    const unsigned char *p = (const unsigned char *)data;
    uint32_t s1 = adler & 0xFFFFu, s2 = (adler >> 16) & 0xFFFFu;
    while (n) {
        size_t k = n > 5552 ? 5552 : n;   /* 保持 s2 不溢出 */
        n -= k;
        while (k--) { s1 += *p++; s2 += s1; }
        s1 %= 65521u;
        s2 %= 65521u;
    }
    return (s2 << 16) | s1;
}

/* ---- MD5 ----------------------------------------------------------------- */

typedef struct {
    uint32_t state[4];
    uint64_t bitlen;
    unsigned char buf[64];
    size_t buflen;
} sky_md5_t;

static const uint32_t sky_md5_k[64] = {
    0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au,
    0xa8304613u, 0xfd469501u, 0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
    0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u, 0xf61e2562u, 0xc040b340u,
    0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
    0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u,
    0x676f02d9u, 0x8d2a4c8au, 0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
    0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u, 0x289b7ec6u, 0xeaa127fau,
    0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
    0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u,
    0xffeff47du, 0x85845dd1u, 0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
    0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u
};

static const int sky_md5_s[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21
};

static uint32_t sky_rotl32(uint32_t x, int c)
{
    return (x << c) | (x >> (32 - c));
}

static void sky_md5_block(sky_md5_t *c, const unsigned char *p)
{
    uint32_t m[16];
    for (int i = 0; i < 16; i++)
        m[i] = (uint32_t)p[i * 4] | ((uint32_t)p[i * 4 + 1] << 8) |
               ((uint32_t)p[i * 4 + 2] << 16) | ((uint32_t)p[i * 4 + 3] << 24);
    uint32_t a = c->state[0], b = c->state[1], d = c->state[2], e = c->state[3];
    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        if (i < 16)      { f = (b & d) | (~b & e);       g = i; }
        else if (i < 32) { f = (e & b) | (~e & d);       g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ d ^ e;                g = (3 * i + 5) & 15; }
        else             { f = d ^ (b | ~e);             g = (7 * i) & 15; }
        uint32_t tmp = e;
        e = d;
        d = b;
        b = b + sky_rotl32(a + f + sky_md5_k[i] + m[g], sky_md5_s[i]);
        a = tmp;
    }
    c->state[0] += a; c->state[1] += b; c->state[2] += d; c->state[3] += e;
}

void sky_md5_init(sky_md5_t *c)
{
    c->state[0] = 0x67452301u; c->state[1] = 0xefcdab89u;
    c->state[2] = 0x98badcfeu; c->state[3] = 0x10325476u;
    c->bitlen = 0;
    c->buflen = 0;
}

void sky_md5_update(sky_md5_t *c, const void *data, size_t n)
{
    const unsigned char *p = (const unsigned char *)data;
    c->bitlen += (uint64_t)n * 8u;
    while (n) {
        size_t take = 64 - c->buflen;
        if (take > n) take = n;
        memcpy(c->buf + c->buflen, p, take);
        c->buflen += take;
        p += take;
        n -= take;
        if (c->buflen == 64) { sky_md5_block(c, c->buf); c->buflen = 0; }
    }
}

void sky_md5_final(sky_md5_t *c, unsigned char out[16])
{
    size_t i = c->buflen;
    c->buf[i++] = 0x80;
    if (i > 56) {
        memset(c->buf + i, 0, 64 - i);
        sky_md5_block(c, c->buf);
        i = 0;
    }
    memset(c->buf + i, 0, 56 - i);
    uint64_t bl = c->bitlen;
    for (int k = 0; k < 8; k++) c->buf[56 + k] = (unsigned char)(bl >> (8 * k));
    sky_md5_block(c, c->buf);
    for (int k = 0; k < 4; k++)
        for (int j = 0; j < 4; j++)
            out[k * 4 + j] = (unsigned char)(c->state[k] >> (8 * j));
}

/* 一次性求 MD5，输出 32 位小写十六进制（malloc）。 */
char *sky_md5_hex(const void *data, size_t n)
{
    sky_md5_t c;
    unsigned char dg[16];
    sky_md5_init(&c);
    sky_md5_update(&c, data, n);
    sky_md5_final(&c, dg);
    char *s = (char *)sky_xmalloc(33);
    for (int i = 0; i < 16; i++) snprintf(s + i * 2, 3, "%02x", dg[i]);
    return s;
}

/* ---- SHA-256 ------------------------------------------------------------- */

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    unsigned char buf[64];
    size_t buflen;
} sky_sha256_t;

static const uint32_t sky_sha_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t sky_rotr32(uint32_t x, int c)
{
    return (x >> c) | (x << (32 - c));
}

static void sky_sha256_block(sky_sha256_t *c, const unsigned char *p)
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = sky_rotr32(w[i - 15], 7) ^ sky_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = sky_rotr32(w[i - 2], 17) ^ sky_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    /* 状态数组按规范顺序 a..h 命名（cc = 规范的 c，避开上下文指针 c）。 */
    uint32_t a = c->state[0], b = c->state[1], cc = c->state[2], d = c->state[3];
    uint32_t e = c->state[4], f = c->state[5], g = c->state[6], h = c->state[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = sky_rotr32(e, 6) ^ sky_rotr32(e, 11) ^ sky_rotr32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + sky_sha_k[i] + w[i];
        uint32_t S0 = sky_rotr32(a, 2) ^ sky_rotr32(a, 13) ^ sky_rotr32(a, 22);
        uint32_t mj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + mj;
        /* t1 只加在新 e 上（e' = d + t1）；其余为整体上移一格。 */
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->state[0] += a; c->state[1] += b; c->state[2] += cc; c->state[3] += d;
    c->state[4] += e; c->state[5] += f; c->state[6] += g; c->state[7] += h;
}

void sky_sha256_init(sky_sha256_t *c)
{
    c->state[0] = 0x6a09e667u; c->state[1] = 0xbb67ae85u;
    c->state[2] = 0x3c6ef372u; c->state[3] = 0xa54ff53au;
    c->state[4] = 0x510e527fu; c->state[5] = 0x9b05688cu;
    c->state[6] = 0x1f83d9abu; c->state[7] = 0x5be0cd19u;
    c->bitlen = 0;
    c->buflen = 0;
}

void sky_sha256_update(sky_sha256_t *c, const void *data, size_t n)
{
    const unsigned char *p = (const unsigned char *)data;
    c->bitlen += (uint64_t)n * 8u;
    while (n) {
        size_t take = 64 - c->buflen;
        if (take > n) take = n;
        memcpy(c->buf + c->buflen, p, take);
        c->buflen += take;
        p += take;
        n -= take;
        if (c->buflen == 64) { sky_sha256_block(c, c->buf); c->buflen = 0; }
    }
}

void sky_sha256_final(sky_sha256_t *c, unsigned char out[32])
{
    size_t i = c->buflen;
    c->buf[i++] = 0x80;
    if (i > 56) {
        memset(c->buf + i, 0, 64 - i);
        sky_sha256_block(c, c->buf);
        i = 0;
    }
    memset(c->buf + i, 0, 56 - i);
    uint64_t bl = c->bitlen;
    for (int k = 0; k < 8; k++) c->buf[63 - k] = (unsigned char)(bl >> (8 * k));
    sky_sha256_block(c, c->buf);
    for (int k = 0; k < 8; k++) {
        out[k * 4 + 0] = (unsigned char)(c->state[k] >> 24);
        out[k * 4 + 1] = (unsigned char)(c->state[k] >> 16);
        out[k * 4 + 2] = (unsigned char)(c->state[k] >> 8);
        out[k * 4 + 3] = (unsigned char)(c->state[k]);
    }
}

char *sky_sha256_hex(const void *data, size_t n)
{
    sky_sha256_t c;
    unsigned char dg[32];
    sky_sha256_init(&c);
    sky_sha256_update(&c, data, n);
    sky_sha256_final(&c, dg);
    char *s = (char *)sky_xmalloc(65);
    for (int i = 0; i < 32; i++) snprintf(s + i * 2, 3, "%02x", dg[i]);
    return s;
}

#endif /* _SKY_HASH_H_ */
