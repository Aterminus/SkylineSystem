/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only */
#include "boot.h"

extern const uint8_t boot_font_8x16[95 * 16];

struct fb_info g_fb;
int g_console_ready = 0;

static int c_cols, c_rows, c_scale, c_col, c_row;
static uint32_t c_fg = 0xE8EEF7, c_bg = 0x10141F;

static uint32_t pack_color(uint32_t rgb) {
    uint32_t r = (rgb >> 16) & 0xFF;
    uint32_t g = (rgb >> 8) & 0xFF;
    uint32_t b = rgb & 0xFF;
    uint32_t v = 0;
    if (g_fb.r_size) {
        uint32_t x = g_fb.r_size >= 8 ? r >> (g_fb.r_size - 8) : r >> (8 - g_fb.r_size);
        v |= (x << g_fb.r_shift);
    }
    if (g_fb.g_size) {
        uint32_t x = g_fb.g_size >= 8 ? g >> (g_fb.g_size - 8) : g >> (8 - g_fb.g_size);
        v |= (x << g_fb.g_shift);
    }
    if (g_fb.b_size) {
        uint32_t x = g_fb.b_size >= 8 ? b >> (g_fb.b_size - 8) : b >> (8 - g_fb.b_size);
        v |= (x << g_fb.b_shift);
    }
    return v;
}

static inline volatile uint32_t *fb_pixel(int x, int y) {
    uint8_t *base = (uint8_t *)(uintptr_t)g_fb.phys;
    return (volatile uint32_t *)(base + (uint64_t)y * g_fb.pitch + (uint64_t)x * 4);
}

static void fill_rect(int x, int y, int w, int h, uint32_t rgb) {
    uint32_t color = pack_color(rgb);
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (int)g_fb.width) w = (int)g_fb.width - x;
    if (y + h > (int)g_fb.height) h = (int)g_fb.height - y;
    for (int yy = 0; yy < h; yy++) {
        uint8_t *p = (uint8_t *)(uintptr_t)g_fb.phys + (uint64_t)(y + yy) * g_fb.pitch + (uint64_t)x * 4;
        volatile uint32_t *px = (volatile uint32_t *)p;
        for (int xx = 0; xx < w; xx++) px[xx] = color;
    }
}

static void draw_glyph(int col, int row, char ch, uint32_t fg, uint32_t bg) {
    if (ch < 0x20 || ch > 0x7E) ch = '?';
    const uint8_t *glyph = &boot_font_8x16[(ch - 0x20) * 16];
    int gx = col * 8 * c_scale;
    int gy = row * 16 * c_scale;
    for (int y = 0; y < 16; y++) {
        uint8_t bits = glyph[y];
        for (int x = 0; x < 8; x++) {
            uint32_t color = (bits & (0x80 >> x)) ? fg : bg;
            if (c_scale == 1) {
                *fb_pixel(gx + x, gy + y) = color;
            } else {
                for (int sy = 0; sy < c_scale; sy++) {
                    volatile uint32_t *p = fb_pixel(gx + x * c_scale, gy + y * c_scale + sy);
                    for (int sx = 0; sx < c_scale; sx++) p[sx] = color;
                }
            }
        }
    }
}

void console_init(void) {
    if (!g_fb.phys || g_fb.bpp != 32 || g_fb.width < 320 || g_fb.height < 200) {
        g_console_ready = 0;
        return;
    }
    c_scale = (g_fb.width >= 1024 && g_fb.height >= 600) ? 2 : 1;
    c_cols = (int)(g_fb.width / (8 * c_scale));
    c_rows = (int)(g_fb.height / (16 * c_scale));
    c_col = c_row = 0;
    g_console_ready = 1;
    console_clear();
}

void console_set_attr(uint32_t fg, uint32_t bg) {
    c_fg = fg;
    c_bg = bg;
}

void console_clear(void) {
    if (!g_console_ready) return;
    fill_rect(0, 0, (int)g_fb.width, (int)g_fb.height, c_bg);
    c_col = c_row = 0;
}

static void scroll_up(void) {
    int line_h = 16 * c_scale;
    uint64_t copy_h = g_fb.pitch * (g_fb.height - (uint64_t)line_h);
    uint8_t *base = (uint8_t *)(uintptr_t)g_fb.phys;
    memmove(base, base + (uint64_t)line_h * g_fb.pitch, (size_t)copy_h);
    fill_rect(0, (int)g_fb.height - line_h, (int)g_fb.width, line_h, c_bg);
    c_row = c_rows - 1;
}

void console_putc(char ch) {
    if (!g_console_ready) return;
    if (ch == '\n') {
        c_col = 0;
        c_row++;
    } else if (ch == '\r') {
        c_col = 0;
    } else if (ch == '\t') {
        c_col = (c_col + 4) & ~3;
    } else if (ch == '\b') {
        if (c_col > 0) c_col--;
        draw_glyph(c_col, c_row, ' ', pack_color(c_fg), pack_color(c_bg));
    } else {
        draw_glyph(c_col, c_row, ch, pack_color(c_fg), pack_color(c_bg));
        c_col++;
        if (c_col >= c_cols) {
            c_col = 0;
            c_row++;
        }
    }
    if (c_row >= c_rows) scroll_up();
}

void console_puts(const char *s) {
    while (*s) console_putc(*s++);
}
