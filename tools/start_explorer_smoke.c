// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/start_explorer_smoke.c —— headless 门禁：开始菜单 + Explorer 文件浏览器
 * ============================================================================
 * 证明什么（串口标记 + screendump 像素差分）：
 *
 *   A1  桌面到 "[perf] desktop ready in"
 *   A2  Ctrl+Alt+B 打开开始菜单（overlay 真的注册/绘制了）
 *   A3  在第一项上回车，通过开始菜单拉起 Explorer
 *   A4  Explorer 用 syscall 23 枚举了**真实**目录
 *       ("[explorer] readdir path=/mp ... source=syscall", rc >= 0)
 *   A5  回车进入目录 ("[explorer] enter dir=...")
 *   A6  Backspace 回到父目录 ("[explorer] up path=/mp")
 *   A7  Esc 退出 Explorer ("[explorer] exit")，WM 回收窗口
 *   A8  没有 panic / STALL WATCHDOG / OOM 崩溃标记
 *   E1  开始菜单的 screendump 与基线帧不同（轮询：菜单由 30 Hz 重活循环
 *       合成，可能晚 1-2 帧才上屏）
 *   E2  Explorer 的 screendump 与开始菜单帧不同
 *   M0  从开始菜单重新拉起 Explorer 进入鼠标阶段
 *   M1  真实注入的点击（HMP mouse_move + mouse_button）被投递给指针下的
 *       客户端："[wm] mouse->client .." 和 "[explorer] mouse click idx=N"
 *   M2  700 ms 内同一行的第二次点击打开该条目 ("[explorer] mouse open idx=N")
 *   M3  键盘路径没被破坏：Esc 仍能退出 ("[explorer] exit" x2)
 *   M4  真实鼠标输入之后没有 panic / STALL / #PF
 *
 * 输出（仓库根下）：
 *   start_explorer_serial.log, start_explorer_base.ppm,
 *   start_explorer_menu.ppm, start_explorer_explorer.ppm,
 *   start_explorer_enter.ppm, start_explorer_mouse.ppm
 *
 * 退出码：0 = PASS（允许 warning），1 = 断言失败，2 = 环境/准备失败。
 * ==========================================================================*/
#include "skyprobe.h"
#include "skyhash.h"
#include "skyimg.h"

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

/* ---- HMP（带 cmd / cmd_fast 两档） --------------------------------------- */

typedef struct {
    sky_hmp_t h;
} smoke_hmp_t;

static char *sm_drain(smoke_hmp_t *s) { return sky_hmp_drain(&s->h); }

static char *sm_cmd(smoke_hmp_t *s, const char *cmd, double settle)
{
    sky_hmp_send(&s->h, cmd);
    sky_sleep_sec(settle);
    return sm_drain(s);
}

/* 注入输入事件用：短 settle + 短 drain 超时。
 * 默认 drain() 每次命令都要阻塞 0.35 s 的 socket 超时，即每个注入事件约
 * 0.5 s。双击要求 press/release/press 落在客户端 700 ms 窗口内，所以输入
 * 路径用这个更便宜的变体（每个事件约 0.13 s）。 */
static char *sm_cmd_fast(smoke_hmp_t *s, const char *cmd, double settle)
{
    sky_hmp_set_timeout(&s->h, 0.05);
    sky_hmp_send(&s->h, cmd);
    sky_sleep_sec(settle);
    char *r = sm_drain(s);
    sky_hmp_set_timeout(&s->h, 0.35);
    return r;
}

/* 把 PS/2 指针移到绝对 (tx,ty)。
 * HMP 的 `mouse_move dx dy` 注入的是**相对**位移，内核会把光标钳在屏幕内，
 * 所以先朝 (0,0) 角连打几次大负位移，再以 <=120 px 的步长走到目标
 * （9 位有符号位移上限）。 */
static void mouse_move_to(smoke_hmp_t *s, int tx, int ty, double settle)
{
    for (int i = 0; i < 8; i++)
        free(sm_cmd_fast(s, "mouse_move -200 -200", settle));
    int dx = tx, dy = ty;
    while (dx != 0 || dy != 0) {
        int sx = dx < -120 ? -120 : (dx > 120 ? 120 : dx);
        int sy = dy < -120 ? -120 : (dy > 120 ? 120 : dy);
        char cmd[64];
        snprintf(cmd, sizeof cmd, "mouse_move %d %d", sx, sy);
        free(sm_cmd_fast(s, cmd, settle));
        dx -= sx;
        dy -= sy;
    }
    sky_sleep_sec(0.25);   /* 让 WM 的 30Hz 重活循环采到最终位置 */
}

static void mouse_click(smoke_hmp_t *s, double settle)
{
    free(sm_cmd_fast(s, "mouse_button 1", settle));
    free(sm_cmd_fast(s, "mouse_button 0", settle));
}

/* 两张 QEMU P6 screendump 之间不同的采样单元数。 */
static long ppm_diff(const char *a, const char *b)
{
    void *da, *db;
    size_t na, nb;
    if (sky_read_file(a, &da, &na) != 0) return 0;
    if (sky_read_file(b, &db, &nb) != 0) { free(da); return 0; }
    long diffs = 0;
    if (na == nb && na >= 100) {
        const unsigned char *pa = (const unsigned char *)da;
        const unsigned char *pb = (const unsigned char *)db;
        /* 固定分辨率下头部相同；只比 RGB 载荷。 */
        const char *marker = (const char *)memmem(pa, na, "255\n", 4);
        size_t off = marker ? (size_t)(marker - (const char *)pa) + 4 : 0;
        size_t step = 120;   /* 约每 40 个像素采一次 */
        for (size_t p = off; p + 3 <= (na < nb ? na : nb); p += step)
            if (memcmp(pa + p, pb + p, 3)) diffs++;
    }
    free(da);
    free(db);
    return diffs;
}

int main(int argc, char **argv)
{
    char *root_arg = NULL, *qemu_arg = NULL, *iso_arg = NULL, *disk_arg = NULL;
    char *port_s = NULL, *wait_s = NULL, *aw_s = NULL;
    sky_args_t a;
    sky_args_init(&a);
    sky_args_opt(&a, "--root", &root_arg, NULL);
    sky_args_opt(&a, "--qemu", &qemu_arg, NULL);
    sky_args_opt(&a, "--iso", &iso_arg, NULL);
    sky_args_opt(&a, "--disk", &disk_arg, NULL);
    sky_args_opt(&a, "--port", &port_s, NULL);
    sky_args_opt(&a, "--wait", &wait_s, NULL);
    sky_args_opt(&a, "--action-wait", &aw_s, NULL);
    sky_args_parse(&a, argc, argv);

    char *root = root_arg ? sky_abspath(root_arg) : sky_repo_root(argv[0]);
    const char *qemu = qemu_arg ? qemu_arg : SKY_QEMU_DEFAULT;
    double wait = sky_atof(wait_s, 180.0);
    double action_wait = sky_atof(aw_s, 30.0);
    int port = (int)sky_atoll(port_s, 0);

    char *iso = iso_arg ? sky_xstrdup(iso_arg) : sky_path_join(root, "SkylineSystem-x86_64.iso");
    char *disk = disk_arg ? sky_xstrdup(disk_arg) : sky_path_join(root, "disk.img");
    char *serial = sky_path_join(root, "start_explorer_serial.log");
    const char *need[3] = { iso, disk, qemu };
    for (int i = 0; i < 3; i++)
        if (!sky_file_exists(need[i])) { printf("ENV ERROR: missing %s\n", need[i]); return 2; }

    static const char *shot_names[] = { "base", "menu", "explorer", "enter", "mouse" };
    char *shots[5];
    for (int i = 0; i < 5; i++) {
        char n[64];
        snprintf(n, sizeof n, "start_explorer_%s.ppm", shot_names[i]);
        shots[i] = sky_path_join(root, n);
        remove(shots[i]);
    }

    if (!port) port = sky_pick_port(45670);
    /* 截断而不是 remove：Windows safe-delete 会静默拒绝，残留标记会污染本轮。 */
    sky_truncate(serial);

    sky_qemu_cfg_t cfg = { qemu, iso, disk, serial, port };
    int argc_q = 0;
    char **qargs = sky_qemu_args(&cfg, &argc_q);

    printf("START MENU / EXPLORER SMOKE\n");
    printf("  root   : %s\n", root);
    printf("  serial : %s\n", serial);
    printf("  HMP    : 127.0.0.1:%d\n", port);

    sky_rx_t *rx_ready = sky_rx_compile("\\[perf\\] desktop ready in");
    sky_rx_t *rx_menu_open = sky_rx_compile("\\[wm\\] start menu: open items=[0-9]+");
    sky_rx_t *rx_menu_launch = sky_rx_compile("\\[wm\\] start menu: launch=Explorer");
    sky_rx_t *rx_menu_close = sky_rx_compile("\\[wm\\] start menu: close");
    sky_rx_t *rx_ex_start = sky_rx_compile("\\[explorer\\] start content=[0-9]+x[0-9]+ cwd=/mp");
    sky_rx_t *rx_ex_readdir = sky_rx_compile(
        "\\[explorer\\] readdir path=/mp rc=[0-9]+ entries=[0-9]+ source=syscall");
    sky_rx_t *rx_ex_enter = sky_rx_compile("\\[explorer\\] enter dir=([^\\r\\n]*)");
    sky_rx_t *rx_ex_up = sky_rx_compile("\\[explorer\\] up path=/mp");
    sky_rx_t *rx_ex_exit = sky_rx_compile("\\[explorer\\] exit");
    sky_rx_t *rx_mouse_click = sky_rx_compile("\\[explorer\\] mouse click idx=([0-9]+)");
    sky_rx_t *rx_mouse_open = sky_rx_compile("\\[explorer\\] mouse open idx=([0-9]+)");
    sky_rx_t *rx_mouse_client = sky_rx_compile("\\[wm\\] mouse->client pid=[0-9]+");
    sky_rx_t *rx_fatal = sky_rx_compile(
        "(?i)(kernel panic|stall watchdog|#PF|general protection|oom killer"
        "|assertion failed|SYSTEM HALTED|Segfault: unmapped)");

    sky_proc_t proc;
    sky_proc_init(&proc);
    smoke_hmp_t hmp;
    sky_hmp_init(&hmp.h);
    int rc = 1;
    char *SERIAL = NULL;

    if (sky_proc_spawn(&proc, qargs, root, NULL) != 0) sky_die("cannot spawn qemu");
    sky_sleep_sec(1.5);
    if (sky_proc_exited(&proc)) { printf("ENV ERROR: QEMU exited immediately\n"); rc = 2; goto cleanup; }

    /* ---- A1 ---- */
    {
        int ok = sky_wait_marker(serial, rx_ready, wait, &proc, 0.4, &SERIAL);
        report("A1) desktop ready", ok, "[perf] desktop ready in");
        if (!ok) {
            size_t n = SERIAL ? strlen(SERIAL) : 0;
            printf("  (serial tail) %.*s\n", (int)(n > 600 ? 600 : n), SERIAL ? SERIAL : "");
            rc = 1;
            goto cleanup;
        }
    }

    /* ---- HMP 连接 + 基线帧 ---- */
    for (int i = 0; i < 20; i++) {
        if (sky_hmp_connect(&hmp.h, "127.0.0.1", port, 10.0) == 0) break;
        sky_sleep_sec(0.5);
    }
    if (!sky_hmp_open(&hmp.h)) { printf("ENV ERROR: cannot connect to HMP monitor\n"); rc = 2; goto cleanup; }
    sky_hmp_set_timeout(&hmp.h, 0.35);
    {
        char cmd[1024];
        snprintf(cmd, sizeof cmd, "screendump %s", shots[0]);
        for (char *p = cmd; *p; p++) if (*p == '\\') *p = '/';
        free(sm_cmd(&hmp, cmd, 1.5));
    }

    /* ---- A2 ---- */
    free(sm_cmd(&hmp, "sendkey ctrl-alt-b", 0.5));
    {
        int ok = sky_wait_marker(serial, rx_menu_open, action_wait, &proc, 0.4, &SERIAL);
        report("A2) Ctrl+Alt+B opens Start menu", ok,
               "[wm] start menu: open items=[0-9]+");
    }

    /* ---- E1 ---- */
    {
        long d = 0;
        double end = sky_mono_sec() + (action_wait < 12.0 ? action_wait : 12.0);
        while (sky_mono_sec() < end) {
            char cmd[1024];
            snprintf(cmd, sizeof cmd, "screendump %s", shots[1]);
            for (char *p = cmd; *p; p++) if (*p == '\\') *p = '/';
            free(sm_cmd(&hmp, cmd, 1.0));
            d = ppm_diff(shots[0], shots[1]);
            if (d > 20) break;
            sky_sleep_sec(0.4);
        }
        report("E1) Start menu changed the frame", d > 20, "diff cells=%ld", d);
    }

    /* ---- A3 / A4 ---- */
    free(sm_cmd(&hmp, "sendkey ret", 0.5));
    {
        int ok3 = sky_wait_marker(serial, rx_menu_launch, action_wait, &proc, 0.4, &SERIAL);
        report("A3) Start menu launches Explorer", ok3,
               "[wm] start menu: launch=Explorer");
        int ok4 = sky_wait_marker(serial, rx_ex_start, action_wait, &proc, 0.4, &SERIAL);
        report("A3b) Explorer window mounted", ok4, "[explorer] start");
        int ok5 = sky_wait_marker(serial, rx_ex_readdir, action_wait, &proc, 0.4, &SERIAL);
        report("A4) real directory enumeration (syscall 23)", ok5,
               "readdir source=syscall rc>=0");
        if (!ok5 && SERIAL) {
            /* 打印最后两条 readdir 行，看看是不是走了 fallback */
            char *save = NULL;
            char *last[2] = { NULL, NULL };
            for (char *line = strtok_r(SERIAL, "\n", &save); line;
                 line = strtok_r(NULL, "\n", &save)) {
                if (strstr(line, "[explorer] readdir")) { last[0] = last[1]; last[1] = line; }
            }
            printf("  (fallback?) %s | %s\n", last[0] ? last[0] : "", last[1] ? last[1] : "");
            free(SERIAL);
            SERIAL = NULL;
        }
    }

    /* ---- E2 ---- */
    {
        long d = 0;
        double end = sky_mono_sec() + (action_wait < 12.0 ? action_wait : 12.0);
        while (sky_mono_sec() < end) {
            char cmd[1024];
            snprintf(cmd, sizeof cmd, "screendump %s", shots[2]);
            for (char *p = cmd; *p; p++) if (*p == '\\') *p = '/';
            free(sm_cmd(&hmp, cmd, 1.0));
            d = ppm_diff(shots[1], shots[2]);
            if (d > 20) break;
            sky_sleep_sec(0.5);
        }
        /* 再等一帧并补拍：客户端 surface 与合成器之间没有 flip/fence，首次出现
         * 差异的那一帧可能仍是半合成状态，证据截图应取稳定帧。 */
        sky_sleep_sec(1.0);
        char cmd[1024];
        snprintf(cmd, sizeof cmd, "screendump %s", shots[2]);
        for (char *p = cmd; *p; p++) if (*p == '\\') *p = '/';
        free(sm_cmd(&hmp, cmd, 1.0));
        long d2 = ppm_diff(shots[1], shots[2]);
        if (d2 > d) d = d2;
        report("E2) Explorer window changed the frame", d > 20, "diff cells=%ld", d);
    }

    /* ---- A5 ---- */
    free(sm_cmd(&hmp, "sendkey ret", 0.5));
    {
        int ok6 = sky_wait_marker(serial, rx_ex_enter, action_wait, &proc, 0.4, &SERIAL);
        char *dir = SERIAL ? sky_rx_last_group(rx_ex_enter, SERIAL, 1) : NULL;
        report("A5) Enter opens a directory", ok6, "dir=%s", dir ? dir : "[explorer] enter dir=");
        free(dir);
    }
    {
        char cmd[1024];
        snprintf(cmd, sizeof cmd, "screendump %s", shots[3]);
        for (char *p = cmd; *p; p++) if (*p == '\\') *p = '/';
        free(sm_cmd(&hmp, cmd, 1.5));
    }

    /* ---- A6 ---- */
    free(sm_cmd(&hmp, "sendkey backspace", 0.5));
    {
        int ok7 = sky_wait_marker(serial, rx_ex_up, action_wait, &proc, 0.4, &SERIAL);
        report("A6) Backspace returns to /mp", ok7, "[explorer] up path=/mp");
    }

    /* ---- A7 ---- */
    free(sm_cmd(&hmp, "sendkey esc", 0.5));
    {
        int ok8 = sky_wait_marker(serial, rx_ex_exit, action_wait, &proc, 0.4, &SERIAL);
        report("A7) Esc exits Explorer", ok8, "[explorer] exit");
    }

    /* ---- 菜单可重复打开 ---- */
    free(sm_cmd(&hmp, "sendkey ctrl-alt-b", 0.5));
    {
        char *t = sky_read_serial(serial);
        size_t n = sky_rx_count(rx_menu_open, t);
        free(t);
        report("A2b) Start menu can be reopened", n >= 2, "open count=%zu", n);
    }
    free(sm_cmd(&hmp, "sendkey esc", 0.5));
    {
        int closed = 0;
        double end = sky_mono_sec() + action_wait;
        while (sky_mono_sec() < end) {
            char *t = sky_read_serial(serial);
            size_t n = sky_rx_count(rx_menu_close, t);
            free(t);
            if (n >= 2) { closed = 1; break; }
            sky_sleep_sec(0.3);
        }
        report("A2c) Esc closes Start menu", closed, "[wm] start menu: close");
    }

    /* ---- A8 ---- */
    {
        free(SERIAL);
        SERIAL = sky_read_serial(serial);
        int bad = sky_rx_count(rx_fatal, SERIAL);
        report("A8) no panic / STALL / #PF markers", bad == 0, "matches=%d", bad);
    }

    /* ================= 鼠标门禁 (P1: Explorer 可鼠标操作) ================== */
    free(sm_cmd(&hmp, "sendkey ctrl-alt-b", 0.5));
    {
        int ok = sky_wait_count(serial, rx_menu_open, 3, action_wait, &proc, 0.3, &SERIAL);
        report("M0) Start menu reopened for mouse phase", ok, "open count>=3");
    }
    free(sm_cmd(&hmp, "sendkey ret", 0.5));
    {
        int ok = sky_wait_count(serial, rx_menu_launch, 2, action_wait, &proc, 0.3, &SERIAL);
        report("M0b) Explorer relaunched", ok, "launch=Explorer x2");
        ok = sky_wait_count(serial, rx_ex_start, 2, action_wait, &proc, 0.3, &SERIAL);
        report("M0c) Explorer mounted again", ok, "[explorer] start x2");
    }
    sky_sleep_sec(1.2);

    /* Explorer body = 640x460，WM 摆放 = 居中 + (dx=110, dy=50)
     *   body 左上 = ((1280-692)/2+110, (800-512)/2+50) = (404, 194)
     *   内容区原点 = body + (0, SKYWIN_TITLE_H=32)
     *   列表首行 y ≈ 内容区 88px
     * 取内容区局部 (66,104)：落在第 1 行内，又远离边框。
     *
     * 两次点击之间**不能**插任何等待/截图：客户端的双击窗口是 700ms，而一次
     * screendump 就要 1.5s、慢机上等一个串口标记也可能上秒 —— 那会把
     * "产品没问题"判成 FAIL（QA 复核时踩到过）。所以先连点两下，再一起等标记。 */
    {
        const int MX = 470, MY = 330;
        mouse_move_to(&hmp, MX, MY, 0.08);
        mouse_click(&hmp, 0.12);      /* 第一次点击 = 单击选中 */
        sky_sleep_sec(0.10);
        mouse_click(&hmp, 0.12);      /* 第二次点击 = 双击打开 */
        int okOpen = sky_wait_count(serial, rx_mouse_open, 1, 10.0, &proc, 0.05, &SERIAL);
        char *click_idx = SERIAL ? sky_rx_last_group(rx_mouse_click, SERIAL, 1) : NULL;
        int okClick = (click_idx != NULL);
        int okDeliver = SERIAL ? (sky_rx_count(rx_mouse_client, SERIAL) >= 1) : 0;
        report("M1) click delivered to the client", okClick && okDeliver,
               "click idx=%s, [wm] mouse->client seen", click_idx ? click_idx : "?");
        free(click_idx);

        char *open_idx = SERIAL ? sky_rx_last_group(rx_mouse_open, SERIAL, 1) : NULL;
        char *click2 = SERIAL ? sky_rx_last_group(rx_mouse_click, SERIAL, 1) : NULL;
        int same = (click2 && open_idx && !strcmp(click2, open_idx));
        report("M2) double click opens the entry", okOpen && same,
               "open idx=%s (same as click: %s)", open_idx ? open_idx : "?",
               same ? "true" : "false");
        free(open_idx);
        free(click2);
    }
    {
        char cmd[1024];
        snprintf(cmd, sizeof cmd, "screendump %s", shots[4]);
        for (char *p = cmd; *p; p++) if (*p == '\\') *p = '/';
        free(sm_cmd(&hmp, cmd, 1.2));
    }

    /* 键盘路径未受影响：Esc 仍然能退出（若双击进了目录/预览，先回到列表）。 */
    {
        char *tail = sky_read_serial(serial);
        const char *after = tail ? strstr(tail, "mouse open") : NULL;
        if (after) {
            if (strstr(after, "[explorer] preview path="))
                free(sm_cmd(&hmp, "sendkey esc", 0.5));
            else if (strstr(after, "[explorer] enter dir="))
                free(sm_cmd(&hmp, "sendkey backspace", 0.5));
        }
        free(tail);
        sky_sleep_sec(0.8);
        free(sm_cmd(&hmp, "sendkey esc", 0.5));
        int okExit = sky_wait_count(serial, rx_ex_exit, 2, action_wait, &proc, 0.3, &SERIAL);
        report("M3) keyboard Esc still exits Explorer", okExit, "[explorer] exit x2");
    }

    {
        free(SERIAL);
        SERIAL = sky_read_serial(serial);
        int bad = sky_rx_count(rx_fatal, SERIAL);
        report("M4) no panic / STALL / #PF after mouse input", bad == 0, "matches=%d", bad);
    }

    printf("\nSTART MENU / EXPLORER SMOKE: %s (%d warning(s))\n",
           R.fail == 0 ? "PASS" : "FAIL", R.warn);
    rc = (R.fail == 0) ? 0 : 1;

cleanup:
    if (sky_hmp_open(&hmp.h)) {
        free(sm_cmd(&hmp, "quit", 0.3));
        sky_hmp_close(&hmp.h);
    }
    sky_qemu_stop(&proc);
    /* QEMU 停了之后再归档，副本才是完整日志。 */
    free(sky_archive_fatal(serial, rx_fatal, "start_explorer_fatal"));

    sky_rx_free(rx_ready);
    sky_rx_free(rx_menu_open);
    sky_rx_free(rx_menu_launch);
    sky_rx_free(rx_menu_close);
    sky_rx_free(rx_ex_start);
    sky_rx_free(rx_ex_readdir);
    sky_rx_free(rx_ex_enter);
    sky_rx_free(rx_ex_up);
    sky_rx_free(rx_ex_exit);
    sky_rx_free(rx_mouse_click);
    sky_rx_free(rx_mouse_open);
    sky_rx_free(rx_mouse_client);
    sky_rx_free(rx_fatal);
    free(SERIAL);
    for (int i = 0; i < 5; i++) free(shots[i]);
    free(qargs);
    free(iso);
    free(disk);
    free(serial);
    free(root);
    sky_args_free(&a);
    return rc;
}
