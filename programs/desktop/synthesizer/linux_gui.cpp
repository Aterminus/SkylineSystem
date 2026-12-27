//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT

/* synthesizer/linux_gui.cpp —— Linux GUI（skygui）桌面接入适配器实现。
 * 见 linux_gui.h。本文件只拥有 desktop 侧逻辑：403 桥封装、窗口挂载、内容镜像、
 * 输入/焦点投递；WM 通用交互（拖动/缩放/最小化/任务栏/置顶/死亡清理）复用
 * wm_client.cpp，不在此重复实现。 */

#include <synthesizer/linux_gui.h>
#include <synthesizer/wm_client.h>
#include <graphic/fb.h>
#include <graphic/skygui_abi.h>
#include <graphic/kbdshare.h>
#include "sky_style.h"
#include <syscall.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

/* 402 通用外部工具入口：tool_id=1 启动 /mp/linuxgui_demo（SSFL 侧实现）。 */
#define LINUXGUI_TOOL_SLOT   402u
#define LINUXGUI_TOOL_ID     1u
#define LINUXGUI_TOOL_X11_SERVER     2u
#define LINUXGUI_TOOL_WL_SERVER      3u
#define LINUXGUI_TOOL_X11_DEMO       4u
#define LINUXGUI_TOOL_WL_DEMO        5u

/* 经原生桥（槽 403）发起一次调用。a1/a2/a3 为 op 对应的入参。 */
static int64_t bridge(uint32_t op, uint64_t a1, uint64_t a2, uint64_t a3) {
    return (int64_t)syscall(SKYGUI_NATIVE_BRIDGE_SLOT, op, a1, a2, a3,
                            0ull, 0ull);
}

/* 串口打点（无 stdio 格式化全量能力时的轻量兜底；这里 snprintf 已可用）。 */
static void linuxgui_log(const char* fmt, ...) {
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;
        syscall(SYS_DBGSOUT, (uint64_t)buf, (uint64_t)n, 0, 0, 0, 0);
    }
}

static bool     g_ready = false;       /* 桥 PING 探测通过 */
static uint32_t g_ready_ticks = 0;
static WmClient* g_focused = nullptr;   /* 当前焦点窗口（可能非 Linux） */
static bool     g_new_frame = false;

static WmClient* find_linux_by_id(uint32_t win_id) {
    const int n = wm_client_count();
    for (int i = 0; i < n; i++) {
        WmClient* c = wm_client_by_order(i);
        if (c && c->is_linux && c->linux_win_id == win_id) return c;
    }
    return nullptr;
}

bool linuxgui_is_linux(const WmClient* c) {
    return c != nullptr && c->is_linux;
}

/* 经 402 槽启动指定 tool_id 的外部 ELF；返回子 pid 或负 errno。 */
static int64_t start_tool(uint32_t tool_id) {
    return (int64_t)syscall(LINUXGUI_TOOL_SLOT, tool_id,
                            0ull, 0ull, 0ull, 0ull, 0ull);
}

int linuxgui_start_demo(void) {
    int64_t pid = (int64_t)syscall(LINUXGUI_TOOL_SLOT, LINUXGUI_TOOL_ID,
                                   0ull, 0ull, 0ull, 0ull, 0ull);
    if (pid < 0) {
        linuxgui_log("[linuxgui] demo launch rc=%lld\n", (long long)pid);
        return (int)pid;
    }
    linuxgui_log("[linuxgui] demo launched pid=%llu\n",
                 (unsigned long long)pid);
    return (int)pid;
}

void linuxgui_start_protocol_stacks(void) {
    /* 服务端先于客户端拉起：2 X11 服务端、3 Wayland 服务端，再 4/5 客户端。
     * 客户端连接失败由其自身重试；这里不阻塞等待。 */
    int64_t x11_server = start_tool(LINUXGUI_TOOL_X11_SERVER);
    int64_t wl_server  = start_tool(LINUXGUI_TOOL_WL_SERVER);
    int64_t x11_demo   = start_tool(LINUXGUI_TOOL_X11_DEMO);
    int64_t wl_demo    = start_tool(LINUXGUI_TOOL_WL_DEMO);
    linuxgui_log("[linuxgui] x11 stack launched server_pid=%lld demo_pid=%lld\n",
                 (long long)x11_server, (long long)x11_demo);
    linuxgui_log("[linuxgui] wayland stack launched server_pid=%lld demo_pid=%lld\n",
                 (long long)wl_server, (long long)wl_demo);
}

/* KBD_* 键码 -> skygui 特殊键码；可打印 ASCII 原样透传。 */
static uint32_t map_keycode(uint16_t k) {
    switch (k) {
    case KBD_KEY_LEFT:  return SKYGUI_KEY_LEFT;
    case KBD_KEY_UP:    return SKYGUI_KEY_UP;
    case KBD_KEY_RIGHT: return SKYGUI_KEY_RIGHT;
    case KBD_KEY_DOWN:  return SKYGUI_KEY_DOWN;
    case KBD_KEY_HOME:  return SKYGUI_KEY_HOME;
    case KBD_KEY_END:   return SKYGUI_KEY_END;
    case KBD_KEY_DEL:   return SKYGUI_KEY_DELETE;
    case '\n': case '\r': return SKYGUI_KEY_ENTER;
    case 0x1B:          return SKYGUI_KEY_ESC;
    case '\t':          return SKYGUI_KEY_TAB;
    case 0x08:          return SKYGUI_KEY_BACKSPACE;
    default:            return (uint32_t)k;
    }
}

static uint32_t map_mods(uint8_t mods) {
    uint32_t m = 0;
    if (mods & (KBD_MOD_LSHIFT | KBD_MOD_RSHIFT)) m |= SKYGUI_MOD_SHIFT;
    if (mods & (KBD_MOD_LCTRL   | KBD_MOD_RCTRL))  m |= SKYGUI_MOD_CTRL;
    if (mods & (KBD_MOD_LALT    | KBD_MOD_RALT))   m |= SKYGUI_MOD_ALT;
    return m;
}

void linuxgui_tick(Compositor& comp, FrameBuffer* fb, bool* dirty,
                   int32_t* py0, int32_t* py1) {
    g_new_frame = false;

    /* 桥就绪探测：未就绪时按节拍重发 PING，避免在 SSFL 桥尚未导出时空转。 */
    if (!g_ready) {
        uint32_t magic = 0;
        int64_t r = bridge(SKYGUI_BRIDGE_PING, (uint64_t)&magic, 0, 0);
        if (r >= 0 && magic == 0x53474C31u) {
            g_ready = true;
            linuxgui_log("[linuxgui] bridge ready\n");
        } else {
            if (++g_ready_ticks % 64u == 1u)
                linuxgui_log("[linuxgui] bridge not ready rc=%lld\n",
                             (long long)r);
            return;
        }
    }

    static skygui_bridge_desc_t descs[SKYGUI_MAX_WINDOWS];
    int64_t n = bridge(SKYGUI_BRIDGE_ENUM, (uint64_t)descs,
                       (uint64_t)SKYGUI_MAX_WINDOWS, 0);
    if (n < 0) {
        linuxgui_log("[linuxgui] enum rc=%lld\n", (long long)n);
        return;
    }

    for (int i = 0; i < n; i++) {
        const skygui_bridge_desc_t* d = &descs[i];
        if (!d->win_id) continue;
        WmClient* c = find_linux_by_id(d->win_id);
        if (!c) {
            c = wm_client_attach_linux(comp, fb, d->win_id, d->pid,
                                      d->width, d->height, d->pitch,
                                      d->surface_va, d->title,
                                      SkyRGBPaper(), 130u, 80u);
            if (c) {
                linuxgui_log("[linuxgui] window id=%u pid=%u %ux%u title=\"%s\"\n",
                             d->win_id, d->pid, d->width, d->height, d->title);
            }
            continue;
        }
        /* 首枚举时内容页可能尚未映射成功（surface_va=0），下一帧重试。 */
        if (d->surface_va) c->linux_surface_va = d->surface_va;
        if (d->width)  c->linux_w  = d->width;
        if (d->height) c->linux_h   = d->height;
        if (d->pitch) c->linux_pitch = d->pitch;

        const bool advanced = (d->commit_seq != c->linux_last_seq);
        const bool was_mirrored = c->linux_mirrored;
        wm_client_linux_mirror(c, d->commit_seq, d->dirty_y0, d->dirty_y1,
                               py0, py1, dirty);
        if (advanced) g_new_frame = true;
        if (!was_mirrored && c->linux_mirrored)
            linuxgui_log("[linuxgui] first frame id=%u seq=%u\n",
                         c->linux_win_id, d->commit_seq);
    }
}

int linuxgui_mouse(WmClient* c, int32_t mx, int32_t my,
                   uint32_t buttons, uint32_t wheel) {
    if (!linuxgui_is_linux(c)) return 0;

    const int32_t lx = mx - c->bodyX;
    const int32_t ly = my - c->bodyY - (int32_t)SKYWIN_TITLE_H;
    const int32_t contentH = (int32_t)c->bodyH - (int32_t)SKYWIN_TITLE_H -
                             SkyWinRadius();
    const uint32_t prev = c->linux_buttons;
    c->linux_buttons = buttons;
    if (lx < 0 || ly < 0 || lx >= (int32_t)c->bodyW || ly >= contentH)
        return 1;   /* 在内容区之外：不投递，但仍是 Linux 窗口 */

    skygui_event_t ev;
    memset(&ev, 0, sizeof(ev));
    const uint32_t down = buttons & ~prev;
    const uint32_t up   = prev & ~buttons;
    if (down)      ev.type = SKYGUI_EV_MOUSE_DOWN;
    else if (up)   ev.type = SKYGUI_EV_MOUSE_UP;
    else           ev.type = SKYGUI_EV_MOUSE_MOVE;
    ev.buttons = buttons;
    ev.x = lx;
    ev.y = ly;
    ev.wheel = wheel;

    bridge(SKYGUI_BRIDGE_INPUT, c->linux_win_id, (uint64_t)&ev, 0);
    return 1;
}

int linuxgui_keyboard(const KbdEvent* ke) {
    if (!ke) return 0;
    WmClient* c = g_focused;
    if (!linuxgui_is_linux(c)) return 0;

    skygui_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type    = (ke->action == KBD_ACTION_DOWN) ? SKYGUI_EV_KEY_DOWN
                                                  : SKYGUI_EV_KEY_UP;
    ev.keycode = map_keycode(ke->key);
    ev.mods    = map_mods(ke->mods);
    bridge(SKYGUI_BRIDGE_INPUT, c->linux_win_id, (uint64_t)&ev, 0);
    return 1;
}

void linuxgui_focus_poll(WmClient* focused) {
    if (focused == g_focused) return;
    if (g_focused && g_focused->is_linux)
        bridge(SKYGUI_BRIDGE_FOCUS, g_focused->linux_win_id, 0, 0);
    if (focused && focused->is_linux)
        bridge(SKYGUI_BRIDGE_FOCUS, focused->linux_win_id, 1, 0);
    g_focused = focused;
}

void linuxgui_on_drop(WmClient* c) {
    if (!linuxgui_is_linux(c)) return;
    bridge(SKYGUI_BRIDGE_RELEASE, c->linux_win_id, 0, 0);
}

void linuxgui_on_close(WmClient* c) {
    if (!linuxgui_is_linux(c)) return;
    linuxgui_log("[linuxgui] close request id=%u\n", c->linux_win_id);
    bridge(SKYGUI_BRIDGE_CLOSE, c->linux_win_id, 0, 0);
}

int linuxgui_has_new_frame(void) {
    return g_new_frame ? 1 : 0;
}
