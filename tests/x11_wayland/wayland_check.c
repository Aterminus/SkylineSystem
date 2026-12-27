//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
/* ============================================================================
 * wayland_check.c —— Wayland wire 编码 / SCM_RIGHTS cmsg / configure 事件
 * 字节级 golden 校验（host, libc）。
 *
 * 独立按 Wayland 协议规范编码 display/registry/pool 消息，按 x86_64 Linux
 * ABI 手工构造 msghdr/iovec/cmsghdr，并与宿主 libc 的 CMSG_* 宏、struct
 * 偏移交叉核对；常量口径与 wayland_demo.c 一致。
 * ==========================================================================*/
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include "proto_golden.h"

/* -------------------------------------------------------------------------- */
/* wl_display.get_registry / sync 消息头 golden                                */
/* -------------------------------------------------------------------------- */
static void check_display_requests(void)
{
    /* get_registry: obj=1, opcode=1, size=12, new_id=2 */
    uint8_t reg[12];
    size_t n = 0;
    h_put_u32(reg + n, WL_DISPLAY_ID); n += 4;
    h_put_u32(reg + n, (12u << 16) | WL_OP_DISPLAY_GET_REG); n += 4;
    h_put_u32(reg + n, WL_REGISTRY_ID); n += 4;

    CHECK(n == 12, "Wayland get_registry message size");
    CHECK(h_get_u32(reg + 0) == 1u, "Wayland get_registry object id");
    CHECK((h_get_u32(reg + 4) >> 16) == 12u, "Wayland get_registry size");
    CHECK((h_get_u32(reg + 4) & 0xFFFFu) == 1u, "Wayland get_registry opcode");
    CHECK(h_get_u32(reg + 8) == 2u, "Wayland get_registry new_id");

    /* sync: obj=1, opcode=0, size=12, new_id=3 */
    uint8_t sync[12];
    n = 0;
    h_put_u32(sync + n, WL_DISPLAY_ID); n += 4;
    h_put_u32(sync + n, (12u << 16) | WL_OP_DISPLAY_SYNC); n += 4;
    h_put_u32(sync + n, 3u); n += 4;
    CHECK((h_get_u32(sync + 4) & 0xFFFFu) == 0u, "Wayland sync opcode");
    CHECK(h_get_u32(sync + 8) == 3u, "Wayland sync new_id");
}

/* -------------------------------------------------------------------------- */
/* wl_registry.bind 消息：interface string 长度/对齐 golden                     */
/* -------------------------------------------------------------------------- */
static void check_registry_bind(void)
{
    const char *iface = "wl_compositor";
    uint32_t name = 1u, version = 1u, new_id = 4u;

    uint32_t slen = (uint32_t)strlen(iface) + 1u;   /* 含 NUL */
    uint32_t str_field = (slen + 3u) & ~3u;         /* 4 字节对齐字节区 */
    uint32_t size = 8u + 4u + 4u + str_field + 4u + 4u;

    uint8_t msg[64];
    memset(msg, 0, sizeof(msg));
    size_t n = 0;
    h_put_u32(msg + n, WL_REGISTRY_ID); n += 4;
    h_put_u32(msg + n, (size << 16) | WL_OP_REGISTRY_BIND); n += 4;
    h_put_u32(msg + n, name); n += 4;
    h_put_u32(msg + n, slen); n += 4;
    memcpy(msg + n, iface, strlen(iface)); n += strlen(iface);
    msg[n++] = 0;                                   /* NUL */
    while (n % 4u) msg[n++] = 0;                    /* pad */
    h_put_u32(msg + n, version); n += 4;
    h_put_u32(msg + n, new_id); n += 4;

    CHECK(slen == 14u, "Wayland bind string len incl NUL");
    CHECK(str_field == 16u, "Wayland bind string padded field");
    CHECK(size == 40u, "Wayland bind total size");
    CHECK(n == 40u, "Wayland bind encoded length");
    CHECK(h_get_u32(msg + 8) == name, "Wayland bind name");
    CHECK(h_get_u32(msg + 12) == slen, "Wayland bind interface len");
    CHECK(memcmp(msg + 16, iface, strlen(iface)) == 0,
          "Wayland bind interface bytes");
    CHECK(msg[16 + strlen(iface)] == 0, "Wayland bind interface NUL");
    CHECK(h_get_u32(msg + 32) == version, "Wayland bind version");
    CHECK(h_get_u32(msg + 36) == new_id, "Wayland bind new_id");
}

/* -------------------------------------------------------------------------- */
/* wl_shm.create_pool 消息体 + SCM_RIGHTS cmsg 布局（x86_64 Linux ABI）          */
/* -------------------------------------------------------------------------- */
static void check_create_pool_scm(void)
{
    uint32_t pool_id = 8u;
    uint32_t shm_size = 560u * 360u * 4u;
    int send_fd = 42;

    /* 消息体：obj=5, opcode=0, size=16, pool_id, size */
    uint8_t payload[16];
    size_t n = 0;
    h_put_u32(payload + n, 5u); n += 4;
    h_put_u32(payload + n, (16u << 16) | WL_OP_SHM_CREATE_POOL); n += 4;
    h_put_u32(payload + n, pool_id); n += 4;
    h_put_u32(payload + n, shm_size); n += 4;

    CHECK(n == 16, "Wayland create_pool payload size");
    CHECK(h_get_u32(payload + 8) == pool_id, "Wayland create_pool pool id");
    CHECK(h_get_u32(payload + 12) == shm_size, "Wayland create_pool shm size");
    CHECK(shm_size == 806400u, "Wayland shm size golden");

    /* cmsg：cmsghdr 16B + int fd 4B，CMSG_SPACE(4)=24B */
    CHECK(CMSG_LEN(sizeof(int)) == 20u, "libc CMSG_LEN(int) == 20");
    CHECK(CMSG_SPACE(sizeof(int)) == 24u, "libc CMSG_SPACE(int) == 24");

    uint8_t cmsg[24];
    memset(cmsg, 0, sizeof(cmsg));
    size_t cmsg_len = 16u + 4u;
    h_put_u32(cmsg + 0, (uint32_t)cmsg_len);
    h_put_u32(cmsg + 8, SOL_SOCKET_HOST);
    h_put_u32(cmsg + 12, SCM_RIGHTS_HOST);
    h_put_u32(cmsg + 16, (uint32_t)send_fd);

    CHECK(h_get_u32(cmsg + 0) == 20u, "SCM_RIGHTS cmsg_len");
    CHECK(h_get_u32(cmsg + 8) == SOL_SOCKET_HOST, "SCM_RIGHTS cmsg_level");
    CHECK(h_get_u32(cmsg + 12) == SCM_RIGHTS_HOST, "SCM_RIGHTS cmsg_type");
    CHECK((int)h_get_u32(cmsg + 16) == send_fd, "SCM_RIGHTS fd payload");

    /* msghdr 手工布局偏移与宿主 struct 交叉核对（x86_64） */
    CHECK(offsetof(struct msghdr, msg_name) == 0u, "msghdr msg_name off");
    CHECK(offsetof(struct msghdr, msg_namelen) == 8u, "msghdr msg_namelen off");
    CHECK(offsetof(struct msghdr, msg_iov) == 16u, "msghdr msg_iov off");
    CHECK(offsetof(struct msghdr, msg_iovlen) == 24u, "msghdr msg_iovlen off");
    CHECK(offsetof(struct msghdr, msg_control) == 32u, "msghdr msg_control off");
    CHECK(offsetof(struct msghdr, msg_controllen) == 40u,
          "msghdr msg_controllen off");
    CHECK(offsetof(struct msghdr, msg_flags) == 48u, "msghdr msg_flags off");
    CHECK(sizeof(struct iovec) == 16u, "struct iovec size 16");

    /* 系统调用号口径 */
    CHECK(HOST_NR_sendmsg == 46u, "sendmsg syscall nr");
    CHECK(HOST_NR_memfd_create == 319u, "memfd_create syscall nr");
    CHECK(HOST_NR_ftruncate == 77u, "ftruncate syscall nr");
    CHECK(HOST_NR_mmap == 9u, "mmap syscall nr");
}

/* -------------------------------------------------------------------------- */
/* xdg_toplevel.configure / xdg_surface.configure 事件解码 golden                */
/* -------------------------------------------------------------------------- */
static void check_configure_events(void)
{
    /* xdg_toplevel.configure: width i32, height i32, states array */
    uint8_t top[16];
    memset(top, 0, sizeof(top));
    h_put_u32(top + 0, 0x00000000u);   /* width 0 = 客户端偏好 */
    h_put_u32(top + 4, 0x00000000u);   /* height 0 */
    h_put_u32(top + 8, 0u);            /* states array len = 0 */
    /* array 4 字节对齐填充已由 memset 覆盖 */

    CHECK((int32_t)h_get_u32(top + 0) == 0, "toplevel configure width");
    CHECK((int32_t)h_get_u32(top + 4) == 0, "toplevel configure height");
    CHECK(h_get_u32(top + 8) == 0u, "toplevel configure states len");

    /* xdg_surface.configure: serial u32 */
    uint8_t surf[8];
    memset(surf, 0, sizeof(surf));
    h_put_u32(surf + 0, 0x2222u);
    CHECK(h_get_u32(surf + 0) == 0x2222u, "xdg_surface configure serial");
}

int wayland_check_run(void)
{
    check_display_requests();
    check_registry_bind();
    check_create_pool_scm();
    check_configure_events();
    return 0;
}
