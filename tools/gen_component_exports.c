// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/gen_component_exports.c —— 生成内核 .kout 导出表（组件 .ko 符号）
 * ============================================================================
 * 内核以前带一份入库的 component_exports.cpp，每个符号一行
 * `extern char kcsym_N[] __asm__("symbol")` + `KMOD_KEXPORT_STR`。那等于把导出
 * 列表变成手工维护的源文件：每加一个组件符号都要改生成源码并盯漂移。
 *
 * 本生成器改成在内核构建期跑：
 *   1. 读**已编译**的组件 .ko，收集其中的未定义符号（组件需要内核镜像提供的）；
 *   2. 产出一个小汇编文件，.kout 条目按**名字**引用内核符号（`.quad symbol`），
 *      最终链接时由链接器解析名字与地址 —— 没有任何地址或 C++ 声明被硬编码；
 *   3. 内核 Makefile 汇编该文件并链进镜像。
 *
 * 产物格式与 KMOD_KEXPORT_STR 产生的逐字节一致：
 *     kmod_export_t { symbol, contract, addr, size, abi, kind, ... }
 * 契约 kernel.component.v1，kind = KMOD_SYM_FUNC。
 * ==========================================================================*/
#include "skytool.h"
#include "skyregex.h"

#include <fcntl.h>
#include <sys/wait.h>

#define DEFAULT_KO_ROOT "kernel/bin-x86_64/components"
#define DEFAULT_OUT    "kernel/obj-x86_64/generated/component_exports.S"

/* 符号名直接出现在汇编里；只接受 GAS 能当标识符的字符集。 */
static int symbol_ok(const char *s)
{
    if (!*s) return 0;
    if (!(isalpha((unsigned char)s[0]) || s[0] == '_' || s[0] == '.' ||
          s[0] == '$' || s[0] == '@'))
        return 0;
    for (const char *p = s + 1; *p; p++)
        if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '.' ||
              *p == '$' || *p == '@'))
            return 0;
    return 1;
}

/* 从 kmod_abi.h 读一个字符串/整数宏，避免脚本和头文件各写一份常量。 */
static char *read_define(const char *path, const char *name, const char *def)
{
    char *text = sky_read_text(path);
    if (!text) return sky_xstrdup(def);
    sky_rx_t *rx = sky_rx_compile("#define[ \t]+[A-Za-z0-9_]+[ \t]+(\"[^\"]*\"|[-0-9A-Za-z_]+)");
    /* 名字要精确匹配，所以再手工比对一次捕获组前缀 */
    char *val = NULL;
    if (rx) {
        size_t len = strlen(text), off = 0;
        size_t nlen = strlen(name);
        while (off <= len) {
            sky_rx_match_t m;
            if (!sky_rx_search_len(rx, text + off, len - off, &m)) break;
            const char *line = text + off + m.start;
            const char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            p += 7;   /* "#define" */
            while (*p == ' ' || *p == '\t') p++;
            if (!strncmp(p, name, nlen) &&
                (p[nlen] == ' ' || p[nlen] == '\t')) {
                val = sky_rx_group(text + off, &m, 1);
                break;
            }
            off += (m.end > 0) ? (size_t)m.end : 1;
        }
        sky_rx_free(rx);
    }
    free(text);
    if (!val) return sky_xstrdup(def);
    if (val[0] == '"') {
        size_t n = strlen(val);
        char *r = sky_xstrndup(val + 1, n >= 2 ? n - 2 : 0);
        free(val);
        return r;
    }
    return val;   /* 数字：调用方自己转 */
}

/* 跑 `nm ...` 并把 stdout 收回来（malloc）。失败返回 NULL。 */
static char *run_nm(char *const argv[])
{
    int fds[2];
    if (pipe(fds) != 0) return NULL;
    pid_t pid = fork();
    if (pid < 0) { close(fds[0]); close(fds[1]); return NULL; }
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        int nul = open("/dev/null", O_WRONLY);
        if (nul >= 0) { dup2(nul, STDERR_FILENO); close(nul); }
        close(fds[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(fds[1]);
    sky_buf_t b;
    sky_buf_init(&b);
    char tmp[8192];
    ssize_t r;
    while ((r = read(fds[0], tmp, sizeof tmp)) > 0) sky_buf_put(&b, tmp, (size_t)r);
    close(fds[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) { sky_buf_free(&b); return NULL; }
    return sky_buf_release(&b);
}

/* nm -u：未定义符号。 */
static void nm_undefined(const char *path, sky_strset_t *out)
{
    char *argv[] = { (char *)"nm", (char *)"-u", (char *)path, NULL };
    char *txt = run_nm(argv);
    if (!txt) sky_die("nm -u failed on %s", path);
    for (char *line = txt; line && *line; ) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        /* 形如 "                 U sym" 或 "U sym"；取最后两个字段 */
        char *tok[8];
        int nt = 0;
        for (char *p = strtok(line, " \t"); p && nt < 8; p = strtok(NULL, " \t"))
            tok[nt++] = p;
        if (nt >= 2 && !strcmp(tok[nt - 2], "U"))
            sky_strset_add(out, tok[nt - 1]);
        if (!nl) break;
        line = nl + 1;
    }
    free(txt);
}

/* nm --defined-only -g：模块自己导出的全局符号。 */
static void nm_defined_global(const char *path, sky_strset_t *out)
{
    char *argv[] = { (char *)"nm", (char *)"--defined-only", (char *)"-g",
                     (char *)path, NULL };
    char *txt = run_nm(argv);
    if (!txt) sky_die("nm --defined-only failed on %s", path);
    for (char *line = txt; line && *line; ) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        char *tok[8];
        int nt = 0;
        for (char *p = strtok(line, " \t"); p && nt < 8; p = strtok(NULL, " \t"))
            tok[nt++] = p;
        if (nt >= 3) sky_strset_add(out, tok[nt - 1]);
        if (!nl) break;
        line = nl + 1;
    }
    free(txt);
}

/* 把一个字符串按 16 字节一行写成 .byte 序列。 */
static void asm_bytes(sky_buf_t *out, const char *label, const char *text)
{
    sky_buf_printf(out, "%s:\n", label);
    size_t n = strlen(text) + 1;   /* 含结尾 NUL */
    for (size_t i = 0; i < n; i += 16) {
        sky_buf_puts(out, "    .byte ");
        for (size_t k = i; k < n && k < i + 16; k++) {
            if (k > i) sky_buf_putc(out, ',');
            sky_buf_printf(out, "0x%02x", (unsigned char)text[k]);
        }
        sky_buf_putc(out, '\n');
    }
}

static int emit(const sky_strlist_t *syms, const char *path,
                const char *contract, long kind, long abi)
{
    sky_buf_t b;
    sky_buf_init(&b);
    sky_buf_puts(&b, "/* GENERATED by tools/bin/gen_component_exports -- do not edit. */\n");
    sky_buf_printf(&b, "/* %zu kernel symbols referenced by component .ko files. */\n", syms->n);
    sky_buf_puts(&b, "/* Addresses are link-time relocations against kernel symbols, */\n");
    sky_buf_puts(&b, "/* not literal values baked into source. */\n\n");
    sky_buf_puts(&b, "    .section .rodata\n");
    sky_buf_puts(&b, "    .balign 8\n");
    asm_bytes(&b, ".Lkout_contract", contract);
    for (size_t i = 0; i < syms->n; i++) {
        char lbl[64];
        snprintf(lbl, sizeof lbl, ".Lkout_name_%zu", i);
        asm_bytes(&b, lbl, syms->v[i]);
    }
    sky_buf_puts(&b, "\n    .section .kout,\"aw\",@progbits\n    .balign 8\n");
    for (size_t i = 0; i < syms->n; i++) {
        sky_buf_printf(&b, ".Lkout_ent_%zu:\n", i);
        sky_buf_printf(&b, "    .quad .Lkout_name_%zu\n", i);
        sky_buf_puts(&b, "    .quad .Lkout_contract\n");
        sky_buf_printf(&b, "    .quad %s\n", syms->v[i]);
        sky_buf_puts(&b, "    .long 0\n");                 /* size */
        sky_buf_printf(&b, "    .long %ld\n", abi);        /* abi_version */
        sky_buf_printf(&b, "    .long %ld\n", kind);       /* kind */
        sky_buf_puts(&b, "    .long 0\n");                 /* flags */
        sky_buf_puts(&b, "    .long 0\n");                 /* aux */
        sky_buf_puts(&b, "    .long 0\n");                 /* reserved */
    }
    sky_buf_puts(&b, "\n    .section .note.GNU-stack,\"\",@progbits\n\n");

    /* 内容没变就不重写，避免无谓地触发内核重编。 */
    char *old = sky_read_text(path);
    if (old && !strcmp(old, b.p)) {
        printf("up to date: %s\n", path);
        free(old);
        sky_buf_free(&b);
        return 0;
    }
    free(old);

    char *dir = sky_dirname(path);
    if (dir && *dir && strcmp(dir, ".")) sky_mkdir_p(dir);
    free(dir);
    if (sky_write_file(path, b.p, b.len) != 0)
        sky_die("cannot write %s", path);
    printf("wrote %s %zu entries\n", path, syms->n);
    sky_buf_free(&b);
    return 1;
}

int main(int argc, char **argv)
{
    char *ko_root = NULL, *extra_ko = NULL, *out_path = NULL;
    sky_args_t a;
    sky_args_init(&a);
    sky_args_opt(&a, "--ko-root", &ko_root, NULL);
    sky_args_opt(&a, "--extra-ko", &extra_ko, NULL);
    sky_args_opt(&a, "--out", &out_path, NULL);
    sky_args_parse(&a, argc, argv);
    if (!ko_root) ko_root = sky_xstrdup(DEFAULT_KO_ROOT);
    if (!out_path) out_path = sky_xstrdup(DEFAULT_OUT);

    /* 仓库根：tools/bin/../.. */
    char *exe = sky_abspath(argv[0]);
    char *dir = sky_dirname(exe);
    char *up2 = sky_path_join(dir, "../..");
    char *root = sky_path_normalize(up2);
    free(up2);
    free(exe);
    free(dir);
    char *abi_h = sky_path_join(root, "kernel/include/kmod/kmod_abi.h");

    sky_strlist_t kos;
    sky_strlist_init(&kos);
    if (sky_walk_files(ko_root, ".ko", &kos) < 0) {
        printf("scanned 0 component .ko, 0 kernel symbols to export\n");
        sky_strlist_free(&kos);
        return 0;
    }
    if (extra_ko) sky_strlist_push(&kos, extra_ko);
    sky_strlist_sort(&kos);

    sky_strset_t undef, defined;
    sky_strset_init(&undef);
    sky_strset_init(&defined);
    for (size_t i = 0; i < kos.n; i++) {
        nm_undefined(kos.v[i], &undef);
        nm_defined_global(kos.v[i], &defined);
    }

    sky_strlist_t skipped, syms;
    sky_strlist_init(&skipped);
    sky_strlist_init(&syms);
    for (size_t i = 0; i < undef.cap; i++) {
        const char *s = undef.slot[i];
        if (!s) continue;
        if (sky_strset_has(&defined, s)) sky_strlist_push(&skipped, s);
        else sky_strlist_push(&syms, s);
    }
    sky_strlist_sort(&skipped);
    sky_strlist_sort(&syms);

    if (skipped.n) {
        printf("cross-module provided (skipped from kernel exports): %zu\n", skipped.n);
        for (size_t i = 0; i < skipped.n; i++) printf("  %s\n", skipped.v[i]);
    }
    printf("scanned %zu component .ko, %zu kernel symbols to export\n",
           kos.n, syms.n);

    int bad = 0;
    for (size_t i = 0; i < syms.n; i++)
        if (!symbol_ok(syms.v[i])) { bad++; if (bad <= 5) fprintf(stderr, "  bad symbol: %s\n", syms.v[i]); }
    if (bad) {
        fprintf(stderr, "error: %d symbols not representable in assembly\n", bad);
        return 2;
    }

    char *contract = read_define(abi_h, "KMOD_CONTRACT_KERNEL_COMPONENT",
                                 "kernel.component.v1");
    char *kind_s = read_define(abi_h, "KMOD_SYM_FUNC", "1");
    long kind = (long)strtol(kind_s, NULL, 0);
    free(kind_s);

    emit(&syms, out_path, contract, kind, 1);

    free(contract);
    free(abi_h);
    free(root);
    sky_strlist_free(&kos);
    sky_strlist_free(&skipped);
    sky_strlist_free(&syms);
    sky_strset_free(&undef);
    sky_strset_free(&defined);
    sky_args_free(&a);
    return 0;
}
