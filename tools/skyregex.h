// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/skyregex.h —— 小型回溯正则引擎（替代 Python re）
 * ============================================================================
 * 覆盖工具脚本实际用到的语法子集：
 *   字面量   .   \d \w \s \D \W \S   [abc] [^a-z]
 *   * + ?    （贪婪）
 *   ( )      捕获组（最多 SKY_RX_MAXG 个）
 *   (?: )    非捕获组
 *   |        交替
 *   (?i)     整个模式大小写不敏感（只能出现在最前面）
 * 不支持：反向引用、懒惰量词、{n,m}、\b、环视。
 *
 * 实现分两步：先把模式解析成 AST，再把 AST 编译成"带续延节点"的程序。
 * 编译时每个子表达式都显式拿到它的后继节点（continuation），所以不存在
 * Thompson 构造里那套"悬空 next 指针再回填"的簿记，嵌套量词与交替不会串。
 *
 * 匹配是带回溯的递归下降，续延用栈上的链表表示。贪婪量词先试"多吃"，
 * 失败再回退 —— 与 Python re 的贪婪语义一致。
 * ==========================================================================*/
#ifndef _SKY_REGEX_H_
#define _SKY_REGEX_H_

#include <ctype.h>
#include <stddef.h>
#include <string.h>

#define SKY_RX_MAXG 8

/* ---- AST ----------------------------------------------------------------- */

enum {
    A_EMPTY = 0, A_CHAR, A_ANY, A_CLASS, A_CAT, A_ALT, A_STAR, A_QUEST, A_GROUP
};

typedef struct {
    int           type;
    unsigned char ch;
    unsigned char cls[32];   /* 256 bit 位图 */
    int           a;         /* CAT: 左；STAR/QUEST/GROUP: 子 */
    int           b;         /* CAT: 右 */
    int          *alts;      /* ALT: 分支数组 */
    int           nalt;
    int           gidx;      /* GROUP: 捕获组号（1 起） */
} rx_ast_t;

/* ---- 程序 ---------------------------------------------------------------- */

enum {
    RX_CHAR = 0, RX_ANY, RX_CLASS, RX_SPLIT, RX_SAVE, RX_END, RX_REPEAT, RX_FAIL
};

typedef struct {
    int           type;
    unsigned char ch;
    unsigned char cls[32];
    int           next;      /* 成功后跳到哪 */
    int           alt;       /* SPLIT 失败后跳到哪 */
    int           gidx;      /* SAVE: 2*g = 起点, 2*g+1 = 终点 */
    int           sub;       /* REPEAT: 单字符匹配器（RX_CHAR / RX_ANY / RX_CLASS） */
    int           min;       /* REPEAT: 最少次数 */
    int           max;       /* REPEAT: 最多次数（-1 = 不限） */
} rx_node_t;

typedef struct {
    rx_node_t *n;
    int        n_nodes;
    int        cap;
    int        icase;
    int        ng;           /* 捕获组个数（含隐式第 0 组） */
    int        entry;        /* 程序入口下标（整体匹配起点 SAVE 节点） */
    int        fail;         /* RX_FAIL 节点下标（交替最后一条分支的兜底） */
} sky_rx_t;

typedef struct {
    int start;                     /* 整体匹配起点 */
    int end;                       /* 整体匹配终点（不含） */
    int gs[SKY_RX_MAXG + 1][2];    /* gs[g][0..1]；-1 = 未参与 */
} sky_rx_match_t;

/* ---- AST 池 -------------------------------------------------------------- */

typedef struct {
    rx_ast_t *v;
    int       n;
    int       cap;
} rx_pool_t;

static int rx_ast_new(rx_pool_t *p, int type)
{
    if (p->n + 1 > p->cap) {
        p->cap = p->cap ? p->cap * 2 : 32;
        p->v = (rx_ast_t *)sky_xrealloc(p->v, sizeof(rx_ast_t) * (size_t)p->cap);
    }
    memset(&p->v[p->n], 0, sizeof(rx_ast_t));
    p->v[p->n].type = type;
    return p->n++;
}

static void rx_setcls(unsigned char *cls, int c)
{
    cls[(c & 0xFF) >> 3] |= (unsigned char)(1u << (c & 7));
}

static int rx_getcls(const unsigned char *cls, int c)
{
    return cls[(c & 0xFF) >> 3] & (1u << (c & 7));
}

static void rx_class_range(unsigned char *cls, int a, int b)
{
    for (int c = a; c <= b; c++) rx_setcls(cls, c);
}

/* 把转义序列还原成字符：\t \n \r \f \v \\ 以及被转义的元字符。 */
static int rx_unescape(int e)
{
    switch (e) {
    case 't': return '\t';
    case 'n': return '\n';
    case 'r': return '\r';
    case 'f': return '\f';
    case 'v': return '\v';
    case '0': return '\0';
    default:  return e;   /* \\ \. \[ \] \( \) \| \* \+ \? \- 等 */
    }
}

/* 解析一个转义类（\d \w \s \D \W \S），大写表示取反。 */
static void rx_escape_class(unsigned char *cls, int c)
{
    int neg = 0;
    if (c == 'D' || c == 'W' || c == 'S') { neg = 1; c = tolower(c); }
    memset(cls, 0, 32);
    if (c == 'd') {
        rx_class_range(cls, '0', '9');
    } else if (c == 'w') {
        rx_class_range(cls, 'a', 'z');
        rx_class_range(cls, 'A', 'Z');
        rx_class_range(cls, '0', '9');
        rx_setcls(cls, '_');
    } else if (c == 's') {
        rx_setcls(cls, ' ');  rx_setcls(cls, '\t'); rx_setcls(cls, '\n');
        rx_setcls(cls, '\r'); rx_setcls(cls, '\f'); rx_setcls(cls, '\v');
    }
    if (neg) for (int i = 0; i < 32; i++) cls[i] = (unsigned char)~cls[i];
}

/* ---- 解析 ---------------------------------------------------------------- */

typedef struct {
    const char *p;
    rx_pool_t  *pool;
    int         ng;
    int         err;
} rx_parser_t;

static int rx_parse_alt(rx_parser_t *ps);

static int rx_parse_atom(rx_parser_t *ps)
{
    rx_pool_t *pool = ps->pool;
    char c = *ps->p;

    if (c == '(') {
        ps->p++;
        int capture = 1;
        if (ps->p[0] == '?' && ps->p[1] == ':') { capture = 0; ps->p += 2; }
        int g = 0;
        if (capture) {
            if (ps->ng >= SKY_RX_MAXG) { ps->err = 1; return -1; }
            g = ++ps->ng;
        }
        int body = rx_parse_alt(ps);
        if (ps->err) return -1;
        if (*ps->p != ')') { ps->err = 1; return -1; }
        ps->p++;
        if (!capture) return body;
        int node = rx_ast_new(pool, A_GROUP);
        pool->v[node].a = body;
        pool->v[node].gidx = g;
        return node;
    }

    if (c == '[') {
        ps->p++;
        int neg = 0;
        if (*ps->p == '^') { neg = 1; ps->p++; }
        int node = rx_ast_new(pool, A_CLASS);
        unsigned char *cls = pool->v[node].cls;
        int first = 1;
        while (*ps->p && (*ps->p != ']' || first)) {
            first = 0;
            int a;
            if (*ps->p == '\\' && ps->p[1]) {
                ps->p++;
                int e = (unsigned char)*ps->p++;
                if (strchr("dwsDWS", e)) {
                    unsigned char tmp[32];
                    rx_escape_class(tmp, e);
                    for (int i = 0; i < 32; i++) cls[i] |= tmp[i];
                    continue;
                }
                a = rx_unescape(e);
            } else {
                a = (unsigned char)*ps->p++;
            }
            if (ps->p[0] == '-' && ps->p[1] && ps->p[1] != ']') {
                ps->p++;
                int b;
                if (*ps->p == '\\' && ps->p[1]) {
                    ps->p++;
                    b = rx_unescape((unsigned char)*ps->p++);
                } else {
                    b = (unsigned char)*ps->p++;
                }
                rx_class_range(cls, a, b);
            } else {
                rx_setcls(cls, a);
            }
        }
        if (*ps->p != ']') { ps->err = 1; return -1; }
        ps->p++;
        if (neg) for (int i = 0; i < 32; i++) cls[i] = (unsigned char)~cls[i];
        return node;
    }

    if (c == '\\' && ps->p[1]) {
        ps->p++;
        int e = (unsigned char)*ps->p++;
        if (strchr("dwsDWS", e)) {
            int node = rx_ast_new(pool, A_CLASS);
            rx_escape_class(pool->v[node].cls, e);
            return node;
        }
        int node = rx_ast_new(pool, A_CHAR);
        pool->v[node].ch = (unsigned char)rx_unescape(e);
        return node;
    }

    if (c == '.') {
        ps->p++;
        return rx_ast_new(pool, A_ANY);
    }

    if (!c || c == '|' || c == ')' || c == '*' || c == '+' || c == '?') {
        ps->err = 1;
        return -1;
    }

    ps->p++;
    int node = rx_ast_new(pool, A_CHAR);
    pool->v[node].ch = (unsigned char)c;
    return node;
}

static int rx_parse_term(rx_parser_t *ps)
{
    int atom = rx_parse_atom(ps);
    if (ps->err) return -1;
    char q = *ps->p;
    if (q != '*' && q != '+' && q != '?') return atom;
    ps->p++;
    rx_pool_t *pool = ps->pool;

    if (q == '*') {
        int n = rx_ast_new(pool, A_STAR);
        pool->v[n].a = atom;
        return n;
    }
    if (q == '?') {
        int n = rx_ast_new(pool, A_QUEST);
        pool->v[n].a = atom;
        return n;
    }
    /* '+' == 原子后接一个星号：回溯语义下与 e+ 等价 */
    int star = rx_ast_new(pool, A_STAR);
    pool->v[star].a = atom;
    int cat = rx_ast_new(pool, A_CAT);
    pool->v[cat].a = atom;
    pool->v[cat].b = star;
    return cat;
}

static int rx_parse_seq(rx_parser_t *ps)
{
    int head = -1;
    while (*ps->p && *ps->p != '|' && *ps->p != ')') {
        int t = rx_parse_term(ps);
        if (ps->err) return -1;
        if (head < 0) { head = t; continue; }
        int cat = rx_ast_new(ps->pool, A_CAT);
        ps->pool->v[cat].a = head;
        ps->pool->v[cat].b = t;
        head = cat;
    }
    if (head < 0) head = rx_ast_new(ps->pool, A_EMPTY);
    return head;
}

static int rx_parse_alt(rx_parser_t *ps)
{
    int first = rx_parse_seq(ps);
    if (ps->err || *ps->p != '|') return first;

    int alts[16];
    int nalt = 0;
    alts[nalt++] = first;
    while (*ps->p == '|' && nalt < 16) {
        ps->p++;
        alts[nalt++] = rx_parse_seq(ps);
        if (ps->err) return -1;
    }
    int node = rx_ast_new(ps->pool, A_ALT);
    ps->pool->v[node].alts = (int *)sky_xmalloc(sizeof(int) * (size_t)nalt);
    memcpy(ps->pool->v[node].alts, alts, sizeof(int) * (size_t)nalt);
    ps->pool->v[node].nalt = nalt;
    return node;
}

/* ---- 编译 ---------------------------------------------------------------- */

static int rx_emit(sky_rx_t *rx, rx_node_t nd)
{
    if (rx->n_nodes + 1 > rx->cap) {
        rx->cap = rx->cap ? rx->cap * 2 : 32;
        rx->n = (rx_node_t *)sky_xrealloc(rx->n, sizeof(rx_node_t) * (size_t)rx->cap);
    }
    rx->n[rx->n_nodes] = nd;
    return rx->n_nodes++;
}

/* 单字符原子（CHAR / ANY / CLASS）带量词时直接编译成 RX_REPEAT：
 * 通用路径是"每多吃一个字符就递归一层"的 SPLIT 环，遇到 `.*` 匹配整段串口
 * 日志会直接把栈打爆；RX_REPEAT 用一次线性扫描 + 逐格回退代替递归。 */
static int rx_single(const rx_pool_t *pool, int a)
{
    if (a < 0) return 0;
    int t = pool->v[a].type;
    return t == A_CHAR || t == A_ANY || t == A_CLASS;
}

static int rx_emit_repeat(sky_rx_t *rx, const rx_pool_t *pool, int a, int k,
                          int min, int max)
{
    const rx_ast_t *n = &pool->v[a];
    rx_node_t nd;
    memset(&nd, 0, sizeof nd);
    nd.type = RX_REPEAT;
    nd.next = k;
    nd.min = min;
    nd.max = max;
    if (n->type == A_CHAR) { nd.sub = RX_CHAR; nd.ch = n->ch; }
    else if (n->type == A_ANY) nd.sub = RX_ANY;
    else { nd.sub = RX_CLASS; memcpy(nd.cls, n->cls, 32); }
    return rx_emit(rx, nd);
}

/* 为 AST 节点 a 生成程序，后继为 k（-1 = 未定，由调用方保证先建好）。 */
static int rx_compile(sky_rx_t *rx, rx_pool_t *pool, int a, int k)
{
    const rx_ast_t *n = &pool->v[a];
    rx_node_t nd;
    memset(&nd, 0, sizeof nd);

    switch (n->type) {
    case A_EMPTY:
        return k;
    case A_CHAR:
        nd.type = RX_CHAR; nd.ch = n->ch; nd.next = k;
        return rx_emit(rx, nd);
    case A_ANY:
        nd.type = RX_ANY; nd.next = k;
        return rx_emit(rx, nd);
    case A_CLASS:
        nd.type = RX_CLASS; nd.next = k;
        memcpy(nd.cls, n->cls, 32);
        return rx_emit(rx, nd);
    case A_CAT:
        /* 解析阶段把 a+ 展开成 CAT(a, STAR(a))，这里还原成一次 REPEAT。 */
        if (rx_single(pool, n->a) && n->b >= 0 &&
            pool->v[n->b].type == A_STAR && pool->v[n->b].a == n->a)
            return rx_emit_repeat(rx, pool, n->a, k, 1, -1);
        return rx_compile(rx, pool, n->a, rx_compile(rx, pool, n->b, k));
    case A_GROUP: {
        memset(&nd, 0, sizeof nd);
        nd.type = RX_SAVE; nd.gidx = 2 * n->gidx;
        int s = rx_emit(rx, nd);
        memset(&nd, 0, sizeof nd);
        nd.type = RX_SAVE; nd.gidx = 2 * n->gidx + 1;
        int e = rx_emit(rx, nd);
        rx->n[e].next = k;
        int body = rx_compile(rx, pool, n->a, e);
        rx->n[s].next = body;
        return s;
    }
    case A_STAR: {
        if (rx_single(pool, n->a)) return rx_emit_repeat(rx, pool, n->a, k, 0, -1);
        memset(&nd, 0, sizeof nd);
        nd.type = RX_SPLIT;
        int s = rx_emit(rx, nd);
        /* 注意：rx_compile 会 realloc rx->n，所以不能写
         * `rx->n[s].next = rx_compile(...)`（左值地址可能先于调用被取走）。 */
        int body = rx_compile(rx, pool, n->a, s);   /* 先贪婪多吃 */
        rx->n[s].next = body;
        rx->n[s].alt = k;                           /* 再回退到后继 */
        return s;
    }
    case A_QUEST: {
        if (rx_single(pool, n->a)) return rx_emit_repeat(rx, pool, n->a, k, 0, 1);
        memset(&nd, 0, sizeof nd);
        nd.type = RX_SPLIT;
        int s = rx_emit(rx, nd);
        int body = rx_compile(rx, pool, n->a, k);
        rx->n[s].next = body;
        rx->n[s].alt = k;
        return s;
    }
    case A_ALT: {
        int splits[16];
        for (int i = 0; i < n->nalt; i++) {
            memset(&nd, 0, sizeof nd);
            nd.type = RX_SPLIT;
            splits[i] = rx_emit(rx, nd);
        }
        for (int i = 0; i < n->nalt; i++) {
            int body = rx_compile(rx, pool, n->alts[i], k);
            rx->n[splits[i]].next = body;
            rx->n[splits[i]].alt = (i + 1 < n->nalt) ? splits[i + 1] : rx->fail;
        }
        return splits[0];
    }
    default:
        return k;
    }
}

sky_rx_t *sky_rx_compile(const char *pat)
{
    sky_rx_t *rx = (sky_rx_t *)sky_xcalloc(1, sizeof(sky_rx_t));
    rx_pool_t pool;
    memset(&pool, 0, sizeof pool);

    if (pat[0] == '(' && pat[1] == '?' && pat[2] == 'i' && pat[3] == ')') {
        rx->icase = 1;
        pat += 4;
    }

    rx_parser_t ps = { pat, &pool, 0, 0 };
    int root = rx_parse_alt(&ps);
    if (ps.err || *ps.p || root < 0) {
        for (int i = 0; i < pool.n; i++) free(pool.v[i].alts);
        free(pool.v);
        free(rx);
        return NULL;
    }

    rx_node_t nd;
    memset(&nd, 0, sizeof nd);
    nd.type = RX_END;
    int end_node = rx_emit(rx, nd);
    rx->n[end_node].next = end_node;

    /* 交替的最后一条分支失败时必须整体失败，不能落到后继（那等于"匹配空串"）。 */
    memset(&nd, 0, sizeof nd);
    nd.type = RX_FAIL;
    rx->fail = rx_emit(rx, nd);

    memset(&nd, 0, sizeof nd);
    nd.type = RX_SAVE; nd.gidx = 1;      /* 整体匹配终点 */
    int e0 = rx_emit(rx, nd);
    rx->n[e0].next = end_node;

    int body = rx_compile(rx, &pool, root, e0);

    memset(&nd, 0, sizeof nd);
    nd.type = RX_SAVE; nd.gidx = 0;      /* 整体匹配起点 */
    int s0 = rx_emit(rx, nd);
    rx->n[s0].next = body;

    /* 入口不是下标 0：RX_END 先 emit（占 0 号），s0 最后 emit。 */
    rx->entry = s0;

    rx->ng = ps.ng + 1;   /* 隐式第 0 组 */

    for (int i = 0; i < pool.n; i++) free(pool.v[i].alts);
    free(pool.v);
    return rx;
}

void sky_rx_free(sky_rx_t *rx)
{
    if (!rx) return;
    free(rx->n);
    free(rx);
}

/* ---- 回溯匹配 ------------------------------------------------------------ */

typedef struct {
    const sky_rx_t *rx;
    const char     *base;
    int             caps[2 * (SKY_RX_MAXG + 1)];
    int             depth;
} rx_ctx_t;

/* 通用量词路径是"每多吃一份就递归一层"，嵌套量词（如 (a*)*）还会构造出
 * 不消费输入的 SPLIT 环。靠深度上限兜底，把"栈溢出崩掉"降级成"本次失败"。 */
#define RX_MAX_DEPTH 20000

static int rx_run(rx_ctx_t *cx, int pc, const char *sp);

/* 单字符匹配：sub 取 RX_CHAR / RX_ANY / RX_CLASS。 */
static int rx_ch_match(const sky_rx_t *rx, const rx_node_t *n, int sub,
                       unsigned char c)
{
    if (sub == RX_ANY) return 1;
    if (sub == RX_CHAR)
        return rx->icase ? (tolower(c) == tolower(n->ch)) : (c == n->ch);
    return rx->icase ? (rx_getcls(n->cls, tolower(c)) ||
                        rx_getcls(n->cls, toupper(c)))
                     : rx_getcls(n->cls, c);
}

static int rx_run_step(rx_ctx_t *cx, int pc, const char *sp)
{
    const sky_rx_t *rx = cx->rx;
    for (;;) {
        const rx_node_t *n = &rx->n[pc];
        switch (n->type) {
        case RX_SAVE:
            cx->caps[n->gidx] = (int)(sp - cx->base);
            pc = n->next;
            continue;
        case RX_SPLIT: {
            /* 失败分支写过的捕获要回滚，否则"未参与"的组会残留半截范围。 */
            int keep[2 * (SKY_RX_MAXG + 1)];
            memcpy(keep, cx->caps, sizeof keep);
            if (rx_run(cx, n->next, sp)) return 1;
            memcpy(cx->caps, keep, sizeof keep);
            pc = n->alt;
            continue;
        }
        case RX_REPEAT: {
            int keep[2 * (SKY_RX_MAXG + 1)];
            const char *p = sp;
            int cnt = 0;
            while (*p && (n->max < 0 || cnt < n->max) &&
                   rx_ch_match(rx, n, n->sub, (unsigned char)*p)) {
                p++;
                cnt++;
            }
            if (cnt < n->min) return 0;
            for (;;) {   /* 贪婪：从最长往回吐 */
                memcpy(keep, cx->caps, sizeof keep);
                if (rx_run(cx, n->next, p)) return 1;
                memcpy(cx->caps, keep, sizeof keep);
                if (cnt == n->min) return 0;
                p--;
                cnt--;
            }
        }
        case RX_END:
            return 1;      /* 整个模式走完 = 匹配成功 */
        case RX_FAIL:
            return 0;
        default: {
            unsigned char c = (unsigned char)*sp;
            if (!c) return 0;
            if (!rx_ch_match(rx, n, n->type, c)) return 0;
            pc = n->next;
            sp++;
            continue;
        }
        }
    }
}

static int rx_run(rx_ctx_t *cx, int pc, const char *sp)
{
    if (cx->depth >= RX_MAX_DEPTH) return 0;
    cx->depth++;
    int r = rx_run_step(cx, pc, sp);
    cx->depth--;
    return r;
}

static void rx_fill(const rx_ctx_t *cx, sky_rx_match_t *m)
{
    if (!m) return;
    m->start = cx->caps[0];
    m->end = cx->caps[1];
    for (int g = 0; g <= SKY_RX_MAXG; g++) {
        m->gs[g][0] = cx->caps[2 * g];
        m->gs[g][1] = cx->caps[2 * g + 1];
    }
}

/* 在 [s, s+len) 里找最左匹配（要求 s[len] == '\0'）。成功返回 1 并填 *m。 */
int sky_rx_search_len(const sky_rx_t *rx, const char *s, size_t len,
                      sky_rx_match_t *m)
{
    if (!rx || !s) return 0;
    rx_ctx_t cx;
    cx.rx = rx;
    cx.base = s;
    cx.depth = 0;
    for (size_t off = 0; off <= len; off++) {
        for (int i = 0; i < 2 * (SKY_RX_MAXG + 1); i++) cx.caps[i] = -1;
        cx.depth = 0;
        if (rx_run(&cx, rx->entry, s + off)) { rx_fill(&cx, m); return 1; }
    }
    return 0;
}

int sky_rx_search(const sky_rx_t *rx, const char *s, sky_rx_match_t *m)
{
    return sky_rx_search_len(rx, s, s ? strlen(s) : 0, m);
}

/* re.match：只在字符串开头尝试。 */
int sky_rx_match(const sky_rx_t *rx, const char *s, sky_rx_match_t *m)
{
    if (!rx || !s) return 0;
    rx_ctx_t cx;
    cx.rx = rx;
    cx.base = s;
    cx.depth = 0;
    for (int i = 0; i < 2 * (SKY_RX_MAXG + 1); i++) cx.caps[i] = -1;
    if (!rx_run(&cx, rx->entry, s)) return 0;
    rx_fill(&cx, m);
    return 1;
}

/* 捕获组 g 的内容（malloc），失败返回 NULL。 */
char *sky_rx_group(const char *s, const sky_rx_match_t *m, int g)
{
    if (g < 0 || g > SKY_RX_MAXG) return NULL;
    if (m->gs[g][0] < 0 || m->gs[g][1] < 0) return NULL;
    return sky_xstrndup(s + m->gs[g][0], (size_t)(m->gs[g][1] - m->gs[g][0]));
}

long long sky_rx_group_int(const char *s, const sky_rx_match_t *m, int g,
                           long long def)
{
    char *t = sky_rx_group(s, m, g);
    if (!t) return def;
    long long v = sky_atoll(t, def);
    free(t);
    return v;
}

/* re.findall 的计数版：统计不重叠匹配数。 */
size_t sky_rx_count(const sky_rx_t *rx, const char *s)
{
    if (!rx || !s) return 0;
    size_t len = strlen(s), off = 0, n = 0;
    while (off <= len) {
        sky_rx_match_t m;
        if (!sky_rx_search_len(rx, s + off, len - off, &m)) break;
        n++;
        off += (m.end > 0) ? (size_t)m.end : 1;
    }
    return n;
}

/* 取出所有匹配里最后一个捕获组 g 的内容（对应 re.findall(...)[-1]）。 */
char *sky_rx_last_group(const sky_rx_t *rx, const char *s, int g)
{
    if (!rx || !s) return NULL;
    size_t len = strlen(s), off = 0;
    char *last = NULL;
    while (off <= len) {
        sky_rx_match_t m;
        if (!sky_rx_search_len(rx, s + off, len - off, &m)) break;
        char *t = sky_rx_group(s + off, &m, g);
        if (t) { free(last); last = t; }
        off += (m.end > 0) ? (size_t)m.end : 1;
    }
    return last;
}

#endif /* _SKY_REGEX_H_ */
