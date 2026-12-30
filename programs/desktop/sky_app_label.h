// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: MIT
//
// sky_app_label.h — 未注册图标的桌面程序标签生成模块。
//
// 桌面外壳在拿不到应用位图图标时，用窗口标题 / 程序名推导出一个短文字标签
// （任务栏药丸左侧 14px 级徽标、macOS 程序坞 42px 图标、标题栏文字位）。
// 本模块只做纯字符串处理：不依赖内核头、不依赖图形库，C++11 仅用标准头，
// 可同时被 desktop 外壳与宿主单测编译。

#ifndef DESKTOP_SKY_APP_LABEL_H
#define DESKTOP_SKY_APP_LABEL_H

#include <stddef.h>

namespace skyapplabel {

/* 取标题/程序名的第一个可显示 token。
 *
 * 规则（自上而下，命中即停）：
 *  1. 路径剥离：按 '/' '\\' 取最后一段（进程命令行 / 可执行文件路径）。
 *  2. 分隔符切词：空格、制表符、'-'、'_'、'.'、'/'、'\\'、':'。
 *  3. 大小写切词：camelCase / PascalCase 边界切开；连续大写字母（缩写词，
 *     如 X11）整体保留，不被压扁成首字母。
 *  4. 显式别名：整串标题（大小写不敏感）命中内置别名表时直接返回别名。
 *  5. 品牌前缀剥离：切出多词时，跳过开头的通用品牌词（skyline / sky /
 *     system / os / app / application），再取第一个剩余词；只剩一个词时不剥离。
 *  6. 安全回退：空串、纯分隔符、不含 ASCII 字母/数字的词（含非 ASCII / UTF-8
 *     多字节）全部回退到 fallback（缺省 "?"）。
 *
 * out 缓冲区由调用方提供；结果始终 NUL 终止，绝不越界写。 */
void first_word(const char* title, char* out, size_t outsz,
                const char* fallback = "?");

/* 紧凑缩写标签：在 first_word 基础上进一步压缩，供任务栏药丸等窄位徽标使用。
 *
 * 规则：
 *  1. 先取 first_word(title, ..., fallback) 得到首词；首词即 fallback（无效 /
 *     非 ASCII）时原样输出 fallback。
 *  2. 首词长度 ≤3 时原样返回；否则取首词前 3 个 ASCII 字母数字字符（保留原
 *     大小写）作为缩写，不补省略号。
 * 结果始终 NUL 终止、不越界；outsz 很小时也安全（仅保证 NUL 终止）。 */
void short_label(const char* title, char* out, size_t outsz,
                 const char* fallback = "?");

/* 首字母大写：第一个 ASCII 字母转大写，其余字符原样保留（缩写词不被压扁）。 */
void capitalize(const char* in, char* out, size_t outsz);

/* ASCII 字母转小写，其余字符原样拷贝。 */
void to_lower(const char* in, char* out, size_t outsz);

/* 按字符数截断：放不下时末尾补 "..."；始终 NUL 终止，不越界。
 * max_chars 为允许保留的最大字符数（不含省略号占位）；小于 1 时按 1 处理。 */
void truncate_chars(const char* in, int max_chars, char* out, size_t outsz);

/* 按估算像素宽度截断：宽度按「字符数 × avg_char_w」估算（与任务栏现有
 * 字符宽度估算口径一致，不依赖 TTF 度量）；放不下时末尾补 "..."，并为
 * 省略号预留 3 个字符宽。始终 NUL 终止，不越界。avg_char_w 单位为 px。 */
void truncate_pixels(const char* in, int max_pixels, int avg_char_w,
                     char* out, size_t outsz);

/* 估算标签像素宽度：字符数 × avg_char_w（多字节按 1 字符计）。 */
int estimated_width(const char* in, int avg_char_w);

} // namespace skyapplabel

#endif // DESKTOP_SKY_APP_LABEL_H
