// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/qemu_monitor.c —— 极简 QEMU monitor（telnet）客户端
 * ============================================================================
 * 等提示符、发命令、把回显打到 stdout。
 *
 * 用法：qemu_monitor <host> <port> cmd1 [cmd2 ...]
 * ==========================================================================*/
#include "skytool.h"
#include "skyproc.h"

/* 读到出现 token 为止（或超时）。返回累计收到的字节数。 */
static size_t recv_until(sky_hmp_t *h, const char *token, double timeout,
                         sky_buf_t *buf)
{
    double end = sky_mono_sec() + timeout;
    size_t before = buf->len;
    while (sky_mono_sec() < end) {
        sky_hmp_set_timeout(h, 1.0);
        char tmp[4096];
        ssize_t r = recv(h->fd, tmp, sizeof tmp, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            continue;   /* EAGAIN = 1s 超时，继续等 */
        }
        if (r == 0) break;
        sky_buf_put(buf, tmp, (size_t)r);
        if (strstr(buf->p ? buf->p : "", token)) break;
    }
    return buf->len - before;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s <host> <port> cmd1 [cmd2 ...]\n", argv[0]);
        return 2;
    }
    const char *host = argv[1];
    int port = (int)sky_atoll(argv[2], 0);
    if (port <= 0) sky_die("bad port: %s", argv[2]);

    sky_hmp_t h;
    if (sky_hmp_connect(&h, host, port, 10.0) != 0)
        sky_die("cannot connect to %s:%d", host, port);

    sky_buf_t out;
    sky_buf_init(&out);
    recv_until(&h, "(qemu)", 20.0, &out);

    for (int i = 3; i < argc; i++) {
        sky_hmp_send(&h, argv[i]);
        recv_until(&h, "(qemu)", 30.0, &out);
        sky_sleep_sec(0.5);
    }
    sky_hmp_close(&h);

    if (out.p) fwrite(out.p, 1, out.len, stdout);
    sky_buf_free(&out);
    return 0;
}
