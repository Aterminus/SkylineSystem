// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/display_latency_probe.c —— headless 门禁：按键 -> **可见字形** 的延迟
 * ============================================================================
 * 为什么需要它
 * ------------
 * input_latency_probe 测的是客户端往自己共享 surface 上画完要多久（微秒）。
 * 那不是用户看到的。WM 只在客户端 bump SKYWIN_PROTO_OUT_SEQ 时才重新合成
 * 客户端 surface；在那个修复之前 Notepad/Explorer 把序号一直留在 0，于是字符
 * 只有等 2 Hz 任务栏时钟兜底（~500 ms）才可见。本探针注入一个键，然后轮询
 * 真实 `screendump` 帧，直到**打出来的字形**在文本行上被正面确认。
 *
 * 方法（独立 QA 复核发现原版有"自证偏低"的偏差之后重写过）
 * --------------------------------------------------------
 * * **正面确认，而不是"任意像素变了"。** 用一次标定按键自动定位第一行文本
 *   周围的窄条。只有当帧里在该窄条上出现一簇**局部的**新墨迹像素时才算数。
 *   实际测到的簇通常是 2x17 px —— render_band() 会连同新字形一起重绘
 *   2 px 宽的光标条。这是对"这一键的重绘确实上屏了"的正面确认，但它不是
 *   对字符做 OCR。旧的"固定大框 hash 变了"判据会被无关重绘触发，而修复后
 *   无关重绘反而更频繁，于是系统性地把修复后的数字拉低。
 * * **每个按键前都现拍一张新基线帧**，按键间隔里的重绘就不会造出假的快样本。
 * * **每次 screendump 都验证完整性。** 目标 PPM 在发命令**之前**先截断到 0，
 *   然后文件必须长到完整 PPM 的确切字节数（第一次 dump 时学到；1280x800 P6
 *   = 3,072,016 B）。不信任任何 HMP 回复当屏障：上一次 dump 的 `info status`
 *   迟到回复会伪造"已写完"的成功判定。这正是第一次重写里产出荒谬的 2 ms
 *   读数的 bug。文件大小是唯一无歧义的完成信号。
 * * **报告两个时间戳。** `upper` = dump 完成时间 - 按键发出时间：像素可见
 *   时刻的严格上界（包含一次完整 PPM 写盘 + QEMU 的 HMP 调度延迟）。
 *   `lower` = 前后两次 dump **发出**时间的中点：松散的下界，因为 QEMU 未必
 *   立刻处理 monitor 命令。门禁用 `upper`，结果不可能被乐观估计美化；
 *   `lower` 只打印出来展示未解析区间的宽度。
 * * **同一次运行里也测旧的"任意像素变了"判据**，旧偏差有多大直接可见。
 *
 * 本门禁是**机制**检查（帧提交是否接通 vs 2 Hz 时钟兜底 ~500 ms），不是绝对
 * 延迟 SLA；旧的绝对数字来自一个有已知低偏差的探针，未经重测不得复用。
 *
 * 退出码：0 = PASS，1 = 太慢 / 没看到字形，2 = 环境错误。
 * ==========================================================================*/
#include "skyprobe.h"
#include "skyhash.h"
#include "skyimg.h"

#define DARK_LEVEL 128
#define DIFF_LEVEL 6
#define MIN_PPM    1000000LL

static const char *KEYS[] = { "a", "b", "c", "d", "e", "f", "g", "h" };
#define N_KEYS 8

static const char *FATAL_PAT =
    "(?i)(kernel panic|stall watchdog|#PF|system halted|oom killer)";

/* 旧的（有偏差的）探针用的固定裁剪框，只保留用来在同一次启动里复现并量化
 * 它的判据。 */
static const int LEGACY_BOX[4] = { 300, 200, 1100, 650 };

/* ---- HMP + 完整 screendump ---------------------------------------------- */

typedef struct {
    sky_hmp_t h;
    long long ppm_size;
} probe_hmp_t;

static void hmp_drain_free(probe_hmp_t *p) { free(sky_hmp_drain(&p->h)); }

static int probe_connect(probe_hmp_t *p, int port)
{
    p->ppm_size = 0;
    if (sky_hmp_connect(&p->h, "127.0.0.1", port, 10.0) != 0) return -1;
    sky_hmp_set_timeout(&p->h, 0.05);
    hmp_drain_free(p);
    return 0;
}

static char *probe_cmd(probe_hmp_t *p, const char *cmd, double settle)
{
    sky_hmp_send(&p->h, cmd);
    if (settle > 0) sky_sleep_sec(settle);
    return sky_hmp_drain(&p->h);
}

/* 注入一个键，不带固定 settle；返回发出时刻。 */
static double probe_send_key(probe_hmp_t *p, const char *key)
{
    sky_hmp_set_timeout(&p->h, 0.001);
    hmp_drain_free(p);
    sky_hmp_set_timeout(&p->h, 0.05);
    char cmd[64];
    snprintf(cmd, sizeof cmd, "sendkey %s", key);
    sky_hmp_send(&p->h, cmd);
    return sky_mono_sec();
}

/* 拍一张**可证明完整**的 screendump。成功返回 1 并给出发出/完成时刻。 */
static int probe_shot(probe_hmp_t *p, const char *path, double timeout,
                      double *t_issue, double *t_done)
{
    if (sky_truncate(path) != 0) { *t_issue = *t_done = sky_mono_sec(); return 0; }
    char cmd[1024];
    snprintf(cmd, sizeof cmd, "screendump %s", path);
    if (sky_hmp_send(&p->h, cmd) != 0) { *t_issue = *t_done = sky_mono_sec(); return 0; }
    *t_issue = sky_mono_sec();
    double deadline = sky_mono_sec() + timeout;
    while (sky_mono_sec() < deadline) {
        long long size = sky_file_size(path);
        if (size < 0) size = 0;
        if (p->ppm_size == 0 && size >= MIN_PPM)
            p->ppm_size = sky_ppm_expected_size(path);   /* 头部已完整 */
        if (p->ppm_size && size == p->ppm_size) {
            *t_done = sky_mono_sec();
            /* 丢掉 HMP 提示符；screendump 本身没有文本回复。 */
            sky_hmp_set_timeout(&p->h, 0.001);
            hmp_drain_free(p);
            sky_hmp_set_timeout(&p->h, 0.05);
            return 1;
        }
        sky_sleep_sec(0.001);
    }
    *t_done = sky_mono_sec();
    return 0;
}

/* ---- 帧统计 -------------------------------------------------------------- */

typedef struct {
    unsigned char *strict_rgb;   /* 严格框内的 RGB */
    int            sw, sh;
    unsigned char *ink;          /* 严格框内的墨迹掩码 */
    char          *legacy_hash;  /* 旧判据：固定大框的 md5 */
    char          *strict_hash;  /* 严格框的 md5 */
} frame_stats_t;

static void frame_stats_free(frame_stats_t *f)
{
    free(f->strict_rgb);
    free(f->ink);
    free(f->legacy_hash);
    free(f->strict_hash);
    memset(f, 0, sizeof *f);
}

static int frame_stats(const char *path, const int *strict_box,
                       const int *legacy_box, frame_stats_t *out)
{
    memset(out, 0, sizeof *out);
    sky_ppm_t img;
    if (sky_ppm_read(path, &img) != 0) return -1;

    {
        int ow, oh;
        unsigned char *crop = sky_rgb_crop(img.rgb, img.w, img.h,
                                           legacy_box[0], legacy_box[1],
                                           legacy_box[2], legacy_box[3], &ow, &oh);
        out->legacy_hash = sky_md5_hex(crop, (size_t)ow * (size_t)oh * 3u);
        free(crop);
    }
    {
        int ow, oh;
        unsigned char *crop = sky_rgb_crop(img.rgb, img.w, img.h,
                                           strict_box[0], strict_box[1],
                                           strict_box[2], strict_box[3], &ow, &oh);
        out->sw = ow;
        out->sh = oh;
        out->strict_rgb = crop;
        out->strict_hash = sky_md5_hex(crop, (size_t)ow * (size_t)oh * 3u);
        size_t np = (size_t)ow * (size_t)oh;
        unsigned char *gray = (unsigned char *)sky_xmalloc(np ? np : 1);
        sky_rgb_to_gray(crop, np, gray);
        out->ink = (unsigned char *)sky_xmalloc(np ? np : 1);
        sky_gray_threshold_lt(gray, np, DARK_LEVEL, out->ink);
        free(gray);
    }
    sky_ppm_free(&img);
    return 0;
}

/* 用一次真实按键定位第一行文本周围的窄条。
 * 任务栏（底部 60 px，2 Hz 时钟）被排除在差分之外，时钟不会定义这个框。
 * 只用变化簇的**顶部**：render_band() 还会重绘状态栏，否则框会横跨整个窗口。 */
static int locate_text_line(const unsigned char *base_rgb, const unsigned char *cur_rgb,
                            int w, int h, int line_h, int *box, int *diffbox)
{
    size_t np = (size_t)w * (size_t)h;
    unsigned char *gray_a = (unsigned char *)sky_xmalloc(np);
    unsigned char *gray_b = (unsigned char *)sky_xmalloc(np);
    unsigned char *diff = (unsigned char *)sky_xmalloc(np);
    sky_rgb_to_gray(base_rgb, np, gray_a);
    sky_rgb_to_gray(cur_rgb, np, gray_b);
    sky_gray_diff(gray_a, gray_b, np, diff);
    unsigned char *mask = (unsigned char *)sky_xmalloc(np);
    sky_gray_threshold_ge(diff, np, DIFF_LEVEL, mask);
    free(gray_a); free(gray_b); free(diff);

    int upper_h = (h - 60 > 1) ? (h - 60) : 1;
    int x0, y0, x1, y1;
    int found = sky_gray_bbox(mask, w, upper_h, &x0, &y0, &x1, &y1);
    free(mask);
    if (!found) return 0;
    if (diffbox) { diffbox[0] = x0; diffbox[1] = y0; diffbox[2] = x1; diffbox[3] = y1; }

    int sx0 = (x0 - 16 > 0) ? (x0 - 16) : 0;
    int sy0 = (y0 - 4 > 0) ? (y0 - 4) : 0;
    int sx1 = (x1 + 240 > x0 + 260) ? (x1 + 240) : (x0 + 260);
    if (sx1 > w) sx1 = w;
    int sy1 = sy0 + line_h;
    if (sy1 > h) sy1 = h;
    if (sx1 <= sx0 || sy1 <= sy0) return 0;
    box[0] = sx0; box[1] = sy0; box[2] = sx1; box[3] = sy1;
    return 1;
}

static double percentile(const double *sorted, size_t n, double q)
{
    if (!n) return 0.0;
    size_t i = (size_t)((double)n * q);
    if (i >= n) i = n - 1;
    return sorted[i];
}

static int cmp_dbl(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv)
{
    char *root_arg = NULL, *qemu_arg = NULL, *label_arg = NULL;
    char *samples_s = NULL, *warmup_s = NULL, *wait_s = NULL, *port_s = NULL;
    char *timeout_s = NULL, *lineh_s = NULL, *box_arg = NULL;
    char *minink_s = NULL, *maxspan_s = NULL;
    char *p50_s = NULL, *p99_s = NULL, *warmmax_s = NULL;
    sky_args_t a;
    sky_args_init(&a);
    sky_args_opt(&a, "--root", &root_arg, NULL);
    sky_args_opt(&a, "--qemu", &qemu_arg, NULL);
    sky_args_opt(&a, "--label", &label_arg, NULL);
    sky_args_opt(&a, "--samples", &samples_s, NULL);
    sky_args_opt(&a, "--warmup", &warmup_s, NULL);
    sky_args_opt(&a, "--wait", &wait_s, NULL);
    sky_args_opt(&a, "--port", &port_s, NULL);
    sky_args_opt(&a, "--timeout-ms", &timeout_s, NULL);
    sky_args_opt(&a, "--line-h", &lineh_s, NULL);
    sky_args_opt(&a, "--box", &box_arg, NULL);
    sky_args_opt(&a, "--min-ink", &minink_s, NULL);
    sky_args_opt(&a, "--max-span", &maxspan_s, NULL);
    sky_args_opt(&a, "--p50-max", &p50_s, NULL);
    sky_args_opt(&a, "--p99-max", &p99_s, NULL);
    sky_args_opt(&a, "--warm-max", &warmmax_s, NULL);
    sky_args_parse(&a, argc, argv);

    char *root = root_arg ? sky_abspath(root_arg) : sky_repo_root(argv[0]);
    const char *qemu = qemu_arg ? qemu_arg : SKY_QEMU_DEFAULT;
    const char *label = label_arg ? label_arg : "";
    int samples = (int)sky_atoll(samples_s, 8);
    int warmup = (int)sky_atoll(warmup_s, 2);
    double wait = sky_atof(wait_s, 180.0);
    int port = (int)sky_atoll(port_s, 0);
    double timeout_ms = sky_atof(timeout_s, 2500.0);
    int line_h = (int)sky_atoll(lineh_s, 32);
    int min_ink = (int)sky_atoll(minink_s, 16);
    int max_span = (int)sky_atoll(maxspan_s, 64);
    double p50_max = sky_atof(p50_s, 350.0);
    double p99_max = sky_atof(p99_s, 450.0);
    double warm_max = sky_atof(warmmax_s, 450.0);

    char *iso = sky_path_join(root, "SkylineSystem-x86_64.iso");
    char *disk = sky_path_join(root, "disk.img");
    char *serial = sky_path_join(root, "display_latency_serial.log");
    char *shot = sky_path_join(root, "display_latency_frame.ppm");
    char *qerr_path = sky_path_join(root, "display_latency_qemu_stderr.log");
    const char *need[3] = { iso, disk, qemu };
    for (int i = 0; i < 3; i++)
        if (!sky_file_exists(need[i])) { printf("ENV ERROR: missing %s\n", need[i]); return 2; }
    sky_truncate(serial);   /* 截断而不是 remove（Windows） */

    sky_buf_t lines;
    sky_buf_init(&lines);
#define SAY(...) do { sky_buf_printf(&lines, __VA_ARGS__); sky_buf_putc(&lines, '\n'); \
                      printf(__VA_ARGS__); printf("\n"); } while (0)

    char stamp[32];
    sky_timestamp(stamp, sizeof stamp);
    char rname[256];
    snprintf(rname, sizeof rname, "display_latency_report_%s_%s.txt",
             (label && *label) ? label : "run", stamp);
    char *out_path = sky_path_join(root, rname);

    if (!port) port = sky_pick_port(45670);
    sky_qemu_cfg_t cfg = { qemu, iso, disk, serial, port };
    int argc_q = 0;
    char **qargs = sky_qemu_args(&cfg, &argc_q);

    SAY("DISPLAY LATENCY PROBE%s  HMP=127.0.0.1:%d", (label && *label) ? label : "", port);
    SAY("  criterion: NEW ink >= %d px in a localized cluster "
        "(width <= %d px, height <= %d px) on the auto-located text line",
        min_ink, max_span, line_h + 6);

    sky_proc_t proc;
    if (sky_proc_spawn(&proc, qargs, root, qerr_path) != 0) sky_die("cannot spawn qemu");

    sky_rx_t *rx_ready = sky_rx_compile("\\[perf\\] desktop ready in");
    sky_rx_t *rx_notepad = sky_rx_compile("\\[notepad\\] start content=");
    sky_rx_t *rx_fatal = sky_rx_compile(FATAL_PAT);

    probe_hmp_t hmp;
    hmp.h.fd = -1;
    hmp.ppm_size = 0;
    int rc = 2;
    double p50 = 0, p99 = 0, wmax = 0;

    sky_sleep_sec(1.5);
    if (sky_proc_exited(&proc)) { SAY("ENV ERROR: QEMU exited immediately"); goto cleanup; }
    if (!sky_wait_marker(serial, rx_ready, wait, &proc, 0.1, NULL)) {
        SAY("FAIL: desktop never became ready");
        rc = 1;
        goto cleanup;
    }
    for (int i = 0; i < 20; i++) {
        if (probe_connect(&hmp, port) == 0) break;
        sky_sleep_sec(0.5);
    }
    if (hmp.h.fd < 0) { SAY("ENV ERROR: cannot connect to HMP"); rc = 2; goto cleanup; }

    free(probe_cmd(&hmp, "sendkey ctrl-alt-n", 0.6));
    if (!sky_wait_marker(serial, rx_notepad, 30.0, &proc, 0.1, NULL)) {
        SAY("FAIL: Notepad did not start");
        rc = 1;
        goto cleanup;
    }
    sky_sleep_sec(1.5);

    {
        double t_issue, t_done;
        /* ---- 标定：用一次真实按键定位文本行 -------------------------- */
        if (!probe_shot(&hmp, shot, 1.0, &t_issue, &t_done)) {
            SAY("ENV ERROR: cannot read screendump (calibration)");
            rc = 2;
            goto cleanup;
        }
        SAY("  full PPM size learned: %lld bytes", hmp.ppm_size);

        sky_ppm_t cal_base;
        if (sky_ppm_read(shot, &cal_base) != 0) {
            SAY("ENV ERROR: cannot decode calibration frame");
            rc = 2;
            goto cleanup;
        }
        double t_cal0 = probe_send_key(&hmp, "a");
        double t_prev = (t_issue > t_cal0) ? t_issue : t_cal0;
        int cal_box[4] = { 0, 0, 0, 0 };
        int diff_box[4] = { 0, 0, 0, 0 };
        int have_cal = 0;
        double cal_dt = -1.0;
        double end = t_cal0 + timeout_ms / 1000.0;
        while (sky_mono_sec() < end) {
            double ti, td;
            if (!probe_shot(&hmp, shot, 1.0, &ti, &td)) continue;
            sky_ppm_t cur;
            if (sky_ppm_read(shot, &cur) != 0) { t_prev = ti; continue; }
            int found = locate_text_line(cal_base.rgb, cur.rgb, cur.w, cur.h,
                                         line_h, cal_box, diff_box);
            sky_ppm_free(&cur);
            if (found) {
                have_cal = 1;
                cal_dt = ((t_prev + ti) * 0.5 - t_cal0) * 1000.0;
                break;
            }
            t_prev = ti;
        }
        sky_ppm_free(&cal_base);

        if (box_arg && *box_arg) {
            int v[4];
            if (sscanf(box_arg, "%d,%d,%d,%d", &v[0], &v[1], &v[2], &v[3]) != 4) {
                SAY("ENV ERROR: --box must be x0,y0,x1,y1");
                rc = 2;
                goto cleanup;
            }
            memcpy(cal_box, v, sizeof v);
            SAY("  strict box overridden by --box: %d,%d,%d,%d",
                cal_box[0], cal_box[1], cal_box[2], cal_box[3]);
        } else if (!have_cal) {
            SAY("ENV ERROR: could not locate the Notepad text line");
            rc = 2;
            goto cleanup;
        } else {
            SAY("  calibration key 'a': %.1f ms (loose lower bound), "
                "full-frame diff bbox=%d,%d,%d,%d",
                cal_dt, diff_box[0], diff_box[1], diff_box[2], diff_box[3]);
            SAY("  auto text-line strip: %d,%d,%d,%d "
                "(taskbar + status bar excluded)",
                cal_box[0], cal_box[1], cal_box[2], cal_box[3]);
        }

        int sw = cal_box[2] - cal_box[0];
        int sh = cal_box[3] - cal_box[1];
        sky_sleep_sec(0.2);

        /* 轮询开销标定走与测量循环**完全相同**的 shot()+frame_stats() 路径，
         * 所以这个数字直接可比。 */
        double t_probe = sky_mono_sec();
        for (int i = 0; i < 10; i++) {
            double ti, td;
            probe_shot(&hmp, shot, 1.0, &ti, &td);
            frame_stats_t fs;
            if (frame_stats(shot, cal_box, LEGACY_BOX, &fs) == 0) frame_stats_free(&fs);
        }
        double poll_ms = (sky_mono_sec() - t_probe) * 100.0;
        SAY("  probe poll overhead: %.1f ms/sample (verified dump+decode)", poll_ms);

        size_t cap = (size_t)(samples + warmup + 1);
        double *strict_s = (double *)sky_xmalloc(sizeof(double) * cap);
        double *legacy_s = (double *)sky_xmalloc(sizeof(double) * cap);
        double *any_s = (double *)sky_xmalloc(sizeof(double) * cap);
        double *strict_w = (double *)sky_xmalloc(sizeof(double) * cap);
        double *legacy_w = (double *)sky_xmalloc(sizeof(double) * cap);
        double *any_w = (double *)sky_xmalloc(sizeof(double) * cap);
        double *est_s = (double *)sky_xmalloc(sizeof(double) * cap);
        size_t ns = 0, nw = 0, nest = 0;

        for (int i = 0; i < samples + warmup; i++) {
            const char *k = KEYS[i % N_KEYS];
            double ti, td;
            /* 每个键之前现拍一张完整基线帧。 */
            if (!probe_shot(&hmp, shot, 1.0, &ti, &td)) {
                SAY("  sample %d: ENV ERROR baseline dump failed", i + 1);
                if (i < warmup) strict_w[nw++] = timeout_ms;
                else strict_s[ns++] = timeout_ms;
                continue;
            }
            frame_stats_t base;
            if (frame_stats(shot, cal_box, LEGACY_BOX, &base) != 0) {
                if (i < warmup) strict_w[nw++] = timeout_ms;
                else strict_s[ns++] = timeout_ms;
                continue;
            }
            double t0 = probe_send_key(&hmp, k);
            double t_prev2 = (ti > t0) ? ti : t0;

            double dt_strict = -1, dt_legacy = -1, dt_any = -1, est_strict = -1;
            long seen_n = 0; int seen_x = 0, seen_y = 0;
            long peak_n = 0; int peak_x = 0, peak_y = 0;
            double end2 = t0 + timeout_ms / 1000.0;
            while (sky_mono_sec() < end2) {
                double t_now, t_dn;
                if (!probe_shot(&hmp, shot, 1.0, &t_now, &t_dn)) { t_prev2 = t_now; continue; }
                /* upper 是严格上界：QEMU 写完这张 dump 时帧缓冲里已经有字形。 */
                double upper = (t_dn - t0) * 1000.0;
                double est = ((t_prev2 + t_now) * 0.5 - t0) * 1000.0;

                frame_stats_t s;
                if (frame_stats(shot, cal_box, LEGACY_BOX, &s) != 0) { t_prev2 = t_now; continue; }
                if (dt_legacy < 0 && strcmp(s.legacy_hash, base.legacy_hash))
                    dt_legacy = upper;
                if (dt_any < 0 && strcmp(s.strict_hash, base.strict_hash))
                    dt_any = upper;
                if (dt_strict < 0) {
                    long n = 0;
                    int bx0 = 1 << 30, by0 = 1 << 30, bx1 = -1, by1 = -1;
                    for (int y = 0; y < sh; y++) {
                        for (int x = 0; x < sw; x++) {
                            size_t idx = (size_t)y * (size_t)sw + (size_t)x;
                            if (s.ink[idx] && !base.ink[idx]) {
                                n++;
                                if (x < bx0) bx0 = x;
                                if (x > bx1) bx1 = x;
                                if (y < by0) by0 = y;
                                if (y > by1) by1 = y;
                            }
                        }
                    }
                    int spanx = n ? (bx1 - bx0 + 1) : 0;
                    int spany = n ? (by1 - by0 + 1) : 0;
                    if (n > peak_n) { peak_n = n; peak_x = spanx; peak_y = spany; }
                    if (n >= min_ink && spanx <= max_span && spany <= line_h + 6) {
                        dt_strict = upper;
                        est_strict = est;
                        seen_n = n; seen_x = spanx; seen_y = spany;
                    }
                }
                frame_stats_free(&s);
                t_prev2 = t_now;
                if (dt_strict >= 0) break;
            }

            int is_warm = (i < warmup);
            const char *tag = is_warm ? "warm  " : "steady";
            double d_s = (dt_strict >= 0) ? dt_strict : timeout_ms;
            double d_l = (dt_legacy >= 0) ? dt_legacy : timeout_ms;
            double d_a = (dt_any >= 0) ? dt_any : timeout_ms;
            if (is_warm) {
                strict_w[nw] = d_s; legacy_w[nw] = d_l; any_w[nw] = d_a; nw++;
            } else {
                strict_s[ns] = d_s; legacy_s[ns] = d_l; any_s[ns] = d_a; ns++;
                if (est_strict >= 0) est_s[nest++] = est_strict;
            }
            if (dt_strict < 0) {
                SAY("  %s %2d: NO GLYPH CONFIRMED within %.0f ms "
                    "(legacy=%.1f, any-strict=%.1f; peak ink/span=%ld/%dx%d, "
                    "needs >=%d / <=%dx%d)",
                    tag, i + 1, timeout_ms, d_l, d_a, peak_n, peak_x, peak_y,
                    min_ink, max_span, line_h + 6);
            } else {
                SAY("  %s %2d: strict=%.1f ms (lower %.1f)  legacy=%.1f  "
                    "any-strict=%.1f  [ink=%ld span=%dx%d]",
                    tag, i + 1, d_s, est_strict, d_l, d_a, seen_n, seen_x, seen_y);
            }
            frame_stats_free(&base);
            sky_sleep_sec(0.15);
        }

        qsort(strict_s, ns, sizeof(double), cmp_dbl);
        qsort(legacy_s, ns, sizeof(double), cmp_dbl);
        qsort(any_s, ns, sizeof(double), cmp_dbl);
        qsort(est_s, nest, sizeof(double), cmp_dbl);
        p50 = percentile(strict_s, ns, 0.50);
        p99 = percentile(strict_s, ns, 0.99);
        double l50 = percentile(legacy_s, ns, 0.50);
        double a50 = percentile(any_s, ns, 0.50);
        SAY("%s", "");
        SAY("  STRICT upper bound (positive glyph confirmation) "
            "p50=%.1f ms  p99=%.1f ms (n=%zu)", p50, p99, ns);
        if (nest)
            SAY("  STRICT lower bound (loose, HMP scheduling) p50=%.1f ms  p99=%.1f ms",
                percentile(est_s, nest, 0.50), percentile(est_s, nest, 0.99));
        else
            SAY("  STRICT lower bound: n/a (no glyph confirmed)");
        SAY("  LEGACY (any pixel in fixed box)      p50=%.1f ms  p99=%.1f ms",
            l50, percentile(legacy_s, ns, 0.99));
        SAY("  ANY-STRICT (any pixel in tight strip) p50=%.1f ms  p99=%.1f ms",
            a50, percentile(any_s, ns, 0.99));
        SAY("  criterion+crop bias (legacy - strict) p50: %+.1f ms", l50 - p50);
        wmax = 0;
        for (size_t i = 0; i < nw; i++) if (strict_w[i] > wmax) wmax = strict_w[i];
        SAY("  warmup strict max: %.1f ms (n=%zu)", wmax, nw);
        SAY("  timing resolution: %.1f ms/poll; `upper` includes one full "
            "PPM write and is conservative.", poll_ms);

        int ok = (p50 < p50_max) && (p99 < p99_max) && (wmax < warm_max);
        SAY("RESULT: %s (strict upper p50<%.0f / p99<%.0f, warmup max<%.0f ms; "
            "2 Hz clock fallback ~500 ms)",
            ok ? "PASS" : "FAIL", p50_max, p99_max, warm_max);
        rc = ok ? 0 : 1;

        free(strict_s); free(legacy_s); free(any_s);
        free(strict_w); free(legacy_w); free(any_w); free(est_s);
        (void)sw;
    }

cleanup:
    if (hmp.h.fd >= 0) {
        free(probe_cmd(&hmp, "quit", 0.3));
        sky_hmp_close(&hmp.h);
    }
    sky_qemu_stop(&proc);

    /* 绝不能再让一次 fatal 内核日志被下一轮的开头截断毁掉。 */
    {
        char *txt = sky_read_serial(serial);
        if (sky_rx_search(rx_fatal, txt, NULL)) {
            char fname[256];
            snprintf(fname, sizeof fname, "display_latency_serial_fatal_%s.log", stamp);
            char *dst = sky_path_join(root, fname);
            if (sky_copy_file(serial, dst) == 0)
                SAY("  fatal markers found: serial archived to %s", dst);
            free(dst);
        }
        free(txt);
    }
    SAY("  report: %s", out_path);
    sky_write_file(out_path, lines.p, lines.len);

    sky_rx_free(rx_ready);
    sky_rx_free(rx_notepad);
    sky_rx_free(rx_fatal);
    sky_buf_free(&lines);
    free(qargs);
    free(iso);
    free(disk);
    free(serial);
    free(shot);
    free(qerr_path);
    free(out_path);
    free(root);
    sky_args_free(&a);
    return rc;
}
