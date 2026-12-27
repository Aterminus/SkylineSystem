//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
/* ============================================================================
 * skygui_abi.h —— SkylineSystem "Linux GUI on desktop" 协议 ABI v1
 * ----------------------------------------------------------------------------
 * Linux ABI（eco=1，SSFL）用户程序通过自定义 Linux 系统调用号 335 创建/绘制/
 * 接收输入的桌面窗口；Skyline 原生 desktop（eco=0）通过原生动态槽 403 枚举
 * 并合成这些窗口。两侧共用本头文件的常量与结构布局（纯 C ABI，指针/整数
 * 宽度固定，禁止引入 libc 依赖）。
 *
 * 像素格式：32-bit ARGB8888，内存字节序小端 0xAARRGGBB，pitch = width * 4。
 * 坐标：窗口内容区局部坐标，原点在内容区左上角，单位为像素。
 * ==========================================================================*/
#ifndef SKYGUI_ABI_H
#define SKYGUI_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SKYGUI_ABI_VERSION        1u
#define SKYGUI_SYSCALL_NR         335u   /* Linux 行号段空洞 335..423 中的首号 */
#define SKYGUI_NATIVE_BRIDGE_SLOT 403u   /* eco=0 动态槽 128..511（SSFL 导出）  */

#define SKYGUI_MAX_TITLE          48u
#define SKYGUI_MAX_WINDOWS        8u     /* 系统同时在册的 Linux GUI 窗口上限 */
#define SKYGUI_MIN_W              32u
#define SKYGUI_MAX_W              1024u
#define SKYGUI_MIN_H              32u
#define SKYGUI_MAX_H              768u
#define SKYGUI_EVENT_RING         64u    /* 每窗口事件环容量（2 的幂）         */
#define SKYGUI_KEY_SPECIAL_BASE   0x100u /* >= 此值为下方功能键编码           */
#define SKYGUI_KEY_LEFT           (SKYGUI_KEY_SPECIAL_BASE + 0u)
#define SKYGUI_KEY_UP             (SKYGUI_KEY_SPECIAL_BASE + 1u)
#define SKYGUI_KEY_RIGHT          (SKYGUI_KEY_SPECIAL_BASE + 2u)
#define SKYGUI_KEY_DOWN           (SKYGUI_KEY_SPECIAL_BASE + 3u)
#define SKYGUI_KEY_ENTER          (SKYGUI_KEY_SPECIAL_BASE + 4u)
#define SKYGUI_KEY_ESC            (SKYGUI_KEY_SPECIAL_BASE + 5u)
#define SKYGUI_KEY_BACKSPACE      (SKYGUI_KEY_SPECIAL_BASE + 6u)
#define SKYGUI_KEY_TAB            (SKYGUI_KEY_SPECIAL_BASE + 7u)
#define SKYGUI_KEY_DELETE         (SKYGUI_KEY_SPECIAL_BASE + 8u)
#define SKYGUI_KEY_HOME           (SKYGUI_KEY_SPECIAL_BASE + 9u)
#define SKYGUI_KEY_END            (SKYGUI_KEY_SPECIAL_BASE + 10u)

/* ---- Linux 客户端系统调用 skygui_ctl(op, a1..a5) -------------------------
 * 返回：>=0 成功（语义见各 op），<0 为负 errno（Linux 约定）。
 * 统一在 SSFL 内做用户指针校验（CopyFromUser/CopyToUser 或等价检查）。 */
enum skygui_client_op {
    SKYGUI_OP_CREATE  = 1, /* a1=width, a2=height, a3=user ptr skygui_win_info,
                            * a4=user ptr NUL 结尾标题（可为 0）; ret=0。
                            * 成功时 info 填 surface_va/width/height/pitch/win_id。*/
    SKYGUI_OP_COMMIT  = 2, /* a1=win_id, a2=dirty_y0, a3=dirty_y1(不含);
                            * y0==y1==0 表示整窗脏；ret=0。*/
    SKYGUI_OP_POLL    = 3, /* a1=win_id, a2=user ptr skygui_event; 非阻塞。
                            * 有事件 ret=1（写回事件），无事件 ret=0。*/
    SKYGUI_OP_DESTROY = 4, /* a1=win_id; ret=0。窗口与映射由 SSFL 回收。 */
};

typedef struct skygui_win_info {
    uint64_t surface_va;  /* 客户端地址空间内可写的 ARGB8888 内容表面 */
    uint32_t width;       /* 像素宽 */
    uint32_t height;      /* 像素高 */
    uint32_t pitch;       /* 每行字节数 = width * 4 */
    uint32_t win_id;      /* 窗口句柄（1..SKYGUI_MAX_WINDOWS），0 非法 */
    uint32_t abi_version; /* = SKYGUI_ABI_VERSION */
    uint32_t reserved;    /* 置 0 */
} skygui_win_info_t;

/* 客户端事件类型（desktop -> 客户端） */
#define SKYGUI_EV_NONE       0u
#define SKYGUI_EV_MOUSE_MOVE 1u
#define SKYGUI_EV_MOUSE_DOWN 2u
#define SKYGUI_EV_MOUSE_UP   3u
#define SKYGUI_EV_WHEEL      4u
#define SKYGUI_EV_KEY_DOWN   5u
#define SKYGUI_EV_KEY_UP     6u
#define SKYGUI_EV_FOCUS_IN   7u
#define SKYGUI_EV_FOCUS_OUT  8u
#define SKYGUI_EV_CLOSE      9u

/* 鼠标按键位图（skygui_event.buttons） */
#define SKYGUI_BTN_LEFT   0x1u
#define SKYGUI_BTN_RIGHT  0x2u
#define SKYGUI_BTN_MIDDLE 0x4u

/* 修饰键位图（skygui_event.mods） */
#define SKYGUI_MOD_SHIFT 0x1u
#define SKYGUI_MOD_CTRL  0x2u
#define SKYGUI_MOD_ALT   0x4u

typedef struct skygui_event {
    uint32_t type;     /* SKYGUI_EV_* */
    uint32_t buttons;  /* 当前按下的鼠标键位图（MOUSE_MOVE/DOWN/UP 有效） */
    int32_t  x;        /* 内容区局部 X（鼠标事件有效；键盘为 0） */
    int32_t  y;        /* 内容区局部 Y */
    int32_t  wheel;    /* 滚轮档数（正 = 向下/远离用户） */
    uint32_t keycode;  /* 可打印 ASCII 或 SKYGUI_KEY_* 特殊键 */
    uint32_t mods;     /* SKYGUI_MOD_* 位图 */
    uint32_t reserved; /* 置 0 */
} skygui_event_t;

/* ---- 原生桌面 -> SSFL 桥（syscall(403, op, a1, a2, a3, ...)） ------------
 * 仅 eco=0 受信桌面进程（desktop）调用；当前进程即调用方。
 * 返回值：>=0 成功数量/0，<0 负 errno（-EPERM 非受信/-EINVAL/-ENOENT）。 */
enum skygui_bridge_op {
    SKYGUI_BRIDGE_ENUM    = 0, /* a1=user ptr skygui_bridge_desc 数组, a2=cap。
                                * 首次枚举时 SSFL 把各窗口内容表面映射进调用方
                                * 地址空间并填 surface_va（失败置 0）；ret=写入条数。*/
    SKYGUI_BRIDGE_INPUT   = 1, /* a1=win_id, a2=user ptr const skygui_event。
                                * 桌面把鼠标/键盘事件压入窗口事件环；环满丢最旧。*/
    SKYGUI_BRIDGE_CLOSE   = 2, /* a1=win_id：投递 SKYGUI_EV_CLOSE 请求客户端退出。*/
    SKYGUI_BRIDGE_RELEASE = 3, /* a1=win_id：强制回收窗口（进程已死后的清理）。*/
    SKYGUI_BRIDGE_FOCUS   = 4, /* a1=win_id, a2=1/0：投递 FOCUS_IN/OUT 事件。*/
    SKYGUI_BRIDGE_PING    = 5, /* a1=user ptr uint32_t out：返回 0x53474C31
                                * ("SGL1")，用于探测 SSFL GUI 桥是否就绪。*/
};

typedef struct skygui_bridge_desc {
    uint32_t win_id;      /* 1..SKYGUI_MAX_WINDOWS */
    uint32_t pid;         /* 属主 Linux 进程 pid */
    uint32_t width;       /* 内容宽（像素） */
    uint32_t height;      /* 内容高（像素） */
    uint32_t pitch;       /* 内容行跨度（字节 = width*4） */
    uint32_t commit_seq;  /* 客户端每次 COMMIT +1；0 表示从未提交 */
    uint32_t dirty_y0;    /* 最近一次 COMMIT 的脏带 y0（含） */
    uint32_t dirty_y1;    /* 最近一次 COMMIT 的脏带 y1（不含） */
    uint64_t surface_va;  /* 调用方（desktop）地址空间内映射的内容表面；未映射 0 */
    char     title[SKYGUI_MAX_TITLE]; /* NUL 结尾窗口标题 */
} skygui_bridge_desc_t;

#ifdef __cplusplus
}
#endif

#endif /* SKYGUI_ABI_H */