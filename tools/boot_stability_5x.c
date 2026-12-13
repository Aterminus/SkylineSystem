// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/boot_stability_5x.c —— headless 门禁：把 ISO 启 N 次，每次都要出现
 *                                "[perf] desktop ready in"
 * ============================================================================
 * 为什么需要它：2026-11 那个 bug 是**概率性**启动挂起 —— /mp/libsky.so
 * （1,032,200 B，启动过程中最大的单次读）读短/读失败会产出 "bad ELF header"，
 * 桌面进程加载失败，屏幕停在壁纸上。这类 bug 只能靠重复证据关掉。
 *
 * 每次启动检查：
 *   * --wait 秒内出现 "[perf] desktop ready in"
 *   * 没有 "[dynlink] ... bad ELF header" / "prepare failed"
 *   * 没有 "[elfimg] short read"（那是重试路径，干净启动不该走）
 *   * 没有 kernel panic / STALL WATCHDOG / #PF
 *
 * 退出码：0 = 全部 ready，1 = 至少一次失败，2 = 环境错误。
 * ==========================================================================*/
#include "skyprobe.h"

/* (?i)(bad ELF header|prepare failed|\[elfimg\] short read|kernel panic
 *      |stall watchdog|#PF|oom killer|assertion failed) */
static const char *BAD_PAT =
    "(?i)(bad ELF header|prepare failed|\\[elfimg\\] short read"
    "|kernel panic|stall watchdog|#PF|oom killer|assertion failed)";

static int one_boot(int idx, const char *qemu, const char *iso, const char *disk,
                    const char *root, double wait, char *detail, size_t dlen)
{
    char name[64];
    snprintf(name, sizeof name, "boot_stability_%d.log", idx);
    char *serial = sky_path_join(root, name);
    remove(serial);

    int port = sky_pick_port(45670);
    sky_qemu_cfg_t cfg = { qemu, iso, disk, serial, port };
    int argc = 0;
    char **qargs = sky_qemu_args(&cfg, &argc);

    double t0 = sky_mono_sec();
    sky_proc_t proc;
    if (sky_proc_spawn(&proc, qargs, root, NULL) != 0) sky_die("cannot spawn qemu");

    sky_rx_t *ready = sky_rx_compile("\\[perf\\] desktop ready in");
    sky_rx_t *ready_ms = sky_rx_compile("\\[perf\\] desktop ready in ([0-9]+)ms");
    sky_rx_t *bad = sky_rx_compile(BAD_PAT);

    int ok = 0;
    detail[0] = 0;
    double end = t0 + wait;
    while (sky_mono_sec() < end) {
        if (sky_proc_exited(&proc)) { snprintf(detail, dlen, "QEMU exited"); break; }
        char *txt = sky_read_serial(serial);
        int hit = sky_rx_search(ready, txt, NULL);
        free(txt);
        if (hit) { ok = 1; break; }
        sky_sleep_sec(0.5);
    }

    char *txt = sky_read_serial(serial);
    if (ok && sky_rx_search(bad, txt, NULL)) {
        ok = 0;
        /* 把命中的标记原样列出来（最多 6 个） */
        sky_buf_t b;
        sky_buf_init(&b);
        size_t len = strlen(txt), off = 0;
        sky_strset_t seen;
        sky_strset_init(&seen);
        int shown = 0;
        while (off <= len && shown < 6) {
            sky_rx_match_t m;
            if (!sky_rx_search_len(bad, txt + off, len - off, &m)) break;
            char *g = sky_rx_group(txt + off, &m, 1);
            if (g && sky_strset_add(&seen, g)) {
                if (b.len) sky_buf_puts(&b, ",");
                sky_buf_puts(&b, g);
                shown++;
            }
            free(g);
            off += (m.end > 0) ? (size_t)m.end : 1;
        }
        snprintf(detail, dlen, "markers: %s", b.p ? b.p : "");
        sky_buf_free(&b);
        sky_strset_free(&seen);
    }
    if (ok) {
        sky_rx_match_t m;
        const char *ms = "?";
        char msbuf[32];
        if (sky_rx_search(ready_ms, txt, &m)) {
            char *g = sky_rx_group(txt, &m, 1);
            if (g) { snprintf(msbuf, sizeof msbuf, "%s", g); ms = msbuf; free(g); }
        }
        snprintf(detail, dlen, "ready in %sms, %.1fs wall", ms, sky_mono_sec() - t0);
    } else if (!detail[0]) {
        snprintf(detail, dlen, "timeout after %.0fs", sky_mono_sec() - t0);
    }
    free(txt);

    if (!sky_proc_exited(&proc)) {
        sky_proc_terminate(&proc);
        if (!sky_proc_wait(&proc, 5.0)) sky_proc_kill(&proc);
    }
    sky_sleep_sec(1.0);   /* 让 QEMU 释放 disk.img 再启下一次 */

    sky_rx_free(ready);
    sky_rx_free(ready_ms);
    sky_rx_free(bad);
    free(qargs);
    free(serial);
    return ok;
}

int main(int argc, char **argv)
{
    char *root_arg = NULL, *qemu_arg = NULL;
    char *runs_s = NULL, *wait_s = NULL;
    sky_args_t a;
    sky_args_init(&a);
    sky_args_opt(&a, "--root", &root_arg, NULL);
    sky_args_opt(&a, "--qemu", &qemu_arg, NULL);
    sky_args_opt(&a, "--runs", &runs_s, NULL);
    sky_args_opt(&a, "--wait", &wait_s, NULL);
    sky_args_parse(&a, argc, argv);

    char *root = root_arg ? sky_abspath(root_arg) : sky_repo_root(argv[0]);
    const char *qemu = qemu_arg ? qemu_arg : SKY_QEMU_DEFAULT;
    int runs = (int)sky_atoll(runs_s, 5);
    double wait = sky_atof(wait_s, 120.0);

    char *iso = sky_path_join(root, "SkylineSystem-x86_64.iso");
    char *disk = sky_path_join(root, "disk.img");
    const char *need[3] = { iso, disk, qemu };
    for (int i = 0; i < 3; i++) {
        if (!sky_file_exists(need[i])) {
            printf("ENV ERROR: missing %s\n", need[i]);
            return 2;
        }
    }

    printf("BOOT STABILITY (%d runs)\n", runs);
    int fails = 0;
    for (int i = 1; i <= runs; i++) {
        char detail[512];
        int ok = one_boot(i, qemu, iso, disk, root, wait, detail, sizeof detail);
        if (!ok) fails++;
        printf("  %-4s boot #%d  %s\n", ok ? "PASS" : "FAIL", i, detail);
    }
    printf("BOOT STABILITY: %s (%d/%d ready)\n",
           fails == 0 ? "PASS" : "FAIL", runs - fails, runs);

    free(iso);
    free(disk);
    free(root);
    sky_args_free(&a);
    return fails == 0 ? 0 : 1;
}
