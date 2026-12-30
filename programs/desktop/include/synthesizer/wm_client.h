//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT

// synthesizer/wm_client.h — generic windowed-client management for the WM.
// Every spawned windowed app (notepad, ...) is a WmClient: the compositor
// only sees a Window on an auto-created layer, and ALL interaction
// (click-to-front, caption drag, close button, dead-process cleanup) is
// app-agnostic code in wm_client.cpp. Adding a windowed app to the desktop
// is one wm_client_spawn() call — no per-app logic in the WM loop.
#ifndef SYNTHESIZER_WM_CLIENT_H
#define SYNTHESIZER_WM_CLIENT_H

#include <stdint.h>
#include <synthesizer/window.h>
#include <graphic/winstyle.h>

struct FrameBuffer;                     /* pointer-only use here */

struct WmClient {
    bool            used;        /* slot occupied                              */
    bool            dragging;    /* caption drag in progress                   */
    bool            pressClose;  /* current press is on the close button       */
    bool            pressMin;    /* current press is on the minimize button    */
    bool            minimized;   /* window hidden via the minimize button      */
    int32_t         grabX, grabY;/* press offset inside the surface            */
    CompLayer*      layer;       /* auto layer (nullptr once dropped)          */
    SkyWinPlacement place;       /* shared surface + client pid                */
    Window          win;         /* compositor window (static storage: stable) */
    const char*     title;       /* spawn title (string-literal lifetime)      */
    uint64_t        last_seq;    /* last observed client OUT_SEQ (frame ping)  */
    uint64_t        last_dirty_seq; /* last consumed client DIRTY_SEQ (row band) */
    uint64_t        cmd_seq;     /* last consumed client->WM command sequence  */

    /* ---- geometry / interactive resize ---- */
    uint32_t        bodyW, bodyH;    /* current body size (spawn size at first) */
    int32_t         bodyX, bodyY;    /* body top-left on the scanout            */
    uint32_t        paperRGB;        /* chrome paper colour                     */
    uint32_t*       rzSurf;          /* WM-owned resize surface (lazy, max size)*/
    int32_t         rzPitch;
    int32_t         rzRows;
    bool            resizing;        /* edge/corner drag in progress            */
    bool            maximized;       /* body stretched to the work area         */
    bool            pre_minimized_max; /* 最小化前的最大化态（恢复时还原）     */
    bool            pressMax;        /* maximize button armed                   */
    uint32_t        savedW, savedH;  /* geometry to restore from maximized      */
    int32_t         savedX, savedY;
    uint8_t         rzDir;           /* bit0 L, bit1 R, bit2 T, bit3 B          */
    int32_t         rsX, rsY, rsW, rsH, rsMX, rsMY;

    /* ---- Linux GUI（skygui）接入态（linux_gui.cpp 填充） -----------------
     * Linux 窗口复用本结构挂到通用 WM 链路；place.proto 恒为 0（无协议页
     * 握手）。下面这些字段只在 is_linux == true 时有效。 */
    bool            is_linux;
    uint32_t        linux_win_id;
    uint64_t        linux_surface_va;  /* 对端内容表面在 desktop 地址空间的 VA */
    uint32_t        linux_w, linux_h, linux_pitch;
    uint64_t        linux_last_seq;    /* 已消费的最近 commit_seq              */
    bool            linux_mirrored;    /* 首帧内容是否已镜像过                 */
    uint32_t        linux_buttons;     /* 上一次样本按键位图（边沿判定用）      */
    char            linux_title[48];    /* 标题自有拷贝（desc.title 寿命不保证） */
    char            title_buf[48];      /* 通用标题自有拷贝（异步 spawn 用）      */
};

/* ---- 异步 spawn 预加载 (性能: sys_load 不占 CPU0) ----
 * 运行期拉起应用时, 主循环只登记请求, 由专用线程在后台 CPU 上执行
 * sys_load(ELF+libsky 读盘/动态链接), 主循环每轮 poll 完成挂窗。
 * 返回 nullptr 的请求会经 wm_client_poll_spawns 在后续轮次完成。 */
void wm_client_enable_async_spawn(void);
void wm_client_poll_spawns (Compositor& comp, FrameBuffer* fb, bool* dirty);

WmClient* wm_client_spawn   (Compositor& comp, FrameBuffer* fb, const char* elf,
                             const char* title, uint32_t bodyW, uint32_t bodyH,
                             uint32_t paperRGB, uint32_t dx, uint32_t dy);
WmClient* wm_client_spawn_external(Compositor& comp, FrameBuffer* fb,
                                const char* title, uint32_t bodyW, uint32_t bodyH,
                                uint32_t paperRGB, uint32_t dx, uint32_t dy);

/* 挂载一个由 SSFL 桥枚举出来的 Linux 窗口：desktop 自有 surfW×surfH 阴影表面，
 * chrome 由 SkyPaintChromeSized 绘制；内容表面 / 协议页均不由外部进程共享。
 * 失败返回 nullptr（不登记 layer）。 */
WmClient* wm_client_attach_linux(Compositor& comp, FrameBuffer* fb,
                                uint32_t win_id, uint32_t pid,
                                uint32_t w, uint32_t h, uint32_t pitch,
                                uint64_t surface_va, const char* title,
                                uint32_t paperRGB, uint32_t dx, uint32_t dy);

/* 把 Linux 内容表面按 commit_seq / 脏带镜像到自有阴影表面的内容区。
 * 损伤行带并入 [*py0,*py1)，有变化时置 *dirty。seq 跳变或脏带非法时整窗镜像。 */
void wm_client_linux_mirror(WmClient* c, uint32_t commit_seq,
                            uint32_t dirty_y0, uint32_t dirty_y1,
                            int32_t* py0, int32_t* py1, bool* dirty);
WmClient* wm_client_hit     (int32_t x, int32_t y);  /* topmost client body at point */

/* ---- interactive resize (8 directions, same model as the console) -------
   The client surface is allocated once at spawn size, so a resized window is
   presented from a WM-owned surface: chrome is repainted at the new body size
   and the client bitmap is mirrored 1:1 (a smaller body crops it, a larger one
   leaves paper). Call order: edge_at() on press -> resize_begin() ->
   resize_drag() while held -> resize_end() on release. */
WmClient* wm_client_edge_at (int32_t x, int32_t y, uint8_t* dir_out);
void      wm_client_resize_begin(WmClient* c, int32_t mx, int32_t my, uint8_t dir);
void      wm_client_resize_drag (WmClient* c, int32_t mx, int32_t my,
                                 int32_t scrW, int32_t scrH, int32_t taskbarH,
                                 bool* dirty);
void      wm_client_resize_end  (WmClient* c, int32_t scrW, int32_t scrH,
                                 int32_t taskbarH, bool* dirty);
bool      wm_client_any_resize(void);

bool      wm_client_pressed (void);                  /* a client owns the press      */
void      wm_client_press   (Compositor& comp, WmClient* c, int32_t mx, int32_t my);
void      wm_client_release (Compositor& comp, int32_t mx, int32_t my,
                             int32_t scrW, int32_t scrH, int32_t taskbarH,
                             bool* dirty);
void      wm_client_drag_all(Compositor& comp, int32_t mx, int32_t my,
                             int32_t scrW, int32_t scrH, int32_t taskbarH);
bool      wm_client_any_drag(void);
/* 当前正在标题栏拖动中的客户端 (没有则 nullptr)。 */
WmClient* wm_client_dragging(void);
void      wm_clients_sweep  (Compositor& comp, bool* dirty);
/* 按 pid 立即摘除一个已退出子进程的窗口（内核 child-exit 事件消费者用）。
 * 找不到（已关闭/未知 pid）返回 false。 */
bool      wm_client_reap_pid(Compositor& comp, int32_t pid, bool* dirty);
/* Per-client frame ping: a client that renders continuously (DOOM) bumps
   OUT_SEQ in its protocol page; poll it every loop turn and mark the scene
   dirty so the compositor picks the new frame up immediately. */
/* py0/py1: 变了内容的客户端所占的**行带并集** (供局部合成);
   无变化时保持原值不变。 */
void      wm_clients_poll_output(bool* dirty, int32_t* py0, int32_t* py1);
int       wm_clients_new_frame(void);
void      wm_client_close   (Compositor& comp, WmClient* c);
/* 最小化：记录 pre_minimized_max（最小化前的最大化态）并隐藏窗口；
 * 不改 z 序（隐藏而已），恢复时由 restore() 重新置顶并按先态还原几何。 */
void      wm_client_minimize(Compositor& comp, WmClient* c);
/* 恢复：先按 pre_minimized_max 还原最大化几何（需要屏幕/任务栏尺寸），
 * 再 SetVisible(true) + RaiseWindow（恢复即置顶）。 */
void      wm_client_restore (Compositor& comp, WmClient* c,
                             int32_t scrW, int32_t scrH, int32_t taskbarH,
                             bool* dirty);
/* Maximize / restore for a generic client: the body is stretched to the work
   area and presented from the WM resize surface (the client bitmap is still
   mirrored 1:1, so this is "more room", not scaling). */
void      wm_client_toggle_max(WmClient* c, int32_t scrW, int32_t scrH,
                               int32_t taskbarH, bool* dirty);
/* 策略/主题切换后按新工作区重新摆放已最大化的客户端（不改变最大化状态）。 */
void      wm_client_apply_policy(WmClient* c, int32_t scrW, int32_t scrH,
                                 int32_t taskbarH, bool* dirty);

/* Enumeration used by taskbar drawing / focus routing. */
int       wm_client_count       (void);                 /* used slots              */
WmClient* wm_client_by_order    (int idx);              /* idx-th used client      */
WmClient* wm_client_top_visible (void);                 /* highest-z shown client  */
WmClient* wm_client_find_title  (const char* title);    /* first client by title   */
WmClient* wm_client_find_pid    (uint64_t pid);          /* first client by pid     */

/* Client -> WM one-shot command mailbox (settings/installer use it).
 * Returns 1 and fills out / cmd / arg if any client published a new command;
 * the command slot is cleared after consumption. */
int       wm_client_poll_command(WmClient** out, uint64_t* cmd,
                                 char* arg, uint32_t argCap);

/* ---- WM -> client 鼠标投递 (协议页 [16..20], 见 graphic/winstyle.h) ----
 * 只有指针**落在该客户端内容区 (body 减去标题栏/圆角行)** 时才写入, 坐标是
 * content-local; 不在内容区就什么都不写 —— 不做全局广播, 否则每个窗口都会
 * 收到不属于自己的点击。窗口被拖动/缩放/最大化后 bodyX/bodyY/bodyW/bodyH 是
 * 权威几何, 所以坐标换算天然跟随几何变化。
 * 返回 1 = 已投递, 0 = 指针不在内容区 (调用方不必日志)。 */
int       wm_client_push_mouse(WmClient* c, int32_t mx, int32_t my,
                               uint32_t buttons);
/* Repaint a client's chrome (title bar/border/paper/radius) with the current
 * runtime theme while preserving its content pixels; marks *dirty. */
void      wm_client_repaint_chrome(WmClient* c, bool* dirty);

#endif /* SYNTHESIZER_WM_CLIENT_H */