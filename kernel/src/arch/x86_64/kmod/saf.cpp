//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/* ============================================================================
 * saf.cpp —— SkylineBoot 模块归档 (.saf) 解析 / 内核模块池注入
 * ----------------------------------------------------------------------------
 * 目标：SkylineBoot 只声明一个
 *      module_path: boot():/boot/modules.saf
 * 该 SAF 里放内核启动依赖的全部 .ko（resident 组件壳 + demo/扩展）。
 *
 * 归档格式：扁平 v2（纯 FNV-1a 哈希索引，无目录树）。布局契约见
 * res/saf/saf2.h，本文件与 host 工具、host 测试镜像同一套二进制布局。
 * 内核侧独立完成 magic/version/flags/边界/桶表/名字/哈希/严格升序/CRC 校验，
 * 不依赖 host 代码与 libc。
 *
 * 注入：
 *   - manifest 名为 kernel.* / core.* 的镜像标记 trusted（内核构建产物），
 *     允许保留名、固定 syscall 槽、能力按清单授予；
 *   - vendor.* 演示模块仍走 STRICT 能力策略；
 *   - 之后 KmodBootLoad() 按 KMOD_MF_BOOT 加载，依赖由 governance 拓扑拉起。
 * ==========================================================================*/
#include <kmod/kmod_internal.h>

#include <stdint.h>
#include <stddef.h>

namespace {

/* ---- 布局常量（与 res/saf/saf2.h 保持一致） ------------------------------ */
constexpr uint64_t S2_MAGIC       = 0x4843524132464153ull; /* "SAF2ARCH" */
constexpr uint32_t S2_VERSION     = 2u;
constexpr uint32_t S2_HDR_SIZE    = 96u;
constexpr uint32_t S2_RECORD_SIZE = 32u;
constexpr uint32_t S2_MAX_NAME     = 1023u;
constexpr uint32_t S2_MAX_FILES    = 65536u;
constexpr uint32_t S2_MAX_HASH     = 131072u;
constexpr uint64_t S2_FNV_OFFSET   = 0xcbf29ce484222325ull;
constexpr uint64_t S2_FNV_PRIME    = 0x100000001b3ull;

constexpr uint32_t S1_NAME_LEN = 256u; /* 仅用于 .ko 名字后缀判定缓冲宽度 */

/* ---- 基础解码 ------------------------------------------------------------ */

static inline uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t rd_u64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static bool span_ok(uint64_t off, uint64_t len, uint64_t total)
{
    return off <= total && len <= total - off;
}

static bool is_power_of_two(uint64_t v)
{
    return v != 0 && (v & (v - 1u)) == 0;
}

/* zlib CRC32（poly 0xEDB88320，init/xorout 0xFFFFFFFF），位运算实现。 */
static uint32_t crc32_block(uint32_t crc, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : (crc >> 1);
    }
    return crc;
}

static uint64_t fnv1a(const uint8_t *s, size_t len)
{
    uint64_t h = S2_FNV_OFFSET;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)s[i];
        h *= S2_FNV_PRIME;
    }
    return h;
}

static bool ends_with_ko(const char *name)
{
    if (!name) return false;
    uint64_t n = 0;
    while (n < S1_NAME_LEN && name[n])
        n++;
    return n >= 3u && name[n - 3u] == '.' && name[n - 2u] == 'k' &&
           name[n - 1u] == 'o';
}

/* ---- 公共注入：inspect + 入池 ------------------------------------------- */

int32_t ingest_blob(const uint8_t *blob, uint64_t size, const char *name,
                   uint32_t *accepted, uint32_t *rejected)
{
    if (!ends_with_ko(name))
        return KMOD_OK;

    kmod_manifest_t man;
    char err[96];
    err[0] = '\0';
    /* SAF 是内核构建产物：先允许保留名读出 manifest，再按 kernel./core.
     * 前缀决定 trusted；vendor.* 仍按普通 .ko 处理。 */
    int32_t irc = KmodElfInspectEx(blob, size, &man, err, sizeof(err), true);
    bool trusted = false;
    if (irc == KMOD_OK)
        trusted = KmodNameIsReserved(man.name);

    /* inspect 已成功则复用 manifest，避免池内第二次 ELF 解析；失败再退回 AddEx。 */
    int32_t rc;
    if (irc == KMOD_OK)
        rc = KmodPoolAddPreinspected(blob, size, false, trusted, &man);
    else
        rc = KmodPoolAddEx(blob, size, false, trusted);
    if (rc >= 0 || rc == KMOD_ERR_EXISTS) {
        (*accepted)++;
        return KMOD_OK;
    }
    (*rejected)++;
    kmod_log("[kmod] saf: %s rejected rc=%d (%s)%s%s\n", name, (int)rc,
             KmodElfErrorString(rc),
             irc == KMOD_OK ? "" : " inspect=", irc == KMOD_OK ? "" : err);
    return KMOD_OK; /* 坏文件不应阻断其它模块；boot gate 会因缺失失败 */
}

/* ---- 归档头解析与校验 ------------------------------------------------------ */

struct saf_hdr {
    uint64_t file_count;
    uint64_t files_off, hash_off, hash_count;
    uint64_t str_off, str_size, data_off, data_size;
};

/* 从记录读取名字到定长缓冲；返回 KMOD_OK / 越界错误。 */
static int32_t record_name(const uint8_t *data, uint64_t total,
                           const saf_hdr *h, uint64_t rec_off,
                           char *out, uint32_t outsz)
{
    uint32_t name_off = rd_u32(data + rec_off + 0);
    uint64_t abs = h->str_off + name_off;
    if (!span_ok(abs, 1u, total)) return KMOD_ERR_FORMAT;
    uint64_t avail = h->str_off + h->str_size - abs;
    uint32_t i = 0;
    while (i < avail && i + 1u < outsz) {
        out[i] = (char)data[abs + i];
        if (out[i] == '\0') break;
        i++;
    }
    out[i] = '\0';
    if (i >= avail) return KMOD_ERR_FORMAT; /* 名字表内未 NUL 收尾 */
    return KMOD_OK;
}

static int32_t validate(const uint8_t *data, uint64_t total, saf_hdr *h)
{
    h->file_count  = rd_u64(data + 24);
    h->files_off   = rd_u64(data + 32);
    h->hash_off    = rd_u64(data + 40);
    h->hash_count  = rd_u64(data + 48);
    h->str_off     = rd_u64(data + 56);
    h->str_size    = rd_u64(data + 64);
    h->data_off    = rd_u64(data + 72);
    h->data_size   = rd_u64(data + 80);

    if (h->file_count > S2_MAX_FILES) return KMOD_ERR_FORMAT;

    /* 区间越界。 */
    if (!span_ok(h->files_off, h->file_count * S2_RECORD_SIZE, total))
        return KMOD_ERR_FORMAT;
    if (!span_ok(h->hash_off, h->hash_count * 4u, total))
        return KMOD_ERR_FORMAT;
    if (!span_ok(h->str_off, h->str_size, total))
        return KMOD_ERR_FORMAT;
    if (!span_ok(h->data_off, h->data_size, total))
        return KMOD_ERR_FORMAT;

    /* 桶表：2 的幂 + 下界 + 上限。 */
    if (!is_power_of_two(h->hash_count)) return KMOD_ERR_FORMAT;
    if (h->hash_count > S2_MAX_HASH) return KMOD_ERR_FORMAT;
    if (h->file_count == 0) {
        if (h->hash_count != 1u) return KMOD_ERR_FORMAT;
    } else if (h->hash_count < h->file_count * 2u) {
        return KMOD_ERR_FORMAT;
    }

    /* 逐记录：名字合法、哈希一致、严格升序、无重复；数据边界。 */
    char prev[S2_MAX_NAME + 1u];
    prev[0] = '\0';
    bool have_prev = false;
    for (uint64_t i = 0; i < h->file_count; i++) {
        uint64_t off = h->files_off + i * S2_RECORD_SIZE;
        uint64_t hash = rd_u64(data + off + 8);
        uint64_t size = rd_u64(data + off + 24);
        uint64_t addr = rd_u64(data + off + 16);

        char nm[S2_MAX_NAME + 1u];
        int32_t rc = record_name(data, total, h, off, nm, sizeof(nm));
        if (rc != KMOD_OK) return rc;

        size_t nl = 0;
        while (nl < S2_MAX_NAME && nm[nl]) nl++;
        if (nl == 0 || nm[nl] != '\0') return KMOD_ERR_FORMAT;
        for (size_t k = 0; k < nl; k++)
            if (nm[k] == '/' || nm[k] == '\\') return KMOD_ERR_FORMAT;

        if (fnv1a((const uint8_t *)nm, nl) != hash) return KMOD_ERR_FORMAT;

        if (have_prev) {
            int c = 0;
            for (size_t k = 0; ; k++) {
                uint8_t a = (uint8_t)prev[k], b = (uint8_t)nm[k];
                if (a != b) { c = (int)a - (int)b; break; }
                if (!a) break;
            }
            if (c >= 0) return KMOD_ERR_FORMAT; /* 非严格升序或重复 */
        }
        for (size_t k = 0; k <= nl; k++) prev[k] = nm[k];
        have_prev = true;

        if (size == 0) {
            if (addr != 0u) return KMOD_ERR_FORMAT;
        } else if (!span_ok(addr, size, total)) {
            return KMOD_ERR_FORMAT;
        }
    }

    /* 桶表一致性：非空桶数 == file_count，索引全部合法。 */
    uint64_t used = 0;
    for (uint64_t b = 0; b < h->hash_count; b++) {
        uint32_t v = rd_u32(data + h->hash_off + b * 4u);
        if (v == 0u) continue;
        if (v > h->file_count) return KMOD_ERR_FORMAT;
        used++;
    }
    if (used != h->file_count) return KMOD_ERR_FORMAT;

    return KMOD_OK;
}

} /* namespace */

extern "C" int32_t KmodSafIngest(const uint8_t *data, uint64_t size)
{
    if (!data || size < 8u)
        return KMOD_ERR_FORMAT;

    uint32_t accepted = 0;
    uint32_t rejected = 0;
    int32_t rc = KMOD_OK;
    uint64_t magic = rd_u64(data + 0);

    if (magic != S2_MAGIC)
        return KMOD_ERR_FORMAT;
    if (size < S2_HDR_SIZE)
        return KMOD_ERR_FORMAT;

    uint32_t version = rd_u32(data + 8);
    if (version != S2_VERSION)
        return KMOD_ERR_VERSION;
    if (rd_u32(data + 12) != 0u)
        return KMOD_ERR_FORMAT;

    uint64_t total = rd_u64(data + 16);
    if (total > size || total < S2_HDR_SIZE)
        return KMOD_ERR_FORMAT;

    saf_hdr h;
    rc = validate(data, size, &h);
    if (rc != KMOD_OK) {
        kmod_log("[kmod] saf: malformed archive rc=%d (%s)\n", (int)rc,
                 KmodElfErrorString(rc));
        return rc;
    }

    /* CRC32 最后校验（字段按 0 计）。 */
    uint32_t crc = 0xFFFFFFFFu;
    crc = crc32_block(crc, data, 88u);
    crc = crc32_block(crc, data + 92u, (size_t)(total - 92u));
    crc = ~crc;
    if (crc != rd_u32(data + 88))
        return KMOD_ERR_FORMAT;

    /* 按记录顺序注入全部 .ko。 */
    for (uint64_t i = 0; i < h.file_count; i++) {
        uint64_t off = h.files_off + i * S2_RECORD_SIZE;
        char nm[S2_MAX_NAME + 1u];
        rc = record_name(data, size, &h, off, nm, sizeof(nm));
        if (rc != KMOD_OK) return rc;
        uint64_t size_rec = rd_u64(data + off + 24);
        uint64_t addr = rd_u64(data + off + 16);
        rc = ingest_blob(data + addr, size_rec, nm, &accepted, &rejected);
        if (rc != KMOD_OK) return rc;
    }

    kmod_log("[kmod] saf: %u .ko accepted, %u rejected (size=%llu)\n", accepted,
             rejected, (unsigned long long)size);
    return KMOD_OK;
}
