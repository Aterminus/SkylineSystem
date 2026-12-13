// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/dosvm_trip_gate.c —— 可逆 IA-32e 退出的 QEMU 门禁
 * ============================================================================
 * 证明（或证伪）某个 AP 真的离开 x86_64、在实模式里跑了一段 16 位 DOS
 * payload、再回到长模式，同时 BSP + 桌面照常运行。证据全部来自串口日志，
 * 不是读代码推出来的：
 *
 *     [dosvm] ready: blob=... @0x70000 ...      (dosvm 组件 init)
 *     [dosvm] dynlink: inject ... rc=0          (DynModule pmm/acpi 注入)
 *     [dosvm] trip begin: cpu=N ...             (syscall 211 -> 0xF0 IPI)
 *     [dosvm] trip OK: cpu=N gen=... trips=...  (返回了，magic 对上)
 *     [dos] init: ...                           (L3 窗口客户端拉起)
 *
 * 实模式窗口里的三重故障会表现为 QEMU 复位或第二次启动横幅，两者都判 FAIL。
 *
 * 用法：
 *   dosvm_trip_gate
 *   dosvm_trip_gate --wait 90 --no-trigger
 * ==========================================================================*/
#include "skyprobe.h"

int main(int argc, char **argv)
{
    char *qemu_arg = NULL, *iso_arg = NULL, *disk_arg = NULL;
    char *wait_s = NULL, *serial_arg = NULL, *shot_arg = NULL;
    int no_trigger = 0, dump_shadow = 0;
    sky_args_t a;
    sky_args_init(&a);
    sky_args_opt(&a, "--qemu", &qemu_arg, NULL);
    sky_args_opt(&a, "--iso", &iso_arg, NULL);
    sky_args_opt(&a, "--disk", &disk_arg, NULL);
    sky_args_opt(&a, "--wait", &wait_s, NULL);
    sky_args_opt(&a, "--serial", &serial_arg, NULL);
    sky_args_opt(&a, "--screenshot", &shot_arg, NULL);
    sky_args_opt(&a, "--no-trigger", NULL, &no_trigger);
    sky_args_opt(&a, "--dump-shadow", NULL, &dump_shadow);
    sky_args_parse(&a, argc, argv);

    char *root = sky_repo_root(argv[0]);
    const char *qemu = qemu_arg ? qemu_arg : SKY_QEMU_DEFAULT;
    double wait = sky_atof(wait_s, 75.0);
    char *iso = iso_arg ? sky_xstrdup(iso_arg) : sky_path_join(root, "SkylineSystem-x86_64.iso");
    char *disk = disk_arg ? sky_xstrdup(disk_arg) : sky_path_join(root, "disk.img");
    char *serial = serial_arg ? sky_xstrdup(serial_arg) : sky_path_join(root, "dosvm_serial.log");

    if (!sky_file_exists(iso)) { printf("MISSING: %s\n", iso); return 2; }
    if (!sky_file_exists(disk)) { printf("MISSING: %s\n", disk); return 2; }
    sky_truncate(serial);   /* 截断而不是 remove（Windows safe-delete 会拒绝） */

    int port = sky_pick_port(45670);
    sky_qemu_cfg_t cfg = { qemu, iso, disk, serial, port };
    int argc_q = 0;
    char **qargs = sky_qemu_args(&cfg, &argc_q);

    printf("[gate] QEMU port=%d wait=%.0fs\n", port, wait);
    sky_proc_t proc;
    if (sky_proc_spawn(&proc, qargs, root, NULL) != 0) sky_die("cannot spawn qemu");

    sky_rx_t *rx_ready = sky_rx_compile("\\[dosvm\\] ready:");
    /* Tier1/Tier2 合并后不再有独立 dosvm.ko 门面；统一 DynModule 在 ready
     * 之后打印 dynlink 注入证据（pmm/acpi resident 模块）。 */
    sky_rx_t *rx_facade = sky_rx_compile("\\[dosvm\\] (facade loaded|dynlink:)");
    sky_rx_t *rx_trip_begin = sky_rx_compile("\\[dosvm\\] trip begin: cpu=([0-9]+)");
    sky_rx_t *rx_trip_ok = sky_rx_compile(
        "\\[dosvm\\] trip OK: cpu=([0-9]+) gen=([0-9]+) trips=([0-9]+)");
    sky_rx_t *rx_trip_fail = sky_rx_compile("\\[dosvm\\] trip (TIMEOUT|FAILED|DISABLED)");
    sky_rx_t *rx_dos_client = sky_rx_compile("\\[dos\\] init:");
    sky_rx_t *rx_fatal = sky_rx_compile(
        "(?i)(kernel panic|triple fault|system halted|#PF|general protection"
        "|uncaught irq|stall watchdog|oom killer|assertion failed)");
    /* 桌面主循环只有在 WM 聚焦了某个窗口、合成器 perf 行出现之后才算起来。
     * 在那之前发键会掉进虚空。TCG 启动时间波动很大（Lua 壁纸 + TTF +
     * 合成器预热），所以用一个**晚**的标记而不是早的 kmod 行做门。 */
    sky_rx_t *rx_desktop_up = sky_rx_compile("\\[wm\\] focus pid=|\\[perf\\] loops=");

    sky_hmp_t hmp;
    sky_hmp_init(&hmp);
    int triggered = 0;
    const char *result = "TIMEOUT";
    char detail[256] = "";
    char *txt = NULL;
    int rc = 1;

    /* phase 1: 等 boot + 组件 init */
    {
        double deadline = sky_mono_sec() + wait;
        int done = 0;
        while (sky_mono_sec() < deadline) {
            free(txt);
            txt = sky_read_serial(serial);
            if (sky_rx_search(rx_fatal, txt, NULL)) {
                result = "FAIL";
                snprintf(detail, sizeof detail, "fatal in serial log");
                break;
            }
            if (sky_rx_search(rx_ready, txt, NULL) &&
                sky_rx_search(rx_facade, txt, NULL)) { done = 1; break; }
            if (sky_proc_exited(&proc)) {
                result = "FAIL";
                snprintf(detail, sizeof detail, "QEMU exited during boot");
                break;
            }
            sky_sleep_sec(0.5);
        }
        if (!done && !strcmp(result, "TIMEOUT")) {
            result = "FAIL";
            snprintf(detail, sizeof detail, "Tier1/Tier2 init markers not seen");
        }
    }

    if (!strcmp(result, "TIMEOUT")) {
        if (!sky_hmp_open(&hmp))
            sky_hmp_connect(&hmp, "127.0.0.1", port, 3.0);

        if (!no_trigger && sky_hmp_open(&hmp)) {
            double up_deadline = sky_mono_sec() + (wait < 90.0 ? wait : 90.0);
            int saw_desktop = 0;
            while (sky_mono_sec() < up_deadline) {
                free(txt);
                txt = sky_read_serial(serial);
                if (sky_rx_search(rx_desktop_up, txt, NULL)) { saw_desktop = 1; break; }
                if (sky_proc_exited(&proc)) break;
                sky_sleep_sec(0.5);
            }
            printf("[gate] desktop_up=%s\n", saw_desktop ? "true" : "false");
            /* 额外缓冲：perf 行可能出现在 WM 还在拉起启动客户端的时候。 */
            sky_sleep_sec(3.0);
            /* Ctrl+Alt+T 打开 DOS 窗口；其客户端启动时打一次 syscall 211，
             * 按 ENTER 再打一次。重试几次：TCG 负载下共享键盘环会丢组合键。 */
            for (int attempt = 0; attempt < 4; attempt++) {
                printf("[gate] sending ctrl-alt-t (attempt %d)\n", attempt + 1);
                free(sky_hmp_cmd(&hmp, "sendkey ctrl-alt-t", 0.7));
                sky_sleep_sec(1.8);
                free(txt);
                txt = sky_read_serial(serial);
                if (sky_rx_search(rx_dos_client, txt, NULL) ||
                    sky_rx_search(rx_trip_begin, txt, NULL))
                    break;
                free(sky_hmp_cmd(&hmp, "sendkey ret", 0.4));
                sky_sleep_sec(0.6);
            }
            triggered = 1;
        }

        double deadline = sky_mono_sec() + (wait < 35.0 ? wait : 35.0);
        int settled = 0;
        while (sky_mono_sec() < deadline) {
            free(txt);
            txt = sky_read_serial(serial);
            sky_rx_match_t m;
            if (sky_rx_search(rx_trip_ok, txt, &m)) {
                result = "PASS";
                char *cpu = sky_rx_group(txt, &m, 1);
                char *gen = sky_rx_group(txt, &m, 2);
                char *trips = sky_rx_group(txt, &m, 3);
                snprintf(detail, sizeof detail,
                         "real-mode round trip returned: cpu=%s gen=%s trips=%s",
                         cpu ? cpu : "?", gen ? gen : "?", trips ? trips : "?");
                free(cpu); free(gen); free(trips);
                /* 给 L3 客户端一个轮询周期（~100ms）取到新 generation 并重绘。 */
                sky_sleep_sec(1.2);
                if (dump_shadow && sky_hmp_open(&hmp)) {
                    /* 物理 0x7F010 = shadow cells 起点（16B 头）。 */
                    char *dump = sky_hmp_cmd(&hmp, "xp /96bx 0x7f010", 0.8);
                    printf("[gate] shadow dump:\n%.1400s\n", dump ? dump : "");
                    free(dump);
                }
                if (shot_arg && *shot_arg && sky_hmp_open(&hmp)) {
                    sky_truncate(shot_arg);
                    char cmd[1024];
                    snprintf(cmd, sizeof cmd, "screendump %s", shot_arg);
                    free(sky_hmp_cmd(&hmp, cmd, 1.2));
                    long long sz = sky_file_size(shot_arg);
                    if (sz >= 0) printf("[gate] screendump: %s (%lld B)\n", shot_arg, sz);
                    else printf("[gate] screendump failed\n");
                }
                settled = 1;
                break;
            }
            if (sky_rx_search(rx_trip_fail, txt, &m)) {
                result = "FAIL";
                char *g = sky_rx_group(txt, &m, 0);
                snprintf(detail, sizeof detail, "trip reported failure: %s",
                         g ? g : "?");
                free(g);
                settled = 1;
                break;
            }
            if (sky_rx_search(rx_fatal, txt, NULL)) {
                result = "FAIL";
                snprintf(detail, sizeof detail, "fatal during trip");
                settled = 1;
                break;
            }
            if (sky_proc_exited(&proc)) {
                result = "FAIL";
                snprintf(detail, sizeof detail, "QEMU exited during trip");
                settled = 1;
                break;
            }
            sky_sleep_sec(0.4);
        }
        if (!settled && !strcmp(result, "TIMEOUT")) {
            result = "FAIL";
            snprintf(detail, sizeof detail,
                     "no [dosvm] trip OK marker within window");
        }
    }

    free(txt);
    txt = sky_read_serial(serial);

    if (sky_hmp_open(&hmp)) {
        free(sky_hmp_cmd(&hmp, "quit", 0.2));
        sky_hmp_close(&hmp);
    }
    if (!sky_proc_wait(&proc, 5.0)) {
        sky_proc_terminate(&proc);
        if (!sky_proc_wait(&proc, 3.0)) sky_proc_kill(&proc);
    }

    printf("\n===== dosvm serial evidence =====\n");
    {
        sky_rx_t *rx_line = sky_rx_compile(
            "(?i)(dosvm|\\[dos\\]|facade|triple|panic|uncaught)");
        char *save = NULL;
        for (char *line = strtok_r(txt, "\n", &save); line;
             line = strtok_r(NULL, "\n", &save)) {
            if (!sky_rx_search(rx_line, line, NULL)) continue;
            size_t n = strlen(line);
            while (n && (line[n - 1] == '\r' || line[n - 1] == ' ')) line[--n] = 0;
            printf("  %.*s\n", (int)(n > 180 ? 180 : n), line);
        }
        sky_rx_free(rx_line);
    }
    printf("\n[gate] triggered=%s ready=%s facade=%s dos_client=%s %s\n",
           triggered ? "True" : "False",
           sky_rx_search(rx_ready, txt, NULL) ? "True" : "False",
           sky_rx_search(rx_facade, txt, NULL) ? "True" : "False",
           sky_rx_search(rx_dos_client, txt, NULL) ? "True" : "False",
           sky_rx_search(rx_trip_ok, txt, NULL) ? "REAL" : "no trip");
    printf("[gate] RESULT %s — %s\n", result, detail);
    printf("[gate] serial: %s (%zu B)\n", serial, strlen(txt));

    /* 失败的串口日志归档一次，免得后续运行覆盖证据。 */
    if (strcmp(result, "PASS")) {
        char name[128];
        snprintf(name, sizeof name, "dosvm_gate_fail_%lld.log",
                 (long long)sky_wall_sec());
        char *dst = sky_path_join(root, name);
        if (sky_copy_file(serial, dst) == 0)
            printf("[gate] FAIL log archived: %s\n", dst);
        free(dst);
    }
    rc = !strcmp(result, "PASS") ? 0 : 1;

    sky_rx_free(rx_ready);
    sky_rx_free(rx_facade);
    sky_rx_free(rx_trip_begin);
    sky_rx_free(rx_trip_ok);
    sky_rx_free(rx_trip_fail);
    sky_rx_free(rx_dos_client);
    sky_rx_free(rx_fatal);
    sky_rx_free(rx_desktop_up);
    free(txt);
    free(qargs);
    free(iso);
    free(disk);
    free(serial);
    free(root);
    sky_args_free(&a);
    return rc;
}
