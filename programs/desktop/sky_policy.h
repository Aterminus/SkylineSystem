//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT

// sky_policy.h — 桌面外壳「策略」层。
//
// 机制/策略分离：
//   - wm_client.cpp / main.cpp（合成、z 序、焦点、拖拽、缩放、外壳窗口管理）
//     是**机制**，只读这里的策略数值决定布局与观感，不关心当前是哪种桌面；
//   - desktop_policy（本文件）是**策略**：外壳形态（Windows/macOS 预设）、
//     顶栏/任务栏/程序坞几何、窗口控制键位置与样式、强调色；
//   - Lua（sky.set_desktop_policy{...}）只改策略，不碰任何机制代码。
//     因此重载一份脚本就能把整机在 Windows 与 macOS 形态之间切换。
#ifndef DESKTOP_SKY_POLICY_H
#define DESKTOP_SKY_POLICY_H

#include <stddef.h>
#include <stdint.h>
#include <graphic/winstyle.h>

enum SkyShellKind {
    SKY_SHELL_WINDOWS = 0,
    SKY_SHELL_MACOS   = 1,
};

enum SkyBarPos {
    SKY_BAR_BOTTOM = 0,
    SKY_BAR_TOP    = 1,
};

enum SkyControlStyle {
    SKY_CTRL_GLYPHS  = 0,   /* Win11：最小化/最大化/关闭字符图形      */
    SKY_CTRL_TRAFFIC = 1,   /* macOS：红黄绿三色「红绿灯」圆点        */
};

struct SkyShellPolicy {
    int32_t  shell;          /* SkyShellKind                           */
    int32_t  bar_pos;        /* SkyBarPos                              */
    int32_t  bar_h;          /* 主栏高度（Windows 任务栏 / macOS 菜单栏）*/
    int32_t  dock_h;         /* macOS 底部程序坞占用带高（0 = 无）     */
    int32_t  controls_left;  /* 1 = 窗口控制键在标题栏左侧（macOS）    */
    int32_t  control_style;  /* SkyControlStyle                        */
    uint32_t accent_rgb;     /* 强调色 0xRRGGBB                        */
    uint32_t bar_rgb;        /* 主栏亚克力基色 0xRRGGBB                */
    uint32_t bar_keep;       /* 主栏保留壁纸比例 0..255                */
    uint32_t dock_rgb;       /* macOS 程序坞基色 0xRRGGBB              */
};

extern SkyShellPolicy g_sky_policy;

/* ---- 用户拖拽结果的持久化覆盖层 -----------------------------------------
 * 与「预设 / 主题脚本」分层：预设 Reset/ApplyPreset 只写 g_sky_policy；
 * 本覆盖层保存用户手动拖拽得到的 bar_pos 与条目顺序，主题脚本跑完后由
 * SkyPolicyApplyPersistOverrides() 回写到 g_sky_policy，保证换主题不丢
 * 用户的手动布局。cfg 缺失/损坏时本层为空，安全回退预设默认值。 */
#define SKY_POLICY_KEY_MAX 48
#define SKY_POLICY_ENT_MAX 24

struct SkyShellPersist {
    int      has_bar_pos;                 /* 1 = 保存过 bar_pos，需回写     */
    int32_t  bar_pos;
    int      order_count;
    char     order[SKY_POLICY_ENT_MAX][SKY_POLICY_KEY_MAX];
};

extern SkyShellPersist g_sky_persist;

void        SkyPolicyReset(void);
void        SkyPolicyApplyPreset(int32_t shell);
const char* SkyPolicyShellName(void);
const char* SkyPolicyBarPosName(void);
const char* SkyPolicyControlSideName(void);
const char* SkyPolicyControlStyleName(void);

/* ---- 持久化覆盖层（底栏位置 + 条目顺序） -------------------------------- */

/* 顺序键：控制台固定为 "console"；客户端取标题（拷贝到 out，截断保护）。 */
const char* SkyPolicyConsoleKey(void);
void        SkyPolicyOrderKey(const char* title, char* out, size_t outsz);

/* cfg 文件位置：主路径 /mp/desktop_shell.cfg；不可写时兜底 /tmp/。 */
const char* SkyPolicyCfgPrimary(void);
const char* SkyPolicyCfgFallback(void);

/* 读取持久化 cfg。path 为 NULL 时依次尝试主路径/兜底路径；文件缺失或损坏
 * 时清空覆盖层并回退预设默认值，不报错。返回 0 读到有效配置，<0 无文件。 */
int         SkyPolicyLoadShellCfg(const char* path);

/* 把当前覆盖层（bar_pos + 顺序）写回 cfg。path 为 NULL 时先写主路径，
 * 失败再写兜底路径。返回 0 成功，<0 两处都失败。 */
int         SkyPolicySaveShellCfg(const char* path);

/* 主题脚本跑完后调用：把保存的 bar_pos 覆盖回 g_sky_policy。顺序覆盖不影响
 * 外壳几何，只在条目收集时由 SkyPolicyOrderMap 应用。 */
void        SkyPolicyApplyPersistOverrides(void);

/* 顺序映射：keys/n 为当前仍存在条目按 spawn 顺序的键；out_idx 返回重排后的
 * keys 下标（长度 n）。保存顺序里仍存在的条目优先按保存顺序排列，新条目追加
 * 末尾，悬空键丢弃。返回重排条目数。 */
int         SkyPolicyOrderMap(const char* const* keys, int n, int* out_idx);

/* 提交一次拖拽重排：visible/n 为拖拽前可见顺序的键，pressed 为被拖条目键，
 * to_slot 为状态机给出的目标槽位。保存顺序更新为可见顺序中把 pressed 移到
 * to_slot 的结果（槽位越界自动收敛）。 */
void        SkyPolicyOrderCommitDrag(const char* const* visible, int n,
                                     const char* pressed, int to_slot);

/* 直接覆盖保存顺序（Lua sky.set_desktop_policy{entry_order=...} 用）。 */
void        SkyPolicyOrderSet(const char* const* keys, int n);

/* 读取当前保存顺序（供 Lua get / 调试）。返回顺序条目数。 */
int         SkyPolicyOrderSnapshot(char out[][SKY_POLICY_KEY_MAX], int cap);

/* ---- 机制层使用的工作区几何 ------------------------------------------ */
int32_t SkyPolicyWorkTop(void);              /* 顶部内缩（macOS 顶栏）  */
int32_t SkyPolicyWorkBottom(int32_t scrH);   /* 底部内缩（任务栏/坞带） */
int32_t SkyPolicyClockBarTop(int32_t scrH);  /* 显示时钟的主栏 y 起点   */
int32_t SkyPolicyClockBarH(void);

/* ---- 窗口控制键命中区（body 本地坐标，which: 0=最小化 1=最大化 2=关闭） ----
   绘制（loader.cpp）与命中（main.cpp / wm_client.cpp）共用同一套矩形，
   切换 Windows/macOS 控件布局时两边不会漂移。 */
static inline void SkyCtrlRect(int32_t bodyW, int which,
                               int32_t* outX, int32_t* outW) {
    if (g_sky_policy.controls_left) {
        /* 红绿灯：从左到右 关闭 / 最小化 / 最大化 */
        const int32_t idx = (which == 2) ? 0 : (which == 0 ? 1 : 2);
        *outX = 8 + idx * 22;
        *outW = 24;
    } else {
        *outX = bodyW - (3 - which) * (int32_t)SKYWIN_BTN_W;
        *outW = (int32_t)SKYWIN_BTN_W;
    }
}

#endif /* DESKTOP_SKY_POLICY_H */