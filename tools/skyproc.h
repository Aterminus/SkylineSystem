// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/skyproc.h —— 进程启停 + QEMU HMP 客户端（替代 subprocess / socket）
 * ============================================================================
 * 只用 POSIX：fork/exec、waitpid、socket。工具集在 WSL 里构建和运行，
 * 与仓库其余部分（make kernel 等）的构建环境一致。
 *
 * 与原 Python 脚本的一处有意差异：QEMU 默认从 PATH 找 `qemu-system-x86_64`
 * （原来是硬编码的 C:\Program Files\qemu\...）。要跑 Windows 版 QEMU 用
 * `--qemu /mnt/c/Program\ Files/qemu/qemu-system-x86_64.exe` 覆盖即可。
 * ==========================================================================*/
#ifndef _SKY_PROC_H_
#define _SKY_PROC_H_

/* sky_buf_t / sky_mono_sec / sky_sleep_sec / memset 都来自 skytool.h。 */
#include "skytool.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---- 进程 ---------------------------------------------------------------- */

typedef struct {
    pid_t pid;
    int   reaped;
    int   status;
} sky_proc_t;

static void sky_proc_init(sky_proc_t *p) { p->pid = -1; p->reaped = 0; p->status = 0; }

/* 启动子进程。argv 以 NULL 结尾；cwd 为 NULL 则继承当前目录；
 * stdout_path 非 NULL 时 stdout/stderr 一起重定向到该文件（"wb" 截断），
 * 否则丢弃（等价于 stdout=DEVNULL, stderr=STDOUT）。 */
int sky_proc_spawn(sky_proc_t *p, char *const argv[], const char *cwd,
                   const char *stdout_path)
{
    sky_proc_init(p);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (cwd && chdir(cwd) != 0) _exit(127);
        int fd;
        if (stdout_path) {
            fd = open(stdout_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd < 0) _exit(127);
        } else {
            fd = open("/dev/null", O_WRONLY);
            if (fd < 0) _exit(127);
        }
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        if (fd > STDERR_FILENO) close(fd);
        execvp(argv[0], argv);
        _exit(127);
    }
    p->pid = pid;
    return 0;
}

/* 非阻塞回收：已退出返回 1（status 填好），仍在跑返回 0。 */
int sky_proc_exited(sky_proc_t *p)
{
    if (p->reaped) return 1;
    if (p->pid <= 0) return 1;
    int st = 0;
    pid_t r = waitpid(p->pid, &st, WNOHANG);
    if (r == p->pid) { p->reaped = 1; p->status = st; return 1; }
    if (r < 0) { p->reaped = 1; p->status = -1; return 1; }
    return 0;
}

void sky_proc_terminate(sky_proc_t *p)
{
    if (!p->reaped && p->pid > 0) kill(p->pid, SIGTERM);
}

void sky_proc_kill(sky_proc_t *p)
{
    if (!p->reaped && p->pid > 0) kill(p->pid, SIGKILL);
}

/* 等最多 timeout 秒；回收成功返回 1。 */
int sky_proc_wait(sky_proc_t *p, double timeout)
{
    double end = sky_mono_sec() + timeout;
    while (sky_mono_sec() < end) {
        if (sky_proc_exited(p)) return 1;
        sky_sleep_sec(0.02);
    }
    return sky_proc_exited(p);
}

/* ---- 端口挑选 ------------------------------------------------------------ */
/* bind(0) 拿到的随机端口偶尔落在 Windows/Hyper-V 的保留段里：脚本能 bind
 * 成功，QEMU 的 inet_listen() 却会失败。所以必须再 bind + listen 复检一次。 */
int sky_pick_port(int fallback)
{
    for (int attempt = 0; attempt < 16; attempt++) {
        int s = socket(AF_INET, SOCK_STREAM, 0);
        if (s < 0) continue;
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        if (bind(s, (struct sockaddr *)&a, sizeof a) != 0) { close(s); continue; }
        socklen_t alen = sizeof a;
        if (getsockname(s, (struct sockaddr *)&a, &alen) != 0) { close(s); continue; }
        int cand = ntohs(a.sin_port);
        close(s);
        if (cand < 1024 || cand >= 49152) continue;

        int t = socket(AF_INET, SOCK_STREAM, 0);
        if (t < 0) continue;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons((uint16_t)cand);
        int ok = (bind(t, (struct sockaddr *)&a, sizeof a) == 0) &&
                 (listen(t, 1) == 0);
        close(t);
        if (ok) return cand;
    }
    return fallback;
}

/* ---- HMP telnet 客户端 --------------------------------------------------- */

typedef struct {
    int fd;
} sky_hmp_t;

static void sky_hmp_init(sky_hmp_t *h) { h->fd = -1; }

int sky_hmp_open(sky_hmp_t *h) { return h->fd >= 0; }

void sky_hmp_set_timeout(sky_hmp_t *h, double sec);

/* 连接 QEMU monitor。失败返回 -1。 */
int sky_hmp_connect(sky_hmp_t *h, const char *host, int port, double timeout)
{
    sky_hmp_init(h);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1) { close(fd); return -1; }

    struct timeval tv;
    tv.tv_sec = (time_t)timeout;
    tv.tv_usec = (suseconds_t)((timeout - (double)tv.tv_sec) * 1e6);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) { close(fd); return -1; }
    h->fd = fd;
    sky_hmp_set_timeout(h, 0.05);
    return 0;
}

void sky_hmp_set_timeout(sky_hmp_t *h, double sec)
{
    if (h->fd < 0) return;
    struct timeval tv;
    tv.tv_sec = (time_t)sec;
    tv.tv_usec = (suseconds_t)((sec - (double)tv.tv_sec) * 1e6);
    if (tv.tv_usec < 0) tv.tv_usec = 0;
    setsockopt(h->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(h->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

int sky_hmp_send_raw(sky_hmp_t *h, const void *p, size_t n)
{
    if (h->fd < 0) return -1;
    const char *b = (const char *)p;
    size_t sent = 0;
    while (sent < n) {
        ssize_t r = send(h->fd, b + sent, n - sent, MSG_NOSIGNAL);
        if (r <= 0) {
            if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                continue;
            return -1;
        }
        sent += (size_t)r;
    }
    return 0;
}

/* 发一条 HMP 命令（自动补 \r\n）。 */
int sky_hmp_send(sky_hmp_t *h, const char *cmd)
{
    sky_buf_t b;
    sky_buf_init(&b);
    sky_buf_puts(&b, cmd);
    sky_buf_puts(&b, "\r\n");
    int rc = sky_hmp_send_raw(h, b.p, b.len);
    sky_buf_free(&b);
    return rc;
}

/* 读到超时或 EOF，返回 malloc 的字符串（可能为空串）。 */
char *sky_hmp_drain(sky_hmp_t *h)
{
    sky_buf_t b;
    sky_buf_init(&b);
    if (h->fd < 0) return sky_buf_release(&b);
    char tmp[65536];
    for (;;) {
        ssize_t r = recv(h->fd, tmp, sizeof tmp, 0);
        if (r > 0) { sky_buf_put(&b, tmp, (size_t)r); continue; }
        if (r == 0) break;                       /* 对端关闭 */
        if (errno == EINTR) continue;
        break;                                   /* EAGAIN/EWOULDBLOCK = 超时 */
    }
    return sky_buf_release(&b);
}

/* 发命令 + 等 settle 秒 + 收干净。 */
char *sky_hmp_cmd(sky_hmp_t *h, const char *cmd, double settle)
{
    sky_hmp_send(h, cmd);
    if (settle > 0) sky_sleep_sec(settle);
    return sky_hmp_drain(h);
}

void sky_hmp_close(sky_hmp_t *h)
{
    if (h->fd >= 0) { close(h->fd); h->fd = -1; }
}

#endif /* _SKY_PROC_H_ */
