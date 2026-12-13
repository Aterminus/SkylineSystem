// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/input_latency_probe.c —— Notepad/Explorer 按键延迟 vs 文档大小
 * ============================================================================
 * 测什么
 * ------
 * 客户端在"第一批键离开共享键盘环"的瞬间打一个戳，重绘完再打一个，每 32 批
 * 打印一次：
 *
 *     [notepad] input_lat  n=32 p50=<us> p99=<us> qmax=<n>   # 取出 -> 画完
 *     [notepad] e2e_lat    n=32 p50=<us> p99=<us> skip=<n>    # 内核入环 -> 画完
 *     [notepad] render_lat n=32 p50=<us> p99=<us>             # 纯绘制
 *     [explorer] input_lat / render_lat ...
 *
 * 32 样本窗口的 p99 就是窗口最大值，读作"最差的一批"。qmax 是批次开始时
 * 环里已经排着的事件数：0/1 表示输入从不排队等帧，更大表示会等。
 *
 * 文档大小扫描才是重点：延迟以前会随屏幕上字形数量增长，所以 "1 行" 和
 * "20 行" 要分开测（--prefill-lines）。每行 --prefill-chars 个字符。
 *
 * 无丢键证据：测完按键后发 Ctrl+S，把 Notepad 的 `[notepad] len=<chars> lines=<n>`
 * 与注入的字符数比对。保存还会打印 TTF 缓存命中率。
 *
 * 退出码：0 = PASS，1 = 缺数据/长度不符，2 = 环境错误。
 * ==========================================================================*/
#include "skyprobe.h"

static const char *ALPHABET = "abcdefghijklmnopqrstuvwxyz0123456789";

/* 按 group 个一组注入键名（吞吐用）。 */
static void hmp_keys(sky_hmp_t *h, const char *const *names, int n,
                     double settle, int group)
{
    for (int i = 0; i < n; i += group) {
        sky_buf_t b;
        sky_buf_init(&b);
        int end = (i + group < n) ? i + group : n;
        for (int k = i; k < end; k++) {
            if (k > i) sky_buf_putc(&b, '\n');
            sky_buf_printf(&b, "sendkey %s", names[k]);
        }
        free(sky_hmp_cmd(h, b.p, settle));
        sky_buf_free(&b);
    }
}

static int find_lat(const char *text, const char *tag, const char *kind,
                    long long *n, long long *p50, long long *p99)
{
    char pat[128];
    snprintf(pat, sizeof pat, "\\[%s\\] %s n=([0-9]+) p50=([0-9]+)us p99=([0-9]+)us",
             tag, kind);
    sky_rx_t *rx = sky_rx_compile(pat);
    if (!rx) return 0;
    size_t len = strlen(text), off = 0;
    int found = 0;
    while (off <= len) {
        sky_rx_match_t m;
        if (!sky_rx_search_len(rx, text + off, len - off, &m)) break;
        *n = sky_rx_group_int(text + off, &m, 1, 0);
        *p50 = sky_rx_group_int(text + off, &m, 2, 0);
        *p99 = sky_rx_group_int(text + off, &m, 3, 0);
        found = 1;
        off += (m.end > 0) ? (size_t)m.end : 1;
    }
    sky_rx_free(rx);
    return found;
}

int main(int argc, char **argv)
{
    char *root_arg = NULL, *qemu_arg = NULL;
    char *keys_s = NULL, *gap_s = NULL, *plines_s = NULL, *pchars_s = NULL;
    char *wait_s = NULL, *label_arg = NULL, *port_s = NULL;
    int skip_explorer = 0;
    sky_args_t a;
    sky_args_init(&a);
    sky_args_opt(&a, "--root", &root_arg, NULL);
    sky_args_opt(&a, "--qemu", &qemu_arg, NULL);
    sky_args_opt(&a, "--keys", &keys_s, NULL);
    sky_args_opt(&a, "--gap", &gap_s, NULL);
    sky_args_opt(&a, "--prefill-lines", &plines_s, NULL);
    sky_args_opt(&a, "--prefill-chars", &pchars_s, NULL);
    sky_args_opt(&a, "--skip-explorer", NULL, &skip_explorer);
    sky_args_opt(&a, "--wait", &wait_s, NULL);
    sky_args_opt(&a, "--label", &label_arg, NULL);
    sky_args_opt(&a, "--port", &port_s, NULL);
    sky_args_parse(&a, argc, argv);

    char *root = root_arg ? sky_abspath(root_arg) : sky_repo_root(argv[0]);
    const char *qemu = qemu_arg ? qemu_arg : SKY_QEMU_DEFAULT;
    int keys = (int)sky_atoll(keys_s, 40);
    double gap = sky_atof(gap_s, 0.05);
    int plines = (int)sky_atoll(plines_s, 1);
    int pchars = (int)sky_atoll(pchars_s, 60);
    double wait = sky_atof(wait_s, 180.0);
    int port = (int)sky_atoll(port_s, 0);

    char *iso = sky_path_join(root, "SkylineSystem-x86_64.iso");
    char *disk = sky_path_join(root, "disk.img");
    char *serial = sky_path_join(root, "input_latency_serial.log");
    char *qerr_path = sky_path_join(root, "input_latency_qemu_stderr.log");
    const char *need[3] = { iso, disk, qemu };
    for (int i = 0; i < 3; i++)
        if (!sky_file_exists(need[i])) { printf("ENV ERROR: missing %s\n", need[i]); return 2; }

    /* 直接截断即可：QEMU 的 -serial file: 本身也是 O_TRUNC 打开；旧实现用
     * os.remove，Windows 的 safe-delete 会拦截，残留日志会污染延迟/len 断言。 */
    sky_truncate(serial);

    if (!port) port = sky_pick_port(45670);
    printf("  HMP    : 127.0.0.1:%d\n", port);

    sky_qemu_cfg_t cfg = { qemu, iso, disk, serial, port };
    int argc_q = 0;
    char **qargs = sky_qemu_args(&cfg, &argc_q);

    printf("INPUT LATENCY PROBE%s  lines=%d chars/line=%d keys=%d\n",
           label_arg ? label_arg : "", plines, pchars, keys);
    sky_proc_t proc;
    if (sky_proc_spawn(&proc, qargs, root, qerr_path) != 0) sky_die("cannot spawn qemu");

    /* 与稳定门禁对齐：给 QEMU 一点时间把 telnet monitor 真正 listen 起来。 */
    sky_sleep_sec(1.5);
    if (sky_proc_exited(&proc)) {
        printf("ENV ERROR: QEMU exited immediately (see input_latency_qemu_stderr.log)\n");
        return 2;
    }

    sky_rx_t *rx_ready = sky_rx_compile("\\[perf\\] desktop ready in");
    sky_rx_t *rx_np_in = sky_rx_compile("\\[notepad\\] input_lat");
    sky_rx_t *rx_ex_in = sky_rx_compile("\\[explorer\\] input_lat");
    sky_rx_t *rx_len = sky_rx_compile("\\[notepad\\] len=([0-9]+) lines=([0-9]+)");
    sky_rx_t *rx_ex_start = sky_rx_compile("\\[explorer\\] start content=");

    sky_hmp_t hmp;
    sky_hmp_init(&hmp);
    int rc = 1;

    if (!sky_wait_marker(serial, rx_ready, wait, &proc, 0.15, NULL)) {
        printf("FAIL: desktop never became ready\n");
        goto done;
    }
    for (int i = 0; i < 20; i++) {
        if (sky_hmp_connect(&hmp, "127.0.0.1", port, 10.0) == 0) break;
        sky_sleep_sec(0.5);
    }
    if (!sky_hmp_open(&hmp)) { printf("ENV ERROR: cannot connect to HMP\n"); rc = 2; goto done; }

    /* ---- Notepad: 聚焦、铺 N 行、然后打字 -------------------------------- */
    free(sky_hmp_cmd(&hmp, "sendkey ctrl-alt-n", 0.6));
    sky_sleep_sec(1.5);

    for (int ln = 0; ln < plines; ln++) {
        const char **pat = (const char **)sky_xmalloc(sizeof(char *) * (size_t)pchars);
        for (int i = 0; i < pchars; i++)
            pat[i] = sky_xstrndup(&ALPHABET[(ln * 7 + i) % strlen(ALPHABET)], 1);
        hmp_keys(&hmp, pat, pchars, 0.06, 8);
        for (int i = 0; i < pchars; i++) free((void *)pat[i]);
        free(pat);
        const char *ret[] = { "ret" };
        hmp_keys(&hmp, ret, 1, 0.05, 1);
    }
    sky_sleep_sec(0.8);
    int prefill_chars = plines * pchars + plines;

    /* QEMU 的 sendkey 组合键偶尔会把修饰键抬起事件丢掉：探针开头发过
     * ctrl-alt-n，若 ALT 粘在内核 mods 里，Notepad 会按设计忽略所有
     * Ctrl+Alt+*（含 Ctrl+S）-> len= 永远不打印。先补一次裸 alt 清粘性。 */
    {
        int base = 0;
        char *t = sky_read_serial(serial);
        base = (int)sky_rx_count(rx_len, t);
        free(t);
        for (int k = 0; k < 5; k++) {
            free(sky_hmp_cmd(&hmp, "sendkey alt", 0.3));
            free(sky_hmp_cmd(&hmp, "sendkey ctrl-s", 0.8));
            sky_sleep_sec(1.0);
            t = sky_read_serial(serial);
            int now = (int)sky_rx_count(rx_len, t);
            free(t);
            if (now > base) break;
        }
    }

    long long base_len = prefill_chars;
    {
        char *t = sky_read_serial(serial);
        sky_rx_match_t m;
        if (sky_rx_search(rx_len, t, &m))
            base_len = sky_rx_group_int(t, &m, 1, prefill_chars);
        free(t);
    }

    /* ---- 打字直到出现一条**新的** input_lat 汇总行 ------------------------ */
    int sent_np = 0;
    int ok_np = 0;
    {
        char *t = sky_read_serial(serial);
        size_t before = sky_rx_count(rx_np_in, t);
        free(t);
        double end = sky_mono_sec() + 60.0;
        while (sent_np < keys * 6 && sky_mono_sec() < end) {
            char cmd[64];
            snprintf(cmd, sizeof cmd, "sendkey %c",
                     ALPHABET[sent_np % (int)strlen(ALPHABET)]);
            free(sky_hmp_cmd(&hmp, cmd, gap));
            sent_np++;
            if (sent_np % 8 == 0) {
                t = sky_read_serial(serial);
                size_t now = sky_rx_count(rx_np_in, t);
                free(t);
                if (now > before) { ok_np = 1; break; }
            }
        }
        if (!ok_np) {
            t = sky_read_serial(serial);
            ok_np = sky_rx_count(rx_np_in, t) > before;
            free(t);
        }
    }

    /* Ctrl+S：打印 len= 与 TTF 缓存统计。 */
    {
        char *t = sky_read_serial(serial);
        int base = (int)sky_rx_count(rx_len, t);
        free(t);
        for (int k = 0; k < 5; k++) {
            free(sky_hmp_cmd(&hmp, "sendkey alt", 0.3));
            free(sky_hmp_cmd(&hmp, "sendkey ctrl-s", 0.8));
            sky_sleep_sec(1.0);
            t = sky_read_serial(serial);
            int now = (int)sky_rx_count(rx_len, t);
            free(t);
            if (now > base) break;
        }
    }

    long long got_len = -1, got_lines = -1;
    {
        char *t = sky_read_serial(serial);
        sky_rx_match_t m;
        if (sky_rx_search(rx_len, t, &m)) {
            got_len = sky_rx_group_int(t, &m, 1, -1);
            got_lines = sky_rx_group_int(t, &m, 2, -1);
        }
        free(t);
    }

    /* ---- Explorer（可选，文档大小对它无意义） ---------------------------- */
    int ok_ex = 1;
    if (!skip_explorer) {
        free(sky_hmp_cmd(&hmp, "sendkey ctrl-alt-e", 0.6));
        sky_wait_marker(serial, rx_ex_start, 30.0, &proc, 0.15, NULL);
        sky_sleep_sec(2.0);

        char *t = sky_read_serial(serial);
        size_t before = sky_rx_count(rx_ex_in, t);
        free(t);
        int sent = 0;
        double end = sky_mono_sec() + 60.0;
        while (sent < keys * 6 && sky_mono_sec() < end) {
            free(sky_hmp_cmd(&hmp, "sendkey down", gap));
            sent++;
            if (sent % 8 == 0) {
                t = sky_read_serial(serial);
                size_t now = sky_rx_count(rx_ex_in, t);
                free(t);
                if (now > before) { ok_ex = 1; break; }
            }
        }
    }

    /* ---- 汇总 ------------------------------------------------------------ */
    {
        char *text = sky_read_serial(serial);
        long long n, p50, p99;
        int has_in = find_lat(text, "notepad", "input_lat", &n, &p50, &p99);
        long long np_in_n = n, np_in_p50 = p50, np_in_p99 = p99;
        int has_rd = find_lat(text, "notepad", "render_lat", &n, &p50, &p99);
        long long np_rd_n = n, np_rd_p50 = p50, np_rd_p99 = p99;
        int has_e2 = find_lat(text, "notepad", "e2e_lat", &n, &p50, &p99);
        long long np_e2_n = n, np_e2_p50 = p50, np_e2_p99 = p99;

        printf("  notepad  input : %s\n",
               has_in ? "ok" : "MISSING");
        if (has_in)
            printf("                   n=%lld p50=%lldus p99=%lldus\n",
                   np_in_n, np_in_p50, np_in_p99);
        printf("  notepad  render: %s\n", has_rd ? "ok" : "MISSING");
        if (has_rd)
            printf("                   n=%lld p50=%lldus p99=%lldus\n",
                   np_rd_n, np_rd_p50, np_rd_p99);
        printf("  notepad  e2e   : %s\n", has_e2 ? "ok" : "MISSING");
        if (has_e2)
            printf("                   n=%lld p50=%lldus p99=%lldus\n",
                   np_e2_n, np_e2_p50, np_e2_p99);

        int has_ex_in = 0, has_ex_rd = 0;
        long long ex_in_n = 0, ex_in_p50 = 0, ex_in_p99 = 0;
        long long ex_rd_n = 0, ex_rd_p50 = 0, ex_rd_p99 = 0;
        if (!skip_explorer) {
            has_ex_in = find_lat(text, "explorer", "input_lat",
                                 &ex_in_n, &ex_in_p50, &ex_in_p99);
            has_ex_rd = find_lat(text, "explorer", "render_lat",
                                 &ex_rd_n, &ex_rd_p50, &ex_rd_p99);
            printf("  explorer input : %s\n", has_ex_in ? "ok" : "MISSING");
            if (has_ex_in)
                printf("                   n=%lld p50=%lldus p99=%lldus\n",
                       ex_in_n, ex_in_p50, ex_in_p99);
            printf("  explorer render: %s\n", has_ex_rd ? "ok" : "MISSING");
            if (has_ex_rd)
                printf("                   n=%lld p50=%lldus p99=%lldus\n",
                       ex_rd_n, ex_rd_p50, ex_rd_p99);
        }

        long long want_len = base_len + sent_np;
        int ok_len = 0;
        if (got_len >= 0) {
            ok_len = (got_len == want_len);
            printf("  len            : got=%lld lines=%lld want=%lld -> %s\n",
                   got_len, got_lines, want_len,
                   ok_len ? "OK" : "MISMATCH (dropped keys!)");
        } else {
            printf("  len            : MISSING (no [notepad] len= marker)\n");
        }

        rc = (ok_np && has_in && ok_len &&
              (skip_explorer || (ok_ex && has_ex_in))) ? 0 : 1;
        printf("RESULT: %s\n", rc == 0 ? "PASS" : "FAIL");
        free(text);
    }

done:
    if (sky_hmp_open(&hmp)) {
        free(sky_hmp_cmd(&hmp, "quit", 0.3));
        sky_hmp_close(&hmp);
    }
    sky_qemu_stop(&proc);

    sky_rx_free(rx_ready);
    sky_rx_free(rx_np_in);
    sky_rx_free(rx_ex_in);
    sky_rx_free(rx_len);
    sky_rx_free(rx_ex_start);
    free(qargs);
    free(iso);
    free(disk);
    free(serial);
    free(qerr_path);
    free(root);
    sky_args_free(&a);
    return rc;
}
