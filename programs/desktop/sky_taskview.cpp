//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
/* ============================================================================
 * sky_taskview.cpp — 见 sky_taskview.h：纯布局 / 采样 / 截断辅助实现。
 * 本文件不 include 任何 WM 状态头，不触碰窗口链表 / 合成器注册表。
 * ========================================================================== */
#include "sky_taskview.h"

#include <string.h>

/* 卡片标题条高度（缩略图下方）。 */
#define TV_TITLE_H    26
/* 卡片内边距。 */
#define TV_PAD         8
/* 网格间距。 */
#define TV_GAP        16
/* 屏幕左右边距。 */
#define TV_MARGIN     24
/* 顶部留给标题 / 提示行的高度。 */
#define TV_TOP         72
/* 底部留白。 */
#define TV_BOTTOM      24
/* 卡片缩略图最小宽 / 单行列数上限。 */
#define TV_MIN_W     120
#define TV_MAX_COLS    6

int tv_layout_cards(int n, int32_t scrW, int32_t scrH, int32_t barH,
                    TvCard* out, int cap) {
    (void)barH;   /* 任务视图整屏覆盖，工作区内缩由 main 的按钮/布局另算 */
    if (!out || cap <= 0 || n <= 0) return 0;
    if (scrW <= 2 * TV_MARGIN || scrH <= TV_TOP + TV_BOTTOM) return 0;

    const int32_t availW = scrW - 2 * TV_MARGIN;
    const int32_t availH = scrH - TV_TOP - TV_BOTTOM;

    int cols = (availW + TV_GAP) / (TV_MIN_W + TV_GAP);
    if (cols < 1) cols = 1;
    if (cols > TV_MAX_COLS) cols = TV_MAX_COLS;
    if (cols > n) cols = n;
    const int rows = (n + cols - 1) / cols;

    int32_t cardW  = (availW - TV_GAP * (cols - 1)) / cols;
    int32_t thumbH = cardW * 10 / 16;           /* 16:10 */
    int32_t cardH  = thumbH + TV_TITLE_H;

    /* 纵向放不下：等比收缩卡片宽 / 高（标题条高度不变）。 */
    const int32_t gridH = rows * cardH + TV_GAP * (rows - 1);
    if (gridH > availH) {
        const int32_t wantH = rows * thumbH + TV_GAP * (rows - 1);
        if (wantH > 0) {
            const int32_t scaled = availH - rows * TV_TITLE_H;
            if (scaled > 0) {
                thumbH = (int32_t)((int64_t)thumbH * scaled / wantH);
                if (thumbH < 40) thumbH = 40;
                cardW  = thumbH * 16 / 10;
                cardH  = thumbH + TV_TITLE_H;
            }
        }
    }

    const int32_t gridW = cols * cardW + TV_GAP * (cols - 1);
    const int32_t gridH2 = rows * cardH + TV_GAP * (rows - 1);
    int32_t gridX = TV_MARGIN + (availW - gridW) / 2;
    int32_t gridY = TV_TOP + (availH - gridH2) / 2;
    if (gridX < TV_MARGIN) gridX = TV_MARGIN;
    if (gridY < TV_TOP)    gridY = TV_TOP;

    int placed = 0;
    for (int i = 0; i < n && placed < cap; i++) {
        const int col = i % cols;
        const int row = i / cols;
        TvCard* c = &out[placed++];
        c->x = gridX + col * (cardW + TV_GAP);
        c->y = gridY + row * (cardH + TV_GAP);
        c->w = cardW;
        c->h = cardH;
        c->tx = c->x + TV_PAD;
        c->ty = c->y + TV_PAD;
        c->tw = cardW - 2 * TV_PAD;
        c->th = thumbH;
        c->cx = c->x + cardW - TV_PAD - 22;
        c->cy = c->y + TV_PAD;
        c->cw = 22;
        c->ch = 22;
    }
    return placed;
}

void tv_sample_region(uint32_t* dst, int32_t dstPitch,
                      int32_t dx, int32_t dy, int32_t dW, int32_t dH,
                      const uint32_t* src, int32_t srcPitch,
                      int32_t sX, int32_t sY, int32_t sW, int32_t sH) {
    if (!dst || !src || dstPitch <= 0 || srcPitch <= 0) return;
    if (dW <= 0 || dH <= 0 || sW <= 0 || sH <= 0) return;
    if (dx < 0 || dy < 0) return;

    for (int32_t j = 0; j < dH; j++) {
        int32_t sy = sY + (int32_t)((uint32_t)j * (uint32_t)sH / (uint32_t)dH);
        if (sy >= sY + sH) sy = sY + sH - 1;
        if (sy < sY)       sy = sY;
        uint32_t* drow = dst + (uint64_t)(dy + j) * (uint32_t)dstPitch + dx;
        const uint32_t* srow = src + (uint64_t)sy * (uint32_t)srcPitch;
        for (int32_t i = 0; i < dW; i++) {
            int32_t sx = sX + (int32_t)((uint32_t)i * (uint32_t)sW / (uint32_t)dW);
            if (sx >= sX + sW) sx = sX + sW - 1;
            if (sx < sX)       sx = sX;
            drow[i] = 0xFF000000u | (srow[sx] & 0x00FFFFFFu);
        }
    }
}

void tv_elide(const char* src, int32_t maxChars, char* out, size_t outsz) {
    if (!out || outsz < 5) return;
    out[0] = '\0';
    if (!src) return;
    if (maxChars < 1) maxChars = 1;
    int32_t n = 0;
    while (src[n] && n < maxChars && n < (int32_t)outsz - 1) {
        out[n] = src[n];
        ++n;
    }
    out[n] = '\0';
    if (src[n]) {                       /* 还有剩余 -> 省略号 */
        if (n > (int32_t)outsz - 5) n = (int32_t)outsz - 5;
        if (n < 0) n = 0;
        out[n] = '.'; out[n + 1] = '.'; out[n + 2] = '.'; out[n + 3] = '\0';
    }
}
