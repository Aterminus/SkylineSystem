//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
/* ============================================================================
 * sky_shell_drag.h —— 桌面底栏条目拖拽 / 底栏吸附「纯状态机」
 * ----------------------------------------------------------------------------
 * 机制/策略分离中的**交互机制**部分：本模块不读取窗口管理器、framebuffer、
 * 内核 syscall 或 Lua 状态，只吃宿主喂进来的指针坐标 + 当前条目列表，输出
 * "是否进入拖拽态 / 插入槽位 / 上下吸附目标"。宿主（main.cpp）负责：
 *   - 按下时把命中的条目与坐标交给 SkyDragBegin；
 *   - 每帧（或每次鼠标移动）刷新当前条目列表并 SkyDragUpdate；
 *   - 释放时 SkyDragEnd，拿到提交的重排槽位与吸附目标后再改策略/布局；
 *   - 取消（窗口关闭、菜单抢占等）时 SkyDragCancel。
 *
 * 条目身份沿用 main.cpp 既有约定：id=0 为控制台，id>0 为客户端顺序号；
 * title 作为稳定映射（条目被关闭后列表里不再出现，状态机里不留悬空指针）。
 * ==========================================================================*/
#ifndef DESKTOP_SKY_SHELL_DRAG_H
#define DESKTOP_SKY_SHELL_DRAG_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 拖拽发生在哪个外壳栏：Windows 任务栏 / macOS 程序坞。 */
typedef enum {
    SKY_DRAG_HOST_TASKBAR = 0,
    SKY_DRAG_HOST_DOCK    = 1,
} SkyDragHost;

/* 吸附后的底栏位置；SKY_SNAP_NONE 表示停留在当前位置（中性带回退）。 */
typedef enum {
    SKY_SNAP_NONE   = -1,
    SKY_SNAP_BOTTOM = 0,
    SKY_SNAP_TOP    = 1,
} SkySnapPos;

#define SKY_DRAG_THRESHOLD_PX 6    /* 按下 -> 拖拽 的位移阈值（px）           */
#define SKY_DRAG_SNAP_NEUTRAL 24   /* 屏幕中线附近不吸附的中性带带宽（px）   */
#define SKY_DRAG_ENT_MAX      24   /* 栏内条目上限（与 TBRect/DockItem 对齐）*/
#define SKY_DRAG_TITLE_MAX    48

/* 宿主喂入的条目几何与身份。x/w 是条目在栏内的命中盒（任务栏药丸宽 /
 * Dock 图标宽），槽位判定按条目中线计算。 */
typedef struct {
    int32_t     x;
    int32_t     w;
    int         id;                 /* 0=控制台, >0=客户端顺序号, -1=溢出指示 */
    const char *title;
} SkyDragEntry;

/* 一次 Update / End 的判定输出。End 时三个布尔互斥补充：
 *   was_click  —— 全程未越阈值，宿主应按点击（toggle/raise）处理；
 *   cancelled  —— 拖拽中被拖条目已不存在（窗口关闭等），本次拖拽作废；
 *   active     —— 处于/曾处于拖拽态；End 时 active=1 表示提交了一次拖拽。 */
typedef struct {
    int         active;
    int         was_click;
    int         cancelled;
    int         from_slot;          /* 被拖条目在当前列表中的下标；-1 无效    */
    int         to_slot;            /* 插入槽位（摘出被拖条目后的剩余列表坐标）；-1 无效 */
    int         snap;               /* SkySnapPos 吸附目标                    */
} SkyDragResult;

/* 状态机实例（宿主持有一份，纯内存，可 memset 清零后用 SkyDragInit 初始化）。 */
typedef struct {
    int         state;              /* 0=IDLE 1=PRESSED 2=ACTIVE             */
    SkyDragHost host;
    int         press_id;
    char        press_title[SKY_DRAG_TITLE_MAX];
    int32_t     press_x, press_y;
    int32_t     last_x, last_y;
    int         n_entries;
    SkyDragEntry entries[SKY_DRAG_ENT_MAX];
    int32_t     threshold_px;       /* 阈值（默认 SKY_DRAG_THRESHOLD_PX）     */
    int32_t     snap_neutral_px;   /* 吸附中性带（默认 SKY_DRAG_SNAP_NEUTRAL）*/
} SkyShellDrag;

/* 初始化 / 复位状态机。 */
void          SkyDragInit(SkyShellDrag *d);

/* 按下某条目。id/title 标识被拖条目；x/y 为按下坐标。 */
void          SkyDragBegin(SkyShellDrag *d, SkyDragHost host, int id,
                           const char *title, int32_t x, int32_t y);

/* 刷新当前显示顺序的条目列表（每帧喂一次即可；内部做拷贝，不持有外部指针）。 */
void          SkyDragSetEntries(SkyShellDrag *d, const SkyDragEntry *ents, int n);

/* 移动事件：返回当前帧判定结果（槽位/吸附可能随指针变化）。
 * current_pos 为当前底栏位置（SkyBarPos 语义：0=bottom 1=top），中性带内
 * 吸附判定回退到它。 */
SkyDragResult SkyDragUpdate(SkyShellDrag *d, int32_t x, int32_t y,
                            int32_t scrH, int current_pos);

/* 释放事件：返回最终提交结果。调用后状态机回到 IDLE。 */
SkyDragResult SkyDragEnd(SkyShellDrag *d, int32_t x, int32_t y, int32_t scrH,
                         int current_pos);

/* 主动取消（不等释放）：状态机回 IDLE，丢弃本次拖拽。 */
void          SkyDragCancel(SkyShellDrag *d);

/* ---- 纯函数（抽出便于宿主单测直接调用） -------------------------------- */

/* 按条目中线计算指针 x 落在哪个插入槽位 [0, n]。 */
int           SkyDragSlotAt(const SkyDragEntry *ents, int n, int32_t x);

/* 上下半区吸附：my < 中线-neutral -> TOP；my > 中线+neutral -> BOTTOM；
 * 中性带内返回 current_pos（保持，不闪回）。current_pos 取 SKY_BAR_* 语义。 */
int           SkyDragSnapAt(int32_t my, int32_t scrH, int32_t neutral_px,
                            int current_pos);

/* 被拖条目当前是否仍在列表中（按 id + title 双重映射）。 */
int           SkyDragEntryAlive(const SkyShellDrag *d, int id,
                                const char *title);

#ifdef __cplusplus
}
#endif

#endif /* DESKTOP_SKY_SHELL_DRAG_H */
