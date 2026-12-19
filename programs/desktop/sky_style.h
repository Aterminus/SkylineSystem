//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
/* ============================================================================
 * sky_style.h —— 桌面运行期窗口主题（chrome 颜色/圆角/阴影）与对话框皮肤
 * ----------------------------------------------------------------------------
 * 编译期默认值仍在 lib/include/graphic/winstyle.h（SKYRGB_ 系列与
 * SKYWIN_RADIUS 常量）。运行期由桌面内嵌 Lua（desktop.lua）通过
 * sky.set_window_style 覆盖窗口视觉参数，通过 sky.set_dialog_style
 * 覆盖模态对话框的 Win11/Fluent 视觉参数；未加载脚本/字段缺省时保持原值。
 *
 * **壁纸不在这里配置**：壁纸由 Lua 脚本直接画进 WallpaperFrameBuffer
 * （lua_glue.cpp 的 sky.wallpaper_* 原语）；C++ 不解析渐变/颜色之类参数。
 *
 * 只允许调整**视觉**参数：几何（窗口 body 尺寸、标题栏高度、协议页布局）
 * 保持 winstyle.h 固定，避免客户端协议/合成器布局漂移。
 * ==========================================================================*/
#ifndef _SKY_STYLE_H_
#define _SKY_STYLE_H_

#include <stdint.h>
#include <graphic/winstyle.h>

typedef struct SkyDesktopStyle {
    /* 窗口 chrome（RGB 低 24 位；alpha 恒 FF） */
    uint32_t win_radius;        /* 圆角半径 px，clamp 到 [0, 20] */
    uint32_t win_title_rgb;
    uint32_t win_border_rgb;
    uint32_t win_separator_rgb;
    uint32_t win_paper_rgb;
    uint32_t win_ink_rgb;
    uint32_t win_close_rgb;
    uint32_t win_shadow_alpha;  /* 阴影强度百分比 0..100（100 = 原 0.28） */
} SkyDesktopStyle;

/* 模态对话框的 Win11/Fluent 皮肤。默认取浅色 Mica 面板 + 蓝色强调色；
 * Lua 可用 sky.set_dialog_style{...} 在主题脚本里整体换肤（深色/自定义配色）。
 * 所有颜色只使用低 24 位 RGB，alpha 由绘制路径按需补齐。 */
typedef struct SkyDialogStyle {
    uint32_t radius;              /* 圆角半径 px，clamp 到 [0, 20]      */
    uint32_t title_rgb;           /* 标题栏底色（默认 #F3F3F3）          */
    uint32_t panel_rgb;           /* 内容区底色（默认 #FFFFFF）          */
    uint32_t border_rgb;          /* 1px 外描边（默认 #D4D4D4）          */
    uint32_t separator_rgb;        /* 标题栏分隔线（默认 #E5E5E5）        */
    uint32_t text_rgb;            /* 主文字（默认 #1B1B1B）              */
    uint32_t muted_rgb;           /* 次要/提示文字（默认 #616161）       */
    uint32_t accent_rgb;          /* 强调色/选中边条（默认 #0067C0）     */
    uint32_t hover_rgb;           /* 列表悬停底色（默认 #F0F0F0）        */
    uint32_t selected_rgb;        /* 列表选中底色（默认 #E5F1FB）        */
    uint32_t close_hover_rgb;     /* 关闭按钮悬停底色（默认 #C42B1C）    */
    uint32_t close_press_rgb;     /* 关闭按钮按下底色（默认 #B3261A）    */
    uint32_t close_text_rgb;      /* 关闭按钮常态叉号色（默认 #1B1B1B）  */
    uint32_t close_hover_text_rgb;/* 关闭按钮悬停叉号色（默认 #FFFFFF）  */
    uint32_t shadow_alpha;        /* 阴影强度百分比 0..100（默认 55）    */
} SkyDialogStyle;

#ifdef __cplusplus
extern "C" {
#endif

extern SkyDesktopStyle g_sky_style;
extern SkyDialogStyle  g_sky_dialog;

/* 恢复编译期默认窗口视觉 */
void SkyStyleReset(void);
/* 恢复默认 Win11 对话框皮肤 */
void SkyDialogStyleReset(void);

#ifdef __cplusplus
} /* extern "C" */

/* 供 loader.cpp / main.cpp / wm_client.cpp 使用的取值辅助（C++ only）。
 * 颜色统一补 0xFF alpha；shadow 返回 0..0.28 的浮点系数。 */
static inline uint32_t SkyRGBTitle(void)     { return 0xFF000000u | (g_sky_style.win_title_rgb & 0x00FFFFFFu); }
static inline uint32_t SkyRGBBorder(void)    { return 0xFF000000u | (g_sky_style.win_border_rgb & 0x00FFFFFFu); }
static inline uint32_t SkyRGBSeparator(void) { return 0xFF000000u | (g_sky_style.win_separator_rgb & 0x00FFFFFFu); }
static inline uint32_t SkyRGBPaper(void)     { return 0xFF000000u | (g_sky_style.win_paper_rgb & 0x00FFFFFFu); }
static inline uint32_t SkyRGBInk(void)       { return 0xFF000000u | (g_sky_style.win_ink_rgb & 0x00FFFFFFu); }
static inline uint32_t SkyRGBClose(void)     { return 0xFF000000u | (g_sky_style.win_close_rgb & 0x00FFFFFFu); }
static inline int32_t  SkyWinRadius(void)    { return (int32_t)g_sky_style.win_radius; }
/* 固定尺寸 console 窗口的运行期内容高度（标题栏高度保持编译期常量） */
static inline int32_t  SkyWinContentH(void)  { return (int32_t)SKYWIN_H - (int32_t)SKYWIN_TITLE_H - SkyWinRadius(); }
static inline float    SkyShadowMax(void)    { return 0.28f * (float)g_sky_style.win_shadow_alpha / 100.0f; }

static inline uint32_t SkyDlgRGB(uint32_t rgb) { return 0xFF000000u | (rgb & 0x00FFFFFFu); }
static inline int32_t  SkyDlgRadius(void)      { return (int32_t)g_sky_dialog.radius; }
static inline float    SkyDlgShadowMax(void)   { return 0.30f * (float)g_sky_dialog.shadow_alpha / 100.0f; }
#endif

#endif /* _SKY_STYLE_H_ */