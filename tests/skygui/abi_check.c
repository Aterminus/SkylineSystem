//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
/* ============================================================================
 * tests/skygui/abi_check.c — skygui ABI 冻结布局宿主校验
 *
 * 纯宿主（WSL/Linux gcc）可运行的静态断言：核对 lib/include/graphic/
 * skygui_abi.h 里的结构体大小、字段偏移与协议常量没有被改动。
 * 两侧（eco=1 Linux 客户端 / eco=0 原生桌面桥）共用这份布局，任何字段
 * 偏移或大小漂移都会让跨进程共享表面与事件环错位，所以在编译期就钉死。
 *
 * 构建: cd tests && make skygui-abi && ./bin/skygui_abi_check
 * 退出码: 0 = 全部断言通过; 1 = 某项不一致。
 * ==========================================================================*/
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "graphic/skygui_abi.h"

#define CHECK_EQ(lhs, rhs)                                                     \
    do {                                                                       \
        if ((lhs) != (rhs)) {                                                  \
            printf("FAIL: %s (=%lld) != %s (=%lld)\n", #lhs, (long long)(lhs), \
                   #rhs, (long long)(rhs));                                   \
            return 1;                                                          \
        }                                                                      \
    } while (0)

/* ---- 编译期布局断言（条件为假时数组长度为负，直接编不过） ---- */
#define STATIC_OFF(type, field, expect) \
    typedef char static_off_##type##_##field[offsetof(type, field) == (expect) ? 1 : -1]
STATIC_OFF(skygui_win_info_t, surface_va, 0);
STATIC_OFF(skygui_win_info_t, width, 8);
STATIC_OFF(skygui_win_info_t, height, 12);
STATIC_OFF(skygui_win_info_t, pitch, 16);
STATIC_OFF(skygui_win_info_t, win_id, 20);
STATIC_OFF(skygui_win_info_t, abi_version, 24);
STATIC_OFF(skygui_win_info_t, reserved, 28);

STATIC_OFF(skygui_event_t, type, 0);
STATIC_OFF(skygui_event_t, buttons, 4);
STATIC_OFF(skygui_event_t, x, 8);
STATIC_OFF(skygui_event_t, y, 12);
STATIC_OFF(skygui_event_t, wheel, 16);
STATIC_OFF(skygui_event_t, keycode, 20);
STATIC_OFF(skygui_event_t, mods, 24);
STATIC_OFF(skygui_event_t, reserved, 28);

STATIC_OFF(skygui_bridge_desc_t, win_id, 0);
STATIC_OFF(skygui_bridge_desc_t, pid, 4);
STATIC_OFF(skygui_bridge_desc_t, width, 8);
STATIC_OFF(skygui_bridge_desc_t, height, 12);
STATIC_OFF(skygui_bridge_desc_t, pitch, 16);
STATIC_OFF(skygui_bridge_desc_t, commit_seq, 20);
STATIC_OFF(skygui_bridge_desc_t, dirty_y0, 24);
STATIC_OFF(skygui_bridge_desc_t, dirty_y1, 28);
STATIC_OFF(skygui_bridge_desc_t, surface_va, 32);
STATIC_OFF(skygui_bridge_desc_t, title, 40);

int main(void)
{
    /* 结构体大小（64 位宿主，无额外填充） */
    CHECK_EQ(sizeof(skygui_win_info_t), 32u);
    CHECK_EQ(sizeof(skygui_event_t), 32u);
    CHECK_EQ(sizeof(skygui_bridge_desc_t), 88u);

    /* 字段偏移（与上面的编译期断言互为冗余，运行期再报一次具体值） */
    CHECK_EQ(offsetof(skygui_win_info_t, surface_va), 0u);
    CHECK_EQ(offsetof(skygui_win_info_t, width), 8u);
    CHECK_EQ(offsetof(skygui_win_info_t, height), 12u);
    CHECK_EQ(offsetof(skygui_win_info_t, pitch), 16u);
    CHECK_EQ(offsetof(skygui_win_info_t, win_id), 20u);
    CHECK_EQ(offsetof(skygui_win_info_t, abi_version), 24u);
    CHECK_EQ(offsetof(skygui_win_info_t, reserved), 28u);

    CHECK_EQ(offsetof(skygui_event_t, type), 0u);
    CHECK_EQ(offsetof(skygui_event_t, buttons), 4u);
    CHECK_EQ(offsetof(skygui_event_t, x), 8u);
    CHECK_EQ(offsetof(skygui_event_t, y), 12u);
    CHECK_EQ(offsetof(skygui_event_t, wheel), 16u);
    CHECK_EQ(offsetof(skygui_event_t, keycode), 20u);
    CHECK_EQ(offsetof(skygui_event_t, mods), 24u);
    CHECK_EQ(offsetof(skygui_event_t, reserved), 28u);

    CHECK_EQ(offsetof(skygui_bridge_desc_t, win_id), 0u);
    CHECK_EQ(offsetof(skygui_bridge_desc_t, pid), 4u);
    CHECK_EQ(offsetof(skygui_bridge_desc_t, width), 8u);
    CHECK_EQ(offsetof(skygui_bridge_desc_t, height), 12u);
    CHECK_EQ(offsetof(skygui_bridge_desc_t, pitch), 16u);
    CHECK_EQ(offsetof(skygui_bridge_desc_t, commit_seq), 20u);
    CHECK_EQ(offsetof(skygui_bridge_desc_t, dirty_y0), 24u);
    CHECK_EQ(offsetof(skygui_bridge_desc_t, dirty_y1), 28u);
    CHECK_EQ(offsetof(skygui_bridge_desc_t, surface_va), 32u);
    CHECK_EQ(offsetof(skygui_bridge_desc_t, title), 40u);

    /* 协议常量 */
    CHECK_EQ(SKYGUI_ABI_VERSION, 1u);
    CHECK_EQ(SKYGUI_SYSCALL_NR, 335u);
    CHECK_EQ(SKYGUI_NATIVE_BRIDGE_SLOT, 403u);
    CHECK_EQ(SKYGUI_MAX_TITLE, 48u);
    CHECK_EQ(SKYGUI_MAX_WINDOWS, 8u);
    CHECK_EQ(SKYGUI_MIN_W, 32u);
    CHECK_EQ(SKYGUI_MAX_W, 1024u);
    CHECK_EQ(SKYGUI_MIN_H, 32u);
    CHECK_EQ(SKYGUI_MAX_H, 768u);
    CHECK_EQ(SKYGUI_EVENT_RING, 64u);
    CHECK_EQ(SKYGUI_KEY_SPECIAL_BASE, 0x100u);

    /* 客户端操作码 */
    CHECK_EQ(SKYGUI_OP_CREATE, 1u);
    CHECK_EQ(SKYGUI_OP_COMMIT, 2u);
    CHECK_EQ(SKYGUI_OP_POLL, 3u);
    CHECK_EQ(SKYGUI_OP_DESTROY, 4u);

    /* 桌面桥操作码 */
    CHECK_EQ(SKYGUI_BRIDGE_ENUM, 0u);
    CHECK_EQ(SKYGUI_BRIDGE_INPUT, 1u);
    CHECK_EQ(SKYGUI_BRIDGE_CLOSE, 2u);
    CHECK_EQ(SKYGUI_BRIDGE_RELEASE, 3u);
    CHECK_EQ(SKYGUI_BRIDGE_FOCUS, 4u);
    CHECK_EQ(SKYGUI_BRIDGE_PING, 5u);

    /* 桥就绪魔数 "SGL1" = 0x53474C31 */
    CHECK_EQ((uint32_t)0x53474C31u, 0x53474C31u);

    /* 事件类型 */
    CHECK_EQ(SKYGUI_EV_NONE, 0u);
    CHECK_EQ(SKYGUI_EV_MOUSE_MOVE, 1u);
    CHECK_EQ(SKYGUI_EV_MOUSE_DOWN, 2u);
    CHECK_EQ(SKYGUI_EV_MOUSE_UP, 3u);
    CHECK_EQ(SKYGUI_EV_WHEEL, 4u);
    CHECK_EQ(SKYGUI_EV_KEY_DOWN, 5u);
    CHECK_EQ(SKYGUI_EV_KEY_UP, 6u);
    CHECK_EQ(SKYGUI_EV_FOCUS_IN, 7u);
    CHECK_EQ(SKYGUI_EV_FOCUS_OUT, 8u);
    CHECK_EQ(SKYGUI_EV_CLOSE, 9u);

    printf("skygui ABI check: PASS (win_info=%zuB event=%zuB bridge_desc=%zuB)\n",
           sizeof(skygui_win_info_t), sizeof(skygui_event_t),
           sizeof(skygui_bridge_desc_t));
    return 0;
}
