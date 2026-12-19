//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT

// sky_policy.cpp — 桌面外壳策略默认值与 Windows/macOS 预设。
#include "sky_policy.h"

SkyShellPolicy g_sky_policy;

void SkyPolicyReset(void) {
    g_sky_policy.shell         = SKY_SHELL_WINDOWS;
    g_sky_policy.bar_pos       = SKY_BAR_BOTTOM;
    g_sky_policy.bar_h         = (int32_t)SKYWIN_TASKBAR_H;
    g_sky_policy.dock_h        = 0;
    g_sky_policy.controls_left = 0;
    g_sky_policy.control_style = SKY_CTRL_GLYPHS;
    g_sky_policy.accent_rgb    = 0x60CDFFu;
    g_sky_policy.bar_rgb       = 0x1B1B21u;
    g_sky_policy.bar_keep      = 26u;
    g_sky_policy.dock_rgb      = 0x23232Du;
}

void SkyPolicyApplyPreset(int32_t shell) {
    if (shell == SKY_SHELL_MACOS) {
        g_sky_policy.shell         = SKY_SHELL_MACOS;
        g_sky_policy.bar_pos       = SKY_BAR_TOP;
        g_sky_policy.bar_h         = 28;
        g_sky_policy.dock_h        = 84;
        g_sky_policy.controls_left = 1;
        g_sky_policy.control_style = SKY_CTRL_TRAFFIC;
        g_sky_policy.accent_rgb    = 0x0A84FFu;
        g_sky_policy.bar_rgb       = 0x1C1C24u;
        g_sky_policy.bar_keep      = 92u;
        g_sky_policy.dock_rgb      = 0x24242Eu;
    } else {
        SkyPolicyReset();
    }
}

const char* SkyPolicyShellName(void) {
    return g_sky_policy.shell == SKY_SHELL_MACOS ? "macos" : "windows";
}

const char* SkyPolicyBarPosName(void) {
    return g_sky_policy.bar_pos == SKY_BAR_TOP ? "top" : "bottom";
}

const char* SkyPolicyControlSideName(void) {
    return g_sky_policy.controls_left ? "left" : "right";
}

const char* SkyPolicyControlStyleName(void) {
    return g_sky_policy.control_style == SKY_CTRL_TRAFFIC ? "traffic_lights"
                                                          : "glyphs";
}

int32_t SkyPolicyWorkTop(void) {
    return g_sky_policy.bar_pos == SKY_BAR_TOP ? g_sky_policy.bar_h : 0;
}

int32_t SkyPolicyWorkBottom(int32_t scrH) {
    (void)scrH;
    if (g_sky_policy.bar_pos == SKY_BAR_BOTTOM) return g_sky_policy.bar_h;
    return g_sky_policy.dock_h;
}

int32_t SkyPolicyClockBarTop(int32_t scrH) {
    if (g_sky_policy.bar_pos == SKY_BAR_TOP) return 0;
    return scrH - g_sky_policy.bar_h;
}

int32_t SkyPolicyClockBarH(void) {
    return g_sky_policy.bar_h;
}