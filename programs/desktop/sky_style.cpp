//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
/* sky_style.cpp — 桌面运行期窗口主题默认值（壁纸改由 Lua 直接绘制）。 */
#include "sky_style.h"

#include <graphic/winstyle.h>

extern "C" {
SkyDesktopStyle g_sky_style;
SkyDialogStyle  g_sky_dialog;
}

/* 编译期默认 = 旧桌面窗口视觉（winstyle.h 常量）。 */
extern "C" void SkyStyleReset(void)
{
    g_sky_style.win_radius        = (uint32_t)SKYWIN_RADIUS;
    g_sky_style.win_title_rgb     = SKYRGB_TITLE & 0x00FFFFFFu;
    g_sky_style.win_border_rgb    = SKYRGB_BORDER & 0x00FFFFFFu;
    g_sky_style.win_separator_rgb = SKYRGB_SEP & 0x00FFFFFFu;
    g_sky_style.win_paper_rgb     = SKYRGB_PAPER & 0x00FFFFFFu;
    g_sky_style.win_ink_rgb       = SKYRGB_INK & 0x00FFFFFFu;
    g_sky_style.win_close_rgb     = SKYRGB_CLOSE & 0x00FFFFFFu;
    g_sky_style.win_shadow_alpha  = 100u;   /* 100% = 原 0.28 */
    SkyDialogStyleReset();
}

/* 默认 Win11/Fluent 浅色对话框皮肤：Mica 标题栏 + 纯白内容区 + 蓝色强调。
 * Lua 主题脚本可在加载后调用 sky.set_dialog_style 整体覆盖。 */
extern "C" void SkyDialogStyleReset(void)
{
    g_sky_dialog.radius           = 10u;
    g_sky_dialog.title_rgb        = 0xF3F3F3u;
    g_sky_dialog.panel_rgb        = 0xFFFFFFu;
    g_sky_dialog.border_rgb       = 0xD4D4D4u;
    g_sky_dialog.separator_rgb    = 0xE5E5E5u;
    g_sky_dialog.text_rgb         = 0x1B1B1Bu;
    g_sky_dialog.muted_rgb        = 0x616161u;
    g_sky_dialog.accent_rgb       = 0x0067C0u;
    g_sky_dialog.hover_rgb        = 0xF0F0F0u;
    g_sky_dialog.selected_rgb     = 0xE5F1FBu;
    g_sky_dialog.close_hover_rgb  = 0xC42B1Cu;
    g_sky_dialog.close_press_rgb  = 0xB3261Au;
    g_sky_dialog.close_text_rgb   = 0x1B1B1Bu;
    g_sky_dialog.close_hover_text_rgb = 0xFFFFFFu;
    g_sky_dialog.shadow_alpha     = 55u;
}