// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/check_spdx.c —— SkylineSystem 的 SPDX / REUSE 覆盖门禁
 * ============================================================================
 * 每个被跟踪的文件必须满足其一：
 *   * 内联携带 SPDX-FileCopyrightText + SPDX-License-Identifier（只写作者，
 *     不写文件名）；
 *   * 被 REUSE.toml 里的注解覆盖（数据/二进制/许可证正文这类没法写注释的）。
 * 用到的每个 SPDX 许可证标识符都必须在 LICENSES/ 下有对应正文。
 *
 * 用法：
 *   check_spdx              门禁：有缺口就 exit 1
 *   check_spdx --list       逐文件打印状态
 * ==========================================================================*/
#include "skytool.h"
#include "skyregex.h"

#include <sys/wait.h>

#define LICENSE_DIR "LICENSES"
#define REUSE_TOML  "REUSE.toml"

/* ---- glob（fnmatch 语义：* 跨 "/"） -------------------------------------- */

static int glob_match(const char *pat, const char *s)
{
    while (*pat) {
        if (*pat == '*') {
            /* 折叠连续的 * */
            while (pat[1] == '*') pat++;
            if (!pat[1]) return 1;
            for (const char *t = s; ; t++) {
                if (glob_match(pat + 1, t)) return 1;
                if (!*t) return 0;
            }
        }
        if (*pat == '?') {
            if (!*s) return 0;
            pat++; s++;
            continue;
        }
        if (*pat == '[') {
            const char *p = pat + 1;
            int neg = 0;
            if (*p == '!' || *p == '^') { neg = 1; p++; }
            int hit = 0;
            int first = 1;
            while (*p && (*p != ']' || first)) {
                first = 0;
                int a = (unsigned char)*p++;
                if (*p == '-' && p[1] && p[1] != ']') {
                    p++;
                    int b = (unsigned char)*p++;
                    if ((unsigned char)*s >= (unsigned)a && (unsigned char)*s <= (unsigned)b)
                        hit = 1;
                } else if ((unsigned char)*s == (unsigned)a) {
                    hit = 1;
                }
            }
            if (*p != ']') return 0;
            p++;
            if (neg) hit = !hit;
            if (!hit) return 0;
            pat = p;
            s++;
            continue;
        }
        if (*pat != *s) return 0;
        pat++;
        s++;
    }
    return !*s;
}

/* REUSE.toml 用 ** 表示任意深度；fnmatch 的 * 本身跨 "/"，折叠后语义一致。 */
static int annotation_matches(const char *path, const char *pat)
{
    sky_buf_t b;
    sky_buf_init(&b);
    for (const char *p = pat; *p;) {
        if (p[0] == '*' && p[1] == '*') {
            sky_buf_putc(&b, '*');
            p += 2;
            while (*p == '*') p++;
            continue;
        }
        sky_buf_putc(&b, *p++);
    }
    int r = glob_match(b.p ? b.p : "", path);
    sky_buf_free(&b);
    return r;
}

/* ---- 极简 TOML（只认 REUSE.toml 用到的那部分） --------------------------- */

typedef struct {
    sky_strlist_t paths;
    int           has_copy;
    int           has_lic;
    char         *lic_expr;
} reuse_ann_t;

typedef struct {
    reuse_ann_t *v;
    size_t       n;
    size_t       cap;
} reuse_anns_t;

static void reuse_push(reuse_anns_t *a, reuse_ann_t ann)
{
    if (a->n + 1 > a->cap) {
        a->cap = a->cap ? a->cap * 2 : 16;
        a->v = (reuse_ann_t *)sky_xrealloc(a->v, sizeof(reuse_ann_t) * a->cap);
    }
    a->v[a->n++] = ann;
}

/* 去掉 TOML 字符串两端的引号并处理基本转义。 */
static char *toml_unquote(const char *s, size_t n)
{
    sky_buf_t b;
    sky_buf_init(&b);
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\\' && i + 1 < n) {
            char c = s[++i];
            switch (c) {
            case 'n': sky_buf_putc(&b, '\n'); break;
            case 't': sky_buf_putc(&b, '\t'); break;
            case 'r': sky_buf_putc(&b, '\r'); break;
            case '"': sky_buf_putc(&b, '"'); break;
            case '\\': sky_buf_putc(&b, '\\'); break;
            default: sky_buf_putc(&b, c); break;
            }
        } else {
            sky_buf_putc(&b, s[i]);
        }
    }
    return sky_buf_release(&b);
}

static void reuse_load(const char *path, reuse_anns_t *out)
{
    memset(out, 0, sizeof *out);
    char *text = sky_read_text(path);
    if (!text) return;

    reuse_ann_t cur;
    memset(&cur, 0, sizeof cur);
    sky_strlist_init(&cur.paths);
    int in_ann = 0;
    int in_array = 0;
    sky_strlist_t pending;
    sky_strlist_init(&pending);

    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') continue;

        if (in_array) {
            /* 数组续行：收字符串直到 ']' */
            for (char *q = p; *q; q++) {
                if (*q == '"') {
                    char *e = strchr(q + 1, '"');
                    if (!e) break;
                    sky_strlist_push(&pending, toml_unquote(q + 1, (size_t)(e - q - 1)));
                    q = e;
                    continue;
                }
                if (*q == ']') { in_array = 0; break; }
            }
            if (!in_array) {
                for (size_t i = 0; i < pending.n; i++)
                    sky_strlist_push(&cur.paths, pending.v[i]);
                sky_strlist_free(&pending);
                sky_strlist_init(&pending);
            }
            continue;
        }

        if (!strncmp(p, "[[annotations]]", 14)) {
            if (in_ann) reuse_push(out, cur);
            memset(&cur, 0, sizeof cur);
            sky_strlist_init(&cur.paths);
            in_ann = 1;
            continue;
        }
        if (!in_ann) continue;

        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = p;
        size_t kl = strlen(key);
        while (kl && (key[kl - 1] == ' ' || key[kl - 1] == '\t')) key[--kl] = 0;
        char *val = eq + 1;
        while (*val == ' ' || *val == '\t') val++;

        if (!strcmp(key, "path")) {
            if (*val == '[') {
                if (strchr(val, ']')) {
                    for (char *q = val; *q; q++) {
                        if (*q != '"') continue;
                        char *e = strchr(q + 1, '"');
                        if (!e) break;
                        sky_strlist_push(&cur.paths, toml_unquote(q + 1, (size_t)(e - q - 1)));
                        q = e;
                    }
                } else {
                    in_array = 1;
                    sky_strlist_free(&pending);
                    sky_strlist_init(&pending);
                }
            } else if (*val == '"') {
                char *e = strrchr(val, '"');
                if (e && e > val)
                    sky_strlist_push(&cur.paths, toml_unquote(val + 1, (size_t)(e - val - 1)));
            }
        } else if (!strcmp(key, "SPDX-FileCopyrightText")) {
            cur.has_copy = 1;
        } else if (!strcmp(key, "SPDX-License-Identifier")) {
            cur.has_lic = 1;
            free(cur.lic_expr);
            cur.lic_expr = NULL;
            if (*val == '"') {
                char *e = strrchr(val, '"');
                if (e && e > val)
                    cur.lic_expr = toml_unquote(val + 1, (size_t)(e - val - 1));
            }
        }
    }
    if (in_ann) reuse_push(out, cur);
    sky_strlist_free(&pending);
    free(text);
}

/* ---- SPDX 标识符解析 ------------------------------------------------------ */

static int id_char(int c)
{
    return isalnum(c) || c == '.' || c == '+' || c == '-';
}

/* ^[A-Za-z0-9.+-]+(?: WITH [A-Za-z0-9.+-]+)?(?: (?:OR|AND) ...)*$ */
static int license_expr_ok(const char *s)
{
    const char *p = s;
    for (;;) {
        if (!id_char((unsigned char)*p)) return 0;
        while (id_char((unsigned char)*p)) p++;
        if (!strncmp(p, " WITH ", 6)) {
            p += 6;
            if (!id_char((unsigned char)*p)) return 0;
            while (id_char((unsigned char)*p)) p++;
        }
        if (!*p) return 1;
        if (!strncmp(p, " OR ", 4)) { p += 4; continue; }
        if (!strncmp(p, " AND ", 5)) { p += 5; continue; }
        return 0;
    }
}

/* 从一行里取 SPDX-License-Identifier 的值（只在行首是注释标记时才算）。 */
static char *license_id_from_line(const char *line)
{
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    static const char *prefixes[] = { "*", "//", "#", ";", "--", "/*",
                                      "<!--", "@REM", NULL };
    const char *hit = NULL;
    for (int i = 0; prefixes[i]; i++) {
        size_t n = strlen(prefixes[i]);
        if (!strncmp(p, prefixes[i], n)) { hit = p + n; break; }
    }
    if (!hit) return NULL;
    while (*hit == ' ' || *hit == '\t') hit++;
    static const char *tag = "SPDX-License-Identifier:";
    if (strncmp(hit, tag, strlen(tag))) return NULL;
    hit += strlen(tag);
    while (*hit == ' ' || *hit == '\t') hit++;
    const char *e = hit + strlen(hit);
    while (e > hit && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) e--;
    if (e == hit) return NULL;
    char *expr = sky_xstrndup(hit, (size_t)(e - hit));

    /* 去掉注释收尾 / 引号 / 逗号等非标识符字符。 */
    static const char *suffixes[] = { "*/", "-->", "\"", ",", "\\", NULL };
    for (int i = 0; suffixes[i]; i++) {
        size_t sl = strlen(suffixes[i]);
        size_t el = strlen(expr);
        if (el >= sl && !strcmp(expr + el - sl, suffixes[i])) {
            expr[el - sl] = 0;
            size_t k = strlen(expr);
            while (k && (expr[k - 1] == ' ' || expr[k - 1] == '\t')) expr[--k] = 0;
        }
    }
    if (!*expr || !license_expr_ok(expr)) { free(expr); return NULL; }
    return expr;
}

static void collect_ids_from_expr(const char *expr, sky_strset_t *ids)
{
    /* 按 " OR " / " AND " 切；每个 part 再按 " WITH " 拆成 base + exception。 */
    char *copy = sky_xstrdup(expr);
    char *p = copy;
    while (*p) {
        char *sep = NULL;
        for (char *q = p; *q; q++) {
            if ((!strncmp(q, " OR ", 4) || !strncmp(q, " AND ", 5))) { sep = q; break; }
        }
        char *part;
        if (sep) {
            *sep = 0;
            part = p;
            p = sep + (sep[1] == 'O' ? 4 : 5);
        } else {
            part = p;
            p = part + strlen(part);
        }
        while (*part == ' ') part++;
        size_t pl = strlen(part);
        while (pl && part[pl - 1] == ' ') part[--pl] = 0;
        if (!*part) continue;
        char *w = strstr(part, " WITH ");
        if (w) {
            *w = 0;
            sky_strset_add(ids, part);
            sky_strset_add(ids, w + 6);
        } else {
            sky_strset_add(ids, part);
        }
    }
    free(copy);
}

static void collect_ids_from_text(const char *text, sky_strset_t *ids)
{
    const char *line = text;
    while (*line) {
        const char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        char *buf = sky_xstrndup(line, len);
        char *expr = license_id_from_line(buf);
        if (expr) {
            collect_ids_from_expr(expr, ids);
            free(expr);
        }
        free(buf);
        if (!nl) break;
        line = nl + 1;
    }
}

/* ---- 主流程 -------------------------------------------------------------- */

static char *git_tracked_files(void)
{
    char *argv[] = { (char *)"git", (char *)"ls-files", (char *)"--cached",
                     (char *)"--others", (char *)"--exclude-standard", NULL };
    int fds[2];
    if (pipe(fds) != 0) sky_die("pipe failed");
    pid_t pid = fork();
    if (pid < 0) sky_die("fork failed");
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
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
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) sky_die("git ls-files failed");
    return sky_buf_release(&b);
}

int main(int argc, char **argv)
{
    int show_list = 0;
    sky_args_t a;
    sky_args_init(&a);
    sky_args_opt(&a, "--list", NULL, &show_list);
    sky_args_parse(&a, argc, argv);

    char *exe = sky_abspath(argv[0]);
    char *dir = sky_dirname(exe);
    char *up2 = sky_path_join(dir, "../..");
    char *root = sky_path_normalize(up2);
    free(up2);
    if (chdir(root) != 0) sky_die("cannot chdir to %s", root);

    char *listing = git_tracked_files();
    reuse_anns_t anns;
    reuse_load(REUSE_TOML, &anns);

    size_t covered_inline = 0, covered_annot = 0;
    sky_strlist_t uncovered;
    sky_strlist_init(&uncovered);
    sky_strset_t used_ids;
    sky_strset_init(&used_ids);

    size_t lic_prefix_len = strlen(LICENSE_DIR) + 1;
    char *save = NULL;
    for (char *path = strtok_r(listing, "\n", &save); path;
         path = strtok_r(NULL, "\n", &save)) {
        if (!*path) continue;
        if (!strncmp(path, LICENSE_DIR, strlen(LICENSE_DIR)) && path[lic_prefix_len - 1] == '/')
            continue;
        char *text = sky_read_text(path);
        if (!text) continue;
        int has_lic = strstr(text, "SPDX-License-Identifier") != NULL;
        int has_cp = strstr(text, "SPDX-FileCopyrightText") != NULL;
        if (has_lic && has_cp) {
            covered_inline++;
            collect_ids_from_text(text, &used_ids);
            if (show_list) printf("inline   %s\n", path);
            free(text);
            continue;
        }
        free(text);

        int ann_copy = 0, ann_lic = 0;
        for (size_t i = 0; i < anns.n && !(ann_copy && ann_lic); i++) {
            for (size_t k = 0; k < anns.v[i].paths.n; k++) {
                if (annotation_matches(path, anns.v[i].paths.v[k])) {
                    ann_copy = anns.v[i].has_copy;
                    ann_lic = anns.v[i].has_lic;
                    break;
                }
            }
        }
        if (ann_copy && ann_lic) {
            covered_annot++;
            if (show_list) printf("annot    %s\n", path);
            continue;
        }
        sky_strlist_push(&uncovered, path);
        if (show_list) printf("MISSING  %s\n", path);
    }

    for (size_t i = 0; i < anns.n; i++)
        if (anns.v[i].lic_expr) collect_ids_from_expr(anns.v[i].lic_expr, &used_ids);

    sky_strlist_t ids;
    sky_strlist_init(&ids);
    sky_strset_sorted(&used_ids, &ids);

    sky_strlist_t missing;
    sky_strlist_init(&missing);
    for (size_t i = 0; i < ids.n; i++) {
        const char *id = ids.v[i];
        if (!*id) continue;
        char *p = sky_path_join(LICENSE_DIR, id);
        if (!sky_file_exists(p)) sky_strlist_push(&missing, id);
        free(p);
    }

    size_t total = covered_inline + covered_annot + uncovered.n;
    printf("SPDX coverage: %zu/%zu files (%.1f%%) inline=%zu annotated=%zu\n",
           total - uncovered.n, total,
           100.0 * (double)(total - uncovered.n) / (double)(total ? total : 1),
           covered_inline, covered_annot);
    if (missing.n) {
        printf("missing license texts: ");
        for (size_t i = 0; i < missing.n; i++)
            printf("%s%s", i ? ", " : "", missing.v[i]);
        printf("\n");
    }
    if (uncovered.n) {
        printf("uncovered files: %zu (first 20)\n", uncovered.n);
        for (size_t i = 0; i < uncovered.n && i < 20; i++)
            printf("  %s\n", uncovered.v[i]);
        return 1;
    }
    if (missing.n) return 1;
    printf("SPDX check: PASS\n");
    return 0;
}
