// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/skytool.h —— 仓库工具集的公共设施
 * ============================================================================
 * 这套工具原本是 res/scripts/ 下的 Python 脚本。现在全部改成 C，只依赖
 * libc + POSIX（不引入第三方库），统一放在 tools/ 下。
 *
 * 本头只放"每个工具都会用到"的东西：内存、动态缓冲、文件、路径、字符串
 * 列表、时间、参数解析。其它能力按需拆到：
 *   skyregex.h  小型回溯正则（替代 Python re）
 *   skyproc.h   进程启动/回收 + QEMU HMP telnet 客户端（替代 subprocess/socket）
 *   skyhash.h   crc32 / adler32 / md5 / sha256（替代 zlib.crc32 / hashlib）
 *   skyrng.h    xoshiro256** + 正态/泊松/Gamma（替代 numpy.random）
 *   skyimg.h    PPM 读 + PNG 写（替代 PIL + zlib.compress）
 *
 * 约定：所有 "x" 前缀的分配函数失败即 exit(1)，工具脚本不做内存错误恢复。
 * ==========================================================================*/
#ifndef _SKY_TOOL_H_
#define _SKY_TOOL_H_

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* ---- 基础 ---------------------------------------------------------------- */

void sky_die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("ERROR: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

void *sky_xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) sky_die("out of memory (%zu bytes)", n);
    return p;
}

void *sky_xcalloc(size_t n, size_t sz)
{
    void *p = calloc(n ? n : 1, sz ? sz : 1);
    if (!p) sky_die("out of memory (%zu x %zu)", n, sz);
    return p;
}

void *sky_xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) sky_die("out of memory (%zu bytes)", n);
    return q;
}

char *sky_xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)sky_xmalloc(n);
    memcpy(p, s, n);
    return p;
}

char *sky_xstrndup(const char *s, size_t n)
{
    char *p = (char *)sky_xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

/* printf 进新分配的缓冲（调用方 free）。 */
char *sky_asprintf(char **out, const char *fmt, ...)
{
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) { va_end(ap2); *out = NULL; return NULL; }
    char *p = (char *)sky_xmalloc((size_t)n + 1);
    vsnprintf(p, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    *out = p;
    return p;
}

/* ---- 动态缓冲 ------------------------------------------------------------ */

typedef struct {
    char  *p;
    size_t len;
    size_t cap;
} sky_buf_t;

void sky_buf_init(sky_buf_t *b) { b->p = NULL; b->len = 0; b->cap = 0; }

void sky_buf_free(sky_buf_t *b) { free(b->p); sky_buf_init(b); }

void sky_buf_reserve(sky_buf_t *b, size_t extra)
{
    if (b->len + extra + 1 <= b->cap) return;
    size_t cap = b->cap ? b->cap : 64;
    while (cap < b->len + extra + 1) cap *= 2;
    b->p = (char *)sky_xrealloc(b->p, cap);
    b->cap = cap;
}

void sky_buf_put(sky_buf_t *b, const void *data, size_t n)
{
    sky_buf_reserve(b, n);
    memcpy(b->p + b->len, data, n);
    b->len += n;
    b->p[b->len] = 0;
}

void sky_buf_putc(sky_buf_t *b, int c)
{
    sky_buf_reserve(b, 1);
    b->p[b->len++] = (char)c;
    b->p[b->len] = 0;
}

void sky_buf_puts(sky_buf_t *b, const char *s) { sky_buf_put(b, s, strlen(s)); }

void sky_buf_printf(sky_buf_t *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) { va_end(ap2); return; }
    sky_buf_reserve(b, (size_t)n);
    vsnprintf(b->p + b->len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    b->len += (size_t)n;
}

/* 取走内容（保证 NUL 结尾），缓冲回到空状态。 */
char *sky_buf_release(sky_buf_t *b)
{
    if (!b->p) sky_buf_reserve(b, 0);
    b->p[b->len] = 0;
    char *r = b->p;
    sky_buf_init(b);
    return r;
}

/* ---- 文件 ---------------------------------------------------------------- */

/* 读整个文件。成功返回 0 并把 malloc 的缓冲交给 *out（长度 *len，不含 NUL）。
 * 失败返回 -1（*out = NULL）。 */
int sky_read_file(const char *path, void **out, size_t *len)
{
    *out = NULL;
    *len = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return -1; }
    rewind(f);
    char *p = (char *)sky_xmalloc((size_t)sz + 1);
    size_t got = fread(p, 1, (size_t)sz, f);
    fclose(f);
    p[got] = 0;
    *out = p;
    *len = got;
    return 0;
}

/* 读文本文件并保证 NUL 结尾；失败返回 NULL（不是空串）。 */
char *sky_read_text(const char *path)
{
    void *p;
    size_t n;
    if (sky_read_file(path, &p, &n) != 0) return NULL;
    return (char *)p;
}

int sky_write_file(const char *path, const void *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t w = len ? fwrite(data, 1, len, f) : 0;
    int rc = (w == len) ? 0 : -1;
    if (fclose(f) != 0) rc = -1;
    return rc;
}

int sky_file_exists(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

long long sky_file_size(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long sz = ftell(f);
    fclose(f);
    return (long long)sz;
}

/* 截断/新建空文件（对应 Python 的 open(path,"wb").close()）。
 * 刻意不用 remove()：Windows 的 safe-delete 会静默拒绝，旧串口日志一旦残留
 * 就会污染下一轮的标记断言。 */
int sky_truncate(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fclose(f);
    return 0;
}

int sky_copy_file(const char *src, const char *dst)
{
    void *p;
    size_t n;
    if (sky_read_file(src, &p, &n) != 0) return -1;
    int rc = sky_write_file(dst, p, n);
    free(p);
    return rc;
}

/* mkdir -p：逐级建目录，已存在不算错。 */
int sky_mkdir_p(const char *path)
{
    if (!path || !*path) return -1;
    char *tmp = sky_xstrdup(path);
    size_t n = strlen(tmp);
    while (n > 1 && tmp[n - 1] == '/') tmp[--n] = 0;
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
#ifdef _WIN32
        if (mkdir(tmp) != 0 && errno != EEXIST) { free(tmp); return -1; }
#else
        if (mkdir(tmp, 0777) != 0 && errno != EEXIST) { free(tmp); return -1; }
#endif
        *p = '/';
    }
#ifdef _WIN32
    int rc = (mkdir(tmp) != 0 && errno != EEXIST) ? -1 : 0;
#else
    int rc = (mkdir(tmp, 0777) != 0 && errno != EEXIST) ? -1 : 0;
#endif
    free(tmp);
    return rc;
}

/* ---- 路径 ---------------------------------------------------------------- */

char *sky_path_join(const char *a, const char *b)
{
    size_t la = strlen(a);
    int need = (la > 0 && a[la - 1] != '/');
    size_t n = la + (size_t)need + strlen(b) + 1;
    char *p = (char *)sky_xmalloc(n);
    snprintf(p, n, "%s%s%s", a, need ? "/" : "", b);
    return p;
}

const char *sky_basename(const char *p)
{
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

char *sky_dirname(const char *p)
{
    const char *s = strrchr(p, '/');
    if (!s) return sky_xstrdup(".");
    if (s == p) return sky_xstrdup("/");
    return sky_xstrndup(p, (size_t)(s - p));
}

/* 规范化成绝对路径（不解析符号链接，不要求路径存在）。 */
char *sky_abspath(const char *p)
{
    if (p[0] == '/') return sky_xstrdup(p);
    char cwd[4096];
    if (!getcwd(cwd, sizeof cwd)) return sky_xstrdup(p);
    return sky_path_join(cwd, p);
}

/* 去掉路径里的 "./" 与 "../" 段，malloc 返回。 */
char *sky_path_normalize(const char *p)
{
    size_t n = strlen(p);
    char **seg = (char **)sky_xmalloc(sizeof(char *) * (n + 2));
    size_t ns = 0;
    char *tmp = sky_xstrdup(p);
    char *save = NULL;
    for (char *t = strtok_r(tmp, "/", &save); t; t = strtok_r(NULL, "/", &save)) {
        if (!strcmp(t, ".") || !*t) continue;
        if (!strcmp(t, "..")) { if (ns) ns--; continue; }
        seg[ns++] = t;
    }
    sky_buf_t b;
    sky_buf_init(&b);
    if (p[0] == '/') sky_buf_putc(&b, '/');
    for (size_t i = 0; i < ns; i++) {
        if (i) sky_buf_putc(&b, '/');
        sky_buf_puts(&b, seg[i]);
    }
    if (b.len == 0) sky_buf_puts(&b, p[0] == '/' ? "/" : ".");
    free(tmp);
    free(seg);
    return sky_buf_release(&b);
}

/* ---- 字符串列表 ---------------------------------------------------------- */

typedef struct {
    char **v;
    size_t n;
    size_t cap;
} sky_strlist_t;

void sky_strlist_init(sky_strlist_t *l) { l->v = NULL; l->n = 0; l->cap = 0; }

void sky_strlist_free(sky_strlist_t *l)
{
    for (size_t i = 0; i < l->n; i++) free(l->v[i]);
    free(l->v);
    sky_strlist_init(l);
}

void sky_strlist_push(sky_strlist_t *l, const char *s)
{
    if (l->n + 1 > l->cap) {
        l->cap = l->cap ? l->cap * 2 : 16;
        l->v = (char **)sky_xrealloc(l->v, sizeof(char *) * l->cap);
    }
    l->v[l->n++] = sky_xstrdup(s);
}

int sky_strlist_cmp(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

void sky_strlist_sort(sky_strlist_t *l)
{
    if (l->n > 1) qsort(l->v, l->n, sizeof(char *), sky_strlist_cmp);
}

/* ---- 字符串集合（开放寻址哈希） ------------------------------------------ */

typedef struct {
    char  **slot;    /* NULL = 空 */
    size_t  cap;     /* 2 的幂 */
    size_t  n;
} sky_strset_t;

static uint64_t sky_fnv1a(const char *s)
{
    uint64_t h = 1469598103934665603ull;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= (uint64_t)*p;
        h *= 1099511628211ull;
    }
    return h;
}

void sky_strset_init(sky_strset_t *s)
{
    s->cap = 64;
    s->n = 0;
    s->slot = (char **)sky_xcalloc(s->cap, sizeof(char *));
}

void sky_strset_free(sky_strset_t *s)
{
    for (size_t i = 0; i < s->cap; i++) free(s->slot[i]);
    free(s->slot);
    s->slot = NULL;
    s->cap = s->n = 0;
}

static void sky_strset_grow(sky_strset_t *s)
{
    size_t ocap = s->cap;
    char **oslot = s->slot;
    s->cap = ocap * 2;
    s->slot = (char **)sky_xcalloc(s->cap, sizeof(char *));
    for (size_t i = 0; i < ocap; i++) {
        if (!oslot[i]) continue;
        size_t m = (size_t)(sky_fnv1a(oslot[i]) & (s->cap - 1));
        while (s->slot[m]) m = (m + 1) & (s->cap - 1);
        s->slot[m] = oslot[i];
    }
    free(oslot);
}

/* 插入；已存在返回 0，新插入返回 1。 */
int sky_strset_add(sky_strset_t *s, const char *v)
{
    if ((s->n + 1) * 2 > s->cap) sky_strset_grow(s);
    size_t m = (size_t)(sky_fnv1a(v) & (s->cap - 1));
    while (s->slot[m]) {
        if (!strcmp(s->slot[m], v)) return 0;
        m = (m + 1) & (s->cap - 1);
    }
    s->slot[m] = sky_xstrdup(v);
    s->n++;
    return 1;
}

int sky_strset_has(const sky_strset_t *s, const char *v)
{
    if (!s->cap) return 0;
    size_t m = (size_t)(sky_fnv1a(v) & (s->cap - 1));
    while (s->slot[m]) {
        if (!strcmp(s->slot[m], v)) return 1;
        m = (m + 1) & (s->cap - 1);
    }
    return 0;
}

/* 导出成已排序的列表（调用方负责 free 列表里的元素）。 */
void sky_strset_sorted(const sky_strset_t *s, sky_strlist_t *out)
{
    for (size_t i = 0; i < s->cap; i++)
        if (s->slot[i]) sky_strlist_push(out, s->slot[i]);
    sky_strlist_sort(out);
}

/* ---- 目录遍历 ------------------------------------------------------------ */

/* sky_walk_files 用到；定义在下面的"字符串小工具"一节。 */
int sky_str_endswith(const char *s, const char *suf);

/* 递归收集 root 下所有以 suffix 结尾的常规文件（suffix 可为 NULL）。
 * 返回收集到的数量；root 不存在返回 -1。 */
long sky_walk_files(const char *root, const char *suffix, sky_strlist_t *out)
{
    struct stat st;
    if (stat(root, &st) != 0 || !S_ISDIR(st.st_mode)) return -1;
    DIR *d = opendir(root);
    if (!d) return -1;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char *p = sky_path_join(root, e->d_name);
        if (stat(p, &st) != 0) { free(p); continue; }
        if (S_ISDIR(st.st_mode)) {
            sky_walk_files(p, suffix, out);
        } else if (S_ISREG(st.st_mode)) {
            if (!suffix || sky_str_endswith(e->d_name, suffix))
                sky_strlist_push(out, p);
        }
        free(p);
    }
    closedir(d);
    return (long)out->n;
}

/* ---- 时间 ---------------------------------------------------------------- */

/* 单调时钟（秒），用于测耗时与超时。 */
double sky_mono_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

double sky_wall_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

void sky_sleep_sec(double s)
{
    if (s <= 0) return;
    struct timespec ts;
    ts.tv_sec = (time_t)s;
    ts.tv_nsec = (long)((s - (double)ts.tv_sec) * 1e9);
    if (ts.tv_nsec < 0) ts.tv_nsec = 0;
    if (ts.tv_nsec >= 1000000000L) ts.tv_nsec = 999999999L;
    while (nanosleep(&ts, &ts) != 0) {
        if (errno != EINTR) break;
    }
}

/* "20261212-153000" 风格时间戳，对应 Python time.strftime("%Y%m%d-%H%M%S")。 */
void sky_timestamp(char *out, size_t n)
{
    time_t t = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    strftime(out, n, "%Y%m%d-%H%M%S", &tmv);
}

/* ---- 字符串小工具 -------------------------------------------------------- */

int sky_str_endswith(const char *s, const char *suf);

int sky_str_contains(const char *hay, const char *needle)
{
    return hay && needle && strstr(hay, needle) != NULL;
}

/* 大小写不敏感的 strstr。 */
const char *sky_stristr(const char *hay, const char *needle)
{
    if (!hay || !needle || !*needle) return hay;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == nl) return p;
    }
    return NULL;
}

/* 统计 needle 在 hay 中出现的次数（不重叠）。 */
size_t sky_str_count(const char *hay, const char *needle)
{
    if (!hay || !needle || !*needle) return 0;
    size_t n = 0, nl = strlen(needle);
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p += nl) n++;
    return n;
}

/* 统计 needle 在 hay 中出现的次数（大小写不敏感、不重叠）。 */
size_t sky_str_count_ci(const char *hay, const char *needle)
{
    if (!hay || !needle || !*needle) return 0;
    size_t n = 0, nl = strlen(needle);
    const char *p = hay;
    while ((p = sky_stristr(p, needle)) != NULL) { n++; p += nl; }
    return n;
}

int sky_str_endswith(const char *s, const char *suf)
{
    size_t ls = strlen(s), lf = strlen(suf);
    return ls >= lf && !memcmp(s + ls - lf, suf, lf);
}

int sky_str_startswith(const char *s, const char *pre)
{
    return !strncmp(s, pre, strlen(pre));
}

/* 把 s 按 sep 切成（最多 max 段）token，返回段数。token 指向 s 内部。 */
int sky_split(char *s, char sep, char **tok, int max)
{
    int n = 0;
    tok[n++] = s;
    for (char *p = s; *p && n < max; p++) {
        if (*p == sep) { *p = 0; tok[n++] = p + 1; }
    }
    return n;
}

/* 解析无符号整数（十进制），失败返回 def。 */
long long sky_atoll(const char *s, long long def)
{
    if (!s || !*s) return def;
    char *end = NULL;
    long long v = strtoll(s, &end, 10);
    if (end == s) return def;
    return v;
}

double sky_atof(const char *s, double def)
{
    if (!s || !*s) return def;
    char *end = NULL;
    double v = strtod(s, &end);
    if (end == s) return def;
    return v;
}

/* ---- 参数解析 ------------------------------------------------------------ */
/* 极简 argparse 替代：支持
 *   --key value     --key=value     --flag（布尔）     位置参数
 * 未知 --xxx 会报错退出，避免"拼错参数却静默跑默认值"。 */

typedef struct {
    const char *name;    /* "--key" */
    int         is_flag; /* 1 = 不吃值 */
    char      **slot;    /* 指向 char*，收到值后填入（flag 则填 "1"/NULL） */
    int        *flag;    /* 与 slot 二选一：布尔开关 */
} sky_arg_t;

typedef struct {
    sky_arg_t *opts;
    size_t     nopt;
    char     **pos;
    size_t     npos;
    size_t     cpos;
    char     **posv;
    size_t     poscap;
} sky_args_t;

void sky_args_init(sky_args_t *a)
{
    memset(a, 0, sizeof *a);
    a->poscap = 8;
    a->posv = (char **)sky_xmalloc(sizeof(char *) * a->poscap);
}

/* 声明一个选项。slot 与 flag 至少给一个。 */
void sky_args_opt(sky_args_t *a, const char *name, char **slot, int *flag)
{
    a->opts = (sky_arg_t *)sky_xrealloc(a->opts, sizeof(sky_arg_t) * (a->nopt + 1));
    a->opts[a->nopt].name = name;
    a->opts[a->nopt].is_flag = (flag != NULL);
    a->opts[a->nopt].slot = slot;
    a->opts[a->nopt].flag = flag;
    a->nopt++;
}

/* 解析 argv（跳过 argv[0]）。未知选项 -> 报错退出。 */
void sky_args_parse(sky_args_t *a, int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        const char *s = argv[i];
        if (s[0] != '-' || !s[1]) {
            if (a->npos + 1 > a->poscap) {
                a->poscap *= 2;
                a->posv = (char **)sky_xrealloc(a->posv, sizeof(char *) * a->poscap);
            }
            a->posv[a->npos++] = argv[i];
            continue;
        }
        const char *eq = strchr(s, '=');
        size_t nlen = eq ? (size_t)(eq - s) : strlen(s);
        sky_arg_t *hit = NULL;
        for (size_t k = 0; k < a->nopt; k++) {
            if (strlen(a->opts[k].name) == nlen &&
                !strncmp(a->opts[k].name, s, nlen)) { hit = &a->opts[k]; break; }
        }
        if (!hit) sky_die("unknown option: %s", s);
        if (hit->is_flag) {
            if (hit->flag) *hit->flag = 1;
            if (hit->slot) *hit->slot = sky_xstrdup(eq ? eq + 1 : "1");
            continue;
        }
        const char *val = NULL;
        if (eq) val = eq + 1;
        else {
            if (i + 1 >= argc) sky_die("option %s needs a value", hit->name);
            val = argv[++i];
        }
        if (hit->slot) *hit->slot = sky_xstrdup(val);
    }
    a->pos = a->posv;
    a->cpos = a->npos;
}

/* 位置参数个数与按下标取。 */
size_t sky_args_pos_count(sky_args_t *a) { return a->npos; }
const char *sky_args_pos(sky_args_t *a, size_t i)
{
    return (i < a->npos) ? a->posv[i] : NULL;
}

void sky_args_free(sky_args_t *a)
{
    for (size_t i = 0; i < a->nopt; i++)
        if (a->opts[i].slot && *a->opts[i].slot) {
            free(*a->opts[i].slot);
            *a->opts[i].slot = NULL;
        }
    free(a->opts);
    free(a->posv);
    memset(a, 0, sizeof *a);
}

#endif /* _SKY_TOOL_H_ */
