//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
//
// settings: SkylineSystem 桌面设置 / 主题加载 GUI。
//
// 职责（对应 KMOD 组件化路线的用户态验收）：
//   - 读取安装程序写出的 /mp/themes.index（每行 "显示名|/mp/xxx.lua"），
//     列出可选 Lua 主题配置；
//   - Up/Down 选择、Enter 应用：写 /mp/selected_theme.txt（格式 "显示名|路径"），
//     并通过 WM 协议页的命令邮箱发送 SKYWIN_CMD_LOAD_LUA 通知 desktop 加载；
//   - 顶部显示当前已应用主题（从 /mp/selected_theme.txt 读）；
//   - 列表为空时每 1s 自动重读 themes.index（Installer 装完自动出现）；L 手动重读；
//   - R -> SKYWIN_CMD_RELOAD_DESKTOP（重载 /mp/desktop.lua）；
//     I -> SKYWIN_CMD_SPAWN_INSTALLER（打开 Installer）；
//     Esc 退出；
//   - index 缺失时显示提示，但 I 仍可用（可先去安装主题）。
//
// 线程/进程模型与 notepad 相同：WM 在启动前填充 0x400000 的 16-slot 协议页
// （内容区 VA/几何），客户端绘制 + 发 CLIENT_READY；键盘从内核输入的共享
// 事件环读取，按 WM 的 focus_owner 做焦点门控。
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <syscall.h>
#include <base/arch/x86_64/syscalln.h>
#include <graphic/fb.h>
#include <graphic/basicdraw.hpp>
#include <graphic/winstyle.h>
#include <graphic/kbdshare.h>
#include <base/font/ttf/ttf.h>
#include <base/prof.h>
#include "../desktop/include/sky_cred_abi.h"

/* Settings -> desktop 私有命令：注销当前会话并回到登录门禁（与 desktop 端
   SKY_CMD_LOGOUT 对齐；lib 协议号只到 5，6 为本地约定）。 */
#define SKY_CMD_LOGOUT 6u

#define SET_THEME_MAX   64
#define SET_NAME_MAX    64
#define SET_PATH_MAX    96
#define SET_LINE_MAX    256
#define SET_QUERY_MAX   40
#define SET_SEARCH_H    32
#define SET_SEARCH_GAP   8
/* 命令邮箱参数区 = SKYWIN_CMD_ARG_BYTES(32) 字节，含 NUL → 路径最长 31 字节 */
#define SET_CMD_PATH_MAX (SKYWIN_CMD_ARG_BYTES - 1u)

#define SET_INDEX_FILE   "/mp/themes.index"
#define SET_SELECTED_FILE "/mp/selected_theme.txt"
#define SET_FONT_PATH    "/mp/SourceHanSerifTC_Medium.ttf"

/* ---- 主题表 + UI 状态 --------------------------------------------------- */
static char g_names[SET_THEME_MAX][SET_NAME_MAX];
static char g_paths[SET_THEME_MAX][SET_PATH_MAX];
static int  g_theme_count = 0;
static int  g_sel = 0;
static int  g_scroll = 0;
static char g_query[SET_QUERY_MAX];
static int  g_filt[SET_THEME_MAX];   /* 搜索过滤后第 i 行 -> 原始主题下标 */
static int  g_filt_count = 0;
static bool g_searchTyping = false;
static char g_current[SET_NAME_MAX];   /* 当前已应用主题显示名；空 = 默认 */
static char g_status[192];
static int  g_status_kind = 0;         /* 0=info 1=ok 2=warn */
static bool g_quit = false;
static volatile uint64_t *g_q = nullptr;

/* ---- 用户与账户页状态 ---------------------------------------------------- */
#define SET_ACC_MAX   8
#define SET_SESS_MAX  16
static int  g_tab = 0;            /* 0=外观  1=账户 */
struct SetAccount { char name[32]; uint32_t uid, gid; };
static SetAccount g_accs[SET_ACC_MAX];
static int  g_accCount = 0;
static char g_curName[32] = "root";
static uint32_t g_curUid = 0, g_curGid = 0, g_curEuid = 0;
static uint32_t g_curGroups[SET_ACC_MAX];
static int  g_curNgroups = 0;
struct SetSession { uint32_t sid, uid, gid, pid; char name[32]; char tty[32]; };
static SetSession g_sess[SET_SESS_MAX];
static int  g_sessCount = 0;
static int32_t g_btnX = 0, g_btnY = 0, g_btnW = 0, g_btnH = 0;
static int32_t g_tabX0 = 0, g_tabX1 = 0, g_tabY = 0, g_tabW = 72, g_tabH = 22;

/* ---- 小工具 ------------------------------------------------------------- */
static void str_copy_bounded(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0)
        return;
    size_t i = 0;
    if (src) {
        for (; i + 1u < cap && src[i]; i++)
            dst[i] = src[i];
    }
    dst[i] = '\0';
}

/* 串口诊断（门禁/回归定位 selected_theme 写入语义用；无 WM 协议依赖）。 */
static void settings_log(const char *fmt, ...)
{
    char buf[240];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;
        syscall(SYS_DBGSOUT, (uint64_t)(uintptr_t)buf, (uint64_t)n,
                0, 0, 0, 0);
    }
}

/* 去首尾空白 + CR/LF（原地，返回同一指针便于链式使用） */
static char *str_trim(char *s)
{
    if (!s)
        return s;
    char *p = s;
    while (*p == ' ' || *p == '\t')
        p++;
    if (p != s) {
        char *d = s;
        while (*p)
            *d++ = *p++;
        *d = '\0';
    }
    size_t n = strlen(s);
    while (n > 0) {
        char c = s[n - 1];
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t')
            s[--n] = '\0';
        else
            break;
    }
    return s;
}

static void set_status(int kind, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_status, sizeof(g_status), fmt, ap);
    va_end(ap);
    g_status_kind = kind;
}

/* 按像素宽度裁剪后绘制（防止长主题名/长状态串画穿 content 区右边界，
   污染 WM 的阴影边距）。max_w <= 0 时不画。 */
static void draw_text_fit(FrameBuffer *cb, TTF_Font *font, int32_t x, int32_t y,
                          const char *text, uint32_t color, int32_t max_w)
{
    if (!text || !text[0] || max_w <= 0)
        return;
    char buf[SET_LINE_MAX];
    str_copy_bounded(buf, sizeof(buf), text);
    int32_t w = 0, h = 0;
    size_t n = strlen(buf);
    while (n > 0) {
        TTF_GetTextSize(font, buf, &w, &h);
        if (w <= max_w)
            break;
        buf[--n] = '\0';
    }
    if (n > 0)
        TTF_DrawText(cb, font, x, y, buf, color);
}

static char set_ascii_lower(char c)
{
    if (c >= 'A' && c <= 'Z') return (char)(c - 'A' + 'a');
    return c;
}

static bool set_match_ci(const char *text, const char *query)
{
    if (!query || !query[0]) return true;
    if (!text) return false;
    for (const char *p = text; *p; p++) {
        const char *a = p;
        const char *b = query;
        while (*a && *b && set_ascii_lower(*a) == set_ascii_lower(*b)) {
            a++;
            b++;
        }
        if (!*b) return true;
    }
    return false;
}

/* 用搜索词重建主题视图；不改变 g_names/g_paths 的原始顺序。 */
static void set_filter_rebuild(bool log)
{
    g_filt_count = 0;
    for (int i = 0; i < g_theme_count; i++) {
        if (set_match_ci(g_names[i], g_query) ||
            set_match_ci(g_paths[i], g_query))
            g_filt[g_filt_count++] = i;
    }
    if (g_filt_count <= 0) {
        g_sel = 0;
        g_scroll = 0;
    } else {
        if (g_sel >= g_filt_count) g_sel = g_filt_count - 1;
        if (g_sel < 0) g_sel = 0;
        if (g_scroll > g_filt_count - 1) g_scroll = g_filt_count - 1;
        if (g_scroll < 0) g_scroll = 0;
    }
    if (log)
        settings_log("[settings] search query=%s matches=%d/%d\n",
                     g_query[0] ? g_query : "(empty)",
                     g_filt_count, g_theme_count);
}

static int set_selected_orig(void)
{
    if (g_sel < 0 || g_sel >= g_filt_count) return -1;
    return g_filt[g_sel];
}

/* ---- /mp/themes.index --------------------------------------------------- */
/* 行格式: "显示名|/mp/xxx.lua"；空行/以 # 开头的行忽略，坏行跳过。 */
static void load_theme_list(void)
{
    g_theme_count = 0;
    g_sel = 0;
    g_scroll = 0;

    FILE *f = fopen(SET_INDEX_FILE, "r");
    if (!f) {
        set_filter_rebuild(false);
        set_status(2, "(no themes installed - press I to run Installer)");
        return;
    }
    char line[SET_LINE_MAX];
    while (g_theme_count < SET_THEME_MAX && fgets(line, (int)sizeof(line), f)) {
        str_trim(line);
        if (line[0] == '\0' || line[0] == '#')
            continue;
        char *bar = strchr(line, '|');
        if (!bar)
            continue; /* 坏行：没有分隔符 */
        *bar = '\0';
        char *name = str_trim(line);
        char *path = str_trim(bar + 1);
        if (name[0] == '\0' || path[0] == '\0')
            continue;
        str_copy_bounded(g_names[g_theme_count], SET_NAME_MAX, name);
        str_copy_bounded(g_paths[g_theme_count], SET_PATH_MAX, path);
        g_theme_count++;
    }
    fclose(f);

    if (g_theme_count == 0) {
        set_filter_rebuild(false);
        set_status(2, "(no themes installed - press I to run Installer)");
        return;
    }
    /* 若当前主题在列表里，默认选中它，Enter 前就能看到"当前项"。 */
    int want_orig = -1;
    for (int i = 0; i < g_theme_count; i++) {
        if (g_current[0] && strcmp(g_names[i], g_current) == 0) {
            want_orig = i;
            break;
        }
    }
    set_filter_rebuild(false);
    if (want_orig >= 0) {
        for (int i = 0; i < g_filt_count; i++) {
            if (g_filt[i] == want_orig) {
                g_sel = i;
                break;
            }
        }
    }
    set_status(1, "Loaded %d theme(s) from %s", g_theme_count, SET_INDEX_FILE);
    settings_log("[settings] list count=%d matches=%d current=%s sel=%d\n",
                 g_theme_count, g_filt_count,
                 g_current[0] ? g_current : "(none)", g_sel);
}

/* ---- /mp/selected_theme.txt（本程序写入 "显示名|路径"，读取兼容旧两行） -- */
static void load_current_theme(void)
{
    g_current[0] = '\0';
    FILE *f = fopen(SET_SELECTED_FILE, "r");
    if (!f)
        return; /* 无文件 = 默认 desktop.lua */
    char line[SET_LINE_MAX];
    if (!fgets(line, (int)sizeof(line), f)) {
        fclose(f);
        return;
    }
    str_trim(line);
    char *bar = strchr(line, '|');
    if (bar) {
        *bar = '\0';
        str_trim(line);
        str_copy_bounded(g_current, sizeof(g_current), line);
    } else if (line[0]) {
        /* 兼容只写显示名的旧格式（路径行忽略；当前主题只看显示名） */
        str_copy_bounded(g_current, sizeof(g_current), line);
    }
    fclose(f);
}

static bool write_selected_theme(const char *name, const char *path)
{
    FILE *f = fopen(SET_SELECTED_FILE, "w");
    if (!f)
        return false;
    bool ok = fprintf(f, "%s|%s\n", name, path) > 0;
    if (fclose(f) != 0)
        ok = false;
    return ok;
}

/* ---- 用户与账户：当前身份 / 内置用户 / 活动会话 --------------------------- */
static void refresh_accounts(void)
{
    g_curUid  = sky_cred_getuid();
    g_curEuid = sky_cred_geteuid();
    g_curGid  = sky_cred_getgid();

    sky_user_info_t usr;
    if (sky_cred_userdb_lookup(nullptr, g_curUid, &usr) == 0) {
        str_copy_bounded(g_curName, sizeof(g_curName), usr.name);
        g_curNgroups = (int)usr.ngroups;
        for (int i = 0; i < g_curNgroups && i < SET_ACC_MAX; i++)
            g_curGroups[i] = usr.groups[i];
    } else {
        snprintf(g_curName, sizeof(g_curName), "uid%u", g_curUid);
        g_curNgroups = 0;
    }

    g_accCount = 0;
    static const char *kBuiltins[] = { "root", "sky", "guest" };
    for (size_t i = 0; i < sizeof(kBuiltins) / sizeof(kBuiltins[0]); i++) {
        if (g_accCount >= SET_ACC_MAX) break;
        if (sky_cred_userdb_lookup(kBuiltins[i], SKY_INVALID_ID, &usr) == 0) {
            str_copy_bounded(g_accs[g_accCount].name,
                             sizeof(g_accs[g_accCount].name), usr.name);
            g_accs[g_accCount].uid = usr.uid;
            g_accs[g_accCount].gid = usr.gid;
            g_accCount++;
        }
    }

    g_sessCount = 0;
    for (uint32_t i = 0; i < SET_SESS_MAX; i++) {
        if (g_sessCount >= SET_SESS_MAX) break;
        sky_session_info_t s;
        if (sky_cred_session_info(i, &s) == 0 && s.active) {
            SetSession *d = &g_sess[g_sessCount++];
            d->sid = s.sid; d->uid = s.uid; d->gid = s.gid; d->pid = s.pid;
            str_copy_bounded(d->name, sizeof(d->name), s.name);
            str_copy_bounded(d->tty, sizeof(d->tty), s.tty_name);
        }
    }
}

/* ---- WM 命令邮箱 -------------------------------------------------------- */
static void send_cmd(uint64_t cmd, const char *arg)
{
    skywin_send_command(g_q, cmd, arg);
}

static void apply_selected_theme(void)
{
    if (g_theme_count <= 0 || g_filt_count <= 0) {
        set_status(2, "(no matching theme selected)");
        return;
    }
    const int orig = set_selected_orig();
    if (orig < 0) {
        set_status(2, "(no matching theme selected)");
        return;
    }
    const char *name = g_names[orig];
    const char *path = g_paths[orig];
    const bool saved = write_selected_theme(name, path);
    settings_log("[settings] apply name=%s path=%s saved=%d sel=%d/%d\n",
                 name, path, saved ? 1 : 0, orig, g_theme_count);
    str_copy_bounded(g_current, sizeof(g_current), name);

    if (strlen(path) > (size_t)SET_CMD_PATH_MAX) {
        /* 协议页参数区固定 32B：超长路径无法传给 desktop，明确提示。 */
        set_status(2, "Applied %s, but path > 31 bytes cannot be sent to WM", name);
        return;
    }
    send_cmd(SKYWIN_CMD_LOAD_LUA, path);
    if (saved)
        set_status(1, "Applied: %s  (Requested: %s)", name, path);
    else
        set_status(2, "Sent LOAD_LUA, but failed to write %s", SET_SELECTED_FILE);
}

/* 注销当前会话并通知 desktop 回到登录门禁（锁定 / 切换用户共用）。 */
static void act_logout(void)
{
    send_cmd(SKY_CMD_LOGOUT, "switch");
    set_status(1, "已请求注销当前会话并返回登录界面");
}

/* 账户页绘制（当前身份 / 内置用户 / 活动会话 / 注销按钮）。 */
static void render_accounts(FrameBuffer *cb, TTF_Font *font, int32_t lineH,
                            uint32_t contentW, uint32_t contentH)
{
    const uint32_t INK    = 0xFFE9E9EFu;
    const uint32_t DIM    = 0xFF9AA0A8u;
    const uint32_t ACCENT = 0xFF60CDFFu;
    const int32_t PAD = 16;
    char line[SET_LINE_MAX];
    int32_t y = lineH + 16;

    snprintf(line, sizeof(line), "当前用户: %s  (uid %u, gid %u)",
             g_curName, g_curUid, g_curGid);
    draw_text_fit(cb, font, PAD, y, line, INK, contentW - 2u * PAD);
    y += lineH;

    char grp[64]; grp[0] = '\0';
    int gn = 0;
    for (int i = 0; i < g_curNgroups; i++)
        gn += snprintf(grp + gn, sizeof(grp) - gn, "%u ", g_curGroups[i]);
    snprintf(line, sizeof(line), "用户组: %s", grp[0] ? grp : "(无)");
    draw_text_fit(cb, font, PAD, y, line, DIM, contentW - 2u * PAD);
    y += lineH + 8;

    TTF_DrawText(cb, font, PAD, y, "用户", DIM);
    y += lineH;
    for (int i = 0; i < g_accCount; i++) {
        snprintf(line, sizeof(line), "%s  (uid %u, gid %u)",
                 g_accs[i].name, g_accs[i].uid, g_accs[i].gid);
        draw_text_fit(cb, font, PAD + 8, y, line, INK, contentW - 2u * PAD);
        y += lineH;
    }
    y += 8;

    TTF_DrawText(cb, font, PAD, y, "活动会话", DIM);
    y += lineH;
    if (g_sessCount == 0)
        draw_text_fit(cb, font, PAD + 8, y, "(无活动会话)", DIM,
                      contentW - 2u * PAD);
    for (int i = 0; i < g_sessCount; i++) {
        snprintf(line, sizeof(line), "#%u %s  uid %u  pid %u  %s",
                 g_sess[i].sid, g_sess[i].name, g_sess[i].uid,
                 g_sess[i].pid, g_sess[i].tty);
        draw_text_fit(cb, font, PAD + 8, y, line, INK, contentW - 2u * PAD);
        y += lineH;
    }

    /* 注销 / 切换用户 按钮（命中矩形供鼠标处理） */
    g_btnX = PAD;
    g_btnY = (int32_t)contentH - lineH - 22;
    g_btnW = 168;
    g_btnH = 30;
    BasicDraw bd(cb);
    bd.DrawRoundedRect(g_btnX, g_btnY, g_btnW, g_btnH, 7, ACCENT, true);
    if (font)
        TTF_DrawText(cb, font, g_btnX + 16, g_btnY + 6, "注销 / 切换用户",
                     0xFF101014u);
}

/* ---- 布局 + 滚动条几何 -------------------------------------------------- */
struct SetLayout {
    int32_t pad;
    int32_t textMaxW;
    int32_t titleY;
    int32_t sepY;
    int32_t currentY;
    int32_t searchY;
    int32_t listTitleY;
    int32_t listTop;
    int32_t listBottom;
    int32_t footerY;
    int     rows;
    bool    compact;
};

static SetLayout set_layout(int32_t lineH, uint32_t contentW, uint32_t contentH)
{
    SetLayout L;
    L.pad = 16;
    L.textMaxW = (int32_t)contentW - 2 * L.pad;
    L.titleY = L.pad;
    L.sepY = L.titleY + lineH + 4;
    L.currentY = L.sepY + 10;
    L.searchY = L.currentY + lineH + 6;
    L.listTitleY = L.searchY + SET_SEARCH_H + SET_SEARCH_GAP;
    L.listTop = L.listTitleY + lineH + 4;
    L.compact = (int)contentH < 240;
    if (L.compact) {
        L.listBottom = L.listTop;
        L.footerY = L.listTop;
        L.rows = 0;
        return L;
    }
    const int footerH = lineH * 3 + 14;
    L.listBottom = (int)contentH - L.pad - footerH;
    if (L.listBottom < L.listTop) L.listBottom = L.listTop;
    L.rows = (L.listBottom - L.listTop) / (lineH > 0 ? lineH : 1);
    if (L.rows < 1) L.rows = 1;
    L.footerY = L.listBottom + 4;
    return L;
}

static bool set_scrollbar_geom(const SetLayout& L, int32_t lineH,
                               uint32_t contentW, int32_t* sx, int32_t* sy,
                               int32_t* sw, int32_t* sh, int32_t* ty,
                               int32_t* th)
{
    if (L.compact || g_filt_count <= L.rows) return false;
    const int32_t x = (int32_t)contentW - L.pad - 3;
    const int32_t y = L.listTop + 2;
    const int32_t h = L.rows * lineH - 4;
    const int32_t maxScroll = g_filt_count - L.rows;
    int32_t thumbH = (h * L.rows) / g_filt_count;
    if (thumbH < 24) thumbH = 24;
    if (thumbH > h) thumbH = h;
    int32_t thumbY = y;
    if (maxScroll > 0) {
        int32_t off = g_scroll;
        if (off < 0) off = 0;
        if (off > maxScroll) off = maxScroll;
        thumbY = y + (h - thumbH) * off / maxScroll;
    }
    if (sx) *sx = x;
    if (sy) *sy = y;
    if (sw) *sw = 5;
    if (sh) *sh = h;
    if (ty) *ty = thumbY;
    if (th) *th = thumbH;
    return true;
}

static bool set_scrollbar_hit(const SetLayout& L, int32_t lineH,
                              uint32_t contentW, int32_t mx, int32_t my,
                              bool* onThumb)
{
    int32_t sx = 0, sy = 0, sw = 0, sh = 0, ty = 0, th = 0;
    if (!set_scrollbar_geom(L, lineH, contentW, &sx, &sy, &sw, &sh, &ty, &th))
        return false;
    if (mx < sx - 6 || mx >= sx + sw + 6) return false;
    if (my < sy || my >= sy + sh) return false;
    if (onThumb) *onThumb = (my >= ty && my < ty + th);
    return true;
}

static void set_clamp_scroll(const SetLayout& L)
{
    if (g_filt_count <= 0) {
        g_sel = 0;
        g_scroll = 0;
        return;
    }
    if (g_sel < 0) g_sel = 0;
    if (g_sel >= g_filt_count) g_sel = g_filt_count - 1;
    if (g_sel < g_scroll) g_scroll = g_sel;
    if (g_sel >= g_scroll + L.rows) g_scroll = g_sel - L.rows + 1;
    const int32_t maxScroll = g_filt_count - L.rows;
    if (maxScroll <= 0) g_scroll = 0;
    else {
        if (g_scroll > maxScroll) g_scroll = maxScroll;
        if (g_scroll < 0) g_scroll = 0;
    }
}

/* ---- 渲染 --------------------------------------------------------------- */
static void render(FrameBuffer *cb, TTF_Font *font, int32_t lineH,
                   uint32_t contentW, uint32_t contentH)
{
    const uint32_t PAPER    = 0xFF0F0F12u;
    const uint32_t INK      = 0xFFE9E9EFu;
    const uint32_t DIM      = 0xFF9AA0A8u;
    const uint32_t MUTED    = 0xFF6E7681u;
    const uint32_t ACCENT   = 0xFF60CDFFu;
    const uint32_t HILITE   = 0xFF1E2A36u;
    const uint32_t SEP      = 0xFF2E2E33u;
    const uint32_t OK_C     = 0xFF8FE388u;
    const uint32_t WARN_C   = 0xFFF0C674u;
    const SetLayout L = set_layout(lineH, contentW, contentH);
    const uint32_t PAD = (uint32_t)L.pad;

    DrawFillRect(cb, 0, 0, contentW, contentH, PAPER);

    /* 标题 + 右侧页签（外观 / 账户） */
    TTF_DrawText(cb, font, (int32_t)PAD, L.titleY, "Settings", ACCENT);
    g_tabX1 = (int32_t)contentW - (int32_t)PAD - 8;
    g_tabX0 = g_tabX1 - g_tabW - 8;
    g_tabY  = (int32_t)L.titleY;
    TTF_DrawText(cb, font, g_tabX0 + 10, g_tabY, "外观", g_tab == 0 ? ACCENT : DIM);
    TTF_DrawText(cb, font, g_tabX1 + 10, g_tabY, "账户", g_tab == 1 ? ACCENT : DIM);
    DrawFillRect(cb, PAD, (uint64_t)L.sepY, contentW - 2u * PAD, 1u, SEP);

    /* 账户页：当前身份 / 内置用户 / 活动会话 / 注销 */
    if (g_tab == 1) {
        render_accounts(cb, font, lineH, contentW, contentH);
        if (g_q)
            __atomic_add_fetch(&g_q[SKYWIN_PROTO_OUT_SEQ], 1u, __ATOMIC_RELEASE);
        return;
    }

    /* 当前已应用主题 */
    char line[SET_LINE_MAX];
    if (g_current[0])
        snprintf(line, sizeof(line), "Current theme: %s", g_current);
    else
        snprintf(line, sizeof(line), "Current theme: (default desktop.lua)");
    draw_text_fit(cb, font, (int32_t)PAD, L.currentY, line,
                  g_current[0] ? INK : DIM, L.textMaxW);

    /* Win11 风格圆角搜索框：放大镜 + 占位符 + 清空按钮。 */
    {
        const int32_t sx = (int32_t)PAD;
        const int32_t sy = L.searchY;
        const int32_t sw = (int32_t)contentW - 2 * (int32_t)PAD;
        const int32_t sh = SET_SEARCH_H;
        BasicDraw sd(cb);
        const uint32_t fill = 0xFF1F1F23u;
        const uint32_t border = (g_searchTyping || g_query[0])
                                    ? ACCENT : 0xFF3A3A42u;
        sd.DrawRoundedRect((uint64_t)sx, (uint64_t)sy, (uint64_t)sw,
                           (uint64_t)sh, 6, fill, true);
        sd.DrawRoundedRect((uint64_t)sx, (uint64_t)sy, (uint64_t)sw,
                           (uint64_t)sh, 6, border, false);
        sd.DrawRoundedRect((uint64_t)(sx + 12), (uint64_t)(sy + 9),
                           10u, 10u, 5u, DIM, false);
        sd.DrawRoundedRect((uint64_t)(sx + 20), (uint64_t)(sy + 18),
                           6u, 2u, 1u, DIM, true);
        sd.DrawRoundedRect((uint64_t)(sx + 24), (uint64_t)(sy + 19),
                           2u, 5u, 1u, DIM, true);
        const int32_t tx = sx + 32;
        const int32_t ty = sy + (sh - 22) / 2;
        if (g_query[0]) {
            char qbuf[SET_QUERY_MAX + 2];
            snprintf(qbuf, sizeof(qbuf), "%s|", g_query);
            draw_text_fit(cb, font, tx, ty, qbuf, INK, sw - 32 - 34);
            if (font) TTF_DrawText(cb, font, sx + sw - 25, ty, "x", MUTED);
        } else {
            draw_text_fit(cb, font, tx, ty, "Search themes", MUTED,
                          sw - 32 - 12);
        }
    }

    /* 列表标题 + 计数 */
    if (g_query[0])
        snprintf(line, sizeof(line), "Themes (%d / %d)", g_filt_count,
                 g_theme_count);
    else
        snprintf(line, sizeof(line), "Themes (%d)", g_theme_count);
    draw_text_fit(cb, font, (int32_t)PAD, L.listTitleY, line, INK, L.textMaxW);

    /* 极窄窗口兜底：放不下 列表 + 两行快捷键 + 状态时，只画一行操作提示，
       避免列表行与底部固定区互相覆盖（正常 620x360 内容区不会走到这里）。 */
    if (L.compact) {
        draw_text_fit(cb, font, (int32_t)PAD, L.listTop,
                      "Type: search   Up/Down Enter: apply   R/I/L   Esc: quit",
                      DIM, L.textMaxW);
        return;
    }

    if (g_theme_count == 0) {
        draw_text_fit(cb, font, (int32_t)PAD, L.listTop,
                      "(no themes installed - press I to run Installer)",
                      WARN_C, L.textMaxW);
    } else if (g_filt_count == 0) {
        draw_text_fit(cb, font, (int32_t)PAD, L.listTop,
                      "(no matching themes)", WARN_C, L.textMaxW);
    } else {
        set_clamp_scroll(L);
        int32_t sbx = 0, sby = 0, sbw = 0, sbh = 0, ty2 = 0, th2 = 0;
        const bool hasBar = set_scrollbar_geom(L, lineH, contentW,
                                               &sbx, &sby, &sbw, &sbh,
                                               &ty2, &th2);
        const int32_t rowMaxW = L.textMaxW - (hasBar ? 14 : 0);

        for (int r = 0; r < L.rows; r++) {
            const int vi = g_scroll + r;
            if (vi >= g_filt_count) break;
            const int oi = g_filt[vi];
            if (oi < 0 || oi >= g_theme_count) continue;
            const int ry = L.listTop + r * lineH;
            const bool sel = (vi == g_sel);
            if (sel)
                DrawFillRect(cb, PAD - 6u, (uint64_t)(ry - 3),
                             contentW - 2u * (PAD - 6u), (uint64_t)lineH,
                             HILITE);
            snprintf(line, sizeof(line), "%c %s", sel ? '>' : ' ',
                     g_names[oi]);
            draw_text_fit(cb, font, (int32_t)PAD, ry, line, sel ? INK : DIM,
                          rowMaxW);
            /* 选中行右侧跟一段暗色路径（放得下才画，避免越界/压字） */
            if (sel) {
                int32_t tw = 0, th = 0;
                TTF_GetTextSize(font, line, &tw, &th);
                int32_t pw = 0, ph = 0;
                TTF_GetTextSize(font, g_paths[oi], &pw, &ph);
                int32_t px = (int32_t)PAD + tw + 18;
                if (px + pw < (int32_t)contentW - (int32_t)PAD -
                                  (hasBar ? 14 : 0))
                    TTF_DrawText(cb, font, px, ry, g_paths[oi], MUTED);
            }
        }
        if (hasBar) {
            BasicDraw sd(cb);
            sd.DrawRoundedRect((uint64_t)sbx, (uint64_t)sby, (uint64_t)sbw,
                               (uint64_t)sbh, 2, 0xFF252A33u, true);
            sd.DrawRoundedRect((uint64_t)sbx, (uint64_t)ty2, (uint64_t)sbw,
                               (uint64_t)th2, 2, 0xFF8FA4C0u, true);
        }
    }

    /* 底部: 分隔线 + 两行快捷键 + 状态行 */
    int fy = L.footerY;
    DrawFillRect(cb, PAD, (uint64_t)fy, contentW - 2u * PAD, 1u, SEP);
    fy += 8;
    draw_text_fit(cb, font, (int32_t)PAD, fy,
                  "Type: Search   Up/Down: Select   Enter: Apply",
                  DIM, L.textMaxW);
    fy += lineH;
    draw_text_fit(cb, font, (int32_t)PAD, fy,
                  "R: Reload desktop  I: Installer  Esc: Clear / Quit",
                  DIM, L.textMaxW);
    fy += lineH;
    if (g_status[0])
        draw_text_fit(cb, font, (int32_t)PAD, fy, g_status,
                      g_status_kind == 2 ? WARN_C
                                         : (g_status_kind == 1 ? OK_C : DIM),
                      L.textMaxW);

    /* 帧提交: 同 Notepad/Explorer, 让 WM 立刻重合成而不是等 2Hz 兜底。 */
    if (g_q)
        __atomic_add_fetch(&g_q[SKYWIN_PROTO_OUT_SEQ], 1u, __ATOMIC_RELEASE);
}

static void settings_log_scroll(const SetLayout& L)
{
    int maxScroll = g_filt_count - L.rows;
    if (maxScroll < 0) maxScroll = 0;
    settings_log("[settings] scroll row=%d max=%d count=%d rows=%d\n",
                 g_scroll, maxScroll, g_filt_count, L.rows);
}

static bool set_query_push(char c)
{
    size_t n = strlen(g_query);
    if (n + 1 >= sizeof(g_query)) return false;
    g_query[n] = c;
    g_query[n + 1] = '\0';
    g_searchTyping = true;
    g_sel = 0;
    g_scroll = 0;
    set_filter_rebuild(true);
    return true;
}

static bool set_query_backspace(void)
{
    size_t n = strlen(g_query);
    if (n == 0) return false;
    n--;
    while (n > 0 && ((unsigned char)g_query[n] & 0xC0u) == 0x80u) n--;
    g_query[n] = '\0';
    g_sel = 0;
    g_scroll = 0;
    set_filter_rebuild(true);
    return true;
}

static void set_query_clear(void)
{
    if (!g_query[0]) {
        g_searchTyping = false;
        return;
    }
    g_query[0] = '\0';
    g_searchTyping = false;
    g_sel = 0;
    g_scroll = 0;
    set_filter_rebuild(true);
}

static void set_drag_scroll(const SetLayout& L, int32_t lineH,
                            uint32_t contentW, int32_t my, int32_t grab)
{
    int32_t sx = 0, sy = 0, sw = 0, sh = 0, ty = 0, th = 0;
    if (!set_scrollbar_geom(L, lineH, contentW, &sx, &sy, &sw, &sh, &ty, &th))
        return;
    const int maxScroll = g_filt_count - L.rows;
    if (maxScroll <= 0) return;
    const int32_t span = sh - th;
    int32_t top = my - grab;
    if (top < sy) top = sy;
    if (top > sy + span) top = sy + span;
    int32_t off = span > 0 ? (top - sy) * maxScroll / span : 0;
    if (off < 0) off = 0;
    if (off > maxScroll) off = maxScroll;
    if (off != g_scroll) {
        g_scroll = off;
        settings_log_scroll(L);
    }
}

/* ---- 键盘 --------------------------------------------------------------- */
/* 返回 true 表示需要重绘。Esc 在搜索词非空时先清搜索，再按一次退出。 */
static bool handle_key(uint16_t key)
{
    /* 账户页：回车触发注销 / 切换用户，Tab 切回外观，Esc 退出。 */
    if (g_tab == 1) {
        switch (key) {
        case '\n': case '\r': act_logout(); return true;
        case 0x09: g_tab = 0; return true;

        case 0x1B: g_quit = true; return false;
        case KBD_KEY_UP: case KBD_KEY_DOWN: return true;
        default: return false;
        }
    }

    /* 搜索框有内容（或鼠标点进搜索框）时，字母键先当输入，不再触发快捷键。 */
    const bool typing = g_searchTyping || g_query[0] != '\0';

    switch (key) {
    case 0x1B: /* Esc */
        if (g_query[0]) {
            set_query_clear();
            return true;
        }
        g_quit = true;
        return false;
    case KBD_KEY_UP:
        if (g_filt_count > 0)
            g_sel = (g_sel + g_filt_count - 1) % g_filt_count;
        return true;
    case KBD_KEY_DOWN:
        if (g_filt_count > 0)
            g_sel = (g_sel + 1) % g_filt_count;
        return true;
    case KBD_KEY_PGUP:
        if (g_filt_count > 0) {
            g_sel -= 5;
            if (g_sel < 0) g_sel = 0;
        }
        return true;
    case KBD_KEY_PGDN:
        if (g_filt_count > 0) {
            g_sel += 5;
            if (g_sel >= g_filt_count) g_sel = g_filt_count - 1;
        }
        return true;
    case KBD_KEY_HOME:
        g_sel = 0;
        return true;
    case KBD_KEY_END:
        if (g_filt_count > 0) g_sel = g_filt_count - 1;
        return true;
    case 0x09:
        g_tab = 1;
        refresh_accounts();
        return true;
    case '\n':
    case '\r':
        apply_selected_theme();
        return true;
    case 0x08:
    case 0x7F:
        return set_query_backspace();
    case KBD_KEY_DEL:
        if (g_query[0]) {
            g_query[0] = '\0';
            g_searchTyping = false;
            g_sel = 0;
            g_scroll = 0;
            set_filter_rebuild(true);
            return true;
        }
        return false;
    case 'r':
    case 'R':
        if (typing) return set_query_push((char)key);
        send_cmd(SKYWIN_CMD_RELOAD_DESKTOP, nullptr);
        set_status(1, "Requested: reload /mp/desktop.lua");
        return true;
    case 'i':
    case 'I':
        if (typing) return set_query_push((char)key);
        send_cmd(SKYWIN_CMD_SPAWN_INSTALLER, nullptr);
        set_status(1, "Requested: open Installer");
        return true;
    case 'l':
    case 'L':
        if (typing) return set_query_push((char)key);
        /* 重新读取 themes.index / selected_theme.txt（Installer 安装完成后，
         * 或外部修改 index 后无需重启 Settings）。 */
        load_current_theme();
        load_theme_list();
        set_status(1, "Reloaded %d theme(s) from %s", g_theme_count,
                   SET_INDEX_FILE);
        return true;
    default:
        if (key >= 0x20u && key < 0x7Fu)
            return set_query_push((char)key);
        return false;
    }
}

int main()
{
    /* WM 在启动前已填充协议页：内容区 VA + 几何（不握手）。 */
    g_q = (volatile uint64_t *)SKYWIN_PROTO_PAGE_VA;
    uint64_t contentVA = g_q[SKYWIN_PROTO_CONTENT_VA];
    uint32_t pitch    = (uint32_t)g_q[SKYWIN_PROTO_PITCH];
    uint32_t contentW = (uint32_t)g_q[SKYWIN_PROTO_CONTENT_W];
    uint32_t contentH = (uint32_t)g_q[SKYWIN_PROTO_CONTENT_H];
    if (!contentVA || !contentW || !contentH || !pitch)
        return 1;

    /* 共享键盘事件环 + 本进程读者槽（WM 按点击把焦点指向该槽）。 */
    uint64_t kbdVA = syscall(SYSCALL_DEV_MMAP, (uint64_t)KBD_DEV_TYPE,
                             0, 0, 0, 0, 0);
    if ((int64_t)kbdVA <= 0)
        return 1;
    KbdShared *kbd = (KbdShared *)kbdVA;
    int kbdSlot = kbd_reader_register(kbd, (int32_t)sys_getpid());
    uint64_t cursor = kbdSlot >= 0 ? kbd_reader_pos(kbd, kbdSlot) : 0;

    /* 字体：与 notepad 相同的按需加载（只驻留小表 + 字形窗口）。 */
    TTF_Font *font = nullptr;
    TTF_ReadFontGlyfLazy(&font, SET_FONT_PATH, 20, 256);
    if (!font)
        return 1;
    int32_t lineH = TTF_GetLineHeight(font);
    if (lineH <= 0)
        lineH = 22;

    FrameBuffer cb;
    cb.BaseAddress       = (void *)contentVA;
    cb.BufferSize        = g_q[SKYWIN_PROTO_CONTENT_SZ];
    cb.PixelsPerScanLine = pitch;      /* 表面 stride（含阴影边距） */
    cb.Width             = contentW;   /* 只画内容区宽度，不碰阴影/圆角 */
    cb.Height            = contentH;

    /* 初始化数据：当前主题 -> 主题列表（预选当前项）。 */
    load_current_theme();
    load_theme_list();
    refresh_accounts();

    render(&cb, font, lineH, contentW, contentH);
    /* 就绪屏障：初始画面已绘好，WM 可挂载窗口。 */
    g_q[SKYWIN_PROTO_CLIENT_READY] = SKYWIN_READY_MAGIC;

    uint64_t last_empty_refresh = (uint64_t)syscall(SYSCALL_MONOTONIC_MS, 0, 0, 0, 0, 0, 0);
    uint64_t mouseSeq = g_q[SKYWIN_PROTO_MOUSE_SEQ];
    uint32_t mouseBtn = 0;
    bool scrollDrag = false;
    int32_t scrollGrab = 0;
    uint64_t lastClickTsc = 0;
    int lastClickIdx = -1;

    for (;;) {
        uint64_t h = __atomic_load_n(&kbd->head, __ATOMIC_ACQUIRE);
        cursor = kbd_reader_resync(kbd, cursor);
        bool changed = false;
        const bool allowed = (kbdSlot < 0) || kbd_focus_allows(kbd, kbdSlot);
        while (cursor < h) {
            KbdEvent e = kbd->ring[cursor & (KBD_RING_CAP - 1u)];
            if (allowed && e.action == KBD_ACTION_DOWN) {
                /* Ctrl/Alt 组合键是桌面热键（如 Ctrl+Alt+S），不能漏成搜索字符。 */
                const uint8_t mods = e.mods & (KBD_MOD_LCTRL | KBD_MOD_RCTRL |
                                               KBD_MOD_LALT | KBD_MOD_RALT);
                if (mods) {
                    cursor++;
                    continue;
                }
                if (handle_key(e.key))
                    changed = true;
            }
            cursor++;
        }
        if (kbdSlot >= 0)
            kbd_reader_setpos(kbd, kbdSlot, cursor);
        if (g_quit)
            break;

        /* ---- 鼠标：搜索框、列表单击/双击、滚动条拖动、滚轮 ---------------- */
        {
            const uint64_t mseq = __atomic_load_n(
                &g_q[SKYWIN_PROTO_MOUSE_SEQ], __ATOMIC_ACQUIRE);
            if (mseq != mouseSeq) {
                mouseSeq = mseq;
                const int32_t mmx = (int32_t)__atomic_load_n(
                    &g_q[SKYWIN_PROTO_MOUSE_X], __ATOMIC_ACQUIRE);
                const int32_t mmy = (int32_t)__atomic_load_n(
                    &g_q[SKYWIN_PROTO_MOUSE_Y], __ATOMIC_ACQUIRE);
                const uint32_t mbtn = (uint32_t)__atomic_load_n(
                    &g_q[SKYWIN_PROTO_MOUSE_BTN], __ATOMIC_ACQUIRE);
                const int64_t mwheel = (int64_t)__atomic_load_n(
                    &g_q[SKYWIN_PROTO_MOUSE_WHEEL], __ATOMIC_ACQUIRE);
                const bool left = (mbtn & 1u) != 0;
                const bool press = left && (mouseBtn & 1u) == 0;
                const SetLayout L = set_layout(lineH, contentW, contentH);

                if (mwheel != 0 && !L.compact && g_filt_count > L.rows) {
                    int maxScroll = g_filt_count - L.rows;
                    int next = g_scroll + (mwheel > 0 ? 3 : -3);
                    if (next < 0) next = 0;
                    if (next > maxScroll) next = maxScroll;
                    if (next != g_scroll) {
                        g_scroll = next;
                        settings_log_scroll(L);
                        changed = true;
                    }
                }

                if (press) {
                    bool handled = false;
                    if (mmy >= g_tabY && mmy < g_tabY + g_tabH) {
                        if (mmx >= g_tabX0 && mmx < g_tabX0 + g_tabW) {
                            g_tab = 0; changed = true; handled = true;
                        } else if (mmx >= g_tabX1 && mmx < g_tabX1 + g_tabW) {
                            g_tab = 1; refresh_accounts(); changed = true;
                            handled = true;
                        }
                    } else if (g_tab == 1 && mmx >= g_btnX &&
                               mmx < g_btnX + g_btnW && mmy >= g_btnY &&
                               mmy < g_btnY + g_btnH) {
                        act_logout();
                        changed = true;
                        handled = true;
                    }
                    if (!handled) {
                    const int32_t sx = L.pad;
                    const int32_t sy = L.searchY;
                    const int32_t sw = (int32_t)contentW - 2 * L.pad;
                    if (g_query[0] && mmx >= sx + sw - 32 &&
                        mmx < sx + sw - 4 && mmy >= sy &&
                        mmy < sy + SET_SEARCH_H) {
                        set_query_clear();
                        changed = true;
                    } else {
                        bool onThumb = false;
                        int32_t sbx = 0, sby = 0, sbw = 0, sbh = 0, ty = 0, th = 0;
                        if (set_scrollbar_hit(L, lineH, contentW, mmx, mmy,
                                              &onThumb) &&
                            set_scrollbar_geom(L, lineH, contentW, &sbx, &sby,
                                               &sbw, &sbh, &ty, &th)) {
                            scrollDrag = true;
                            scrollGrab = onThumb ? (mmy - ty) : (th / 2);
                            set_drag_scroll(L, lineH, contentW, mmy, scrollGrab);
                            changed = true;
                        } else if (mmx >= sx && mmx < sx + sw &&
                                   mmy >= sy && mmy < sy + SET_SEARCH_H) {
                            g_searchTyping = true;
                            changed = true;
                        } else if (!L.compact && g_filt_count > 0 &&
                                   mmy >= L.listTop && mmy < L.listBottom) {
                            const int r = (mmy - L.listTop) /
                                          (lineH > 0 ? lineH : 1);
                            const int vi = g_scroll + r;
                            if (r >= 0 && r < L.rows && vi >= 0 &&
                                vi < g_filt_count) {
                                const uint64_t nowTsc = sky_rdtsc();
                                const uint64_t dtMs = lastClickTsc
                                    ? (nowTsc - lastClickTsc) / sky_tsc_per_ms()
                                    : 0u;
                                const bool dbl = (vi == lastClickIdx) &&
                                                 (dtMs <= 700u);
                                lastClickTsc = nowTsc;
                                lastClickIdx = vi;
                                g_sel = vi;
                                set_clamp_scroll(L);
                                changed = true;
                                if (dbl) {
                                    settings_log("[settings] mouse open idx=%d name=%s dt=%llums\n",
                                                 set_selected_orig(),
                                                 g_names[set_selected_orig()],
                                                 (unsigned long long)dtMs);
                                    apply_selected_theme();
                                    lastClickIdx = -1;
                                } else {
                                    settings_log("[settings] mouse click idx=%d name=%s dt=%llums\n",
                                                 set_selected_orig(),
                                                 g_names[set_selected_orig()],
                                                 (unsigned long long)dtMs);
                                }
                            }
                        }
                    }
                    }
                } else if (left && scrollDrag) {
                    set_drag_scroll(L, lineH, contentW, mmy, scrollGrab);
                    changed = true;
                } else if (!left && (mouseBtn & 1u)) {
                    scrollDrag = false;
                }
                mouseBtn = mbtn;
            }
        }

        /* 首启时 Settings 先于 Installer 打开：若列表为空，每秒重读一次
         * themes.index，安装完成后自动显示主题（无需重启 Settings）。 */
        if (g_theme_count == 0) {
            uint64_t now = (uint64_t)syscall(SYSCALL_MONOTONIC_MS, 0, 0, 0, 0, 0, 0);
            if (now - last_empty_refresh >= 1000u) {
                last_empty_refresh = now;
                load_current_theme();
                load_theme_list();
                if (g_theme_count > 0)
                    changed = true;
            }
        }

        if (changed)
            render(&cb, font, lineH, contentW, contentH);
        sys_yield(); /* 事件驱动：空闲时让出 CPU */
    }

    if (kbdSlot >= 0)
        kbd_reader_unregister(kbd, kbdSlot);
    return 0;
}
