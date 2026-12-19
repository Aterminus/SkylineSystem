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

void        SkyPolicyReset(void);
void        SkyPolicyApplyPreset(int32_t shell);
const char* SkyPolicyShellName(void);
const char* SkyPolicyBarPosName(void);
const char* SkyPolicyControlSideName(void);
const char* SkyPolicyControlStyleName(void);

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