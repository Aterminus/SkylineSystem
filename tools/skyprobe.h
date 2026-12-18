// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/skyprobe.h —— QEMU 探针的公共骨架
 * ============================================================================
 * res/scripts/test/ 下 8 个门禁/探针共用同一套动作：起 QEMU（headless +
 * telnet monitor）、读串口日志、等标记、按出现次数等标记、归档致命日志、
 * 打印 PASS/FAIL 行。这里抽出来一份，探针本身只留各自的断言逻辑。
 *
 * 与原 Python 的一处有意差异：QEMU 默认从 PATH 找 `qemu-system-x86_64`
 * （原来硬编码 C:\Program Files\qemu\...）。要跑 Windows 版 QEMU 用 --qemu
 * 覆盖即可。
 * ==========================================================================*/
#ifndef _SKY_PROBE_H_
#define _SKY_PROBE_H_

#include "skyproc.h"
#include "skyregex.h"
#include "skytool.h"

#define SKY_QEMU_DEFAULT "qemu-system-x86_64"

/* ---- 串口日志 ------------------------------------------------------------ */

static char *sky_read_serial(const char *path)
{
    char *t = sky_read_text(path);
    return t ? t : sky_xstrdup("");
}

/* ---- 仓库根 -------------------------------------------------------------- */

static char *sky_repo_root(const char *argv0)
{
    /* 可执行文件在 <root>/tools/bin/，仓库根要往上退两级。 */
    char *exe = sky_abspath(argv0);
    char *dir = sky_dirname(exe);
    char *up2 = sky_path_join(dir, "../..");
    char *root = sky_path_normalize(up2);
    free(up2);
    free(exe);
    free(dir);
    return root;
}

/* ---- QEMU 参数 ----------------------------------------------------------- */

typedef struct {
    const char *qemu;
    const char *iso;
    const char *disk;
    const char *serial;
    int         port;
} sky_qemu_cfg_t;

/* 生成标准 headless QEMU 参数表（argv 以 NULL 结尾）。调用方负责 free。
 * monitor 用 telnet，磁盘挂 ide-hd。 */
static char **sky_qemu_args(const sky_qemu_cfg_t *c, int *argc_out)
{
    static char portbuf[32];
    static char monbuf[96];
    static char drivebuf[512];
    snprintf(portbuf, sizeof portbuf, "%d", c->port);
    snprintf(monbuf, sizeof monbuf, "telnet:127.0.0.1:%d,server,nowait", c->port);
    snprintf(drivebuf, sizeof drivebuf, "file=%s,if=none,id=drive0,format=raw", c->disk);

    char **v = (char **)sky_xmalloc(sizeof(char *) * 32);
    int n = 0;
    v[n++] = (char *)c->qemu;
    v[n++] = (char *)"-M";         v[n++] = (char *)"q35";
    v[n++] = (char *)"-cpu";       v[n++] = (char *)"max";
    v[n++] = (char *)"-m";         v[n++] = (char *)"2048M";
    v[n++] = (char *)"-smp";       v[n++] = (char *)"4";
    v[n++] = (char *)"-cdrom";     v[n++] = (char *)c->iso;
    v[n++] = (char *)"-serial";    v[n++] = sky_path_join("file:", c->serial);
    v[n++] = (char *)"-monitor";   v[n++] = monbuf;
    v[n++] = (char *)"-display";   v[n++] = (char *)"none";
    v[n++] = (char *)"-vga";       v[n++] = (char *)"std";
    v[n++] = (char *)"-no-reboot";
    v[n++] = (char *)"-no-shutdown";
    v[n++] = (char *)"-drive";     v[n++] = drivebuf;
    v[n++] = (char *)"-device";    v[n++] = (char *)"ide-hd,drive=drive0,bus=ide.0";
    v[n] = NULL;
    if (argc_out) *argc_out = n;
    return v;
}

/* ---- 等标记 -------------------------------------------------------------- */

/* 等 pattern 在串口里出现；超时或 QEMU 提前退出返回 0。last 可选，收到最后
 * 读到的串口全文（调用方 free）。 */
static int sky_wait_marker(const char *serial, const sky_rx_t *rx, double timeout,
                           sky_proc_t *proc, double poll, char **last)
{
    double end = sky_mono_sec() + timeout;
    char *txt = NULL;
    int ok = 0;
    while (sky_mono_sec() < end) {
        if (proc && sky_proc_exited(proc)) break;
        free(txt);
        txt = sky_read_serial(serial);
        if (sky_rx_search(rx, txt, NULL)) { ok = 1; break; }
        sky_sleep_sec(poll);
    }
    if (last) *last = txt;
    else free(txt);
    return ok;
}

/* 等 pattern 至少出现 want 次。 */
static int sky_wait_count(const char *serial, const sky_rx_t *rx, size_t want,
                          double timeout, sky_proc_t *proc, double poll,
                          char **last)
{
    double end = sky_mono_sec() + timeout;
    char *txt = NULL;
    int ok = 0;
    while (sky_mono_sec() < end) {
        if (proc && sky_proc_exited(proc)) break;
        free(txt);
        txt = sky_read_serial(serial);
        if (sky_rx_count(rx, txt) >= want) { ok = 1; break; }
        sky_sleep_sec(poll);
    }
    if (last) *last = txt;
    else free(txt);
    return ok;
}

/* ---- 归档致命日志 -------------------------------------------------------- */

/* 串口里出现致命标记时留一份不可变副本。
 * 规范路径每轮开头都会被截断，一次干净的 PASS 运行会把上一次 STALL / #PF
 * 的唯一证据悄悄毁掉（https://aterminus.github.io/docs/ 里记过一次）。所以要在任何后续运行之前归档。 */
static char *sky_archive_fatal(const char *serial, const sky_rx_t *fatal,
                               const char *tag)
{
    char *txt = sky_read_serial(serial);
    if (!fatal || !sky_rx_search(fatal, txt, NULL)) { free(txt); return NULL; }
    free(txt);

    char stamp[32];
    sky_timestamp(stamp, sizeof stamp);
    char name[256];
    snprintf(name, sizeof name, "%s_%s_%d.log", tag, stamp, (int)getpid());
    char *dir = sky_dirname(serial);
    char *dst = sky_path_join(dir, name);
    free(dir);
    if (sky_copy_file(serial, dst) != 0) { free(dst); return NULL; }
    printf("  FATAL SERIAL ARCHIVED: %s\n", dst);
    return dst;
}

/* ---- 报告 ---------------------------------------------------------------- */

typedef struct {
    int fail;
    int warn;
} sky_report_t;

static void sky_report(sky_report_t *r, const char *name, int ok,
                       const char *detail, int warn_only)
{
    const char *tag = ok ? "PASS" : (warn_only ? "WARN" : "FAIL");
    if (!ok) { if (warn_only) r->warn++; else r->fail++; }
    printf("  %-4s %-52s %s\n", tag, name, detail ? detail : "");
}

/* ---- QEMU 收尾 ----------------------------------------------------------- */

/* terminate -> 等 5s -> kill。 */
static void sky_qemu_stop(sky_proc_t *p)
{
    if (sky_proc_exited(p)) return;
    sky_sleep_sec(0.5);
    if (sky_proc_exited(p)) return;
    sky_proc_terminate(p);
    if (!sky_proc_wait(p, 5.0)) sky_proc_kill(p);
}

#endif /* _SKY_PROBE_H_ */
