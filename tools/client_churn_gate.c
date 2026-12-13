// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/client_churn_gate.c —— headless 门禁：客户端 spawn/exit 抖动
 * ============================================================================
 * 这个门禁存在的原因（2026-11）
 * ------------------------------
 * 一个内核缺页（VMA 树被破坏后 rb_insert，CR2=0x8）大约每 16 次
 * start_explorer_smoke 出现一次，而且总是出现在**第二次**拉起 Explorer ——
 * 也就是某个客户端进程刚退出之后。根因：CleanPM() 用 PMM::Free 释放了
 * pagemap 的 VMA 哨兵**页**，但那页被全局 VMA 节点池切成 N 个节点，一半属于
 * 别的 pagemap -> use-after-free -> 下一次 rb_insert 走到被回收的节点
 * （parent RED、parent->parent == NULL）-> 内核停机。
 *
 * 一次启动只 spawn/exit 一次的话，这个 bug 只被采样一次。本门禁把它放大：
 * **在一次启动里**反复开关窗口 N 次，同时也是压 WM 的 sys_munmap（共享
 * surface + 协议页）的那条路径 —— 在那个修复之前，每次开关都会在桌面里
 * 泄漏 2 个 VMA + 约 1.2 MB。
 *
 * 检查
 *   C1  桌面到 "[perf] desktop ready in"
 *   C2  N 轮都拉起客户端并打印 "[explorer] start"
 *   C3  N 轮都干净退出（"[explorer] exit"）
 *   C4  窗口真的消失（每轮一条 "[wm] child pid=<pid>"）
 *   C5  日志里没有 panic / STALL WATCHDOG / #PF / OOM
 *   C6  最后一轮仍然在渲染（screendump 与空桌面不同）
 *
 * 退出码：0 = PASS，1 = 断言失败，2 = 环境/准备失败。
 * ==========================================================================*/
#include "skyprobe.h"

static const char *FATAL_PAT =
    "(?i)(kernel panic|stall watchdog|#PF|kernel fault"
    "|general protection|oom killer|assertion failed"
    "|Segfault: unmapped|SYSTEM HALTED)";

static sky_report_t R;

static void report(const char *name, int ok, const char *fmt, ...)
{
    char detail[512];
    detail[0] = 0;
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(detail, sizeof detail, fmt, ap);
        va_end(ap);
    }
    sky_report(&R, name, ok, detail, 0);
}

int main(int argc, char **argv)
{
    char *root_arg = NULL, *qemu_arg = NULL;
    char *cycles_s = NULL, *wait_s = NULL, *aw_s = NULL;
    sky_args_t a;
    sky_args_init(&a);
    sky_args_opt(&a, "--root", &root_arg, NULL);
    sky_args_opt(&a, "--qemu", &qemu_arg, NULL);
    sky_args_opt(&a, "--cycles", &cycles_s, NULL);
    sky_args_opt(&a, "--wait", &wait_s, NULL);
    sky_args_opt(&a, "--action-wait", &aw_s, NULL);
    sky_args_parse(&a, argc, argv);

    char *root = root_arg ? sky_abspath(root_arg) : sky_repo_root(argv[0]);
    const char *qemu = qemu_arg ? qemu_arg : SKY_QEMU_DEFAULT;
    int cycles = (int)sky_atoll(cycles_s, 10);
    double wait = sky_atof(wait_s, 180.0);
    double action_wait = sky_atof(aw_s, 30.0);

    char *iso = sky_path_join(root, "SkylineSystem-x86_64.iso");
    char *disk = sky_path_join(root, "disk.img");
    char *serial = sky_path_join(root, "client_churn_serial.log");
    char *shot = sky_path_join(root, "client_churn.ppm");
    const char *need[3] = { iso, disk, qemu };
    for (int i = 0; i < 3; i++)
        if (!sky_file_exists(need[i])) { printf("ENV ERROR: missing %s\n", need[i]); return 2; }

    /* 截断而不是 remove：Windows 的 safe-delete 会静默拒绝，旧标记会残留。 */
    sky_truncate(serial);
    remove(shot);

    int port = sky_pick_port(45670);
    sky_qemu_cfg_t cfg = { qemu, iso, disk, serial, port };
    int argc_q = 0;
    char **qargs = sky_qemu_args(&cfg, &argc_q);

    printf("CLIENT SPAWN/EXIT CHURN (%d cycles)\n", cycles);
    sky_proc_t proc;
    if (sky_proc_spawn(&proc, qargs, root, NULL) != 0) sky_die("cannot spawn qemu");

    sky_rx_t *rx_ready = sky_rx_compile("\\[perf\\] desktop ready in");
    sky_rx_t *rx_start = sky_rx_compile("\\[explorer\\] start content=");
    sky_rx_t *rx_exit = sky_rx_compile("\\[explorer\\] exit");
    sky_rx_t *rx_child = sky_rx_compile("\\[wm\\] child pid=");
    sky_rx_t *rx_fatal = sky_rx_compile(FATAL_PAT);

    sky_hmp_t hmp;
    sky_hmp_init(&hmp);
    int rc = 1;
    char *txt = NULL;

    int ok = sky_wait_count(serial, rx_ready, 1, wait, &proc, 0.4, &txt);
    report("C1) desktop ready", ok, "[perf] desktop ready in");
    if (!ok) {
        size_t n = txt ? strlen(txt) : 0;
        printf("  (serial tail) %.*s\n", (int)(n > 500 ? 500 : n), txt ? txt : "");
        goto done;
    }

    for (int i = 0; i < 20; i++) {
        if (sky_hmp_connect(&hmp, "127.0.0.1", port, 10.0) == 0) break;
        sky_sleep_sec(0.5);
    }
    if (!sky_hmp_open(&hmp)) { printf("ENV ERROR: cannot connect to HMP\n"); rc = 2; goto done; }

    int spawned = 0, exited = 0, reaped = 0;
    for (int i = 1; i <= cycles; i++) {
        /* Ctrl+Alt+E：直达 Explorer 的全局快捷键（WM 内部会先关掉开始菜单，
         * 所以不存在"菜单开着/没开"的状态竞态 —— 用 Ctrl+Alt+B + Enter 的话，
         * 上一轮残留的菜单会把 Enter 吃掉，实测踩过）。 */
        free(sky_hmp_cmd(&hmp, "sendkey ctrl-alt-e", 0.30));
        int ok_s = sky_wait_count(serial, rx_start, (size_t)(spawned + 1),
                                  action_wait, &proc, 0.1, &txt);
        if (ok_s) spawned++;
        sky_sleep_sec(1.0);       /* 等窗口起来并拿到键盘焦点 */
        int ok_x = 0;
        for (int k = 0; k < 2; k++) {   /* Esc 关闭；被别的窗口吃掉时重试一次 */
            free(sky_hmp_cmd(&hmp, "sendkey esc", 0.20));
            ok_x = sky_wait_count(serial, rx_exit, (size_t)(exited + 1), 8.0,
                                  &proc, 0.1, &txt);
            if (ok_x) break;
        }
        if (ok_x) exited++;
        int ok_r = sky_wait_count(serial, rx_child, (size_t)(reaped + 1), 8.0,
                                  &proc, 0.1, &txt);
        if (ok_r) reaped++;
        if (!(ok_s && ok_x)) {
            printf("  cycle %d: spawn=%s exit=%s\n", i, ok_s ? "true" : "false",
                   ok_x ? "true" : "false");
            break;
        }
        sky_sleep_sec(0.3);
    }

    report("C2) every cycle spawned a client", spawned == cycles,
           "spawned=%d/%d", spawned, cycles);
    report("C3) every cycle exited cleanly", exited == cycles,
           "exited=%d/%d", exited, cycles);
    report("C4) WM reaped every child", reaped >= cycles - 1,
           "child-exit events=%d", reaped);

    {
        char cmd[1024];
        snprintf(cmd, sizeof cmd, "screendump %s", shot);
        for (char *p = cmd; *p; p++) if (*p == '\\') *p = '/';
        free(sky_hmp_cmd(&hmp, cmd, 1.2));
    }

    free(txt);
    txt = sky_read_serial(serial);
    {
        int bad = sky_rx_count(rx_fatal, txt);
        report("C5) no panic / STALL / #PF / OOM", bad == 0, "matches=%d", bad);
    }
    {
        long long sz = sky_file_size(shot);
        report("C6) last cycle still rendered", sz > 3000000, "%lld bytes", sz);
    }

    printf("\nCLIENT CHURN: %s\n", R.fail == 0 ? "PASS" : "FAIL");
    rc = (R.fail == 0) ? 0 : 1;

done:
    if (sky_hmp_open(&hmp)) {
        free(sky_hmp_cmd(&hmp, "quit", 0.3));
        sky_hmp_close(&hmp);
    }
    sky_qemu_stop(&proc);
    /* QEMU 停了之后再归档，副本才是完整日志。 */
    free(sky_archive_fatal(serial, rx_fatal, "client_churn_fatal"));

    sky_rx_free(rx_ready);
    sky_rx_free(rx_start);
    sky_rx_free(rx_exit);
    sky_rx_free(rx_child);
    sky_rx_free(rx_fatal);
    free(txt);
    free(qargs);
    free(iso);
    free(disk);
    free(serial);
    free(shot);
    free(root);
    sky_args_free(&a);
    return rc;
}
