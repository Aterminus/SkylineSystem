// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: MIT
/* ============================================================================
 * res/saf/saf2.h —— Skyline SAF 扁平归档格式定义 + host 侧读写公共接口
 * ----------------------------------------------------------------------------
 * 当前版本 v2：纯扁平「文件名 FNV-1a 哈希 → 文件」索引，无目录树、无 children
 * 数组、无路径递归。host 工具（saf-make / saf-extract / make_modules_saf）与
 * host 测试（tests/saf）共享本头；内核解析器（kmod/saf.cpp、VFS reader）镜像
 * 同一套二进制布局，字段偏移/宽度以本文件为准。
 *
 * 二进制布局（全部小端，偏移相对归档起点，数据区 8 字节对齐）：
 *
 *   [archive header, S2_HDR_SIZE = 96 字节]
 *     0   u64 magic        S2_MAGIC ("SAF2ARCH" LE)
 *     8   u32 version      S2_VERSION
 *     12  u32 flags        预留 0
 *     16  u64 total_size   归档总字节数（边界校验上限）
 *     24  u64 file_count   文件记录条数
 *     32  u64 files_off    文件记录数组起始偏移
 *     40  u64 hash_off     哈希桶表起始偏移
 *     48  u64 hash_count   桶表长度（2 的幂；file_count=0 时为 1，否则 >= 2*file_count）
 *     56  u64 str_off      字符串表偏移
 *     64  u64 str_size    字符串表字节数
 *     72  u64 data_off     数据区起始偏移（8 对齐）
 *     80  u64 data_size    数据区字节数
 *     88  u32 crc32        CRC32(zlib)，覆盖 [0,88) 与 [92,total_size)；CRC/reserved 按 0 计
 *     92  u32 reserved     预留 0
 *
 *   [file record, S2_RECORD_SIZE = 32 字节]，记录按 name strcmp 升序确定性排列：
 *     0   u32 name_off     相对 str_off 的名字偏移（NUL 结尾）
 *     4   u32 flags        预留 0
 *     8   u64 name_hash    FNV-1a 64-bit 名字哈希
 *     16  u64 data_off     文件数据绝对偏移；空文件 size=0 时为 0
 *     24  u64 size         文件字节大小
 *
 *   [hash table] hash_count × u32，值 = 文件记录下标 + 1（0 表示空桶）；
 *     线性开放寻址：bucket = (hash + i) & (hash_count - 1)。命中需先比 name_hash，
 *     再到字符串表按名字精确 strcmp；哈希碰撞不等则继续探测。
 *
 *   [string table] 去重后的 NUL 结尾名字拼接（顺序与记录一致）。
 *   [data region]   文件数据，逐项 8 字节对齐；空文件不占数据区。
 * ==========================================================================*/
#ifndef SAF2_H
#define SAF2_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 版本标识 ------------------------------------------------------------- */
#define S2_MAGIC       0x4843524132464153ull  /* "SAF2ARCH" LE */
#define S2_VERSION     2u

#define S2_HDR_SIZE     96u
#define S2_RECORD_SIZE 32u
#define S2_MAX_NAME     1023u
#define S2_MAX_FILES    65536u
/* 桶表长度上限：2 的幂，覆盖 2*S2_MAX_FILES。 */
#define S2_MAX_HASH     131072u

/* FNV-1a 64-bit 常量 */
#define S2_FNV_OFFSET   0xcbf29ce484222325ull
#define S2_FNV_PRIME    0x100000001b3ull

/* ---- 返回码 -------------------------------------------------------------- */
enum {
    S2_OK = 0,
    S2_ERR_MAGIC = -1,
    S2_ERR_VERSION = -2,
    S2_ERR_TRUNCATED = -3,
    S2_ERR_BOUNDS = -4,
    S2_ERR_BADNAME = -5,
    S2_ERR_CRC = -6,
    S2_ERR_FORMAT = -7,
    S2_ERR_DUPLICATE = -8,
    S2_ERR_NOMEM = -9,
    S2_ERR_IO = -10,
    S2_ERR_NOTFOUND = -11,
    S2_ERR_HASH = -12
};

/* ---- 基础编码/解码（纯 C，可被 host 与内核共用样式） --------------------- */
uint32_t s2_rd_u32(const uint8_t *p);
uint64_t s2_rd_u64(const uint8_t *p);
void     s2_wr_u32(uint8_t *p, uint32_t v);
void     s2_wr_u64(uint8_t *p, uint64_t v);

/* FNV-1a 64-bit，对不含 NUL 的名字字节流计算。 */
uint64_t s2_fnv1a(const uint8_t *s, size_t len);

/* zlib CRC32（poly 0xEDB88320，init/xorout 0xFFFFFFFF），位运算实现，无表。 */
uint32_t s2_crc32_block(uint32_t crc, const uint8_t *p, size_t n);
static inline uint32_t s2_crc32_final(uint32_t crc) { return ~crc; }

/* ---- host 扁平文件集合 ---------------------------------------------------- */
typedef struct {
    char    *name;   /* 归属集合，释放时 free */
    uint8_t *data;   /* 归属集合，释放时 free */
    size_t   size;
} s2_flat_file_t;

/* 从宿主目录收集普通文件；recursive=1 递归子目录，名字一律用 basename 展平。
 * 重名不在本函数内拒绝，留待写入时按哈希 + 精确名称检测。返回 S2_OK 或负错误码。 */
int  s2_collect_dir(const char *dir, int recursive,
                    s2_flat_file_t **out_files, size_t *out_n);
void s2_flat_free(s2_flat_file_t *files, size_t n);

/* 写扁平 v2 归档到内存（buf 交给调用方 free）/ 磁盘。重复 basename 拒绝。 */
int s2_write_flat_mem(const s2_flat_file_t *files, size_t n,
                      uint8_t **out, size_t *out_len);
int s2_write_flat_file(const s2_flat_file_t *files, size_t n, const char *path);

/* ---- host 归档句柄（只读，不复制归档缓冲；调用方保证 data 存活） -------- */
typedef struct s2_arch s2_arch_t;

/* 打开并校验：magic/version/flags/边界/桶表/名字/哈希/严格升序/CRC。成功返回 0。 */
int s2_arch_open(const uint8_t *data, size_t len, s2_arch_t **out);
void s2_arch_close(s2_arch_t *a);

/* 文件记录条数；打开成功后可调用。 */
size_t s2_arch_count(s2_arch_t *a);

typedef struct {
    const char *name;
    uint64_t    name_hash;
    size_t      size;
    const uint8_t *data;
} s2_entry_view_t;

/* 按名字哈希查找：先比 name_hash，再精确 strcmp。命中 S2_OK，未命中 NOTFOUND。 */
int s2_arch_find_file(s2_arch_t *a, const char *name,
                      const uint8_t **data, size_t *size);

/* 按记录下标取条目；越界返回 NOTFOUND。 */
int s2_arch_at(s2_arch_t *a, size_t idx, s2_entry_view_t *view);

/* 顺序遍历（按记录升序）：回调对每个文件触发；返回非零则中止。 */
typedef int (*s2_walk_cb)(const s2_entry_view_t *view, void *ctx);
int s2_arch_walk(s2_arch_t *a, s2_walk_cb cb, void *ctx);

/* 把归档平铺解出到输出目录（每个名字直接作为单层文件名，不建子目录）。 */
int s2_arch_extract(s2_arch_t *a, const char *out_dir);

#ifdef __cplusplus
}
#endif

#endif /* SAF2_H */
