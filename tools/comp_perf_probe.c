// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/comp_perf_probe.c —— 合成器性能探针
 * ============================================================================
 * 启动、触发全屏重绘、解析 `[perf]` 行。
 * 连发若干次 Ctrl+Alt+B（开始菜单开关，强制整帧合成），然后读桌面每 ~250ms
 * 打出的 `[perf] loops=... comp=N avg_us=U`，报告平均合成耗时。
 *
 * 用法：comp_perf_probe [--toggles N] [--label X] [--port P] [--root D] [--qemu Q]
 * ==========================================================================*/
#include "skyprobe.h"

static int cmp_i64(const void *a, const void *b)
{
    long long x = *(const long long *)a, y = *(const long long *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv)
{
    char *root_arg = NULL, *qemu_arg = NULL;
    char *toggles_s = NULL, *label_arg = NULL, *port_s = NULL;
    sky_args_t a;
    sky_args_init(&a);
    sky_args_opt(&a, "--root", &root_arg, NULL);
    sky_args_opt(&a, "--qemu", &qemu_arg, NULL);
    sky_args_opt(&a, "--toggles", &toggles_s, NULL);
    sky_args_opt(&a, "--label", &label_arg, NULL);
    sky_args_opt(&a, "--port", &port_s, NULL);
    sky_args_parse(&a, argc, argv);

    char *root = root_arg ? sky_abspath(root_arg) : sky_repo_root(argv[0]);
    const char *qemu = qemu_arg ? qemu_arg : SKY_QEMU_DEFAULT;
    int toggles = (int)sky_atoll(toggles_s, 12);
    const char *label = label_arg ? label_arg : "run";
    int port = (int)sky_atoll(port_s, 4666);

    char *iso = sky_path_join(root, "SkylineSystem-x86_64.iso");
    char *disk = sky_path_join(root, "disk.img");
    char lname[128];
    snprintf(lname, sizeof lname, "comp_perf_%s.log", label);
    char *serial = sky_path_join(root, lname);
    remove(serial);

    char drivebuf[512], monbuf[96], serialbuf[512];
    snprintf(drivebuf, sizeof drivebuf, "file=%s,if=none,id=d0,format=raw", disk);
    snprintf(monbuf, sizeof monbuf, "tcp:127.0.0.1:%d,server,nowait", port);
    snprintf(serialbuf, sizeof serialbuf, "file:%s", serial);

    char *qargs[] = {
        (char *)qemu, (char *)"-M", (char *)"q35", (char *)"-cpu", (char *)"max",
        (char *)"-m", (char *)"2048M", (char *)"-smp", (char *)"4",
        (char *)"-cdrom", iso,
        (char *)"-drive", drivebuf,
        (char *)"-device", (char *)"ide-hd,drive=d0,bus=ide.0",
        (char *)"-snapshot", (char *)"-display", (char *)"none",
        (char *)"-serial", serialbuf,
        (char *)"-monitor", monbuf,
        (char *)"-net", (char *)"nic", (char *)"-net", (char *)"user",
        (char *)"-no-reboot", NULL
    };

    sky_proc_t proc;
    if (sky_proc_spawn(&proc, qargs, root, NULL) != 0) sky_die("cannot spawn qemu");

    int rc = 1;
    double deadline = sky_mono_sec() + 120.0;
    int ready = 0;
    while (sky_mono_sec() < deadline) {
        char *t = sky_read_serial(serial);
        int hit = strstr(t, "desktop ready") != NULL;
        free(t);
        if (hit) { ready = 1; break; }
        if (sky_proc_exited(&proc)) { printf("qemu exited early\n"); goto done; }
        sky_sleep_sec(0.2);
    }
    if (!ready) { printf("desktop never became ready\n"); goto done; }

    sky_hmp_t hmp;
    sky_hmp_init(&hmp);
    if (sky_hmp_connect(&hmp, "127.0.0.1", port, 5.0) != 0) {
        printf("cannot connect to HMP on port %d\n", port);
        goto done;
    }
    free(sky_hmp_cmd(&hmp, "", 0.2));
    sky_sleep_sec(0.5);
    for (int i = 0; i < toggles; i++)
        free(sky_hmp_cmd(&hmp, "sendkey ctrl-alt-b", 0.35));
    sky_sleep_sec(1.2);   /* 等最后一个 perf 窗口刷出来 */
    sky_hmp_close(&hmp);

    {
        char *text = sky_read_serial(serial);
        sky_rx_t *rx = sky_rx_compile("comp=([0-9]+) avg_us=([0-9]+)");
        long long *vals = (long long *)sky_xmalloc(sizeof(long long) * 4096);
        size_t nv = 0, len = strlen(text), off = 0;
        while (off <= len && nv < 4096) {
            sky_rx_match_t m;
            if (!sky_rx_search_len(rx, text + off, len - off, &m)) break;
            long long comp = sky_rx_group_int(text + off, &m, 1, 0);
            long long avg = sky_rx_group_int(text + off, &m, 2, 0);
            if (comp > 0) vals[nv++] = avg;
            off += (m.end > 0) ? (size_t)m.end : 1;
        }
        sky_rx_free(rx);

        if (nv == 0) {
            printf("no comp>0 perf samples\n");
            free(vals);
            free(text);
            goto done;
        }
        size_t start = (nv > 20) ? nv - 20 : 0;
        size_t n = nv - start;
        long long *v = vals + start;
        qsort(v, n, sizeof(long long), cmp_i64);
        long long median = (n % 2) ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
        printf("%s: samples=%zu median=%lldus min=%lldus max=%lldus\n",
               label, n, median, v[0], v[n - 1]);
        printf("  values:");
        for (size_t i = 0; i < n; i++) printf(" %lld", v[i]);
        printf("\n");
        free(vals);
        free(text);
        rc = 0;
    }

done:
    sky_proc_terminate(&proc);
    if (!sky_proc_wait(&proc, 10.0)) sky_proc_kill(&proc);

    free(iso);
    free(disk);
    free(serial);
    free(root);
    sky_args_free(&a);
    return rc;
}
