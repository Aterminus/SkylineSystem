//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
//
// notepad: SkylineSystem's first interactive GUI app. It reads the keyboard
// event ring (mmap shared page, fed by the PS/2 and USB HID drivers through
// the kernel input core), edits a simple line-based text buffer, and draws
// text + caret into the WM-provided content surface.
//
// File management (added with the Open/Close dialogs):
//   Ctrl+O  Open dialog  - file list from /mp/files.index (fallback built in)
//   Ctrl+W  Close dialog - Save and Close / Discard and Close / Cancel
//   Ctrl+S  Save the buffer to the current path (default /mp/notes.txt)
// A dialog is modal: it is a real top-level window owned by the desktop WM
// (independent title bar, shadow, close button, keyboard/mouse modality),
// requested through the protocol page (SKYWIN_CMD_DIALOG_OPEN) and awaited
// synchronously here. This file only builds the request and acts on the
// returned item index; no modal overlay is painted into the editor canvas.
// Up/Down/Enter/Esc are handled by the WM while the dialog has input focus.
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>            // INT32_MAX (脏行带哨兵)
#include <syscall.h>
#include <base/arch/x86_64/syscalln.h>
#include <graphic/fb.h>
#include <graphic/winstyle.h>
#include <graphic/kbdshare.h>
#include <base/font/ttf/ttf.h>
#include <base/prof.h>          // sky_rdtsc / SkyLat (输入延迟量化)

#define NOTE_MAX_LINES  256
#define NOTE_MAX_COLS   200
#define NOTE_MAX_PATH   192
#define NOTE_MAX_INDEX  16
#define NOTE_DEFAULT_PATH "/mp/notes.txt"
#define NOTE_INDEX_PATH   "/mp/files.index"
#define NOTE_STATUS_MS  2500u

/* A/B 量化开关 (P0-2): 1 = 优化前的行为 (每次变更整页重绘), 0 = 按行带局部
   重绘。同一份源码编出两个版本、跑同一个探针 (res/scripts/test/
   tools/bin/input_latency_probe), 才能给出可信的 before/after 数据。 */
#ifndef SKY_FULL_REDRAW
#define SKY_FULL_REDRAW 0
#endif

/* ------------------------------------------------------------------ */
/* editor state                                                        */
/* ------------------------------------------------------------------ */
static char g_lines[NOTE_MAX_LINES][NOTE_MAX_COLS];
static int  g_nLines = 1;
static int  g_curLine = 0;
static int  g_curCol  = 0;

/* current file path ("" = not associated yet -> default path on save) */
static char g_path[NOTE_MAX_PATH];

/* transient status line (Saved/Opened/errors) */
static char     g_status[NOTE_MAX_PATH + 64];
static bool     g_statusErr = false;
static uint64_t g_statusUntilMs = 0;

/* ------------------------------------------------------------------ */
/* dialog state                                                        */
/* ------------------------------------------------------------------ */
enum NoteDialog {
    DLG_NONE = 0,
    DLG_OPEN,
    DLG_CLOSE,
};

struct NoteIndexEntry {
    char label[56];
    char path[NOTE_MAX_PATH];
};

static NoteIndexEntry g_index[NOTE_MAX_INDEX];
static int  g_nIndex = 0;
static char g_dlgErr[128];
/* note_dlg_run() 返回后置 1：主循环借此把本地键盘游标同步到 WM 已推进过的
   reader 位置（对话框模态期间的按键全部丢弃，不能补读成编辑输入）。 */
static int  g_dlgSync = 0;
static bool g_needFullRedraw = false;

/* 垂直滚动状态（由 main 在拿到内容区高度/字体行高后初始化）。 */
static int  g_scrollRow = 0;     /* 顶部可见的第一行（文档行号） */
static int  g_viewRows = 1;      /* 一屏可完整显示的行数 */
static int  g_textBottom = 0;    /* 文本区底边像素（不含底部状态条） */
static int  g_lineH = 22;        /* 当前字体行高 */

static const char* const kCloseItems[3] = {
    "Save and Close",
    "Discard and Close",
    "Cancel",
};

/* 字体句柄 (main 里创建): 让 note_* 辅助函数也能打 TTF 缓存统计。 */
static TTF_Font* g_font = nullptr;
/* 延迟诊断的窗口级计数 (每 32 个按键批次清零一次) */
static uint32_t g_qMax = 0;      /* 本窗口内见过的最大"环里积压事件数" */
static uint32_t g_e2eSkip = 0;   /* 端到端样本里被丢弃的跨核异常值 */
/* 三个直方图放到文件作用域: note_quick_save() 也要能把窗口清零 (探针用
   Ctrl+S 把"铺文档"阶段的冷启动样本丢掉, 再测稳态输入)。 */
static SkyLat g_lat;             /* 取出 -> 画完 (同线程 TSC) */
static SkyLat g_latRender;       /* 纯绘制 */
static SkyLat g_latE2E;          /* 内核入环 -> 画完 */

static void note_log(const char* fmt, ...);   /* 定义在后面, 这里先声明 */

/* 文档字符数 (含 '\n'): 门禁用它证明"注入 N 个字符, 收到的就是 N 个",
   即没有丢字/乱序。 */
static uint64_t note_total_chars(void) {
    uint64_t n = 0;
    for (int i = 0; i < g_nLines; i++) n += (uint64_t)strlen(g_lines[i]);
    if (g_nLines > 1) n += (uint64_t)(g_nLines - 1);   /* 行间换行符 */
    return n;
}

/* TTF 缓存命中率 + lazy glyf 的读盘统计 (证明"热路径不再碰字形文件")。 */
static void note_log_ttf(const char* tag) {
    if (!g_font) return;
    TTF_CacheStats cs;
    TTF_GetCacheStats(g_font, &cs);
    TTF_AtlasStats as;
    TTF_GetAtlasStats(g_font, &as);
    unsigned long cap = 0, resident = 0, fetches = 0, bytes = 0;
    TTF_GetGlyfStats(g_font, &cap, &resident, &fetches, &bytes);
    unsigned long tot = cs.hit_count + cs.miss_count;
    unsigned long pct = tot ? (cs.hit_count * 100u) / tot : 0u;
    note_log("[notepad] ttf %s: hit=%lu miss=%lu hit%%=%lu atlas glyphs=%d/%d "
             "evict=%lu | glyf win=%luKB res=%lu fetch=%lu bytes=%lu\n",
             tag, cs.hit_count, cs.miss_count, pct,
             (int)as.glyph_count, (int)as.glyph_max, as.evict_count,
             cap / 1024u, resident, fetches, bytes);
}

/* ---- tiny line-buffer editor ------------------------------------------- */
static void ed_insert(char c) {
    int len = (int)strlen(g_lines[g_curLine]);
    if (len >= NOTE_MAX_COLS - 1) return;
    for (int i = len; i >= g_curCol; i--) g_lines[g_curLine][i + 1] = g_lines[g_curLine][i];
    g_lines[g_curLine][g_curCol] = c;
    g_curCol++;
}

static void ed_enter() {
    if (g_nLines >= NOTE_MAX_LINES - 1) return;
    for (int i = g_nLines; i > g_curLine; i--)
        strcpy(g_lines[i + 1], g_lines[i]);
    strcpy(g_lines[g_curLine + 1], &g_lines[g_curLine][g_curCol]);
    g_lines[g_curLine][g_curCol] = '\0';
    g_nLines++;
    g_curLine++;
    g_curCol = 0;
}

static void ed_backspace() {
    if (g_curCol > 0) {
        int len = (int)strlen(g_lines[g_curLine]);
        for (int i = g_curCol - 1; i < len; i++)
            g_lines[g_curLine][i] = g_lines[g_curLine][i + 1];
        g_curCol--;
    } else if (g_curLine > 0) {
        int prevLen = (int)strlen(g_lines[g_curLine - 1]);
        int curLen  = (int)strlen(g_lines[g_curLine]);
        if (prevLen + curLen >= NOTE_MAX_COLS) return;
        strcpy(&g_lines[g_curLine - 1][prevLen], g_lines[g_curLine]);
        for (int i = g_curLine; i < g_nLines - 1; i++)
            strcpy(g_lines[i], g_lines[i + 1]);
        g_lines[g_nLines - 1][0] = '\0';
        g_nLines--;
        g_curLine--;
        g_curCol = prevLen;
    }
}

static void ed_delete() {
    int len = (int)strlen(g_lines[g_curLine]);
    if (g_curCol < len) {
        for (int i = g_curCol; i < len; i++)
            g_lines[g_curLine][i] = g_lines[g_curLine][i + 1];
    } else if (g_curLine < g_nLines - 1) {
        int nxtLen = (int)strlen(g_lines[g_curLine + 1]);
        if (len + nxtLen < NOTE_MAX_COLS) {
            strcpy(&g_lines[g_curLine][len], g_lines[g_curLine + 1]);
            for (int i = g_curLine + 1; i < g_nLines - 1; i++)
                strcpy(g_lines[i], g_lines[i + 1]);
            g_lines[g_nLines - 1][0] = '\0';
            g_nLines--;
        }
    }
}

static void ed_left() {
    if (g_curCol > 0) g_curCol--;
    else if (g_curLine > 0) {
        g_curLine--;
        g_curCol = (int)strlen(g_lines[g_curLine]);
    }
}
static void ed_right() {
    int len = (int)strlen(g_lines[g_curLine]);
    if (g_curCol < len) g_curCol++;
    else if (g_curLine < g_nLines - 1) { g_curLine++; g_curCol = 0; }
}
static void ed_up() {
    if (g_curLine > 0) {
        g_curLine--;
        int len = (int)strlen(g_lines[g_curLine]);
        if (g_curCol > len) g_curCol = len;
    }
}
static void ed_down() {
    if (g_curLine < g_nLines - 1) {
        g_curLine++;
        int len = (int)strlen(g_lines[g_curLine]);
        if (g_curCol > len) g_curCol = len;
    }
}

static int note_max_scroll(void) {
    int m = g_nLines - g_viewRows;
    return m > 0 ? m : 0;
}

static void note_clamp_scroll(void) {
    int m = note_max_scroll();
    if (g_scrollRow > m) g_scrollRow = m;
    if (g_scrollRow < 0) g_scrollRow = 0;
}

/* 光标移出视口时自动滚动，保证编辑位置始终可见。 */
static void note_ensure_cursor_visible(void) {
    if (g_viewRows < 1) g_viewRows = 1;
    if (g_curLine < g_scrollRow) g_scrollRow = g_curLine;
    else if (g_curLine >= g_scrollRow + g_viewRows)
        g_scrollRow = g_curLine - g_viewRows + 1;
    note_clamp_scroll();
}

static void ed_key(uint16_t key) {
    if (key >= 0x20u && key < 0x7Fu) { ed_insert((char)key); return; }
    switch (key) {
    case '\n': ed_enter(); return;
    case 0x08: ed_backspace(); return;
    case '\t': ed_insert('\t'); return;
    case KBD_KEY_LEFT:  ed_left(); return;
    case KBD_KEY_RIGHT: ed_right(); return;
    case KBD_KEY_UP:    ed_up(); return;
    case KBD_KEY_DOWN:  ed_down(); return;
    case KBD_KEY_HOME:  g_curCol = 0; return;
    case KBD_KEY_END:   g_curCol = (int)strlen(g_lines[g_curLine]); return;
    case KBD_KEY_PGUP:
        g_curLine -= g_viewRows;
        if (g_curLine < 0) g_curLine = 0;
        if (g_curCol > (int)strlen(g_lines[g_curLine]))
            g_curCol = (int)strlen(g_lines[g_curLine]);
        return;
    case KBD_KEY_PGDN:
        g_curLine += g_viewRows;
        if (g_curLine >= g_nLines) g_curLine = g_nLines - 1;
        if (g_curCol > (int)strlen(g_lines[g_curLine]))
            g_curCol = (int)strlen(g_lines[g_curLine]);
        return;
    case KBD_KEY_DEL:   ed_delete(); return;
    default: return;
    }
}

/* ================================================================== */
/* small helpers                                                       */
/* ================================================================== */
static uint64_t note_now_ms(void) {
    return (uint64_t)syscall(SYSCALL_MONOTONIC_MS, 0, 0, 0, 0, 0, 0);
}

static bool note_ctrl_held(uint8_t mods) {
    return (mods & (uint8_t)(KBD_MOD_LCTRL | KBD_MOD_RCTRL)) != 0;
}

static bool note_alt_held(uint8_t mods) {
    return (mods & (uint8_t)(KBD_MOD_LALT | KBD_MOD_RALT)) != 0;
}

static void note_copy(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    size_t i = 0;
    if (src) {
        for (; i + 1 < cap && src[i]; i++) dst[i] = src[i];
    }
    dst[i] = '\0';
}

static void note_set_path(const char* path) {
    note_copy(g_path, sizeof(g_path), path);
}

static const char* note_current_path(void) {
    return g_path[0] ? g_path : NOTE_DEFAULT_PATH;
}

static void note_set_status(const char* text, bool is_error) {
    note_copy(g_status, sizeof(g_status), text);
    g_statusErr = is_error;
    g_statusUntilMs = note_now_ms() + NOTE_STATUS_MS;
}

/* ================================================================== */
/* serial markers for the QEMU headless gate (SYSCALL_DBGSOUT = 24)    */
/* ------------------------------------------------------------------ */
/* One marker per real event, never per frame. Every line ends with    */
/* '\n'; the formats are part of the automation contract, keep them    */
/* stable ("[notepad] dialog=open items=<N>" etc.).                    */
/* ================================================================== */
static void note_serial(const char* text, size_t len) {
    if (!text || len == 0) return;
    syscall(SYS_DBGSOUT, (uint64_t)text, (uint64_t)len, 0, 0, 0, 0);
}

static void note_log(const char* fmt, ...) {
    char buf[320];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
    note_serial(buf, (size_t)n);
}

/* ================================================================== */
/* file I/O (stdio from libsky)                                        */
/* ================================================================== */
/* Save the whole buffer (lines joined by '\n') to `path`.
 * Returns 0 on success; on failure writes a short reason to err.
 * bytes_out (optional) receives the number of bytes actually written. */
static int note_save(const char* path, char* err, size_t errcap,
                     uint64_t* bytes_out) {
    if (bytes_out) *bytes_out = 0;
    FILE* f = fopen(path, "w");
    if (!f) {
        snprintf(err, errcap, "cannot open for write");
        return -1;
    }
    uint64_t written = 0;
    for (int i = 0; i < g_nLines; i++) {
        size_t len = strlen(g_lines[i]);
        if (len && fwrite(g_lines[i], 1, len, f) != len) {
            snprintf(err, errcap, "write failed");
            fclose(f);
            return -1;
        }
        written += (uint64_t)len;
        if (i + 1 < g_nLines) {
            if (fwrite("\n", 1, 1, f) != 1) {
                snprintf(err, errcap, "write failed");
                fclose(f);
                return -1;
            }
            written += 1u;
        }
    }
    if (fclose(f) != 0) {
        snprintf(err, errcap, "flush/close failed");
        return -1;
    }
    if (bytes_out) *bytes_out = written;
    return 0;
}

/* Load a text file into g_lines: split on '\n', drop CR (CRLF files),
 * truncate lines longer than NOTE_MAX_COLS-1 and cap at NOTE_MAX_LINES.
 * bytes_out (optional) receives the number of file bytes consumed. */
static int note_load(const char* path, char* err, size_t errcap,
                     bool* truncated_out, uint64_t* bytes_out) {
    if (truncated_out) *truncated_out = false;
    if (bytes_out) *bytes_out = 0;
    FILE* f = fopen(path, "r");
    if (!f) {
        snprintf(err, errcap, "file not found");
        return -1;
    }

    int line = 0;
    int col = 0;
    bool truncated = false;
    int nlines = 1;
    int c;
    uint64_t bytes = 0;
    g_lines[0][0] = '\0';
    while ((c = fgetc(f)) != EOF) {
        bytes++;
        if (c == '\r') continue;              /* tolerate CRLF */
        if (c == '\n') {
            g_lines[line][col] = '\0';
            if (line + 1 >= NOTE_MAX_LINES) { /* too many lines: stop */
                truncated = true;
                break;
            }
            line++;
            col = 0;
            g_lines[line][0] = '\0';
            nlines = line + 1;
        } else {
            if (col < NOTE_MAX_COLS - 1)
                g_lines[line][col++] = (char)c;
            else
                truncated = true;             /* drop rest of this line */
        }
    }
    if (ferror(f)) {
        fclose(f);
        snprintf(err, errcap, "read error");
        return -1;
    }
    fclose(f);

    g_lines[line][col] = '\0';
    if (nlines < line + 1) nlines = line + 1;
    g_nLines = nlines;
    g_curLine = 0;
    g_curCol = 0;
    g_scrollRow = 0;
    if (truncated_out) *truncated_out = truncated;
    if (bytes_out) *bytes_out = bytes;
    return 0;
}

/* Trim trailing CR/LF/spaces/tabs in place. */
static void note_trim_right(char* s) {
    size_t n = strlen(s);
    while (n > 0) {
        char c = s[n - 1];
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t') s[--n] = '\0';
        else break;
    }
}

/* Read /mp/files.index: one "label|/mp/path" per line. If the file is
 * missing/empty/malformed we fall back to a small built-in list so the
 * Open dialog is always usable (Installer normally writes the index). */
static void note_load_index(void) {
    g_nIndex = 0;
    FILE* f = fopen(NOTE_INDEX_PATH, "r");
    if (f) {
        char raw[256];
        while (g_nIndex < NOTE_MAX_INDEX && fgets(raw, (int)sizeof(raw), f)) {
            note_trim_right(raw);
            if (!raw[0]) continue;
            char* bar = strchr(raw, '|');
            if (!bar) continue;
            *bar = '\0';
            char* label = raw;
            char* path = bar + 1;
            while (*path == ' ' || *path == '\t') path++;
            if (!path[0]) continue;
            /* trim label trailing spaces */
            char* le = bar;
            while (le > label && (le[-1] == ' ' || le[-1] == '\t')) *--le = '\0';
            if (!label[0]) label = path;
            note_copy(g_index[g_nIndex].label, sizeof(g_index[0].label), label);
            note_copy(g_index[g_nIndex].path, sizeof(g_index[0].path), path);
            g_nIndex++;
        }
        fclose(f);
    }
    if (g_nIndex == 0) {
        static const char* const kFallback[3][2] = {
            {"notes.txt", NOTE_DEFAULT_PATH},
            {"desktop.lua", "/mp/desktop.lua"},
            {"theme_aurora.lua", "/mp/theme_aurora.lua"},
        };
        for (int i = 0; i < 3 && g_nIndex < NOTE_MAX_INDEX; i++) {
            note_copy(g_index[g_nIndex].label, sizeof(g_index[0].label),
                      kFallback[i][0]);
            note_copy(g_index[g_nIndex].path, sizeof(g_index[0].path),
                      kFallback[i][1]);
            g_nIndex++;
        }
    }
}

/* ================================================================== */
/* dialogs (WM-owned real windows)                                     */
/* ================================================================== */
static void note_statusf(bool is_error, const char* fmt, const char* a,
                         const char* b) {
    char msg[NOTE_MAX_PATH + 64];
    snprintf(msg, sizeof(msg), fmt, a ? a : "", b ? b : "");
    note_set_status(msg, is_error);
}

static void note_quick_save(void) {
    const char* path = note_current_path();
    char err[96];
    uint64_t nbytes = 0;
    if (note_save(path, err, sizeof(err), &nbytes) == 0) {
        if (!g_path[0]) note_set_path(path);
        note_statusf(false, "Saved: %s", g_path, "");
        note_log("[notepad] saved path=%s bytes=%llu\n", g_path,
                 (unsigned long long)nbytes);
        /* 门禁用: 文档字符数必须等于注入的键数 (证明无丢字/乱序),
           顺便打一次 TTF 缓存命中率。 */
        note_log("[notepad] len=%llu lines=%d\n",
                 (unsigned long long)note_total_chars(), g_nLines);
        note_log_ttf("save");
        /* 保存 = 重新开始一个测量窗口: 探针先 Ctrl+S 把"铺文档"阶段
           (冷缓存/大量首见字形) 的样本丢掉, 再输入被测量的字符,
           这样读到的分位数是**稳态**输入, 不掺冷启动。 */
        sky_lat_reset(&g_lat);
        sky_lat_reset(&g_latRender);
        sky_lat_reset(&g_latE2E);
        g_qMax = 0;
        g_e2eSkip = 0;
    } else {
        note_statusf(true, "Save failed: %s (%s)", path, err);
        note_log("[notepad] save_failed path=%s\n", path);
    }
}

static int note_dlg_run(const SkyWinDialogRequest* req) {
    volatile uint64_t* q = (volatile uint64_t*)SKYWIN_PROTO_PAGE_VA;
    const uint64_t rseq = __atomic_load_n(&q[SKYWIN_PROTO_DLG_RSEQ],
                                          __ATOMIC_ACQUIRE);
    skywin_dlg_publish(q, req);
    skywin_send_command(q, SKYWIN_CMD_DIALOG_OPEN, nullptr);
    const uint64_t t0 = note_now_ms();
    for (;;) {
        if (__atomic_load_n(&q[SKYWIN_PROTO_DLG_RSEQ], __ATOMIC_ACQUIRE) != rseq)
            break;
        if (note_now_ms() - t0 > 15000u) {
            note_log("[notepad] dialog=timeout\n");
            g_dlgSync = 1;
            return -1;
        }
        sys_yield();
    }
    int64_t res = (int64_t)__atomic_load_n(&q[SKYWIN_PROTO_DLG_RESULT],
                                           __ATOMIC_ACQUIRE);
    g_dlgSync = 1;
    return res < 0 ? -1 : (int)res;
}

static void note_dlg_item(SkyWinDialogRequest* req, const char* text) {
    if (!req || req->item_count >= SKYWIN_DLG_MAX_ITEMS) return;
    note_copy(req->items[req->item_count], SKYWIN_DLG_ITEM_LEN, text);
    req->item_count++;
}

static void note_open_dialog_flow(void) {
    note_load_index();
    note_log("[notepad] dialog=open items=%d\n", g_nIndex);
    char errmsg[SKYWIN_DLG_MSG_LEN];
    errmsg[0] = '\0';
    for (;;) {
        static SkyWinDialogRequest req;
        memset(&req, 0, sizeof(req));
        req.kind = SKYWIN_DLG_KIND_LIST;
        req.selected = 0;
        note_copy(req.title, sizeof(req.title), "Open File");
        if (errmsg[0]) note_copy(req.message, sizeof(req.message), errmsg);
        for (int i = 0; i < g_nIndex; i++)
            note_dlg_item(&req, g_index[i].label);
        note_dlg_item(&req, "Cancel");
        const int res = note_dlg_run(&req);
        if (res < 0 || res >= g_nIndex) {
            g_dlgErr[0] = '\0';
            return;
        }
        char err[96];
        bool truncated = false;
        uint64_t nbytes = 0;
        if (note_load(g_index[res].path, err, sizeof(err), &truncated,
                      &nbytes) != 0) {
            snprintf(g_dlgErr, sizeof(g_dlgErr), "Open failed: %s", err);
            note_copy(errmsg, sizeof(errmsg), g_dlgErr);
            note_log("[notepad] open_failed path=%s\n", g_index[res].path);
            continue;
        }
        note_set_path(g_index[res].path);
        g_dlgErr[0] = '\0';
        note_log("[notepad] opened path=%s bytes=%llu\n", g_path,
                 (unsigned long long)nbytes);
        if (truncated)
            note_statusf(false, "Opened: %s (truncated)", g_path, "");
        else
            note_statusf(false, "Opened: %s", g_path, "");
        g_needFullRedraw = true;
        return;
    }
}

static void note_close_dialog_flow(void) {
    note_log("[notepad] dialog=close\n");
    char errmsg[SKYWIN_DLG_MSG_LEN];
    errmsg[0] = '\0';
    for (;;) {
        static SkyWinDialogRequest req;
        memset(&req, 0, sizeof(req));
        req.kind = SKYWIN_DLG_KIND_CHOICE;
        req.selected = 0;
        note_copy(req.title, sizeof(req.title), "Close Document");
        if (errmsg[0])
            note_copy(req.message, sizeof(req.message), errmsg);
        else
            note_copy(req.message, sizeof(req.message),
                      "Save changes before closing?");
        for (int i = 0; i < 3; i++) note_dlg_item(&req, kCloseItems[i]);
        const int res = note_dlg_run(&req);
        if (res == 1) {                          /* Discard and Close */
            note_log("[notepad] close choice=discard\n");
            note_log("[notepad] len=%llu lines=%d\n",
                     (unsigned long long)note_total_chars(), g_nLines);
            note_log_ttf("exit");
            note_log("[notepad] exit saved=0\n");
            sys_exit(0);
        }
        if (res != 0) {                          /* Cancel / Esc / close X */
            note_log("[notepad] close choice=cancel\n");
            g_dlgErr[0] = '\0';
            return;
        }
        /* Save and Close */
        note_log("[notepad] close choice=save\n");
        const char* path = note_current_path();
        char err[96];
        uint64_t nbytes = 0;
        if (note_save(path, err, sizeof(err), &nbytes) != 0) {
            snprintf(g_dlgErr, sizeof(g_dlgErr), "Save failed: %s", err);
            note_copy(errmsg, sizeof(errmsg), g_dlgErr);
            note_log("[notepad] save_failed path=%s\n", path);
            continue;
        }
        if (!g_path[0]) note_set_path(path);
        note_log("[notepad] saved path=%s bytes=%llu\n", g_path,
                 (unsigned long long)nbytes);
        note_log("[notepad] len=%llu lines=%d\n",
                 (unsigned long long)note_total_chars(), g_nLines);
        note_log_ttf("exit");
        note_log("[notepad] exit saved=1\n");
        sys_exit(0);                             /* WM reaps the window */
    }
}

/* ================================================================== */
/* rendering helpers                                                   */
/* ================================================================== */
/* Draw text clipped to maxW pixels (shrink until it fits). UTF-8 safe:
 * shrinking never leaves a dangling continuation byte. */
static void note_text_fit(FrameBuffer* fb, TTF_Font* font, int32_t x, int32_t y,
                          const char* text, uint32_t color, int32_t maxW) {
    if (!fb || !font || !text || !text[0] || maxW <= 0) return;
    char buf[NOTE_MAX_COLS];
    size_t len = strlen(text);
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    memcpy(buf, text, len);
    buf[len] = '\0';
    while (len > 0) {
        int32_t w = 0, h = 0;
        TTF_GetTextSize(font, buf, &w, &h);
        if (w <= maxW) break;
        len--;
        while (len > 0 && ((unsigned char)buf[len] & 0xC0u) == 0x80u)
            len--;                               /* back over UTF-8 tail */
        buf[len] = '\0';
    }
    if (len == 0) return;
    TTF_DrawText(fb, font, x, y, buf, color);
}

static void note_draw_status(FrameBuffer* cb, TTF_Font* font, int32_t lineH,
                             uint32_t contentW, uint32_t contentH) {
    /* 底部固定状态条：始终占位并画出分隔线，避免状态文字出现/消失时
       文本区高度跳动；有状态消息就显示消息，否则显示静态快捷键提示。 */
    int32_t y = (int32_t)contentH - lineH - 1;
    if (y < 0) y = 0;
    DrawFillRect(cb, 0, (uint64_t)y, contentW, 1u, 0xFF2A2A34u);
    if (lineH > 0)
        DrawFillRect(cb, 0, (uint64_t)(y + 1), contentW, (uint64_t)lineH,
                     0xFF121216u);
    const char* text = g_status[0] ? g_status
                                   : "Ctrl+O Open   Ctrl+S Save   Ctrl+W Close";
    const uint32_t color = g_status[0]
                         ? (g_statusErr ? 0xFFFF8A8Au : 0xFF8FD3A0u)
                         : 0xFF6E7280u;
    note_text_fit(cb, font, 8, y + 1, text, color, (int32_t)contentW - 16);
}

/* ================================================================== */
/* key dispatch                                                        */
/* ================================================================== */
static void note_handle_key(uint16_t key, uint8_t mods) {
    if (note_ctrl_held(mods)) {
        /* Ctrl+Alt+* 是 desktop 的全局快捷键（Settings/Notepad/Installer）；
         * 客户端必须忽略，否则 Notepad 会把 Ctrl+Alt+S 误当成 Ctrl+S 保存。 */
        if (note_alt_held(mods)) return;
        if (key == 'o' || key == 'O') { note_open_dialog_flow(); return; }
        if (key == 'w' || key == 'W') { note_close_dialog_flow(); return; }
        if (key == 's' || key == 'S') { note_quick_save(); return; }
        if (key == KBD_KEY_HOME) {
            g_curLine = 0; g_curCol = 0; return;
        }
        if (key == KBD_KEY_END) {
            g_curLine = g_nLines - 1;
            g_curCol = (int)strlen(g_lines[g_curLine]);
            return;
        }
        return;   /* consume other Ctrl combos so they never insert text */
    }
    ed_key(key);
}

int main() {
    /* The WM filled the fixed protocol page before launching us: it carries
       the content-area VA and geometry (read once, no handshake). */
    volatile uint64_t* q = (volatile uint64_t*)SKYWIN_PROTO_PAGE_VA;
    uint64_t contentVA = q[SKYWIN_PROTO_CONTENT_VA];
    uint32_t pitch    = (uint32_t)q[SKYWIN_PROTO_PITCH];
    uint32_t contentW = (uint32_t)q[SKYWIN_PROTO_CONTENT_W];
    uint32_t contentH = (uint32_t)q[SKYWIN_PROTO_CONTENT_H];
    if (!contentVA) return 1;

    /* Map the shared keyboard event ring. */
    uint64_t kbdVA = syscall(SYSCALL_DEV_MMAP, (uint64_t)KBD_DEV_TYPE,
                             0, 0, 0, 0, 0);
    if ((int64_t)kbdVA <= 0) return 1;
    KbdShared* kbd = (KbdShared*)kbdVA;
    int kbdSlot = kbd_reader_register(kbd, (int32_t)sys_getpid());
    uint64_t cursor = kbdSlot >= 0 ? kbd_reader_pos(kbd, kbdSlot) : 0;

    TTF_Font* font = nullptr;
    /* on-demand: read only the tables the rasterizer needs */
    TTF_ReadFontGlyfLazy(&font, "/mp/SourceHanSerifTC_Medium.ttf", 20, 256);
    if (!font) return 1;
    g_font = font;          /* 供 note_log_ttf() 打缓存统计 */
    int32_t lineH = TTF_GetLineHeight(font);
    if (lineH <= 0) lineH = 22;

    FrameBuffer cb;
    cb.BaseAddress       = (void*)contentVA;
    cb.BufferSize        = q[SKYWIN_PROTO_CONTENT_SZ];
    /* PixelsPerScanLine is the wider shadow-bearing surface stride, while
       Width is the body-wide run so every fill/clip stops at the content edge
       and never paints the shadow margin (which squared off the right edge). */
    cb.PixelsPerScanLine = pitch;
    cb.Width             = contentW;
    cb.Height            = contentH;

    const int PAD_X = 8, PAD_Y = 6;
    const uint32_t PAPER = 0xFF0F0F12u;
    const uint32_t INK   = 0xFFE9E9EFu;
    const uint32_t CARET = 0xFF8FD3FFu;

    /* 文本区固定占用底部状态条以上的空间；g_viewRows 决定一屏行数。 */
    g_lineH = lineH;
    g_textBottom = (int32_t)contentH - lineH - 1;
    if (g_textBottom < 0) g_textBottom = 0;
    g_viewRows = (g_textBottom - PAD_Y) / lineH;
    if (g_viewRows < 1) g_viewRows = 1;
    g_scrollRow = 0;

    /* ---- 局部重绘 ---------------------------------------------------------
     * 原来每次 changed 都整页重绘: contentW*contentH*4 B 的填充 (~850 KB)
     * 加上每一行一次 TTF_DrawText。QEMU TCG 下一帧 10~30 ms, 而事件循环
     * 每个按键都会走一次 —— 快速打字时延迟就按"键数 × 单帧"累积。
     * 现在按**像素行带**重绘: 只清掉真正变了的那几行再重画, 其余像素原样
     * 保留 (内容区是 WM 共享的 surface, 没人会擦掉它)。
     * 弹窗 (Open/Close) 是覆盖整块的模态层, 仍然整页重绘 —— 它不是打字热
     * 路径, 而且必须盖住下面的文本。整页路径的帧提交由 render_full() 推迟
     * 到模态层也写完之后统一执行, 不在 render_band 里提前递增 OUT_SEQ。 */
    /* WM 只靠 OUT_SEQ 变化才把客户端 surface 搬运/重合成; release 语义保证
       序号对 WM 可见之前, 本次帧的所有像素写入已经完成。因此提交必须是每条
       绘制路径的最后一步, 并集中在一处, 避免模态层被漏在提交之后。 */
    /* 本帧累积的脏行带 (内容坐标, 半开区间)。
       每个 render_band 把自己的范围并进来, commit_frame 一口气发布给 WM。
       打字时这通常只有一行高 (17 px), WM 因此只重合成那 17 行, 而不是整屏
       800 行 —— 这是"按键到上屏"延迟从几十毫秒降到个位数的主路径。
       哨兵用 INT32_MAX / -1: 空带 (y1 <= y0) 表示"本帧一个像素都没动",
       此时不发布脏带, 也不递增 dirty_seq。 */
    int32_t frameY0 = INT32_MAX, frameY1 = -1;

    auto commit_frame = [&]() {
        /* 顺序: 带 -> dirty_seq -> OUT_SEQ。全部 release, WM 看到 OUT_SEQ
           变化时, 像素与脏带都已在共享页里可见。 */
        if (frameY1 > frameY0) {
            q[SKYWIN_PROTO_DIRTY_Y0] = (uint64_t)frameY0;
            q[SKYWIN_PROTO_DIRTY_Y1] = (uint64_t)frameY1;
            __atomic_add_fetch(&q[SKYWIN_PROTO_DIRTY_SEQ], 1u, __ATOMIC_RELEASE);
        }
        frameY0 = INT32_MAX;
        frameY1 = -1;
        __atomic_add_fetch(&q[SKYWIN_PROTO_OUT_SEQ], 1u, __ATOMIC_RELEASE);
    };
    auto render_band = [&](int32_t y0, int32_t y1, bool commit) {
        if (y0 < 0) y0 = 0;
        if (y1 > (int32_t)contentH) y1 = (int32_t)contentH;
        if (y0 >= y1) return;
        if (y0 < frameY0) frameY0 = y0;
        if (y1 > frameY1) frameY1 = y1;
        DrawFillRect(&cb, 0, (uint64_t)y0, contentW, (uint64_t)(y1 - y0), PAPER);
        for (int32_t sr = 0; sr < g_viewRows; sr++) {
            const int i = g_scrollRow + sr;
            if (i >= g_nLines) break;
            const int y = PAD_Y + sr * lineH;
            if (y + lineH <= y0) continue;
            if (y >= y1) break;
            if (g_lines[i][0])
                TTF_DrawText(&cb, font, PAD_X, y, g_lines[i], INK);
        }
        /* caret: a 2 px bar at the pixel width of the prefix text.
           只画在光标行处于视口内且该行带被重绘时。 */
        {
            const int row = g_curLine - g_scrollRow;
            if (row >= 0 && row < g_viewRows) {
                char prefix[NOTE_MAX_COLS];
                int n = g_curCol;
                if (n < 0) n = 0;
                if (n > NOTE_MAX_COLS - 1) n = NOTE_MAX_COLS - 1;
                memcpy(prefix, g_lines[g_curLine], (size_t)n);
                prefix[n] = '\0';
                int32_t px = 0, ph = 0;
                TTF_GetTextSize(font, prefix, &px, &ph);
                if (ph <= 0) ph = lineH;
                const int cx = PAD_X + px;
                const int cy = PAD_Y + row * lineH;
                if (cy < y1 && cy + lineH > y0)
                    DrawFillRect(&cb, cx, cy, 2, ph, CARET);
            }
        }
        /* 右侧垂直滚动条：仅在内容超出一屏时显示；轨道贴右侧，滑块按
           当前顶部行换算高度/位置。鼠标拖动滑块由主循环处理。 */
        if (g_nLines > g_viewRows) {
            const int32_t trackX = (int32_t)contentW - 10;
            const int32_t trackY = PAD_Y;
            const int32_t trackH = g_textBottom - PAD_Y - 2;
            int32_t thumbH = (int32_t)((int64_t)trackH * g_viewRows / g_nLines);
            if (thumbH < 24) thumbH = 24;
            if (thumbH > trackH) thumbH = trackH;
            const int32_t maxScroll = g_nLines - g_viewRows;
            int32_t thumbY = trackY;
            if (maxScroll > 0) {
                int32_t off = g_scrollRow;
                if (off < 0) off = 0;
                if (off > maxScroll) off = maxScroll;
                thumbY = trackY + (trackH - thumbH) * off / maxScroll;
            }
            if (trackY < y1 && trackY + trackH > y0) {
                DrawFillRect(&cb, trackX, trackY, 6, trackH, 0xFF1B1B22u);
                DrawFillRect(&cb, trackX + 1, thumbY, 4, thumbH, 0xFF5A6070u);
            }
        }
        /* 状态栏自带底色填充, 只在行带相交时画 (它会盖住底部的空行) */
        const int32_t sy = (int32_t)contentH - lineH - 1;
        if (sy < y1 && sy + lineH + 1 > y0)
            note_draw_status(&cb, font, lineH, contentW, contentH);

        /* 帧提交必须发生在全部像素写入之后。 */
        if (commit) commit_frame();
    };
    auto render_full = [&]() {
        render_band(0, (int32_t)contentH, false);
        commit_frame();
    };

    /* 垂直滚动条几何与拖动：与 render_band 里的绘制公式保持一致。 */
    auto scrollbar_geom = [&](int32_t* sx, int32_t* sy, int32_t* sw,
                              int32_t* sh, int32_t* ty, int32_t* th) -> bool {
        if (g_nLines <= g_viewRows) return false;
        const int32_t x = (int32_t)contentW - 10;
        const int32_t y = PAD_Y;
        const int32_t h = g_textBottom - PAD_Y - 2;
        int32_t thumbH = (int32_t)((int64_t)h * g_viewRows / g_nLines);
        if (thumbH < 24) thumbH = 24;
        if (thumbH > h) thumbH = h;
        const int32_t maxScroll = g_nLines - g_viewRows;
        int32_t thumbY = y;
        if (maxScroll > 0) {
            int32_t off = g_scrollRow;
            if (off < 0) off = 0;
            if (off > maxScroll) off = maxScroll;
            thumbY = y + (h - thumbH) * off / maxScroll;
        }
        if (sx) *sx = x;
        if (sy) *sy = y;
        if (sw) *sw = 6;
        if (sh) *sh = h;
        if (ty) *ty = thumbY;
        if (th) *th = thumbH;
        return true;
    };
    auto scroll_set = [&](int32_t row) -> bool {
        const int32_t maxScroll = note_max_scroll();
        if (row < 0) row = 0;
        if (row > maxScroll) row = maxScroll;
        if (row == g_scrollRow) return false;
        g_scrollRow = row;
        return true;
    };
    auto scroll_track_to = [&](int32_t my, int32_t grab) -> bool {
        int32_t sx = 0, sy = 0, sw = 0, sh = 0, ty = 0, th = 0;
        if (!scrollbar_geom(&sx, &sy, &sw, &sh, &ty, &th)) return false;
        const int32_t maxScroll = note_max_scroll();
        const int32_t span = sh - th;
        int32_t top = my - grab;
        if (top < sy) top = sy;
        if (top > sy + span) top = sy + span;
        int32_t row = 0;
        if (span > 0) row = (top - sy) * maxScroll / span;
        return scroll_set(row);
    };

    uint64_t lastMouseSeq = __atomic_load_n(&q[SKYWIN_PROTO_MOUSE_SEQ],
                                            __ATOMIC_ACQUIRE);
    uint32_t lastMouseBtn = 0;
    bool scrollDrag = false;
    int32_t scrollGrab = 0;

    /* 输入延迟样本 (每 32 个按键批次汇总一次 p50/p99 到串口) */
    sky_lat_reset(&g_lat);
    sky_lat_reset(&g_latRender);
    sky_lat_reset(&g_latE2E);
    g_qMax = 0; g_e2eSkip = 0;
    (void)sky_tsc_per_ms();       /* 预热 TSC 标定, 别算进第一个样本 */

    /* 预热常用 ASCII 字形: 字形缓存是进程内的, 新起的 Notepad 缓存是冷的,
       第一个按键才惰性加载 glyf —— QEMU TCG 下实测首键上屏 568 ms, 而
       稳态只有 115 ms。这里在 READY 之前逐字栅格化一遍(都画在 (4,4),
       单字符不会越界), 随后 render_full() 清屏覆盖, 把冷启动成本挪到
       用户开始打字之前。 */
    static const char kWarmGlyphs[] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
        " .,;:/-_()[]{}'\"=+*#@!?<>";
    for (const char* p = kWarmGlyphs; *p; ++p) {
        char one[2] = {*p, '\0'};
        TTF_DrawText(&cb, font, 4, 4, one, INK);
    }

    g_lines[0][0] = '\0';
    render_full();
    /* Universal readiness barrier: tell the WM our initial surface is
       painted. READY 是挂载信号; 输出帧的搬运另由 OUT_SEQ 递增驱动
       (见 commit_frame / render_band 末尾), 两者互不影响。 */
    q[SKYWIN_PROTO_CLIENT_READY] = SKYWIN_READY_MAGIC;
    /* Serial marker for the QEMU headless gate: first frame painted + READY. */
    note_log("[notepad] start content=%ux%u\n", (unsigned)contentW,
             (unsigned)contentH);

    for (;;) {
        uint64_t h = __atomic_load_n(&kbd->head, __ATOMIC_ACQUIRE);
        cursor = kbd_reader_resync(kbd, cursor);
        bool keyChanged = false;
        bool statusChanged = false;
        uint64_t tFirstKey = 0;   /* 本批第一个按键被取出的时刻 (TSC) */
        /* 本批开始时环里已经积压了多少事件。这是"输入是否在等渲染"的
           **无时钟偏差**证据: 处理及时时它应当恒为 0~1; 一旦客户端被一帧
           拖住, 按键就会在环里排队, 这个值线性增长。 */
        const uint64_t qPending = (h > cursor) ? (h - cursor) : 0u;
        if (qPending > (uint64_t)g_qMax) g_qMax = (uint32_t)qPending;
        /* 内核入环时刻 (KbdEvent.tsc_lo, 低 32 位): 端到端延迟起点。 */
        uint32_t tKernel = 0;
        /* 变化前的光标/行数/滚动位置: 决定局部重绘的行带 */
        const int prevCurLine = g_curLine;
        const int prevNLines  = g_nLines;
        const int prevScrollRow = g_scrollRow;
        /* Focus gate: only the focused notepad edits text; a non-focused
           instance still drains the ring below. */
        bool allowed = (kbdSlot < 0) || kbd_focus_allows(kbd, kbdSlot);
        while (cursor < h) {
            KbdEvent e = kbd->ring[cursor & (KBD_RING_CAP - 1u)];
            if (allowed && e.action == KBD_ACTION_DOWN) {
                if (tFirstKey == 0) {
                    tFirstKey = sky_rdtsc();
                    /* 平行数组里的入环时刻 (与事件同槽位) */
                    tKernel = kbd->stamp[cursor & (KBD_RING_CAP - 1u)];
                }
                note_handle_key(e.key, e.mods);
                keyChanged = true;
                if (g_dlgSync) {
                    /* WM 对话框关闭时已把本客户端 reader 游标推进到 head；
                       丢弃旧快照里的剩余按键，重新对齐本地游标。 */
                    g_dlgSync = 0;
                    uint64_t p = (kbdSlot >= 0)
                                     ? kbd_reader_pos(kbd, kbdSlot)
                                     : __atomic_load_n(&kbd->head,
                                                       __ATOMIC_ACQUIRE);
                    cursor = kbd_reader_resync(kbd, p);
                    h = __atomic_load_n(&kbd->head, __ATOMIC_ACQUIRE);
                    if (cursor >= h) { cursor = h; break; }
                    continue;
                }
            }
            cursor++;
        }
        if (kbdSlot >= 0) kbd_reader_setpos(kbd, kbdSlot, cursor);
        if (keyChanged) note_ensure_cursor_visible();
        /* Expire the transient status line (Saved:/Opened:/error). */
        if (g_status[0] && note_now_ms() >= g_statusUntilMs) {
            g_status[0] = '\0';
            statusChanged = true;
        }
        /* 鼠标：滚轮 / 拖动右侧滚动条；鼠标事件由 WM 写进协议页 [16..20]。 */
        {
            uint64_t mseq = __atomic_load_n(&q[SKYWIN_PROTO_MOUSE_SEQ],
                                            __ATOMIC_ACQUIRE);
            if (mseq != lastMouseSeq) {
                const int32_t mmx = (int32_t)__atomic_load_n(
                    &q[SKYWIN_PROTO_MOUSE_X], __ATOMIC_ACQUIRE);
                const int32_t mmy = (int32_t)__atomic_load_n(
                    &q[SKYWIN_PROTO_MOUSE_Y], __ATOMIC_ACQUIRE);
                const uint32_t mbtn = (uint32_t)__atomic_load_n(
                    &q[SKYWIN_PROTO_MOUSE_BTN], __ATOMIC_ACQUIRE);
                const int64_t mwheel = (int64_t)__atomic_load_n(
                    &q[SKYWIN_PROTO_MOUSE_WHEEL], __ATOMIC_ACQUIRE);
                lastMouseSeq = mseq;
                const bool left = (mbtn & 1u) != 0;
                if (mwheel != 0) {
                    const int32_t step = (mwheel > 0 ? 1 : -1) * 3;
                    scroll_set(g_scrollRow + step);
                }
                if (left && !(lastMouseBtn & 1u)) {
                    int32_t sx = 0, sy = 0, sw = 0, sh = 0, ty = 0, th = 0;
                    if (scrollbar_geom(&sx, &sy, &sw, &sh, &ty, &th) &&
                        mmx >= sx - 6 && mmx < sx + sw + 6 &&
                        mmy >= sy && mmy < sy + sh) {
                        scrollDrag = true;
                        scrollGrab = (mmy >= ty && mmy < ty + th)
                                   ? (mmy - ty) : (th / 2);
                        scroll_track_to(mmy, scrollGrab);
                    }
                } else if (left && scrollDrag) {
                    scroll_track_to(mmy, scrollGrab);
                } else if (!left && (lastMouseBtn & 1u)) {
                    scrollDrag = false;
                }
                lastMouseBtn = mbtn;
            }
        }
        const bool scrollChanged = (g_scrollRow != prevScrollRow);
        if (scrollChanged) {
            note_log("[notepad] scroll row=%d max=%d lines=%d view=%d\n",
                     g_scrollRow, note_max_scroll(), g_nLines, g_viewRows);
        }
        if (keyChanged || statusChanged || scrollChanged) {
            const uint64_t t0 = keyChanged ? tFirstKey : sky_rdtsc();
            const uint64_t tr0 = sky_rdtsc();      /* 纯绘制耗时起点 */
            if (g_needFullRedraw) {
                g_needFullRedraw = false;
                render_full();               /* 打开新文件/换缓冲区后整页重画 */
            } else if (SKY_FULL_REDRAW || scrollChanged) {
                render_full();               /* A/B 整页重绘，或视口滚动 */
            } else if (statusChanged && !keyChanged) {
                int32_t sy = (int32_t)contentH - lineH - 1;
                if (sy < 0) sy = 0;
                render_band(sy, (int32_t)contentH, true);
            } else if (statusChanged && keyChanged) {
                render_full();
            } else if (g_nLines != prevNLines) {
                /* 行数变了 (Enter / 行首退格 / Delete 合并行): 从最早变化的
                   屏幕行一直重画到文本区末尾 —— 下面的行整体位移了。 */
                int fromDoc = prevCurLine < g_curLine ? prevCurLine : g_curLine;
                if (fromDoc < g_scrollRow) fromDoc = g_scrollRow;
                int32_t y0 = PAD_Y + (fromDoc - g_scrollRow) * lineH;
                if (y0 < 0) y0 = 0;
                if (y0 < g_textBottom) {
                    render_band(y0, (int32_t)contentH, true);
                } else {
                    render_full();
                }
            } else {
                /* 行数不变: 只需重画"旧光标行 ∪ 新光标行" (插入/退格只改
                   当前行; 上下键只是光标换行)。 */
                int loDoc = prevCurLine < g_curLine ? prevCurLine : g_curLine;
                int hiDoc = prevCurLine > g_curLine ? prevCurLine : g_curLine;
                int lo = loDoc - g_scrollRow;
                int hi = hiDoc - g_scrollRow;
                if (lo < 0) lo = 0;
                if (hi >= g_viewRows) hi = g_viewRows - 1;
                if (lo <= hi) {
                    int32_t y0 = PAD_Y + lo * lineH;
                    int32_t y1 = PAD_Y + (hi + 1) * lineH;
                    if (y1 > g_textBottom) y1 = g_textBottom;
                    if (y0 < y1) render_band(y0, y1, true);
                }
            }
            const uint64_t nowTsc = sky_rdtsc();
            const uint64_t renderUs = sky_tsc_to_us(nowTsc - tr0);
            if (keyChanged) {
                /* (a) 取出 -> 画完 (同线程 TSC, 无跨核偏差, 与历史数据可比) */
                if (sky_lat_add(&g_lat, sky_tsc_to_us(nowTsc - t0))) {
                    uint32_t p50 = 0, p99 = 0;
                    int n = 0;
                    sky_lat_report(&g_lat, &p50, &p99, &n);
                    note_log("[notepad] input_lat n=%d p50=%uus p99=%uus "
                             "qmax=%u e2e_skip=%u\n",
                             n, (unsigned)p50, (unsigned)p99, (unsigned)g_qMax,
                             (unsigned)g_e2eSkip);
                    g_qMax = 0;
                }
                /* (b) 内核入环 -> 画完 (端到端)。TSC 在 SMP 下可能跨核偏移,
                       离谱值 (>=200ms) 只计数不采样, 避免污染分位数。 */
                if (tKernel) {
                    const uint32_t dcyc = (uint32_t)((uint32_t)nowTsc - tKernel);
                    const uint64_t e2eUs = sky_tsc_to_us(dcyc);
                    if (e2eUs < 200000ull) {
                        if (sky_lat_add(&g_latE2E, e2eUs)) {
                            uint32_t e50 = 0, e99 = 0;
                            int en = 0;
                            sky_lat_report(&g_latE2E, &e50, &e99, &en);
                            note_log("[notepad] e2e_lat n=%d p50=%uus p99=%uus "
                                     "skip=%u\n",
                                     en, (unsigned)e50, (unsigned)e99,
                                     (unsigned)g_e2eSkip);
                        }
                    } else {
                        g_e2eSkip++;
                    }
                }
                if (sky_lat_add(&g_latRender, renderUs)) {
                    uint32_t r50 = 0, r99 = 0;
                    int rn = 0;
                    sky_lat_report(&g_latRender, &r50, &r99, &rn);
                    note_log("[notepad] render_lat n=%d p50=%uus p99=%uus\n",
                             rn, (unsigned)r50, (unsigned)r99);
                }
            }
        }
        /* 输入优先: 渲染期间到达的按键已经在环里了 —— 立刻再走一轮,
           不要先 yield 一整圈 (原来那次 yield 会把按键拖到下一轮, 用户体感
           就是"打完字才一次性出现")。环空才让出 CPU。 */
        if (__atomic_load_n(&kbd->head, __ATOMIC_ACQUIRE) != cursor)
            continue;
        sys_yield();   /* event loop: stay cheap, text editing is not 60 Hz */
    }
    return 0;
}
