//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
/* ============================================================================
 * x11_check.c —— X11 Core wire 编码/事件布局字节级 golden 校验（host, libc）。
 *
 * 独立按 X11 协议规范编码 Setup / CreateWindow / PutImage 请求头，按契约
 * 布局解码 Expose / ButtonPress 事件；常量口径与 x11_demo.c 一致。
 * ==========================================================================*/
#include <stdio.h>
#include <string.h>
#include "proto_golden.h"

/* -------------------------------------------------------------------------- */
/* Setup 请求（12 字节）golden                                                  */
/* -------------------------------------------------------------------------- */
static void check_setup_request(void)
{
    uint8_t req[12];
    memset(req, 0, sizeof(req));
    req[0] = 0x6C;                       /* 'l' little-endian */
    h_put_u16(req + 2, 11);              /* major version */
    h_put_u16(req + 4, 0);               /* minor version */
    h_put_u16(req + 6, 0);               /* auth proto name len */
    h_put_u16(req + 8, 0);               /* auth data len */

    static const uint8_t golden[12] = {
        0x6C, 0x00, 0x0B, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    CHECK(memcmp(req, golden, 12) == 0, "X11 setup request bytes");
    CHECK(req[0] == 0x6C, "X11 setup order byte");
    CHECK(h_get_u16(req + 2) == 11, "X11 setup major version");
}

/* -------------------------------------------------------------------------- */
/* CreateWindow 请求 golden（与客户端同一字段顺序/对齐）                          */
/* -------------------------------------------------------------------------- */
static void check_create_window(void)
{
    uint32_t wid = 0x02000001u;
    uint32_t parent = 0x00000020u;
    uint32_t event_mask = X11_EVENT_KEY_PRESS | X11_EVENT_KEY_RELEASE |
                          X11_EVENT_BUTTON_PRESS | X11_EVENT_BUTTON_REL |
                          X11_EVENT_POINTER_MOT | X11_EVENT_EXPOSURE |
                          X11_EVENT_STRUCTURE;
    uint32_t mask = X11_CW_BACK_PIXEL | X11_CW_BORDER_PIXEL | X11_CW_EVENT_MASK;

    uint8_t req[44];
    size_t n = 0;
    req[n++] = (uint8_t)X11_OP_CREATE_WINDOW;
    req[n++] = 0;
    h_put_u16(req + n, 11); n += 2;      /* 8 固定字 + 3 values */
    h_put_u32(req + n, wid); n += 4;
    h_put_u32(req + n, parent); n += 4;
    h_put_u16(req + n, 0); n += 2;       /* x */
    h_put_u16(req + n, 0); n += 2;       /* y */
    h_put_u16(req + n, 560); n += 2;     /* width */
    h_put_u16(req + n, 360); n += 2;     /* height */
    h_put_u16(req + n, 0);  n += 2;      /* border width */
    h_put_u16(req + n, 1);  n += 2;      /* class InputOutput */
    h_put_u32(req + n, 0);  n += 4;      /* visual CopyFromParent */
    h_put_u32(req + n, mask); n += 4;
    h_put_u32(req + n, 0xFF16223Eu); n += 4;  /* back pixel */
    h_put_u32(req + n, 0xFF3A5A7Au); n += 4;  /* border pixel */
    h_put_u32(req + n, event_mask); n += 4;

    CHECK(n == 44, "X11 CreateWindow total length");
    CHECK(req[0] == X11_OP_CREATE_WINDOW, "X11 CreateWindow opcode");
    CHECK(h_get_u16(req + 2) == 11, "X11 CreateWindow length words");
    CHECK(h_get_u32(req + 4) == wid, "X11 CreateWindow wid");
    CHECK(h_get_u32(req + 8) == parent, "X11 CreateWindow parent");
    CHECK(h_get_u16(req + 16) == 560, "X11 CreateWindow width");
    CHECK(h_get_u16(req + 18) == 360, "X11 CreateWindow height");
    CHECK(h_get_u16(req + 22) == 1, "X11 CreateWindow class");
    CHECK(h_get_u32(req + 28) == 0x80Au, "X11 CreateWindow value mask");
    CHECK(h_get_u32(req + 40) == event_mask, "X11 CreateWindow event mask");
    CHECK(event_mask == 0x8204Fu, "X11 event mask golden value");
}

/* -------------------------------------------------------------------------- */
/* PutImage 请求头 golden（280 x 32 半宽分条，数据 <=64KB）                       */
/* -------------------------------------------------------------------------- */
static void check_put_image(void)
{
    uint32_t drawable = 0x02000001u;
    uint32_t gc = 0x02000002u;
    uint16_t w = 280, h = 32;
    size_t data_bytes = (size_t)w * h * 4u;
    size_t data_words = (data_bytes + 3u) / 4u;
    uint16_t length = (uint16_t)(6u + data_words);

    uint8_t hdr[24];
    size_t n = 0;
    hdr[n++] = (uint8_t)X11_OP_PUT_IMAGE;
    hdr[n++] = X11_Z_PIXMAP;
    h_put_u16(hdr + n, length); n += 2;
    h_put_u32(hdr + n, drawable); n += 4;
    h_put_u32(hdr + n, gc); n += 4;
    h_put_u16(hdr + n, w); n += 2;
    h_put_u16(hdr + n, h); n += 2;
    h_put_u16(hdr + n, 0); n += 2;       /* x */
    h_put_u16(hdr + n, 0); n += 2;       /* y */
    hdr[n++] = 0;                        /* left pad */
    hdr[n++] = X11_DEPTH_24;             /* depth */
    h_put_u16(hdr + n, 0); n += 2;       /* pad */

    CHECK(n == 24, "X11 PutImage header length");
    CHECK(hdr[0] == X11_OP_PUT_IMAGE, "X11 PutImage opcode");
    CHECK(hdr[1] == X11_Z_PIXMAP, "X11 PutImage format");
    CHECK(data_bytes == 35840u, "X11 PutImage strip bytes <=64KB");
    CHECK(data_words == 8960u, "X11 PutImage data words");
    CHECK(length == 8966u, "X11 PutImage length words");
    CHECK(h_get_u16(hdr + 12) == w, "X11 PutImage width");
    CHECK(h_get_u16(hdr + 14) == h, "X11 PutImage height");
    CHECK(hdr[20] == 0, "X11 PutImage left pad");
    CHECK(hdr[21] == 24, "X11 PutImage depth");
}

/* -------------------------------------------------------------------------- */
/* Expose 事件 32 字节布局解码                                                  */
/* -------------------------------------------------------------------------- */
static void check_expose_event(void)
{
    uint8_t ev[32];
    memset(ev, 0, sizeof(ev));
    ev[0] = X11_EV_EXPOSE;
    ev[1] = 0;
    h_put_u16(ev + 2, 0x1234);
    h_put_u32(ev + 4, 0x00000020u);      /* window */
    h_put_u16(ev + 8, 8);                /* x */
    h_put_u16(ev + 10, 4);               /* y */
    h_put_u16(ev + 12, 560);              /* width */
    h_put_u16(ev + 14, 360);              /* height */
    h_put_u16(ev + 16, 1);               /* count */

    CHECK(ev[0] == 12, "X11 Expose type");
    CHECK(h_get_u16(ev + 2) == 0x1234, "X11 Expose sequence");
    CHECK(h_get_u32(ev + 4) == 0x20u, "X11 Expose window");
    CHECK(h_get_u16(ev + 8) == 8, "X11 Expose x");
    CHECK(h_get_u16(ev + 10) == 4, "X11 Expose y");
    CHECK(h_get_u16(ev + 12) == 560, "X11 Expose width");
    CHECK(h_get_u16(ev + 14) == 360, "X11 Expose height");
    CHECK(h_get_u16(ev + 16) == 1, "X11 Expose count");
}

/* -------------------------------------------------------------------------- */
/* ButtonPress 事件 32 字节布局解码                                              */
/* -------------------------------------------------------------------------- */
static void check_button_event(void)
{
    uint8_t ev[32];
    memset(ev, 0, sizeof(ev));
    ev[0] = X11_EV_BUTTON_PRESS;
    ev[1] = 1;                            /* button 1 left */
    h_put_u16(ev + 2, 0x0042);
    h_put_u32(ev + 4, 0x11223344u);      /* time */
    h_put_u32(ev + 8, 0x20u);            /* root */
    h_put_u32(ev + 12, 0x02000001u);     /* event window */
    h_put_u32(ev + 16, 0u);              /* child */
    h_put_u16(ev + 20, 100);             /* root x */
    h_put_u16(ev + 22, 80);              /* root y */
    h_put_u16(ev + 24, 10);              /* event x */
    h_put_u16(ev + 26, 20);              /* event y */
    h_put_u32(ev + 28, 0x100u);          /* state Button1Mask */

    CHECK(ev[0] == 4, "X11 ButtonPress type");
    CHECK(ev[1] == 1, "X11 ButtonPress detail");
    CHECK(h_get_u32(ev + 4) == 0x11223344u, "X11 ButtonPress time");
    CHECK(h_get_u32(ev + 12) == 0x02000001u, "X11 ButtonPress event window");
    CHECK((int16_t)h_get_u16(ev + 24) == 10, "X11 ButtonPress event x");
    CHECK((int16_t)h_get_u16(ev + 26) == 20, "X11 ButtonPress event y");
    CHECK(h_get_u32(ev + 28) == 0x100u, "X11 ButtonPress state");
}

int x11_check_run(void)
{
    check_setup_request();
    check_create_window();
    check_put_image();
    check_expose_event();
    check_button_event();
    return 0;
}
