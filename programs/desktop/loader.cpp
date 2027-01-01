//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT

// TLoad: spawn the userspace console process (hw2.elf) and hand it a
// FIXED-SIZE modern (Win11-style) rounded ARGB surface to render into, WITHOUT mapping
// the real MMIO scanout into it.

//   share 1 (window surface)   src = hw2 (fresh zero pages, SKYWIN_W x H),
//                              dst = desktop (alias VA used to present it)
//     the DESKTOP rasterizes the window chrome (soft shadow, rounded body,
//     on its alias before launching the client; hw2 then ONLY runs its libc
//     flanterm printf into the inner content area. The desktop mounts the
//     SAME physical pages as one centered, non-fullscreen compositor window.

//   share 2 (4 KiB protocol page)  src = hw2 fixed 0x400000 (.prepad),
//                                  dst = desktop alias VA for writing.

// The protocol (see graphic/winstyle.h) carries TWO geometries:
//   [0..4] inner text area -> consumed verbatim by the libc console
//   [5..7] whole window    -> whole-surface geometry (chrome is owned by the
//                             desktop WM; kept for protocol completeness)

// The desktop-side alias + centered placement is returned through *place.

#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <syscall.h>
#include <base/arch/x86_64/syscalln.h>
#include <graphic/fb.h>
#include <graphic/flanterm.h>
#include <base/font/ttf/ttf.h>
#include <graphic/winstyle.h>
#include "sky_style.h"
#include "sky_policy.h"

#define PAGE_SIZE    4096UL
#define SHARE_FLAGS  7UL

static inline uint64_t align_up(uint64_t x, uint64_t a) {
    return (x + (a - 1)) & ~(a - 1);
}

/* spawn 失败诊断：以前 SpawnWindowedApp 一路静默返回 0，WM 只是不弹窗口，
   从串口完全看不出是 ELF 加载、共享内存还是 launch 失败。 */
static void spawn_diag(const char* fmt, ...) {
    char buf[192];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;
        syscall(SYSCALL_DBGSOUT, (uint64_t)(uintptr_t)buf, (uint64_t)n,
                0, 0, 0, 0);
    }
}

/* Capture the rdi/rsi sideband (resolved src/dst VAs) immediately after the
   syscall returns, before the compiler can reuse those registers. */
static inline void read_sideband(uint64_t *src_va, uint64_t *dst_va) {
    __asm__ volatile("movq %%rdi, %0\n\t"
                     "movq %%rsi, %1"
                     : "=r"(*src_va), "=r"(*dst_va)
                     :: "rdi", "rsi", "memory");
}

/* ---- modern (Win11/Fluent) software rasterizer --------------------------
 * Paints ONE ARGB surface (visible body + symmetric shadow margin) off-line:
 *   - a rounded-rectangle signed-distance field gives anti-aliased 8px
 *     corners (a 1px coverage band, no jagged outline);
 *   - a second rounded box, offset down-right and fading with distance, is a
 *     soft directional drop shadow that composites over the wallpaper;
 *   - a flat cool-dark caption, a 1px luminous hairline rim, a faint caption
 *     separator and a near-black terminal paper fill the body;
 *   - the caption glyph and close cross are stamped last on the opaque bar.
 * Pixels outside body+shadow keep alpha 0, so the compositor shows wallpaper
 * through the rounded corners. This runs ONCE, before the client launches and
 * never on the per-frame compose path, so its cost is irrelevant to the
 * pointer/compositor fluidity. */
static inline float sky_fabsf(float x) { return x < 0.f ? -x : x; }
static inline float sky_fmaxf(float a, float b) { return a > b ? a : b; }
static inline float sky_clamp01(float x) { return x < 0.f ? 0.f : (x > 1.f ? 1.f : x); }

/* Signed distance (px) from a box-centred point to a rounded rectangle with
   straight half-extents (rx,ry) and corner radius r: <0 inside, >0 outside. */
static inline float rounded_sdf(float px, float py, float rx, float ry, float r) {
    float qx = sky_fmaxf(sky_fabsf(px) - rx, 0.f);
    float qy = sky_fmaxf(sky_fabsf(py) - ry, 0.f);
    return __builtin_sqrtf(qx * qx + qy * qy) - r;
}

/* 标题栏的竖向明暗：紧贴边框的 1px 高光 + 自上而下由亮到暗的缓变（Win11 Mica
   的 "受光"感），比原来一整条平涂的色块更有层次。系数是乘法，超 255 的通道钳到
   255；by 是 body 空间的行号（0 = 标题栏最上一行，TH-1 = 分隔线那一行）。
   注意第 0 行现在是发丝边框（见 SkyPaintChromeSized 的 d > -1 判据），所以高光
   落在第 1 行 —— 视觉上就是"边框 + 紧贴内侧一道受光"。 */
static inline uint32_t sky_title_fill(int32_t by, int32_t TH) {
    const uint32_t t = SkyRGBTitle();
    float k;
    if (by <= 1)          k = 1.18f;              /* 紧贴边框的 1px 高光 */
    else if (by >= TH - 2) k = 0.93f;             /* 紧贴分隔线的最暗行 */
    else {
        const float u = (float)by / (float)(TH - 2);   /* 0..1 */
        k = 1.08f - 0.15f * u;
    }
    uint32_t r = (uint32_t)((float)((t >> 16) & 0xFF) * k + 0.5f);
    uint32_t g = (uint32_t)((float)((t >> 8)  & 0xFF) * k + 0.5f);
    uint32_t b = (uint32_t)((float)( t        & 0xFF) * k + 0.5f);
    if (r > 255u) r = 255u;
    if (g > 255u) g = 255u;
    if (b > 255u) b = 255u;
    return (r << 16) | (g << 8) | b;
}

/* Solid disc for macOS traffic lights (DrawCircle in fb.c only outlines). */
static void sky_fill_disc(FrameBuffer* s, int32_t cx, int32_t cy, int32_t r,
                          uint32_t color) {
    for (int32_t dy = -r; dy <= r; dy++) {
        int32_t span = r * r - dy * dy;
        if (span < 0) continue;
        int32_t dx = (int32_t)__builtin_sqrtf((float)span);
        DrawFillRect(s, (uint64_t)(cx - dx), (uint64_t)(cy + dy),
                     (uint64_t)(2 * dx + 1), 1u, color);
    }
}

/* Stamp the three caption controls (minimize / maximize-or-restore / close)
   inside a body whose top-left within the tightly packed surface is (bx0,by0)
   and whose width is bodyW. Geometry comes from SkyCtrlRect() so the painter
   and the WM hit-tests share one source of truth: Win11 right-aligned glyphs
   or macOS left-aligned traffic lights, chosen by the shell policy. */
void SkyPaintCaptionIcons(FrameBuffer* s, int32_t bx0, int32_t by0,
                          int32_t bodyW, int32_t titleH, int maximized) {
    const int32_t cy = by0 + titleH / 2;

    if (g_sky_policy.control_style == SKY_CTRL_TRAFFIC) {
        /* macOS traffic lights: close=red, minimize=yellow, maximize=green. */
        static const uint32_t kLight[3] = {
            0xFFFEBC2Eu,   /* which 0 = minimize */
            0xFF28C840u,   /* which 1 = maximize */
            0xFFFF5F57u,   /* which 2 = close    */
        };
        for (int which = 0; which < 3; which++) {
            int32_t rx = 0, rw = 0;
            SkyCtrlRect(bodyW, which, &rx, &rw);
            const int32_t cx = bx0 + rx + rw / 2;
            sky_fill_disc(s, cx, cy, 6, kLight[which]);
        }
        return;
    }

    int32_t rx = 0, rw = 0;
    const int32_t bw = (int32_t)SKYWIN_BTN_W;

    /* minimize: one horizontal rule centred in the button */
    SkyCtrlRect(bodyW, 0, &rx, &rw);
    int32_t cx = bx0 + rx + bw / 2;
    DrawLine(s, cx - 5, cy, cx + 5, cy, SkyRGBClose());

    /* maximize / restore: hollow square, or two overlapping squares */
    SkyCtrlRect(bodyW, 1, &rx, &rw);
    cx = bx0 + rx + bw / 2;
    if (maximized) {
        DrawRect(s, cx - 2, cy - 8, 7, 7, SkyRGBClose());    /* rear box  */
        DrawRect(s, cx - 5, cy - 5, 10, 10, SkyRGBClose());  /* front box */
    } else {
        DrawRect(s, cx - 5, cy - 5, 10, 10, SkyRGBClose());
    }

    /* close: a cross centred in the close button */
    SkyCtrlRect(bodyW, 2, &rx, &rw);
    cx = bx0 + rx + bw / 2;
    DrawLine(s, cx - 5, cy - 5, cx + 5, cy + 5, SkyRGBClose());
    DrawLine(s, cx + 5, cy - 5, cx - 5, cy + 5, SkyRGBClose());
}

/* Dialog caption control: only the close button (a red traffic light in
   macOS mode, the usual cross in Windows mode). */
static void sky_paint_dialog_close(FrameBuffer* s, int32_t bx0, int32_t by0,
                                   int32_t bodyW, int32_t titleH) {
    int32_t rx = 0, rw = 0;
    SkyCtrlRect(bodyW, 2, &rx, &rw);
    const int32_t cx = bx0 + rx + rw / 2;
    const int32_t cy = by0 + titleH / 2;
    if (g_sky_policy.control_style == SKY_CTRL_TRAFFIC) {
        sky_fill_disc(s, cx, cy, 6, 0xFFFF5F57u);
    } else {
        DrawLine(s, cx - 5, cy - 5, cx + 5, cy + 5, SkyRGBClose());
        DrawLine(s, cx + 5, cy - 5, cx - 5, cy + 5, SkyRGBClose());
    }
}

/* Caption text placement follows the pointer policy: Win11 keeps the title
   left-aligned after the border; macOS centres it inside the title bar. */
static void sky_paint_title(FrameBuffer* wb, int32_t bx0, int32_t by0,
                            int32_t bodyW, int32_t titleH, const char* title) {
    int32_t tx = bx0 + 14;
    if (g_sky_policy.controls_left) {
        int32_t len = 0;
        while (title && title[len]) len++;
        int32_t tw = len * 9;               /* 22px serif ≈ 9px per glyph */
        tx = bx0 + (bodyW - tw) / 2;
        if (tx < bx0 + 72) tx = bx0 + 72;   /* keep clear of traffic lights */
    }
    TTF_Font* font = console_font();
    if (font)
        TTF_DrawText(wb, font, tx, by0 + (titleH - 22) / 2,
                     title ? title : "", SkyRGBInk());
}

void sky_paint_chrome_impl(FrameBuffer *wb, int32_t surfW, int32_t surfH,
                           int32_t bodyW, int32_t bodyH, int restoreGlyph,
                           const char* title, uint32_t paperRGB,
                           int dialogOnlyClose);

/* Rasterize the modern rounded/shadowed chrome for a body of bodyW x bodyH
   placed at (M,M) inside a surface whose scanline pitch is surfW and whose
   painted height is surfH. The fixed normal surface passes the tightly-packed
   SKYWIN_SURF_* size; the WM runtime resize surface passes a fixed maximum
   pitch and only the current body height, so a resized window keeps the exact
   same look (pixels right/below the body stay alpha 0 and are skipped by the
   compositor). restoreGlyph selects the two-box "restore" caption icon.
   Title/control placement comes from the shell policy (sky_policy.h). */
void SkyPaintChromeSized(FrameBuffer *wb, int32_t surfW, int32_t surfH,
                         int32_t bodyW, int32_t bodyH, int restoreGlyph,
                         const char* title, uint32_t paperRGB) {
    sky_paint_chrome_impl(wb, surfW, surfH, bodyW, bodyH, restoreGlyph,
                          title, paperRGB, 0);
}

/* 对话框专用 Win11/Fluent chrome：独立于普通窗口的薄荷色 chrome，
   - 默认浅色 Mica：F3F3F3 标题栏 + FFFFFF 内容区 + D4D4D4 描边 + 10px 圆角；
   - 标题左对齐（Segoe 风格），右上角 46x32 关闭按钮，悬停/按下变 Win11 红底白叉；
   - 颜色/圆角/阴影全部来自 g_sky_dialog，Lua 可用 sky.set_dialog_style 换肤。
   closeHover/closePressed 决定关闭按钮的交互态；main.cpp 在 hover/按压时重绘。 */
void SkyPaintDialogChromeState(FrameBuffer *wb, int32_t surfW, int32_t surfH,
                               int32_t bodyW, int32_t bodyH, const char* title,
                               int closeHover, int closePressed) {
    if (!wb || !wb->BaseAddress) return;
    const int32_t M  = (int32_t)SKYWIN_SHADOW;
    const int32_t TH = (int32_t)SKYWIN_TITLE_H;
    const float   BW = (float)bodyW, BH = (float)bodyH;
    const float   R  = (float)SkyDlgRadius();
    const float   HW = BW * 0.5f, HH = BH * 0.5f;
    const float   RX = HW - R, RY = HH - R;
    const int32_t closeX = M + bodyW - (int32_t)SKYWIN_BTN_W;
    const int32_t closeW = (int32_t)SKYWIN_BTN_W;

    const uint32_t cTitle     = SkyDlgRGB(g_sky_dialog.title_rgb);
    const uint32_t cPanel     = SkyDlgRGB(g_sky_dialog.panel_rgb);
    const uint32_t cBorder    = SkyDlgRGB(g_sky_dialog.border_rgb);
    const uint32_t cSep       = SkyDlgRGB(g_sky_dialog.separator_rgb);
    const uint32_t cText      = SkyDlgRGB(g_sky_dialog.text_rgb);
    const uint32_t cCloseHot  = SkyDlgRGB(g_sky_dialog.close_hover_rgb);
    const uint32_t cCloseDown = SkyDlgRGB(g_sky_dialog.close_press_rgb);
    const uint32_t cCloseGlyph = SkyDlgRGB(closeHover || closePressed
                                           ? g_sky_dialog.close_hover_text_rgb
                                           : g_sky_dialog.close_text_rgb);

    const float SH_OX = 0.f, SH_OY = 6.f;
    const float SH_RANGE = (float)SKYWIN_SHADOW - 2.f;
    const float SH_MAX = SkyDlgShadowMax();

    uint32_t *out = (uint32_t*)wb->BaseAddress;
    for (int32_t y = 0; y < surfH; y++) {
        const float by = (float)(y - M);
        for (int32_t x = 0; x < surfW; x++) {
            const float bx = (float)(x - M);
            const uint32_t idx = (uint32_t)y * (uint32_t)surfW + (uint32_t)x;
            const float d = rounded_sdf(bx + 0.5f - HW, by + 0.5f - HH,
                                        RX, RY, R);
            float cov;
            if (d <= -0.5f) cov = 1.f;
            else if (d >= 0.5f) cov = 0.f;
            else cov = 0.5f - d;

            uint32_t fill;
            const bool inClose = (x >= closeX && x < closeX + closeW &&
                                  y >= M && y < M + TH);
            if (d > -1.0f) {
                fill = cBorder;
            } else if ((int32_t)by == TH - 1) {
                fill = cSep;
            } else if (by < (float)TH) {
                fill = inClose && closePressed ? cCloseDown
                     : inClose && closeHover   ? cCloseHot
                                               : cTitle;
            } else {
                fill = cPanel;
            }

            if (cov >= 1.f) {
                out[idx] = 0xFF000000u | (fill & 0x00FFFFFFu);
                continue;
            }

            const float ds = rounded_sdf(bx + 0.5f - (HW + SH_OX),
                                         by + 0.5f - (HH + SH_OY),
                                         RX, RY, R);
            float sh = 0.f;
            if (ds < SH_RANGE) {
                float t = sky_clamp01(1.f - ds / SH_RANGE);
                sh = SH_MAX * t * t;
            }
            const float aOut = cov + sh * (1.f - cov);
            if (aOut <= 0.003f) { out[idx] = 0; continue; }

            const uint32_t fr = (fill >> 16) & 0xFF;
            const uint32_t fg = (fill >> 8) & 0xFF;
            const uint32_t fb = fill & 0xFF;
            uint32_t oa = (uint32_t)(aOut * 255.f + 0.5f);
            uint32_t orr = (uint32_t)(fr * cov / aOut + 0.5f);
            uint32_t og  = (uint32_t)(fg * cov / aOut + 0.5f);
            uint32_t ob  = (uint32_t)(fb * cov / aOut + 0.5f);
            if (oa > 255) oa = 255;
            out[idx] = (oa << 24) | (orr << 16) | (og << 8) | ob;
        }
    }

    /* 标题文字：左对齐 16px 边距，垂直居中；Win11 对话框标题使用常规字重。 */
    TTF_Font* font = console_font();
    if (font && title && title[0])
        TTF_DrawText(wb, font, M + 16, M + (TH - 22) / 2, title, cText);

    /* 关闭按钮：46x32 命中矩形内画 9x9 交叉；悬停/按下时叉号变白。 */
    const int32_t cx = closeX + closeW / 2;
    const int32_t cy = M + TH / 2;
    DrawLine(wb, cx - 4, cy - 4, cx + 4, cy + 4, cCloseGlyph);
    DrawLine(wb, cx - 3, cy - 4, cx + 4, cy + 3, cCloseGlyph);
    DrawLine(wb, cx + 4, cy - 4, cx - 4, cy + 4, cCloseGlyph);
    DrawLine(wb, cx + 4, cy - 3, cx - 3, cy + 4, cCloseGlyph);
}

void SkyPaintDialogChrome(FrameBuffer *wb, int32_t surfW, int32_t surfH,
                          int32_t bodyW, int32_t bodyH,
                          const char* title, uint32_t paperRGB) {
    (void)paperRGB;
    SkyPaintDialogChromeState(wb, surfW, surfH, bodyW, bodyH, title, 0, 0);
}

/* Maximized console surface: opaque, fills its whole surface (no shadow
   margin), body top-left at (0,0). Follows the same policy for title align
   and caption controls as the normal rounded chrome. */
void SkyPaintMaximizedChrome(FrameBuffer* wb, int32_t w, int32_t h,
                             const char* title) {
    const int32_t TH = (int32_t)SKYWIN_TITLE_H;
    DrawFillRect(wb, 0, 0, (uint64_t)w, (uint64_t)TH, SkyRGBTitle());
    DrawFillRect(wb, 0, (uint64_t)TH, (uint64_t)w, (uint64_t)(h - TH),
                 SkyRGBPaper());
    DrawFillRect(wb, 0, (uint64_t)(TH - 1), (uint64_t)w, 1u,
                 SkyRGBSeparator());
    sky_paint_title(wb, 0, 0, w, TH, title);
    SkyPaintCaptionIcons(wb, 0, 0, w, TH, 1);
}

void sky_paint_chrome_impl(FrameBuffer *wb, int32_t surfW, int32_t surfH,
                           int32_t bodyW, int32_t bodyH, int restoreGlyph,
                           const char* title, uint32_t paperRGB,
                           int dialogOnlyClose) {
    const int32_t SW = surfW;
    const int32_t SH = surfH;
    const int32_t M  = (int32_t)SKYWIN_SHADOW;
    const float   BW = (float)bodyW, BH = (float)bodyH;
    const float   R  = (float)SkyWinRadius();
    const int32_t TH = (int32_t)SKYWIN_TITLE_H;
    const float   HW = BW * 0.5f, HH = BH * 0.5f;
    const float   RX = HW - R, RY = HH - R;      /* straight part half-extents */

    /* soft directional shadow (key light from the upper-left) */
    const float SH_OX    = 3.f;                     /* shadow offset right    */
    const float SH_OY    = 5.f;                     /* shadow offset down     */
    const float SH_RANGE = (float)SKYWIN_SHADOW - 2.f;
    /* 阴影强度走运行期主题 (sky.set_window_style 的 shadow_alpha)，默认仍是
       原来的 0.28；之前这里写死 0.28，Lua 里配的 shadow_alpha 实际不生效。 */
    const float SH_MAX   = SkyShadowMax();          /* nearest shadow alpha   */

    uint32_t *out = (uint32_t*)wb->BaseAddress;
    for (int32_t y = 0; y < SH; y++) {
        float by = (float)(y - M);                 /* body-space coordinate  */
        for (int32_t x = 0; x < SW; x++) {
            float bx = (float)(x - M);
            uint32_t idx = (uint32_t)y * (uint32_t)SW + (uint32_t)x;

            /* 1) body coverage from the SDF (1px anti-aliasing band).
               取样点必须是**像素中心** (bx+0.5, by+0.5)。原来在整数格点上取样,
               直边上 d 恒为 0/-1/-2…, 于是 "d > -1" 的发丝边框在直边上**一个
               像素都画不出来**, 只有圆角弧上 d 落到 (-1,-0.5] 的零星像素会命中
               —— 整圈边框退化成几十个散点 (实测整帧只有 50 个边框色像素, 而
               周长应有 ~2000), 并且边缘像素是 50% 透明, 轮廓整体发"毛"。
               改成像素中心后直边上 d 恒为 -0.5/-1.5/…, 边框恰好 1px 且连续。 */
            float d = rounded_sdf(bx + 0.5f - HW, by + 0.5f - HH, RX, RY, R);
            float cov;
            if (d <= -0.5f)     cov = 1.f;
            else if (d >= 0.5f) cov = 0.f;
            else                cov = 0.5f - d;

            /* 2) 填充色只判一次, 不透明像素和抗锯齿像素共用。旧代码两个分支
               各判各的 (抗锯齿分支根本没有边框项), 边缘像素与内侧像素颜色
               不一致, 轮廓上因此有杂色。 */
            uint32_t fill;
            if (d > -1.0f)                 fill = SkyRGBBorder();   /* hairline */
            else if ((int32_t)by == TH-1)  fill = SkyRGBSeparator();     /* separator*/
            else if (by < (float)TH)       fill = sky_title_fill((int32_t)by, TH);
            else                           fill = paperRGB;       /* client paper */

            /* Common case — strictly inside: opaque body, skip the shadow's
               second sqrt entirely. */
            if (cov >= 1.f) {
                out[idx] = 0xFF000000u | (fill & 0x00FFFFFFu);
                continue;
            }

            /* 3) soft shadow: distance to the body box shifted down-right */
            float ds = rounded_sdf(bx + 0.5f - (HW + SH_OX),
                                   by + 0.5f - (HH + SH_OY), RX, RY, R);
            float sh = 0.f;
            if (ds < SH_RANGE) {
                float t = sky_clamp01(1.f - ds / SH_RANGE);
                sh = SH_MAX * t * t;             /* quadratic, soft tail     */
            }

            /* 4) composite body over the black shadow over transparent */
            float aOut = cov + sh * (1.f - cov);
            if (aOut <= 0.003f) { out[idx] = 0; continue; }

            uint32_t fr = (fill >> 16) & 0xFF, fg = (fill >> 8) & 0xFF, fb = fill & 0xFF;
            /* shadow is pure black, so out_rgb = fill*cov / aOut */
            uint32_t oa = (uint32_t)(aOut * 255.f + 0.5f);
            uint32_t orr = (uint32_t)(fr * cov / aOut + 0.5f);
            uint32_t og  = (uint32_t)(fg * cov / aOut + 0.5f);
            uint32_t ob  = (uint32_t)(fb * cov / aOut + 0.5f);
            if (oa > 255) oa = 255;
            out[idx] = (oa << 24) | (orr << 16) | (og << 8) | ob;
        }
    }

    /* 4) caption glyph, placed according to the shell policy */
    sky_paint_title(wb, M, M, bodyW, TH, title);

    /* 5) caption controls: Win11 min/max/close glyphs, macOS traffic lights,
       or the dialog's single close control. */
    if (dialogOnlyClose)
        sky_paint_dialog_close(wb, M, M, bodyW, TH);
    else
        SkyPaintCaptionIcons(wb, M, M, bodyW, TH, restoreGlyph);
}

/* Spawn a windowed userspace app and hand it an ARGB surface (chrome painted
   by the WM before launch) plus the fixed protocol page. Generic over the elf
   path, title and body size; TLoad and the notepad launch both use this. */
/* 用已由 sys_load 加载好的 pid 完成窗口建立 (映射共享页 / 涂装饰 / 启动 /
   握手)。拆出来给异步预加载路径复用 (见 wm_client.cpp 的 WmSpawnLoaderThread):
   sys_load 在 TCG 下单次可达 1~2.4s 且会卡住调用线程所在 CPU 的定时器 tick,
   必须放在独立线程/CPU 上跑, 主循环只做剩下的毫秒级工作。 */
uint64_t SpawnWindowedAppFromPid(FrameBuffer *Fb, const char* elf, const char* title,
                          uint32_t bodyW, uint32_t bodyH,
                          SkyWinPlacement *place, uint32_t paperRGB, uint64_t pid) {
    if (!Fb || !Fb->BaseAddress) return 0;
    if ((int64_t)pid <= 0) {
        spawn_diag("[wm] spawn: sys_load(%s) rc=%lld\n",
                   elf, (long long)(int64_t)pid);
        return 0;
    }

    uint64_t self      = sys_getpid();
    uint32_t surfW     = bodyW + 2u * SKYWIN_SHADOW;
    uint32_t surfH     = bodyH + 2u * SKYWIN_SHADOW;
    uint64_t winBytes  = align_up((uint64_t)surfW * surfH * sizeof(uint32_t),
                                  PAGE_SIZE);

    /* share 1: client owns the fresh window surface, desktop aliases it. */
    uint64_t r1 = sys_pmmapSHARE(self, 0, winBytes, SHARE_FLAGS,
                                 (uint64_t)pid, 0);
    uint64_t client_whole = 0, desk_whole = 0;
    read_sideband(&client_whole, &desk_whole);
    if ((int64_t)r1 < 0 || client_whole == 0 || desk_whole == 0) {
        spawn_diag("[wm] spawn: surface share failed (%s) r1=%lld cva=0x%llx dva=0x%llx\n",
                   elf, (long long)(int64_t)r1,
                   (unsigned long long)client_whole,
                   (unsigned long long)desk_whole);
        /* 失败回滚 —— 击杀已加载的客户端进程 */
        sys_kill(pid, 9);
        return 0;
    }

    /* 协议页: 两条路径, 先试 A, 不行再退回 B。
       ------------------------------------------------------------------
       协议页是 WM 与客户端之间的**用户态 ABI** (固定 VA 见 winstyle.h)。
       它以前靠内核加载器兜底映射, 现在内核不认识它了(内核无关性: 换一套
       窗口系统, ELF 加载器一行都不用改), 代价改由这里付。

       路径 A —— 给"固定 VA 是空洞"的客户端补一页:
         PIE(ET_DYN) 客户端被内核对搬到高地址 (bias >= 0x10000000), 那个
         固定 VA 就是空洞; 而路径 B 里**客户端是 src**, 共享的是它"已经
         存在"的一页, 空洞会让调用直接失败、客户端被击杀。
         反方向复用同一条原语即可:
             src = WM      (src_addr=0 -> 内核 EAlloc 一页并登记 VMA)
             dst = 客户端  (固定协议页 VA)
         pmmapSHARE 对"调用方指定 dst 区间"的全部要求是**无 VMA 重叠 +
         PTE 未映射**, 空洞正好满足。
         成功后 WM 已经拿到可写别名 (pre_src), 这就是协议页本尊, 不必再走
         路径 B —— 少一次映射, 也不留多余别名。

       路径 B —— 原路径: 静态客户端 (.prepad 已占住那一页) 直接用。
         对它们路径 A 必然失败 (PTE 已映射), 这是常态而非错误。
         内核在失败路径上会把 EAlloc 的页 VMM::Free 掉, 所以 A 失败不泄漏。 */
    uint64_t proto_src = 0, proto = 0;
    bool proto_ok = false;
    {
        const uint64_t rPre = sys_pmmapSHARE((uint64_t)pid,
                                             SKYWIN_PROTO_PAGE_VA,
                                             PAGE_SIZE, SHARE_FLAGS, self, 0);
        uint64_t pre_src = 0, pre_dst = 0;
        read_sideband(&pre_src, &pre_dst);
        if ((int64_t)rPre >= 0 && pre_src != 0 && pre_dst != 0) {
            proto     = pre_src;      /* WM 侧可写别名 */
            proto_src = pre_dst;      /* 客户端侧固定 VA */
            proto_ok  = true;
        }
    }
    if (!proto_ok) {
        const uint64_t r2 = sys_pmmapSHARE(self, 0, PAGE_SIZE, SHARE_FLAGS,
                                           (uint64_t)pid, SKYWIN_PROTO_PAGE_VA);
        read_sideband(&proto_src, &proto);
        if ((int64_t)r2 >= 0 && proto != 0) proto_ok = true;
    }
    if (!proto_ok) {
        spawn_diag("[wm] spawn: proto share failed (%s) proto=0x%llx\n",
                   elf, (unsigned long long)proto);
        /* 失败回滚 —— share 1 桌面别名归还 + 进程击杀兜底 */
        sys_munmap(desk_whole, winBytes);
        sys_kill(pid, 9);
        return 0;
    }
    (void)proto_src;

    /* Inner content-area origin inside the ARGB surface.
       左右各内缩 SKYWIN_CONTENT_INSET: body 最外 1px 是 chrome 的发丝边框,
       内容区若等于 body 宽度, 客户端一填底色就把左右两条边框盖掉。 */
    const uint32_t contentX = SKYWIN_SHADOW + SKYWIN_CONTENT_INSET;
    const uint32_t contentY = SKYWIN_SHADOW + SKYWIN_TITLE_H;
    const uint32_t contentW = bodyW - 2u * SKYWIN_CONTENT_INSET;
    const uint32_t contentH = bodyH - SKYWIN_TITLE_H - SkyWinRadius();
    uint64_t content_off =
        ((uint64_t)contentY * surfW + contentX) * sizeof(uint32_t);

    memset((void*)proto, 0, PAGE_SIZE);
    volatile uint64_t *q = (volatile uint64_t*)proto;
    q[SKYWIN_PROTO_CONTENT_VA]  = client_whole + content_off;
    q[SKYWIN_PROTO_CONTENT_SZ]  = (uint64_t)surfW * contentH * sizeof(uint32_t);
    q[SKYWIN_PROTO_CONTENT_W]   = contentW;
    q[SKYWIN_PROTO_CONTENT_H]   = contentH;
    q[SKYWIN_PROTO_PITCH]       = surfW;
    q[SKYWIN_PROTO_WHOLE_VA]    = client_whole;
    q[SKYWIN_PROTO_WIN_W]       = surfW;
    q[SKYWIN_PROTO_WIN_H]       = surfH;

    /* The WM paints the decoration on its alias BEFORE the client launches. */
    FrameBuffer wb;
    wb.BaseAddress       = (void*)desk_whole;
    wb.BufferSize        = (uint64_t)surfW * surfH * sizeof(uint32_t);
    wb.Width             = surfW;
    wb.Height            = surfH;
    wb.PixelsPerScanLine = surfW;
    SkyPaintChromeSized(&wb, (int32_t)surfW, (int32_t)surfH,
                        (int32_t)bodyW, (int32_t)bodyH, 0, title, paperRGB);

    int64_t launchRc = (int64_t)sys_launch(pid);
    if (launchRc < 0) {
        spawn_diag("[wm] spawn: sys_launch(%s) rc=%lld\n",
                   elf, (long long)launchRc);
        /* 启动失败回滚 —— 归还 share 1 桌面别名 + 击杀进程 */
        sys_munmap(desk_whole, winBytes);
        sys_kill(pid, 9);
        return 0;
    }

    /* Bounded readiness handshake (replaces the old fixed blind yield count).
       Wait for CLIENT_READY; console clients additionally wait until OUT_SEQ
       has gone quiet, i.e. the initial printf burst is fully rendered. The
       hard iteration cap guarantees a client that never signals cannot hang
       the desktop during boot.

       2026-11 修复 (偶发启动卡死): 原来只靠 2000 次 yield 的硬上限兜底。若
       客户端进程在加载后立刻死掉 (ELF/so 读取失败、字体缺失……), 桌面仍要
       陪它空转满 2000 次, 而启动阶段还会自动 spawn Notepad/Settings, 于是
       "一个客户端失败"被放大成"整个桌面像卡死"。现在每隔 64 次就探一次
       进程存活, 死了立即放弃等待; 窗口本身保留 (纸面已由 WM 预涂), 其余
       窗口不受影响。 */
    bool died = false;
    {
        uint64_t last_seq = 0;
        uint32_t quiet = 0, hold = 0;
        bool mounted = false;
        /* P4 非阻塞优先: 客户端启动 (ELF/.so/TTF 在 TCG 下常以秒计) 期间,
           旧实现最多做 2000 次 yield 等 CLIENT_READY, 整个桌面主循环停摆,
           同核的光标线程也被一起拖死 (实测光标迟滞峰值 3.19s = 一次 spawn)。
           现在最多等 96 次让出 (不足 1ms): 还没就绪也先把已预涂装饰的窗口
           挂上, 客户端就绪后的输出由主循环 OUT_SEQ 轮询异步上屏。 */
        for (uint32_t i = 0; i < 96u; i++) {
            if ((i & 7u) == 7u && (int64_t)sys_kill(pid, 0) < 0) {
                died = true;
                spawn_diag("[wm] spawn: %s exited before CLIENT_READY (pid=%llu)\n",
                           elf, (unsigned long long)pid);
                break;
            }
            uint64_t ready = q[SKYWIN_PROTO_CLIENT_READY];
            uint64_t seq   = q[SKYWIN_PROTO_OUT_SEQ];
            if (ready != SKYWIN_READY_MAGIC) {
                quiet = 0; hold = 0; last_seq = seq;
            } else if (seq != 0) {
                /* Console client: require the output counter to settle. */
                hold = 0;
                if (seq == last_seq) {
                    if (++quiet >= SKYWIN_STARTUP_QUIET) { mounted = true; break; }
                } else {
                    quiet = 0;
                    last_seq = seq;
                }
            } else {
                /* Non-console client: READY is sufficient; tiny settle. */
                if (++hold >= SKYWIN_READY_SETTLE) { mounted = true; break; }
            }
            sys_yield();
        }
        if (!mounted && died)
            spawn_diag("[wm] spawn: %s not mounted (exited during startup)\n", elf);
        (void)SKYWIN_STARTUP_WAIT_MAX; (void)SKYWIN_STARTUP_QUIET;
        (void)SKYWIN_READY_SETTLE;
    }

    /* 启动握手期内客户端已退出 = 明确失败: 回滚共享页/杀进程, 回 0。
       调用方 (>0 才算成功) 据此重试或上报, 绝不能把死客户端挂成伪成功窗口。 */
    if (died) {
        sys_munmap(desk_whole, winBytes);
        sys_kill(pid, 9);
        spawn_diag("[wm] spawn: %s aborted, died before ready (pid=%llu)\n",
                   elf, (unsigned long long)pid);
        return 0;
    }

    if (place) {
        place->desk_surf  = desk_whole;
        place->client_pid = pid;
        place->w = surfW;
        place->h = surfH;
        place->x = (Fb->Width  > surfW) ? (uint32_t)((Fb->Width  - surfW) / 2u) : 0u;
        place->y = (Fb->Height > surfH) ? (uint32_t)((Fb->Height - surfH) / 2u) : 0u;
        place->proto = proto;   /* WM 据此监视 OUT_SEQ 标记窗口 dirty */
    }
    return desk_whole;
}

/* 同步入口: 先 sys_load 再走 FromPid (启动期窗口仍用这条; 运行期改为异步预加载) */
uint64_t SpawnWindowedApp(FrameBuffer *Fb, const char* elf, const char* title,
                          uint32_t bodyW, uint32_t bodyH,
                          SkyWinPlacement *place, uint32_t paperRGB) {
    if (!Fb || !Fb->BaseAddress) return 0;
    uint64_t pid = sys_load((uint64_t)elf, 0, 0);
    return SpawnWindowedAppFromPid(Fb, elf, title, bodyW, bodyH, place, paperRGB, pid);
}

uint64_t TLoad(FrameBuffer *Fb, SkyWinPlacement *place) {
    return SpawnWindowedApp(Fb, "/mp/hw2.elf", "Skyline Console",
                            SKYWIN_W, SKYWIN_H, place, SkyRGBPaper());
}


/* 启动通用外部工具窗口：桌面只通过 SSFL 的通用外部工具入口（槽 402，
 * tool_id=0）发起请求，具体加载方式、参数与环境由兼容模块内部决定。
 * 工具不参与 Skyline 窗口协议，窗口内容面由桌面提供普通内存，只显示
 * chrome 与纸面；输出走串口，WM 仍用 sys_kill 探活回收窗口。 */
uint64_t SpawnExternalTool(FrameBuffer *Fb, const char* title,
                           uint32_t bodyW, uint32_t bodyH,
                           SkyWinPlacement *place, uint32_t paperRGB) {
    if (!Fb || !Fb->BaseAddress) return 0;
    uint64_t pid = syscall(402u, 0u, 0u, 0u, 0u, 0u, 0u);
    if ((int64_t)pid < 0) {
        spawn_diag("[wm] spawn-external: slot402 rc=%lld\n",
                   (long long)(int64_t)pid);
        return 0;
    }
    uint32_t surfW = bodyW + 2u * SKYWIN_SHADOW;
    uint32_t surfH = bodyH + 2u * SKYWIN_SHADOW;
    uint64_t winBytes = (uint64_t)surfW * surfH * sizeof(uint32_t);
    uint32_t *surf = (uint32_t*)malloc((size_t)winBytes);
    if (!surf) {
        sys_kill(pid, 9);
        return 0;
    }
    memset(surf, 0, (size_t)winBytes);
    FrameBuffer wb;
    wb.BaseAddress       = (void*)surf;
    wb.BufferSize        = winBytes;
    wb.Width             = surfW;
    wb.Height            = surfH;
    wb.PixelsPerScanLine = surfW;
    SkyPaintChromeSized(&wb, (int32_t)surfW, (int32_t)surfH,
                        (int32_t)bodyW, (int32_t)bodyH, 0, title, paperRGB);
    if (place) {
        place->desk_surf  = (uint64_t)(uintptr_t)surf;
        place->client_pid = pid;
        place->w = surfW;
        place->h = surfH;
        place->x = (Fb->Width  > surfW) ? (uint32_t)((Fb->Width  - surfW) / 2u) : 0u;
        place->y = (Fb->Height > surfH) ? (uint32_t)((Fb->Height - surfH) / 2u) : 0u;
        place->proto = 0;
    }
    return (uint64_t)(uintptr_t)surf;
}
