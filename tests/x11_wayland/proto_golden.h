//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
/* ============================================================================
 * proto_golden.h —— X11 / Wayland wire 协议常量与小端编码辅助（host 测试）。
 *
 * 本头不 include 任何服务端源码；下列常量与 SSFL/gui/x11/x11_demo.c、
 * SSFL/gui/wayland/wayland_demo.c 两端实现保持同一 ABI 口径，测试独立
 * 编码 golden 字节流并反向解码校验布局。
 * ==========================================================================*/
#ifndef PROTO_GOLDEN_H
#define PROTO_GOLDEN_H

#include <stdint.h>
#include <stddef.h>

/* -------------------------------------------------------------------------- */
/* Linux x86_64 系统调用号（与客户端一致）                                       */
/* -------------------------------------------------------------------------- */
#define HOST_NR_read          0u
#define HOST_NR_write         1u
#define HOST_NR_close         3u
#define HOST_NR_poll          7u
#define HOST_NR_socket        41u
#define HOST_NR_connect       42u
#define HOST_NR_sendmsg       46u
#define HOST_NR_ftruncate     77u
#define HOST_NR_mmap          9u
#define HOST_NR_munmap        11u
#define HOST_NR_memfd_create  319u

/* -------------------------------------------------------------------------- */
/* X11 Core 协议常量                                                            */
/* -------------------------------------------------------------------------- */
#define X11_OP_CREATE_WINDOW    1u
#define X11_OP_DESTROY_WINDOW   4u
#define X11_OP_MAP_WINDOW       8u
#define X11_OP_CREATE_GC        55u
#define X11_OP_PUT_IMAGE        72u

#define X11_EV_KEY_PRESS       2u
#define X11_EV_KEY_RELEASE      3u
#define X11_EV_BUTTON_PRESS     4u
#define X11_EV_BUTTON_RELEASE   5u
#define X11_EV_MOTION           6u
#define X11_EV_EXPOSE           12u
#define X11_EV_DESTROY_NOTIFY  17u

#define X11_CW_BACK_PIXEL       0x00000002u
#define X11_CW_BORDER_PIXEL     0x00000008u
#define X11_CW_EVENT_MASK       0x00000800u

#define X11_GC_FOREGROUND       0x00000004u
#define X11_GC_BACKGROUND       0x00000008u

#define X11_EVENT_KEY_PRESS     0x00000001u
#define X11_EVENT_KEY_RELEASE   0x00000002u
#define X11_EVENT_BUTTON_PRESS  0x00000004u
#define X11_EVENT_BUTTON_REL    0x00000008u
#define X11_EVENT_POINTER_MOT   0x00000040u
#define X11_EVENT_EXPOSURE      0x00080000u
#define X11_EVENT_STRUCTURE     0x00002000u

#define X11_Z_PIXMAP            2u
#define X11_DEPTH_24            24u

/* -------------------------------------------------------------------------- */
/* Wayland wire 常量                                                            */
/* -------------------------------------------------------------------------- */
#define WL_DISPLAY_ID           1u
#define WL_REGISTRY_ID          2u

#define WL_OP_DISPLAY_SYNC      0u
#define WL_OP_DISPLAY_GET_REG   1u
#define WL_OP_REGISTRY_BIND     0u
#define WL_OP_SHM_CREATE_POOL   0u
#define WL_OP_POOL_CREATE_BUF   0u
#define WL_OP_SURFACE_ATTACH    1u
#define WL_OP_SURFACE_DAMAGE    2u
#define WL_OP_SURFACE_FRAME     3u
#define WL_OP_SURFACE_COMMIT    6u
#define WL_OP_XDG_ACK_CONFIG    4u

#define WL_SHM_FORMAT_XRGB8888  1u

#define SOL_SOCKET_HOST         1u
#define SCM_RIGHTS_HOST         1u

/* 小端读写辅助 */
static inline void h_put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static inline void h_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)(v >> 24);
}

static inline uint16_t h_get_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t h_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* 测试断言计数 */
extern int g_checks;
extern int g_failures;

#define CHECK(cond, msg) do { \
    g_checks++; \
    if (!(cond)) { g_failures++; printf("FAIL: %s\n", msg); } \
} while (0)

#endif /* PROTO_GOLDEN_H */
