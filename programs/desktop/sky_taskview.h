//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
/* ============================================================================
 * sky_taskview.h — Win11 风格「程序鸟瞰图 / Task View」纯几何与采样辅助。
 *
 * 任务视图的状态机（overlay 注册、按键/鼠标路由、聚焦/关闭路径、串口日志）
 * 与 main.cpp 内的开始菜单 / 对话框 / 登录门禁保持同一套模式，住在 main.cpp；
 * 本头文件只放与 WM 状态解耦的纯函数：卡片网格布局、ARGB 缩略图最近邻采样、
 * 标题省略号截断。main.cpp  include "sky_taskview.h" 即可使用。
 * ========================================================================== */
#ifndef SKY_TASKVIEW_H
#define SKY_TASKVIEW_H

#include <stdint.h>
#include <stddef.h>

/* ---- 快捷键 --------------------------------------------------------------
 * Ctrl+Alt+Tab（ke.key == '\t'）切换打开 / 关闭任务视图。
 *
 * 为什么不用 F3：PS/2 键盘驱动（kernel input/kbd.cpp）只把可打印字符与
 * 方向键 / Home / End / PgUp / PgDn / Ins / Del 解码到事件环，F1..F12 没有
 * 映射到任何 keycode，桌面侧收不到，因此 F3 不可用。
 *
 * 现有 Ctrl+Alt 绑定：B(开始菜单) / E(Explorer) / S(Settings) / N(Notepad) /
 * I(Installer) / T(DOS) / C(Console) / M(最大化) / H(最小化) / G(Linux GUI)；
 * Tab 未被占用，无冲突。
 */
#define TV_TOGGLE_KEY '\t'

/* 一张鸟瞰卡片的几何：整卡 + 内嵌缩略图 + 右上角关闭按钮。全部屏幕坐标。 */
struct TvCard {
    int32_t x, y, w, h;          /* 整卡（含标题条）                       */
    int32_t tx, ty, tw, th;        /* 缩略图区域（16:10）                     */
    int32_t cx, cy, cw, ch;      /* 右上角关闭按钮命中区                    */
};

/* 卡片最大数量（与 WM 客户端槽位上限 WM_MAX_CLIENTS 对齐，外加 Console）。 */
#define TV_MAX_CARDS 12

/* 网格布局：按当前窗口数 n 计算一屏居中的卡片阵列。
 * 缩略图比例 16:10；标题条固定在缩略图下方。out 为调用方拥有的 TvCard 数组，
 * cap 为其容量。返回实际落位的卡片数（<= min(n, cap)）。纯函数，不碰窗口状态。 */
int tv_layout_cards(int n, int32_t scrW, int32_t scrH, int32_t barH,
                    TvCard* out, int cap);

/* 最近邻（nearest-neighbor）从源 ARGB 矩形采样到目标矩形。
 * dst/dstPitch 为目标缓冲；src/srcPitch 为源缓冲；sX/sY/sW/sH 为源内矩形。
 * 所有入参做越界保护：源为空、宽高非正、目标非正都直接返回，绝不解引用空地址。
 * 目标像素统一补 0xFF alpha（内容区视为不透明纸面）。 */
void tv_sample_region(uint32_t* dst, int32_t dstPitch,
                      int32_t dx, int32_t dy, int32_t dW, int32_t dH,
                      const uint32_t* src, int32_t srcPitch,
                      int32_t sX, int32_t sY, int32_t sW, int32_t sH);

/* 按字符数截断标题（放不下时末尾补 "..."）。out 容量 outsz，nullptr 安全。 */
void tv_elide(const char* src, int32_t maxChars, char* out, size_t outsz);

#endif /* SKY_TASKVIEW_H */
