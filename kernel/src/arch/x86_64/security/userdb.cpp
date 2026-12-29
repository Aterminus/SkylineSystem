//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * userdb.cpp —— 内置用户/组数据库（kernel.cred.v1，只读静态表）
 * ==========================================================================
 * 账户口径见 include/security/userdb.h。口令不落明文：表内只存 16 字节盐与
 * SHA-256(salt || pass) 摘要，校验时按相同方案重算并常量时间比较。
 * 宿主测试双端编译（-D__KERNEL_TEST_HOST__ 用 libc 字符串函数）。
 * ==========================================================================*/
#include <security/sky_cred.h>
#include <security/userdb.h>

#ifdef __KERNEL_TEST_HOST__
#include <cstring>
#include <cstdint>
#ifndef EPERM
#define EPERM 1
#endif
#ifndef ENOENT
#define ENOENT 2
#endif
#ifndef EINVAL
#define EINVAL 22
#endif
#else
#include <klib/errno.h>
#include <klib/str.h>
#endif

namespace {

/* ------------------------------------------------------------------ */
/* SHA-256（纯 C 实现，不依赖外部库）                                  */
/* ------------------------------------------------------------------ */
typedef struct {
    uint32_t h[8];
    uint8_t  blk[64];
    uint32_t blk_len;
    uint64_t total;
} sha256_ctx_t;

static const uint32_t k_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t rotr(uint32_t x, uint32_t n)
{
    return (x >> n) | (x << (32u - n));
}

static void sha256_init(sha256_ctx_t *c)
{
    c->h[0] = 0x6a09e667u; c->h[1] = 0xbb67ae85u;
    c->h[2] = 0x3c6ef372u; c->h[3] = 0xa54ff53au;
    c->h[4] = 0x510e527fu; c->h[5] = 0x9b05688cu;
    c->h[6] = 0x1f83d9abu; c->h[7] = 0x5be0cd19u;
    c->blk_len = 0u;
    c->total = 0u;
}

static void sha256_compress(sha256_ctx_t *c, const uint8_t blk[64])
{
    uint32_t w[64];
    for (uint32_t i = 0u; i < 16u; i++) {
        w[i] = ((uint32_t)blk[i * 4u] << 24u) |
               ((uint32_t)blk[i * 4u + 1u] << 16u) |
               ((uint32_t)blk[i * 4u + 2u] << 8u) |
               ((uint32_t)blk[i * 4u + 3u]);
    }
    for (uint32_t i = 16u; i < 64u; i++) {
        uint32_t s0 = rotr(w[i - 15u], 7u) ^ rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
        uint32_t s1 = rotr(w[i - 2u], 17u) ^ rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint32_t A = c->h[0], B = c->h[1], C = c->h[2], D = c->h[3];
    uint32_t E = c->h[4], F = c->h[5], G = c->h[6], H = c->h[7];
    for (uint32_t i = 0u; i < 64u; i++) {
        uint32_t S1 = rotr(E, 6u) ^ rotr(E, 11u) ^ rotr(E, 25u);
        uint32_t ch = (E & F) ^ ((~E) & G);
        uint32_t t1 = H + S1 + ch + k_sha256_k[i] + w[i];
        uint32_t S0 = rotr(A, 2u) ^ rotr(A, 13u) ^ rotr(A, 22u);
        uint32_t maj = (A & B) ^ (A & C) ^ (B & C);
        uint32_t t2 = S0 + maj;
        H = G; G = F; F = E; E = D + t1; D = C; C = B; B = A; A = t1 + t2;
    }
    c->h[0] += A; c->h[1] += B; c->h[2] += C; c->h[3] += D;
    c->h[4] += E; c->h[5] += F; c->h[6] += G; c->h[7] += H;
}

static void sha256_update(sha256_ctx_t *c, const uint8_t *data, uint32_t len)
{
    c->total += len;
    while (len > 0u) {
        uint32_t take = 64u - c->blk_len;
        if (take > len) take = len;
        for (uint32_t i = 0u; i < take; i++) c->blk[c->blk_len + i] = data[i];
        c->blk_len += take;
        data += take; len -= take;
        if (c->blk_len == 64u) {
            sha256_compress(c, c->blk);
            c->blk_len = 0u;
        }
    }
}

static void sha256_finish(sha256_ctx_t *c, uint8_t out32[32])
{
    uint64_t bits = c->total * 8u;
    uint8_t pad = 0x80u;
    sha256_update(c, &pad, 1u);
    uint8_t zero = 0u;
    while (c->blk_len != 56u) sha256_update(c, &zero, 1u);
    uint8_t lenb[8];
    for (uint32_t i = 0u; i < 8u; i++)
        lenb[i] = (uint8_t)(bits >> (56u - i * 8u));
    sha256_update(c, lenb, 8u);
    for (uint32_t i = 0u; i < 8u; i++) {
        out32[i * 4u]     = (uint8_t)(c->h[i] >> 24u);
        out32[i * 4u + 1u] = (uint8_t)(c->h[i] >> 16u);
        out32[i * 4u + 2u] = (uint8_t)(c->h[i] >> 8u);
        out32[i * 4u + 3u] = (uint8_t)(c->h[i]);
    }
}

/* 计算 SHA-256(salt[16] || pass)，摘要写入 out32。 */
static void credential_digest(const uint8_t salt[16], const char *pass,
                             uint8_t out32[32])
{
    sha256_ctx_t ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, salt, 16u);
    uint32_t plen = 0u;
#ifdef __KERNEL_TEST_HOST__
    plen = (uint32_t)std::strlen(pass);
#else
    plen = (uint32_t)strlen(pass);
#endif
    sha256_update(&ctx, (const uint8_t *)pass, plen);
    sha256_finish(&ctx, out32);
}

/* 常量时间比较：差异汇总到 acc，避免提前退出泄漏前缀信息。 */
static int digest_equal(const uint8_t a[32], const uint8_t b[32])
{
    uint32_t acc = 0u;
    for (uint32_t i = 0u; i < 32u; i++) acc |= (uint32_t)(a[i] ^ b[i]);
    return acc == 0u;
}

/* ------------------------------------------------------------------ */
/* 内置账户表：仅存盐与摘要，不存明文口令                               */
/* ------------------------------------------------------------------ */
typedef struct sky_user_entry {
    const char *name;
    uint8_t  salt[16];
    uint8_t  hash[32];
    uint32_t uid;
    uint32_t gid;
    uint32_t ngroups;
    const uint32_t groups[SKY_CRED_MAX_GROUPS];
    const char *home;
    const char *shell;
} sky_user_entry_t;

const sky_user_entry_t k_users[] = {
    { "root",
      { 0x73u, 0x6Bu, 0x6Cu, 0x69u, 0x6Eu, 0x65u, 0x2Du, 0x72u,
        0x6Fu, 0x6Fu, 0x74u, 0x2Du, 0x30u, 0x30u, 0x30u, 0x31u },
      { 0xFBu, 0xAEu, 0xCDu, 0xE2u, 0xC0u, 0xFFu, 0x4Cu, 0x92u,
        0x7Fu, 0x8Bu, 0x33u, 0x19u, 0xEAu, 0xD0u, 0x2Cu, 0x84u,
        0x8Fu, 0xABu, 0x1Fu, 0x19u, 0xF9u, 0x8Au, 0xA4u, 0x66u,
        0x3Eu, 0x3Eu, 0x85u, 0x85u, 0x34u, 0x2Eu, 0x51u, 0xA9u },
      0u,    0u,   1u, { 0u },                 "/root",       "/bin/sh" },
    { "sky",
      { 0x73u, 0x6Bu, 0x6Cu, 0x69u, 0x6Eu, 0x65u, 0x2Du, 0x73u,
        0x6Bu, 0x79u, 0x2Du, 0x2Du, 0x30u, 0x30u, 0x30u, 0x31u },
      { 0x26u, 0x88u, 0x64u, 0xC3u, 0x56u, 0xEDu, 0x15u, 0x81u,
        0xD4u, 0x12u, 0x89u, 0xEFu, 0x7Cu, 0xBAu, 0x76u, 0x0Du,
        0x9Cu, 0x4Bu, 0xE7u, 0x35u, 0x19u, 0x60u, 0x6Bu, 0xF9u,
        0xFAu, 0x06u, 0xF3u, 0x4Cu, 0x3Fu, 0xE8u, 0x0Bu, 0x5Du },
      1000u, 100u, 2u, { 100u, 10u },         "/home/sky",  "/bin/sh" },
    { "guest",
      { 0x73u, 0x6Bu, 0x6Cu, 0x69u, 0x6Eu, 0x65u, 0x2Du, 0x67u,
        0x75u, 0x65u, 0x73u, 0x74u, 0x2Du, 0x30u, 0x30u, 0x31u },
      { 0x7Eu, 0x56u, 0x7Du, 0x33u, 0xE3u, 0x5Fu, 0x78u, 0x2Du,
        0x51u, 0x2Au, 0xB6u, 0xD8u, 0x42u, 0x6Cu, 0x1Eu, 0xF4u,
        0xD6u, 0x5Du, 0xACu, 0x7Fu, 0x37u, 0x6Du, 0xBAu, 0xF6u,
        0x29u, 0x98u, 0x5Cu, 0x91u, 0x19u, 0x7Du, 0x4Eu, 0x36u },
      1001u, 100u, 1u, { 100u },              "/home/guest","/bin/sh" },
};
const uint32_t k_user_count = sizeof(k_users) / sizeof(k_users[0]);

typedef struct sky_group_entry {
    const char *name;
    uint32_t gid;
} sky_group_entry_t;

const sky_group_entry_t k_groups[] = {
    { "root",  0u },
    { "wheel", 10u },
    { "users", 100u },
};
const uint32_t k_group_count = sizeof(k_groups) / sizeof(k_groups[0]);

void copy_field(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0u) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t i = 0u;
    while (i + 1u < cap && src[i] != '\0') { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

const sky_user_entry_t *find_entry(const char *name)
{
    for (uint32_t i = 0u; i < k_user_count; i++) {
#ifdef __KERNEL_TEST_HOST__
        if (std::strcmp(name, k_users[i].name) == 0) return &k_users[i];
#else
        if (strcmp(name, k_users[i].name) == 0) return &k_users[i];
#endif
    }
    return nullptr;
}

} /* namespace */

int32_t SkyUserDbLookup(const char *name, uint32_t uid,
                        sky_user_info_t *out, uint32_t cap)
{
    if (!out || cap < (uint32_t)sizeof(sky_user_info_t)) return -EINVAL;

    for (uint32_t i = 0u; i < k_user_count; i++) {
        const sky_user_entry_t *u = &k_users[i];
        int32_t match = 0;
        if (name != nullptr) {
#ifdef __KERNEL_TEST_HOST__
            match = (std::strcmp(name, u->name) == 0);
#else
            match = (strcmp(name, u->name) == 0);
#endif
        } else {
            match = (uid == u->uid);
        }
        if (!match) continue;

        out->uid = u->uid;
        out->gid = u->gid;
        out->ngroups = u->ngroups;
        out->flags = 0u;
        copy_field(out->name, sizeof(out->name), u->name);
        copy_field(out->home, sizeof(out->home), u->home);
        copy_field(out->shell, sizeof(out->shell), u->shell);
        for (uint32_t g = 0u; g < SKY_CRED_MAX_GROUPS; g++) {
            out->groups[g] = (g < u->ngroups) ? u->groups[g] : 0u;
        }
        return 0;
    }
    return -ENOENT;
}

int32_t SkyGroupDbLookup(uint32_t gid, sky_group_info_t *out, uint32_t cap)
{
    if (!out || cap < (uint32_t)sizeof(sky_group_info_t)) return -EINVAL;

    for (uint32_t i = 0u; i < k_group_count; i++) {
        const sky_group_entry_t *g = &k_groups[i];
        if (g->gid != gid) continue;
        out->gid = g->gid;
        out->flags = 0u;
        out->pad[0] = out->pad[1] = 0u;
        copy_field(out->name, sizeof(out->name), g->name);
        return 0;
    }
    return -ENOENT;
}

int32_t SkyUserDbCheckPass(const char *name, const char *pass)
{
    if (!name || !pass) return -ENOENT;
    const sky_user_entry_t *u = find_entry(name);
    if (!u) return -ENOENT;
    uint8_t digest[32];
    credential_digest(u->salt, pass, digest);
    return digest_equal(digest, u->hash) ? 1 : 0;
}

#ifdef __KERNEL_TEST_HOST__
/* 测试钩子：导出某账户的盐与摘要，供宿主测试校验散列方案（不落明文）。 */
extern "C" int32_t SkyUserDbGetCredentialForTest(const char *name,
                                                  uint8_t out_salt[16],
                                                  uint8_t out_hash[32])
{
    const sky_user_entry_t *u = find_entry(name);
    if (!u) return -ENOENT;
    for (uint32_t i = 0u; i < 16u; i++) out_salt[i] = u->salt[i];
    for (uint32_t i = 0u; i < 32u; i++) out_hash[i] = u->hash[i];
    return 0;
}
#endif
