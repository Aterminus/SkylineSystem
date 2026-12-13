// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/mouse_cursor_probe.c —— 鼠标光标探针
 * ============================================================================
 * 启动、注入一次相对移动、比较两帧。
 * headless 启动 ISO（QEMU HMP 走 TCP），等桌面，截一帧，注入
 * `mouse_move dx dy`，再截一帧，报告像素差分的连通域。工作正常的合成器光标
 * 会表现为两个 ~16x16 的连通域（旧位置 + 新位置）；卡住/不存在的光标只会
 * 出现时钟/任务栏噪声（或者什么都没有）。
 * ==========================================================================*/
#include "skyprobe.h"
#include "skyhash.h"
#include "skyimg.h"

typedef struct {
    int n, x0, y0, x1, y1;
} comp_t;

static int cmp_comp_desc(const void *a, const void *b)
{
    const comp_t *x = (const comp_t *)a, *y = (const comp_t *)b;
    if (x->n != y->n) return (y->n > x->n) ? 1 : -1;
    if (x->x0 != y->x0) return (y->x0 > x->x0) ? 1 : -1;
    return 0;
}

/* 4 邻域连通域（不跨行环绕）。 */
static comp_t *components(const unsigned char *pa, const unsigned char *pb,
                          int w, int h, size_t *nout)
{
    size_t np = (size_t)w * (size_t)h;
    unsigned char *diff = (unsigned char *)sky_xcalloc(np, 1);
    unsigned char *seen = (unsigned char *)sky_xcalloc(np, 1);
    for (size_t i = 0; i < np; i++)
        if (memcmp(pa + i * 3, pb + i * 3, 3)) diff[i] = 1;

    comp_t *out = NULL;
    size_t n = 0, cap = 0;
    int *stack = (int *)sky_xmalloc(sizeof(int) * np);

    for (size_t start = 0; start < np; start++) {
        if (!diff[start] || seen[start]) continue;
        size_t sp = 0;
        stack[sp++] = (int)start;
        seen[start] = 1;
        comp_t c = { 0, 1000000000, 1000000000, -1, -1 };
        while (sp) {
            int p = stack[--sp];
            c.n++;
            int x = p % w, y = p / w;
            if (x < c.x0) c.x0 = x;
            if (x > c.x1) c.x1 = x;
            if (y < c.y0) c.y0 = y;
            if (y > c.y1) c.y1 = y;
            int cand[4] = { p - 1, p + 1, p - w, p + w };
            for (int k = 0; k < 4; k++) {
                int q = cand[k];
                if (q < 0 || q >= (int)np) continue;
                if (!diff[q] || seen[q]) continue;
                if (abs((q % w) - x) > 1) continue;   /* 不跨行 */
                seen[q] = 1;
                stack[sp++] = q;
            }
        }
        if (n + 1 > cap) {
            cap = cap ? cap * 2 : 16;
            out = (comp_t *)sky_xrealloc(out, sizeof(comp_t) * cap);
        }
        out[n++] = c;
    }
    free(stack);
    free(diff);
    free(seen);
    if (n > 1) qsort(out, n, sizeof(comp_t), cmp_comp_desc);
    *nout = n;
    return out;
}

int main(int argc, char **argv)
{
    char *root_arg = NULL, *qemu_arg = NULL, *port_s = NULL;
    sky_args_t a;
    sky_args_init(&a);
    sky_args_opt(&a, "--root", &root_arg, NULL);
    sky_args_opt(&a, "--qemu", &qemu_arg, NULL);
    sky_args_opt(&a, "--port", &port_s, NULL);
    sky_args_parse(&a, argc, argv);

    char *root = root_arg ? sky_abspath(root_arg) : sky_repo_root(argv[0]);
    const char *qemu = qemu_arg ? qemu_arg : SKY_QEMU_DEFAULT;
    int port = (int)sky_atoll(port_s, 4555);

    char *iso = sky_path_join(root, "SkylineSystem-x86_64.iso");
    char *disk = sky_path_join(root, "disk.img");
    char *serial = sky_path_join(root, "mouse_probe_serial.log");
    char *shot_a = sky_path_join(root, "mouse_probe_a.ppm");
    char *shot_b = sky_path_join(root, "mouse_probe_b.ppm");
    if (!sky_file_exists(iso)) { printf("missing ISO\n"); return 2; }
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

    /* 光标线程在桌面 ready 后还要跑完首轮采样/首帧，留出暖机时间；单次
     * mouse_move 偶发丢包（PS/2 报文在启动窗口内被吞），因此分两步移动并对
     * 空 diff 重试。 */
    sky_sleep_sec(1.0);

    {
        char cmd[1024];
        snprintf(cmd, sizeof cmd, "screendump %s", shot_a);
        free(sky_hmp_cmd(&hmp, cmd, 0.6));
    }
    sky_ppm_t pa;
    if (sky_ppm_read(shot_a, &pa) != 0) { printf("cannot read %s\n", shot_a); goto done; }

    comp_t *comps = NULL;
    size_t ncomps = 0;
    int wb = 0, hb = 0;
    for (int attempt = 0; attempt < 3; attempt++) {
        free(sky_hmp_cmd(&hmp, "mouse_move 250 150", 0.45));
        free(sky_hmp_cmd(&hmp, "mouse_move 250 150", 0.75));
        char cmd[1024];
        snprintf(cmd, sizeof cmd, "screendump %s", shot_b);
        free(sky_hmp_cmd(&hmp, cmd, 0.6));

        sky_ppm_t pb;
        if (sky_ppm_read(shot_b, &pb) != 0) continue;
        wb = pb.w;
        hb = pb.h;
        free(comps);
        comps = components(pa.rgb, pb.rgb, pa.w, pa.h, &ncomps);
        sky_ppm_free(&pb);
        if (ncomps) break;
        sky_sleep_sec(0.4);
    }
    sky_hmp_close(&hmp);

    printf("frame %d %d %d %d\n", pa.w, pa.h, wb, hb);
    printf("top diff components (pixels,x0,y0,x1,y1):\n");
    for (size_t i = 0; i < ncomps && i < 8; i++)
        printf("   (%d, %d, %d, %d, %d)\n", comps[i].n, comps[i].x0,
               comps[i].y0, comps[i].x1, comps[i].y1);
    {
        char *log = sky_read_serial(serial);
        printf("first packet: %s\n", strstr(log, "First packet") ? "True" : "False");
        free(log);
    }
    rc = ncomps ? 0 : 1;
    free(comps);
    sky_ppm_free(&pa);

done:
    sky_proc_terminate(&proc);
    if (!sky_proc_wait(&proc, 10.0)) sky_proc_kill(&proc);

    free(iso);
    free(disk);
    free(serial);
    free(shot_a);
    free(shot_b);
    free(root);
    sky_args_free(&a);
    return rc;
}
