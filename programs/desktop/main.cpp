//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
#include <graphic/fb.h>
#include <syscall.h>


#include <base/arch/x86_64/syscalln.h>
#include <graphic/devtype.h>   /* DEV_TYPE_FRAMEBUFFER: 设备类型编号权威 */
#include <graphic/basicdraw.hpp>
#include <graphic/winstyle.h>
#include "sky_style.h"
#include "sky_policy.h"
#include "lua_glue.h"
#include "sky_taskview.h"
#include "sky_app_label.h"
#include "sky_shell_drag.h"
#include <sky_cred_abi.h>

/* Settings -> desktop 私有命令：注销当前会话并回到登录门禁（lib 协议号只到 5，
   6 为本外壳与 Settings 之间的本地约定，不进 lib ABI）。 */
#define SKY_CMD_LOGOUT 6u
#include <graphic/flanterm.h>
#include <graphic/kbdshare.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>


#include <base/font/ttf/ttf.h>
#include <mouse/ps2.h>
#include <synthesizer/window.h>
#include <synthesizer/wm_client.h>
#include <synthesizer/linux_gui.h>
/* __thread 消除全局缓冲的非重入问题 (合成器 worker 线程
   并行调用 to_string 时互不踩踏) */
static __thread char intTo_stringOutput[128];

uint64_t TLoad(FrameBuffer *Fb, SkyWinPlacement *place);

/* 临时性能埋点 (synthesizer/window.cpp 提供) */
extern "C" void comp_perf_take(uint64_t* compose_cyc, uint64_t* compose_cnt,
                               uint64_t* band_cyc, uint64_t* band_cnt,
                               uint64_t* lock_miss);

/* Caption glyph painter + sized chrome rasterizer, both defined in loader.cpp */
void SkyPaintCaptionIcons(FrameBuffer* s, int32_t bx0, int32_t by0,
                          int32_t bodyW, int32_t titleH, int maximized);
void SkyPaintChromeSized(FrameBuffer* s, int32_t surfW, int32_t surfH,
                         int32_t bodyW, int32_t bodyH, int restoreGlyph,
                         const char* title, uint32_t paperRGB);
/* Dialog chrome (single close control) + opaque maximized chrome, loader.cpp */
void SkyPaintDialogChrome(FrameBuffer* s, int32_t surfW, int32_t surfH,
                          int32_t bodyW, int32_t bodyH,
                          const char* title, uint32_t paperRGB);
void SkyPaintDialogChromeState(FrameBuffer* s, int32_t surfW, int32_t surfH,
                               int32_t bodyW, int32_t bodyH,
                               const char* title, int closeHover,
                               int closePressed);
void SkyPaintMaximizedChrome(FrameBuffer* s, int32_t w, int32_t h,
                             const char* title);

/* Pointer shape for an edge-resize direction bitmask (bit0 L,1 R,2 T,3 B):
   corners get the diagonal double-arrow, pure edges the axis-aligned one. */
static uint32_t cursor_shape_for(uint8_t dir) {
    const bool l = (dir & 1) != 0, r = (dir & 2) != 0;
    const bool t = (dir & 4) != 0, b = (dir & 8) != 0;
    if ((l || r) && (t || b)) return SKY_CURSOR_SIZE_DIAG;
    if (l || r)               return SKY_CURSOR_SIZE_HORZ;
    if (t || b)               return SKY_CURSOR_SIZE_VERT;
    return SKY_CURSOR_ARROW;
}

const char *to_string(uint64_t value)
{
    uint8_t i = 0;
    if (value == 0) {
        intTo_stringOutput[i++] = '0';
        intTo_stringOutput[i] = '\0';
        return intTo_stringOutput;
    }
    while (value > 0) {
        intTo_stringOutput[i++] = (value % 10) + '0';
        value /= 10;
    }
    intTo_stringOutput[i] = '\0';
    uint8_t left = 0;
    uint8_t right = i - 1;
    while (left < right) {
        char temp = intTo_stringOutput[left];
        intTo_stringOutput[left] = intTo_stringOutput[right];
        intTo_stringOutput[right] = temp;
        left++;
        right--;
    }
    return intTo_stringOutput;
}
const char *to_string(int64_t value)
{
    if (value < 0) {
        uint64_t u_val = -value;
        const char* num_str = to_string(u_val);
        uint8_t len = 0;
        while (num_str[len] != '\0') len++;
        for (int8_t j = len; j >= 0; j--) {
            intTo_stringOutput[j + 1] = intTo_stringOutput[j];
        }
        intTo_stringOutput[0] = '-';
        return intTo_stringOutput;
    }
    return to_string((uint64_t)value);
}

/* DrawMousePointer extern 已随 bd.cpp 死函数一并删除 */

/* ---- monotonic TSC frame-pacing helpers -----------------------------------
 * The kernel's uptime_ms is only refreshed by the idle thread, which does
 * not run while this main loop is RUNNABLE, so it cannot pace the cursor.
 * Derive cycles/ms directly from CPUID 0x15 (crystal*num/den) with 0x16
 * (base MHz) and a conservative 3 GHz fallback. */
static inline uint64_t rdtsc64() {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static uint64_t probe_tsc_per_ms() {
    /* 首选**内核用 HPET 校准过**的值 (SysInfo.reserved[0])。
       原来只靠 CPUID 0x15/0x16 猜: QEMU 下这两片经常给出垃圾值, 实测算出
       ~4 cycles/ms (真实 2610428), 于是 scene_gap/clock_gap/idle_gap 全部
       塌成 0 —— 任务栏 (圆角 pill + SDF 文本) 每一轮重活都重绘一遍, 桌面
       直接把一个核烧满, 表现就是"进桌面后整机卡"。 */
    {
        SysInfo* si = (SysInfo*)sys_sysinfo(0);
        if ((int64_t)si >= 0) {
            const uint64_t v = si->reserved[0];
            sys_sysinfo((uint64_t)si);        /* 把映射还给内核 */
            if (v >= 100000ull && v <= 100000000ull) return v;
        }
    }
    uint32_t a, b, c, d;
    a = 0x15; c = 0;                                   /* TSC / crystal ratio */
    __asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                                    : "0"(a), "2"(c) : "memory");
    if (a && b && c) return (uint64_t)c * b / a / 1000u;     /* Hz -> /ms    */
    a = 0x16; c = 0;                                   /* processor base MHz */
    __asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                                    : "0"(a), "2"(c) : "memory");
    if (a) return (uint64_t)a * 1000u;               /* MHz -> cycles/ms      */
    return 3000000u;                                  /* assume 3 GHz         */
}

const char* to_string(char value)
{
    intTo_stringOutput[0] = value;
    intTo_stringOutput[1] = '\0';
    return intTo_stringOutput;
}

/* ========================================================================== */
/*  Window-manager helpers: acrylic taskbar, clock/power tray, geometry,      */
/*  runtime resize surface and 1:1 client-content mirror.                     */
/* ========================================================================== */

/* Calendar fields the tray shows (Win11-style two-line clock). */
/* 整机物理内存总量 (MiB)。用 SysInfo.mem_total —— 静态值, 不需要实际分配
   或触碰任何页面 (以前试过"探测剩余内存", 那要真分配 24 MiB, 在低内存下
   反而把整机拖进换页)。拿不到时返回 0, 调用方按"内存未知"处理。 */
static uint64_t wm_total_mem_mb(void) {
    SysInfo* si = (SysInfo*)sys_sysinfo(0);
    if ((int64_t)si < 0) return 0;
    uint64_t total = si->mem_total;
    sys_sysinfo((uint64_t)si);          /* 把映射还给内核 */
    return total >> 20;
}

/* 归还控制台窗口在桌面 pagemap 里占的两张共享页 (surface + 协议页)。
   与 loader.cpp 的 TLoad/SpawnWindowedApp 配对 —— 那里只负责映射。
   必须在 UnregisterWindow 之后调用, 并把 place 里的别名清 0: 主循环后面
   还会 `if (place.proto) ...` 轮询 OUT_SEQ, 清掉才不会读已拆的映射。 */
static void wm_console_release(SkyWinPlacement* pl) {
    if (!pl) return;
    const uint64_t pg = 4096UL;
    if (pl->desk_surf && pl->w && pl->h) {
        uint64_t bytes = (uint64_t)pl->w * (uint64_t)pl->h * sizeof(uint32_t);
        bytes = (bytes + pg - 1) & ~(pg - 1);
        sys_munmap(pl->desk_surf, bytes);
    }
    if (pl->proto) sys_munmap(pl->proto, pg);
    pl->desk_surf = 0;
    pl->proto     = 0;
}

struct WmDateTime { int year, month, day, hh, mm, wday; };

/* Integer source-over used for the taskbar's acrylic darkening. */
static inline uint32_t wm_acrylic_mix(uint32_t wallpaper, uint32_t base_rgb,
                                      uint32_t k) {
    const uint32_t ik = 255u - k;
    uint32_t wr = (wallpaper >> 16) & 0xFF, wg = (wallpaper >> 8) & 0xFF, wb = wallpaper & 0xFF;
    uint32_t br = (base_rgb >> 16) & 0xFF,
             bg = (base_rgb >> 8)  & 0xFF, bb = base_rgb & 0xFF;
    uint32_t r = (wr * k + br * ik) / 255u;
    uint32_t g = (wg * k + bg * ik) / 255u;
    uint32_t b = (wb * k + bb * ik) / 255u;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static inline uint32_t wm_acrylic_pixel(uint32_t wallpaper) {
    return wm_acrylic_mix(wallpaper, SKY_ACRYLIC_BASE, SKY_ACRYLIC_KEEP);
}

/* 按当前外壳策略取亚克力像素（Windows 用固定 Win11 基色，macOS 用策略里
   的栏色/保留率）。 */
static inline uint32_t wm_shell_acrylic_pixel(uint32_t wallpaper) {
    return wm_acrylic_mix(wallpaper, g_sky_policy.bar_rgb, g_sky_policy.bar_keep);
}

/* Paint the bottom taskbar straight into the wallpaper bitmap (bottom-most
   compositor layer). `cleanBar` is the pristine wallpaper strip; it is
   restored first so repeatedly repainting (clock tick / state change) never
   compounds the acrylic darkening. appState: 0 idle (shown), 1 active
   (minimized), 2 closed (no app entry). */
/* One taskbar pill geometry. Shared by drawing and click hit-testing so the
   click areas can never drift from what is painted. */
struct TBRect {
    int32_t x, w;
    int id, state;          /* id: 0=控制台, >0 客户端序号; -1=溢出指示 */
    const char* title;
    const char* rawtitle;   /* 原始完整标题（日志 / 策略顺序键） */
    char    text[40];       /* 实际绘制用的（首词截断）标签 */
};

/* Lay out pills left-to-right: console first (unless closed), then every
   generic client in spawn order. state: 0 shown, 1 minimized. */
/* 任务栏药丸的最小/最大宽度，以及右侧给时钟预留的宽度。
   原来宽度 = 文字宽 + 34（下限 96），于是 "Skyline Console" 这种长标题
   一个就占 ~200px，开三个窗口就把整条栏塞满、时钟被挤到角落。 */
#define TB_MIN_W        72
#define TB_MAX_W        200
#define TB_GAP          8

/* ---- 开始菜单（Start Menu）-----------------------------------------------
 * 任务栏最左侧固定一个"开始"按钮；点开后注册一个 WM 自绘的 ARGB overlay
 * 窗口（RegisterWindowAuto -> 独占最高 z 的 layer），菜单项直接调用
 * raise_or_spawn() 启动/聚焦应用。菜单打开期间键盘焦点被钉在 WM 自己的
 * reader slot（见 wm_refocus），客户端收不到键，Esc 不会误关应用。
 * 菜单不是普通 WmClient：它没有客户端进程/协议页，surface 由 WM 独占。 */
#define SKY_START_BTN_X    10
#define SKY_START_BTN_W    46
#define SKY_START_MENU_X   10
#define SKY_START_MENU_W  300
#define SKY_START_MENU_H  440
#define SKY_START_ITEM_H   34
#define SKY_START_ITEM_TOP 92
#define SKY_START_ITEMS     10

/* 任务栏固定的 Task View（程序鸟瞰图）按钮：开始按钮右侧；Windows 任务栏形态
 * 有入口，macOS 顶栏形态暂不放置（快捷键两种形态都可用）。
 * 药丸区从 Task View 按钮右侧开始；所有调用点（绘制 + 命中测试）共用这些宏，
 * 不会出现"画在 A 处、点在 B 处"的漂移。 */
#define SKY_TV_BTN_X   (SKY_START_BTN_X + SKY_START_BTN_W + TB_GAP)
#define SKY_TV_BTN_W   40
#define TB_LEFT_MARGIN  (SKY_TV_BTN_X + SKY_TV_BTN_W + TB_GAP)
#define SKY_TRAY_RESERVE 216

struct StartItem {
    const char* label;
    const char* title;      /* WM 窗口标题（raise_or_spawn 用），nullptr = 非应用项 */
    const char* elf;
    uint32_t    w, h, paper, dx, dy;
    int         kind;       /* 0=应用, 1=Console, 2=About */
};

static const StartItem kStartItems[SKY_START_ITEMS] = {
    {"Explorer",          "Explorer",  "/mp/explorer.elf",  640u, 460u, 0xFF0F0F12u, 110u, 50u, 0},
    {"Notepad",           "Notepad",   "/mp/notepad.elf",   560u, 420u, 0xFF0F0F12u,  90u, 70u, 0},
    {"Settings",          "Settings",  "/mp/settings.elf",  620u, 360u, 0xFF121218u,  40u, 40u, 0},
    {"Installer / Setup", "Installer", "/mp/installer.elf", 560u, 380u, 0xFF14141Au,  70u, 60u, 0},
    /* 272 而不是 248：contentH = h - TITLE_H(32) - radius(8) - 其余装饰，
     * 248 实测只给 200px，放不下 8px 状态栏 + 25*8=200px 文本屏（末行被裁）。
     * 272 给 224px，状态栏/文本屏都能完整居中显示。 */
    {"DOS Console",       "DOS",       "/mp/dos.elf",       660u, 272u, 0xFF000000u,  90u, 60u, 0},
    {"GCC Toolchain",     "GCC Toolchain", nullptr,        600u, 360u, 0xFF0F0F12u,120u, 80u, 3},
    {"Console",           nullptr,     nullptr,               0u,   0u, 0u,            0u,  0u, 1},
    {"About...",          nullptr,     nullptr,               0u,   0u, 0u,            0u,  0u, 2},
    {"锁定",              nullptr,     nullptr,               0u,   0u, 0u,            0u,  0u, 4},
    {"切换用户",          nullptr,     nullptr,               0u,   0u, 0u,            0u,  0u, 5},
};

/* 文件级状态：desktop 是单进程，任务栏绘制（文件级函数）与主循环共用。 */
static bool       g_startOpen     = false;
static bool       g_startAbout    = false;
static int        g_startSel      = 0;
static int        g_startPressIdx = -1;
static int32_t    g_startX = 0, g_startY = 0;
static Window     g_startWin;                 /* 全局零初始化 */
static CompLayer* g_startLayer   = nullptr;
static uint32_t*  g_startSurf    = nullptr;

/* ---- 任务视图（Task View / 程序鸟瞰图）----------------------------------
 * 全屏 ARGB overlay（机制同登录门禁 / 开始菜单）：打开时枚举 Console + 全部
 * WmClient（含最小化），网格卡片带内容缩略图；点卡片聚焦置顶并关闭鸟瞰图，
 * 卡片关闭按钮走现有 wm_client_close / Console 关闭路径，鸟瞰图保持打开并
 * 随窗口集合变化实时重排。快捷键 Ctrl+Alt+Tab（见 sky_taskview.h 说明）。 */
struct TvEntry {
    bool         is_console;
    WmClient*    client;        /* nullptr = Console 主窗口 */
    const char*  title;
};
static bool        g_tvOpen       = false;
static bool        g_tvPressClose = false;
static int         g_tvHover      = -1;
static int         g_tvPressIdx   = -1;
static Window      g_tvWin;
static CompLayer*  g_tvLayer      = nullptr;
static uint32_t*   g_tvSurf       = nullptr;
static TvEntry     g_tvEntries[TV_MAX_CARDS];
static TvCard      g_tvCards[TV_MAX_CARDS];
static int         g_tvCount      = 0;
static int         g_tvLastCount  = -1;
static uint64_t    g_tvLastPids[TV_MAX_CARDS];

/* ---- 底栏 / 程序坞鼠标拖拽（重排 + 上下吸附）状态 ------------------------- */
static SkyShellDrag g_shellDrag;
static bool         g_shellDragInit   = false;
static bool         g_shellDragActive = false;
static int          g_shellDragHost   = -1;   /* 0=任务栏 1=Dock */
static int          g_shellDragTo     = -1;
static int          g_shellDragSnap   = -1;
static bool         g_shellDragBeginLogged = false;
static char         g_shellDragKey[SKY_POLICY_KEY_MAX];

/* ---- 多用户 / 登录会话状态（门禁交互逻辑在 main 内的 lambda） ------------ */
struct SkyAccount { char name[32]; uint32_t uid, gid; };
static SkyAccount g_accounts[8];
static int        g_accountCount = 0;
static bool       g_loginOpen    = false;
static bool       g_loginBoot    = true;   /* true=首启门禁, false=锁屏/切换 */
static int        g_loginSel      = 0;      /* 选中的账户行 */
static int        g_loginField   = 0;      /* 0=用户名 1=密码 */
static char       g_loginUser[32];
static char       g_loginPass[32];
static char       g_loginErr[96];
static char       g_curName[32]  = "root";
static uint32_t   g_curUid = 0, g_curGid = 0, g_curSid = 0;
static Window     g_loginWin;
static CompLayer* g_loginLayer = nullptr;
static uint32_t*  g_loginSurf  = nullptr;
static bool       g_requestLogout = false;   /* 菜单/客户端请求注销 */
static bool       g_forceDirty     = false;   /* 门禁变化需要整屏重组 */

/* 定长串拷贝（本地，避免依赖 libc strlcpy）。 */
static void sky_str_copy(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) return;
    size_t i = 0;
    if (src) {
        for (; i + 1u < cap && src[i]; i++) dst[i] = src[i];
    }
    dst[i] = '\0';
}

/* 刷新当前进程身份快照（uid/gid/会话/用户名）。 */
static void cred_current_refresh(void)
{
    g_curUid = sky_cred_getuid();
    g_curGid = sky_cred_getgid();
    sky_session_info_t sess;
    if (sky_cred_session_info(SKY_SESSION_CURRENT, &sess) == 0) {
        g_curSid = sess.sid;
        sky_str_copy(g_curName, sizeof(g_curName), sess.name);
    } else {
        sky_user_info_t usr;
        if (sky_cred_userdb_lookup(nullptr, g_curUid, &usr) == 0)
            sky_str_copy(g_curName, sizeof(g_curName), usr.name);
        else
            snprintf(g_curName, sizeof(g_curName), "uid%u", g_curUid);
    }
}

/* 拉取内置账户列表（root/sky/guest）；全部失败时回退只显示 root。 */
static void cred_load_accounts(void)
{
    g_accountCount = 0;
    static const char *kBuiltins[] = { "root", "sky", "guest" };
    for (size_t i = 0; i < sizeof(kBuiltins) / sizeof(kBuiltins[0]); i++) {
        if (g_accountCount >= (int)(sizeof(g_accounts) / sizeof(g_accounts[0])))
            break;
        sky_user_info_t usr;
        if (sky_cred_userdb_lookup(kBuiltins[i], SKY_INVALID_ID, &usr) == 0) {
            SkyAccount *a = &g_accounts[g_accountCount++];
            sky_str_copy(a->name, sizeof(a->name), usr.name);
            a->uid = usr.uid; a->gid = usr.gid;
        }
    }
    if (g_accountCount == 0) {
        sky_str_copy(g_accounts[0].name, sizeof(g_accounts[0].name), "root");
        g_accounts[0].uid = 0; g_accounts[0].gid = 0;
        g_accountCount = 1;
    }
}

/* 开始菜单的锚点由外壳策略决定：Windows 任务栏在底部 -> 菜单从开始按钮上方
   弹出；macOS 菜单栏在顶部 -> 菜单从 "Skyline" 菜单项下方展开。 */
static inline void start_menu_geom(uint32_t H, uint32_t barH,
                                   int32_t* x, int32_t* y) {
    (void)barH;
    *x = SKY_START_MENU_X;
    if (g_sky_policy.bar_pos == SKY_BAR_TOP) {
        *y = g_sky_policy.bar_h + 6;
    } else {
        *y = (int32_t)H - g_sky_policy.bar_h - SKY_START_MENU_H - 8;
    }
    if (*y < 8) *y = 8;
    if (*y + (int32_t)SKY_START_MENU_H > (int32_t)H - 8)
        *y = (int32_t)H - SKY_START_MENU_H - 8;
}

static inline bool start_btn_hit(int32_t mx, int32_t my,
                                 uint32_t H, uint32_t barH) {
    (void)barH;
    if (g_sky_policy.bar_pos == SKY_BAR_TOP) {
        return mx >= 8 && mx < 96 &&
               my >= 0 && my < g_sky_policy.bar_h;
    }
    return mx >= SKY_START_BTN_X && mx < SKY_START_BTN_X + SKY_START_BTN_W &&
           my >= (int32_t)H - g_sky_policy.bar_h && my < (int32_t)H;
}

/* Task View 任务栏按钮命中：仅 Windows 底部任务栏形态（macOS 顶栏无入口）。 */
static inline bool tv_btn_hit(int32_t mx, int32_t my,
                              uint32_t H, uint32_t barH) {
    (void)barH;
    if (g_sky_policy.bar_pos == SKY_BAR_TOP) return false;
    return mx >= SKY_TV_BTN_X && mx < SKY_TV_BTN_X + SKY_TV_BTN_W &&
           my >= (int32_t)H - g_sky_policy.bar_h && my < (int32_t)H;
}

/* 鸟瞰卡片 / 卡片关闭按钮命中（纯几何，坐标来自 tv_layout_cards 落位）。 */
static inline bool tv_card_hit(const TvCard* c, int32_t mx, int32_t my) {
    return c && mx >= c->x && mx < c->x + c->w && my >= c->y && my < c->y + c->h;
}
static inline bool tv_close_hit(const TvCard* c, int32_t mx, int32_t my) {
    return c && mx >= c->cx && mx < c->cx + c->cw &&
           my >= c->cy && my < c->cy + c->ch;
}

/* 命中菜单项返回下标 [0, SKY_START_ITEMS)，否则 -1。About 页面没有条目。 */
static inline int start_item_at(int32_t mx, int32_t my,
                                uint32_t H, uint32_t barH) {
    int32_t x = 0, y = 0;
    start_menu_geom(H, barH, &x, &y);
    if (g_startAbout || mx < x || mx >= x + (int32_t)SKY_START_MENU_W ||
        my < y || my >= y + (int32_t)SKY_START_MENU_H)
        return -1;
    const int idx = (my - (y + (int32_t)SKY_START_ITEM_TOP)) /
                    (int32_t)SKY_START_ITEM_H;
    return (idx >= 0 && idx < SKY_START_ITEMS) ? idx : -1;
}

/* 按**字符数**截断（放不下时末尾补 "..."）。
   为什么不用 TTF_GetTextSize 量像素：实测它对同样的字符串报出的宽度
   与实际绘制的宽度相差很大（"Notepad" 报 >166px，实际只有约 70px），
   照它定宽/截断会把三个药丸全顶到上限、标题被截成 "Not..."。
   用固定平均字宽估算既确定又不会溢出。 */
#define TB_CHAR_W 9
static void tb_elide(const char* src, int32_t maxChars, char* out, size_t outsz) {
    if (!out || outsz < 5) return;
    if (!src) { out[0] = 0; return; }
    if (maxChars < 1) maxChars = 1;
    int32_t slen = (int32_t)strlen(src);
    int32_t keep = maxChars;
    int32_t n = 0;
    if (slen > maxChars) {
        /* 省略号占 3 个字符位；总显示宽度不超过 maxChars。 */
        keep = (maxChars > 3) ? (maxChars - 3) : 1;
    } else {
        keep = slen;
    }
    while (n < keep && n < slen && n < (int32_t)outsz - 1) {
        out[n] = src[n];
        ++n;
    }
    out[n] = 0;
    if (slen > n) {                     /* 还有剩余 -> 加省略号 */
        if (n > (int32_t)outsz - 5) n = (int32_t)outsz - 5;
        if (n < 0) n = 0;
        out[n] = '.'; out[n+1] = '.'; out[n+2] = '.'; out[n+3] = 0;
    }
}

/* 未注册图标的程序：在任务栏 / Dock 图标位显示程序名第一个英文单词。
   同一条日志只打一次，供 QEMU 验收脚本断言（[appicon] label ...）。 */
static void appicon_log(const char* title, const char* word) {
    if (!title || !title[0] || !word || !word[0]) return;
    static char seen_t[32][64];
    static int  seen_n = 0;
    for (int i = 0; i < seen_n; i++)
        if (strcmp(seen_t[i], title) == 0) return;
    if (seen_n < 32) {
        strncpy(seen_t[seen_n], title, sizeof(seen_t[0]) - 1);
        seen_t[seen_n][sizeof(seen_t[0]) - 1] = '\0';
        seen_n++;
    }
    char msg[192];
    int k = snprintf(msg, sizeof(msg), "[appicon] label title=%s word=%s\n",
                     title, word);
    if (k > 0) syscall(SYS_DBGSOUT, (uint64_t)msg, (uint64_t)k, 0, 0, 0, 0);
}

static void shell_serial(const char* msg) {
    if (!msg || !msg[0]) return;
    size_t n = 0;
    while (msg[n]) n++;
    if (n == 0) return;
    syscall(SYS_DBGSOUT, (uint64_t)msg, (uint64_t)n, 0, 0, 0, 0);
}

/* 布局药丸：从左到右，控制台在最前（未关闭时），然后按 spawn 顺序的客户端。
   availW 是药丸区可用宽度（已扣除左边距和右侧时钟预留）。
   三层自适应，保证任何情况下都不会盖住时钟、也不会画出屏幕：
     1) 自然宽度（文字 + 34），各自限制在 [TB_MIN_W, TB_MAX_W]；
     2) 总宽超出可用宽 -> 所有药丸取等宽（仍不低于 TB_MIN_W），标题用省略号截断；
     3) 等宽也放不下 -> 只保留放得下的若干个，最后一个显示 "+N" 表示其余窗口。 */
#define TB_PAD_W        26
static int tb_layout(TBRect* r, int cap, int consoleHidden, int consoleMinimized,
                     TTF_Font* f, int32_t availW) {
    if (!r || cap <= 0) return 0;

    /* --- 收集条目（控制台 + 客户端），再按持久化 entry_order 重排 --- */
    struct { const char* title; int id, state; } src[24], ordsrc[24];
    int ns = 0;
    if (!consoleHidden) {
        src[ns].title = "Skyline Console"; src[ns].id = 0;
        src[ns].state = consoleMinimized ? 1 : 0;   /* 与 wmMode/z/focus 一致 */
        ns++;
    }
    int cc = wm_client_count();
    for (int i = 0; i < cc && ns < 24; i++) {
        WmClient* c = wm_client_by_order(i);
        if (!c) continue;
        src[ns].title = c->title ? c->title : ""; src[ns].id = i + 1;
        src[ns].state = c->minimized ? 1 : 0;
        ns++;
    }
    if (ns == 0) return 0;

    char  keys[24][SKY_POLICY_KEY_MAX];
    const char* keyptrs[24];
    int   ord[24];
    for (int i = 0; i < ns; i++) {
        SkyPolicyOrderKey(src[i].title, keys[i], sizeof(keys[i]));
        keyptrs[i] = keys[i];
    }
    int no = SkyPolicyOrderMap(keyptrs, ns, ord);
    if (no < 1 || no > ns) { no = ns; for (int i = 0; i < ns; i++) ord[i] = i; }
    for (int i = 0; i < no; i++) ordsrc[i] = src[ord[i]];
    ns = no;

    /* 图标位文字 = 程序名第一个英文单词（无图标注册表，不再画通用色块）。
       宽度按首词字符数估算，避免 "Skyline Console" 这类长标题撑爆药丸。 */
    char labels[24][32];
    for (int i = 0; i < ns; i++)
        skyapplabel::first_word(ordsrc[i].title, labels[i], sizeof(labels[i]));
    (void)f;
    int32_t want[24];
    int64_t total = 0;
    for (int i = 0; i < ns; i++) {
        int32_t len = (int32_t)strlen(labels[i]);
        int32_t pw = len * TB_CHAR_W + TB_PAD_W;
        if (pw < TB_MIN_W) pw = TB_MIN_W;
        if (pw > TB_MAX_W) pw = TB_MAX_W;
        want[i] = pw;
        total += pw + (i ? TB_GAP : 0);
    }

    int n = ns;                     /* 实际要放几个 */
    int32_t w = 0;                  /* 统一宽度（0 表示用各自自然宽） */

    if (total > availW) {
        /* --- 2) 等宽压缩 --- */
        int32_t uni = (availW - TB_GAP * (ns - 1)) / ns;
        if (uni >= TB_MIN_W) {
            w = uni;
            if (w > TB_MAX_W) w = TB_MAX_W;
        } else {
            /* --- 3) 放不下就少放几个，末尾留一个 "+N" 指示 --- */
            int32_t keep = (availW + TB_GAP) / (TB_MIN_W + TB_GAP);
            if (keep < 1) keep = 1;
            if (keep > ns) keep = ns;
            /* 留一格给 "+N"（除非全部放得下） */
            int overflow = ns - keep;
            if (overflow > 0) {
                if (keep > 1) keep -= 1;
                overflow = ns - keep;
            }
            n = keep + (overflow > 0 ? 1 : 0);
            w = TB_MIN_W;
        }
    }

    /* --- 落位 + 截断标题 --- */
    int32_t x = TB_LEFT_MARGIN;
    for (int i = 0; i < n && i < cap; i++) {
        int32_t pw = (w > 0) ? w : want[i];
        if (i == n - 1 && n < ns) {
            /* 溢出指示药丸 */
            int rest = ns - i;
            r[i].x = x; r[i].w = pw; r[i].id = -1; r[i].state = 0;
            r[i].text[0] = '+';
            if (rest >= 10) { r[i].text[1] = (char)('0' + rest / 10); r[i].text[2] = (char)('0' + rest % 10); r[i].text[3] = 0; }
            else { r[i].text[1] = (char)('0' + rest); r[i].text[2] = 0; }
            r[i].title = r[i].text;
            r[i].rawtitle = "";
        } else {
            r[i].x = x; r[i].w = pw; r[i].id = ordsrc[i].id;
            r[i].state = ordsrc[i].state;
            tb_elide(labels[i], (pw - TB_PAD_W) / TB_CHAR_W,
                     r[i].text, sizeof(r[i].text));
            r[i].title = r[i].text;
            r[i].rawtitle = ordsrc[i].title;
        }
        x += pw + TB_GAP;
    }
    return (n < cap) ? n : cap;
}

/* 任务栏拖拽条目几何：只包含实际可见的药丸（溢出指示 id=-1 跳过）。 */
static int tb_drag_entries(SkyDragEntry* out, int cap, int consoleHidden,
                           int consoleMinimized, TTF_Font* f, int32_t availW) {
    TBRect tr[12];
    int nt = tb_layout(tr, 12, consoleHidden, consoleMinimized, f, availW);
    int n = 0;
    for (int i = 0; i < nt && n < cap; i++) {
        if (tr[i].id < 0) continue;
        out[n].x = tr[i].x; out[n].w = tr[i].w;
        out[n].id = tr[i].id; out[n].title = tr[i].rawtitle;
        n++;
    }
    return n;
}

/* 任务栏最左侧的开始按钮。四格窗口标记用方块画，不依赖字体（缺字体时
   按钮仍可点、状态仍可辨）。打开时边框用 accent 高亮。 */
static void wm_draw_start_button(FrameBuffer* lb, uint32_t H, uint32_t barH) {
    if (g_sky_policy.bar_pos == SKY_BAR_TOP) {
        /* macOS 菜单栏最左：强调色小圆点 + "Skyline" 菜单标题；打开时高亮。 */
        const int32_t bh = g_sky_policy.bar_h;
        const int32_t x = 8, y = 2, w = 88, h = bh - 4;
        if (g_startOpen) {
            BasicDraw b(lb);
            b.DrawRoundedRect(x, y, w, h, 6, 0x403F3F52u, true);
        }
        BasicDraw b(lb);
        const uint32_t acc = 0xFF000000u | (g_sky_policy.accent_rgb & 0xFFFFFFu);
        b.DrawRoundedRect((uint64_t)(x + 10), (uint64_t)(bh / 2 - 4),
                          8, 8, 4, acc, true);
        TTF_Font* f = console_font();
        if (f) TTF_DrawText(lb, f, x + 24, (bh - 22) / 2, "Skyline", 0xFFF2F2F7u);
        return;
    }
    (void)H;
    const int32_t x = SKY_START_BTN_X;
    const int32_t y = (int32_t)H - (int32_t)barH + 7;
    const int32_t h = (int32_t)barH - 14;
    BasicDraw b(lb);
    b.DrawRoundedRect(x, y, SKY_START_BTN_W, h, 7,
                      g_startOpen ? 0xFF3A3A42u : 0xFF2A2A30u, true);
    b.DrawRoundedRect(x, y, SKY_START_BTN_W, h, 7,
                      g_startOpen ? SKYRGB_ACCENT : SKYRGB_BORDER, false);
    const uint32_t ic = g_startOpen ? 0xFFFFFFFFu : 0xFFE9E9EFu;
    const int32_t ix = x + 14, iy = y + 10;
    DrawFillRect(lb, ix,       iy,       8u, 8u, ic);
    DrawFillRect(lb, ix + 10,  iy,       8u, 8u, ic);
    DrawFillRect(lb, ix,       iy + 10,  8u, 8u, ic);
    DrawFillRect(lb, ix + 10,  iy + 10,  8u, 8u, ic);
}

/* Task View 任务栏按钮：开始按钮右侧。图标为前后叠放的两个小窗口矩形
 * （鸟瞰图示意），打开时描边用强调色。macOS 顶栏形态不绘制。 */
static void wm_draw_tv_button(FrameBuffer* lb, uint32_t H, uint32_t barH) {
    if (g_sky_policy.bar_pos == SKY_BAR_TOP) return;
    const int32_t x = SKY_TV_BTN_X;
    const int32_t y = (int32_t)H - (int32_t)barH + 7;
    const int32_t h = (int32_t)barH - 14;
    BasicDraw b(lb);
    b.DrawRoundedRect(x, y, SKY_TV_BTN_W, h, 7,
                      g_tvOpen ? 0xFF3A3A42u : 0xFF2A2A30u, true);
    b.DrawRoundedRect(x, y, SKY_TV_BTN_W, h, 7,
                      g_tvOpen ? SKYRGB_ACCENT : SKYRGB_BORDER, false);
    const uint32_t ic = g_tvOpen ? 0xFFFFFFFFu : 0xFFE9E9EFu;
    /* 后层小窗（左上）+ 前层小窗（右下），模拟多窗口鸟瞰 */
    b.DrawRoundedRect(x + 12, y + 9, 12, 12, 2, ic, false);
    b.DrawRoundedRect(x + 18, y + 13, 12, 12, 2, ic, true);
}

/* 重绘开始菜单的 ARGB surface（WM 独占，不经过任何客户端协议页）。
   surface 之外保持全透明，圆角与描边由 BasicDraw 的 SDF 处理。 */
static void wm_paint_start_menu(uint32_t H, uint32_t barH) {
    if (!g_startSurf) return;
    const int32_t W = (int32_t)SKY_START_MENU_W;
    const int32_t MW = (int32_t)SKY_START_MENU_H;
    int32_t x = 0, y = 0;
    start_menu_geom(H, barH, &x, &y);
    g_startX = x; g_startY = y;

    FrameBuffer fb;
    fb.BaseAddress       = g_startSurf;
    fb.BufferSize        = (uint64_t)W * MW * sizeof(uint32_t);
    fb.Width             = (uint64_t)W;
    fb.PixelsPerScanLine = (uint64_t)W;
    fb.Height            = (uint64_t)MW;
    memset(g_startSurf, 0, (size_t)W * MW * sizeof(uint32_t));

    BasicDraw d(&fb);
    d.DrawRoundedRect(0, 0, W, MW, 14, 0xFF1B1F27u, true);
    d.DrawRoundedRect(0, 0, W, MW, 14, 0xFF4A5260u, false);
    /* 顶部 1px 受光高光 + 标题区略亮的底色，让菜单有"面板"而不是"色块" */
    DrawFillRect(&fb, 14, 1, (uint32_t)(W - 28), 1u, 0xFF5A6478u);

    TTF_Font* f = console_font();
    const uint32_t INK    = 0xFFE9E9EFu;
    const uint32_t DIM    = 0xFF9AA0A8u;
    const uint32_t ACCENT = 0xFF000000u | (g_sky_policy.accent_rgb & 0xFFFFFFu);
    const uint32_t SEP    = 0xFF343A45u;
    const uint32_t HILITE = 0xFF2B3644u;
    const uint32_t WARN   = 0xFFF0C674u;

    if (f) {
        TTF_DrawText(&fb, f, 18, 12, "SkylineSystem", INK);
        TTF_DrawText(&fb, f, 18, 38, g_startAbout ? "About" : "Start", ACCENT);
    }
    DrawFillRect(&fb, 16, 64, (uint32_t)(W - 32), 1u, SEP);

    if (g_startAbout) {
        static const char* kAbout[] = {
            "SkylineSystem  (x86_64)",
            "Boot: SkylineBoot | FS: ext4",
            "User-space WM + compositor",
            "Apps: Explorer, Notepad,",
            "Ctrl+Alt+B  open Start menu",
            "Ctrl+Alt+E  open Explorer",
            "Ctrl+Alt+T  open DOS Console",
            "Esc: back",
        };
        const int kAboutN = (int)(sizeof(kAbout) / sizeof(kAbout[0]));
        for (int i = 0; i < kAboutN; i++) {
            if (f) TTF_DrawText(&fb, f, 20, 82 + i * 26,
                                kAbout[i], i == kAboutN - 1 ? WARN : DIM);
            else DrawFillRect(&fb, 20, 86 + i * 26, 12u, 8u, SEP);
        }
    } else {
        if (f) TTF_DrawText(&fb, f, 18, 70, "APPLICATIONS", DIM);
        for (int i = 0; i < SKY_START_ITEMS; i++) {
            const int32_t iy = (int32_t)SKY_START_ITEM_TOP +
                               i * (int32_t)SKY_START_ITEM_H;
            const bool sel = (i == g_startSel);
            if (sel) {
                /* 选中条：圆角高亮 + 左侧圆角 accent 竖条（原来是直角矩形） */
                d.DrawRoundedRect(10, iy, W - 20, 32, 6, HILITE, true);
                d.DrawRoundedRect(10, iy + 6, 3, 20, 1, ACCENT, true);
            }
            /* 图标色块：应用=accent，Console=灰，About=暖黄（圆角小方块） */
            const uint32_t icon = kStartItems[i].kind == 2 ? WARN
                                : kStartItems[i].kind == 1 ? 0xFF7A8494u
                                : ACCENT;
            d.DrawRoundedRect(20, iy + 9, 14, 14, 3, icon, true);
            if (f)
                TTF_DrawText(&fb, f, 48, iy + 5, kStartItems[i].label,
                             sel ? 0xFFFFFFFFu : INK);
        }
    }

    const int32_t fy = MW - 42;
    DrawFillRect(&fb, 16, (uint32_t)fy, (uint32_t)(W - 32), 1u, SEP);
    if (f) {
        TTF_DrawText(&fb, f, 18, fy + 6,
                     g_startAbout ? "Esc: back    Ctrl+Alt+B: close"
                                  : "Up/Down  Enter  Esc    Ctrl+Alt+B",
                     DIM);
    }
}

/* 任务栏药丸左侧的应用色块：按窗口 id 稳定取色（同一个窗口每次都是同一个
   颜色，重启后也不变），溢出指示药丸 (id < 0) 用中性灰。 */
static uint32_t tb_app_color(int32_t id) {
    static const uint32_t kPal[] = {
        0xFF60CDFFu, 0xFF7BD88Fu, 0xFFF0C674u, 0xFFB48EF7u,
        0xFFFF8A65u, 0xFF4DD0C4u, 0xFFF06292u, 0xFF9FA8DAu,
    };
    if (id < 0) return 0xFF7A8494u;
    return kPal[(uint32_t)id % (sizeof(kPal) / sizeof(kPal[0]))];
}

static void wm_draw_windows_taskbar(uint32_t* wall, const uint32_t* cleanBar,
                                    uint32_t W, uint32_t H, int appState,
                                    const WmDateTime* dt, bool haveClock) {
    if (!wall || !cleanBar) return;   /* cleanBar malloc failure guard */
    FrameBuffer lb;
    lb.BaseAddress       = wall;
    lb.BufferSize        = (uint64_t)W * H * sizeof(uint32_t);
    lb.Width = lb.PixelsPerScanLine = W;
    lb.Height            = H;

    const uint32_t barH = (uint32_t)g_sky_policy.bar_h;
    const uint32_t y0   = H - barH;

    /* 1) restore the pristine wallpaper strip, then darken it in place so the
          wallpaper glows through (Win11 acrylic / macOS translucency). */
    memcpy(wall + (uint64_t)y0 * W, cleanBar, (size_t)W * barH * sizeof(uint32_t));
    uint32_t* stripe = wall + (uint64_t)y0 * W;
    for (uint32_t i = 0; i < W * barH; i++) stripe[i] = wm_acrylic_pixel(stripe[i]);
    DrawFillRect(&lb, 0, y0, W, 1, SKYRGB_TB_HILITE);   /* luminous top edge  */

    /* 1b) Start + Task View fixed slots; pills start to their right because
           TB_LEFT_MARGIN already accounts for both button widths. */
    wm_draw_start_button(&lb, H, barH);
    wm_draw_tv_button(&lb, H, barH);

    /* 2) left: one rounded pill per open window (console + generic clients) */
    TTF_Font* f = console_font();
    TBRect rects[12];
    const int32_t pillAvail = (int32_t)W - TB_LEFT_MARGIN - SKY_TRAY_RESERVE;
    int ne = tb_layout(rects, 12, appState == 2, appState == 1, f, pillAvail);
    const int32_t py = (int32_t)y0 + 7, ph = (int32_t)barH - 14;
    for (int i = 0; i < ne; i++) {
        const TBRect* t = &rects[i];
        BasicDraw pill(&lb);
        const bool on = (t->state == 1);
        const uint32_t face = on ? SKYRGB_TBTN_ON : SKYRGB_TBTN_IDLE;
        pill.DrawRoundedRect(t->x, py, t->w, ph, 7, face, true);
        pill.DrawRoundedRect(t->x, py, t->w, ph, 7, on ? SKYRGB_ACCENT : SKYRGB_BORDER, false);
        /* 图标位不再画通用色块占位：直接显示程序名第一个英文单词
           （由 tb_layout 按首词截断），底部保留运行中 accent 指示线。 */
        appicon_log(t->rawtitle, t->text);
        if (on) {
            const int32_t uw = t->w > 40 ? 18 : 10;
            DrawFillRect(&lb, t->x + (t->w - uw) / 2, py + ph - 3, uw, 2,
                         SKYRGB_ACCENT);
        }
        if (f)
            TTF_DrawText(&lb, f, t->x + 13, py + (ph - 22) / 2,
                         t->title, on ? 0xFFFFFFFFu : SKYRGB_INK);
    }
    /* 拖拽重排时的插入位置指示线（位于目标槽位左侧）。 */
    if (g_shellDragActive && g_shellDragHost == 0 && ne > 0) {
        int slot = g_shellDragTo;
        if (slot < 0) slot = 0;
        if (slot > ne) slot = ne;
        int32_t tx = (slot < ne) ? rects[slot].x - TB_GAP / 2
                                 : rects[ne - 1].x + rects[ne - 1].w + TB_GAP / 2;
        DrawFillRect(&lb, tx - 1, (uint32_t)(py + 4), 3u,
                     (uint32_t)(ph - 8), SKYRGB_ACCENT);
    }

    /* 3) right tray: Win11-style two-line clock, right aligned */
    TTF_Font* tf = console_font();
    char line1[8] = "", line2[16] = "";
    if (haveClock && dt) {
        line1[0] = (char)('0' + dt->hh / 10); line1[1] = (char)('0' + dt->hh % 10);
        line1[2] = ':';
        line1[3] = (char)('0' + dt->mm / 10); line1[4] = (char)('0' + dt->mm % 10);
        line1[5] = '\0';

        /* second line: YYYY/M/D (unpadded month/day, Win11 CJK locale look) */
        int n = 0;
        const char* ys = to_string((uint64_t)dt->year);
        while (*ys) line2[n++] = *ys++;
        line2[n++] = '/';
        if (dt->month >= 10) { line2[n++] = '1'; line2[n++] = (char)('0' + dt->month - 10); }
        else line2[n++] = (char)('0' + dt->month);
        line2[n++] = '/';
        if (dt->day >= 10) { line2[n++] = (char)('0' + dt->day / 10); line2[n++] = (char)('0' + dt->day % 10); }
        else line2[n++] = (char)('0' + dt->day);
        line2[n] = '\0';
    }

    /* 时钟的宽度用**字符数估算**, 不再调用 TTF_GetTextSize。
       原因: 该函数在字体被绘制过一帧之后就会返回放大约 11 倍的值
       (实测同一字符串: 第一帧 33/72, 之后恒定 371/389, 行高 18→71),
       于是时钟被画到屏幕中间并截断成 ": 5" —— 就是"时间不显示"。
       实测比例约 7px/字符 ("11:10"≈33px、"2026/10/25"≈72px), 用它右对齐
       既准确又不依赖那个会漂移的状态。 */
    /* 时钟度量: 只在**第一次**真正量一次, 之后一直复用。
       原因: TTF_GetTextSize 在第一帧返回正确值 (实测 "11:07"=33px, 行高 18),
       但字体被绘制过一帧之后, 同样的字符串会返回 371px / 行高 71 ——
       lazy glyph 窗口 (ttf_glyf_load) 会就地改写字体数据, 度量随之失真。
       把唯一正确的那次结果缓存下来, 位置就永远是对的。 */
    static int32_t s_w1 = 0, s_w2 = 0, s_th = 0;
    if (s_th == 0 && tf && haveClock) {
        int32_t t1 = 0, t2 = 0, h1 = 0, h2 = 0;
        TTF_GetTextSize(tf, line1, &t1, &h1);
        TTF_GetTextSize(tf, line2, &t2, &h2);
        /* 合理性检查: 只接受"像样"的度量, 荒谬值 (字体状态已坏) 直接丢弃 */
        if (t1 > 0 && t1 < 120 && t2 > 0 && t2 < 200 && h1 > 6 && h1 < 40) {
            s_w1 = t1; s_w2 = t2;
            s_th = h1;
        }
    }
    int32_t w1 = s_w1, w2 = s_w2, th = s_th ? s_th : 15;
    int32_t blockW = w1 > w2 ? w1 : w2;
    int32_t blockH = 2 * th + 2;
    int32_t right  = (int32_t)W - (int32_t)SKY_TRAY_MARGIN;
    int32_t blockTop = (int32_t)y0 + ((int32_t)barH - blockH) / 2;
    (void)blockW;
    if (tf && haveClock) {
        TTF_DrawText(&lb, tf, right - w1, blockTop,             line1, SKYRGB_TRAY_INK);
        TTF_DrawText(&lb, tf, right - w2, blockTop + th + 2,    line2, SKYRGB_TRAY_INK);
    }

    /* 托盘图标：分隔线 + 网络信号条 + 音量喇叭，全部用基本图元画（不依赖
       字体，缺字体时托盘也不会空一块）。位置按时钟块的实际宽度左推，时钟
       本身的位置不变，所以既有门禁/截图采样不受影响。 */
    {
        const int32_t cy   = (int32_t)y0 + (int32_t)barH / 2;
        const int32_t cw   = (haveClock && tf) ? blockW : 72;
        const int32_t sepX = right - cw - 18;
        DrawFillRect(&lb, sepX, (uint32_t)(cy - 9), 1, 18, 0xFF3A3A44u);

        /* 当前用户（名称 + uid，来自 getuid/geteuid 后的身份快照） */
        char userLabel[48];
        snprintf(userLabel, sizeof(userLabel), "%s (%u)", g_curName, g_curUid);
        const int32_t userW = (int32_t)strlen(userLabel) * 9;
        if (tf)
            TTF_DrawText(&lb, tf, sepX - userW - 12, cy - 9, userLabel,
                         SKYRGB_TRAY_INK);

        /* 网络：四根递增信号条 */
        const int32_t nx = sepX - userW - 30;
        for (int b = 0; b < 4; b++) {
            const int32_t bh = 4 + b * 3;
            DrawFillRect(&lb, nx + b * 5, (uint32_t)(cy + 7 - bh), 3, (uint32_t)bh,
                         SKYRGB_TRAY_INK);
        }

        /* 音量：喇叭机身 + 喇叭口 + 一道声波 */
        const int32_t vx = nx - 26;
        DrawFillRect(&lb, vx,     (uint32_t)(cy - 3), 4,  6, SKYRGB_TRAY_INK);
        DrawFillRect(&lb, vx + 4, (uint32_t)(cy - 6), 3, 12, SKYRGB_TRAY_INK);
        DrawLine(&lb, vx + 10, cy - 4, vx + 12, cy,     SKYRGB_TRAY_INK);
        DrawLine(&lb, vx + 12, cy,     vx + 10, cy + 4, SKYRGB_TRAY_INK);
    }
    /* 垂直拖到底栏吸附目标（顶/底）时的边缘预览线。 */
    if (g_shellDragActive && g_shellDragHost == 0) {
        if (g_shellDragSnap == SKY_SNAP_TOP)
            DrawFillRect(&lb, 0, 0, W, 4u, SKYRGB_ACCENT);
        else if (g_shellDragSnap == SKY_SNAP_BOTTOM)
            DrawFillRect(&lb, 0, H - 4u, W, 4u, SKYRGB_ACCENT);
    }
}

/* ==========================================================================
   macOS 形态的外壳：顶部菜单栏（Skyline / File / Edit / View / Window /
   Help + 右侧时钟）+ 底部悬浮程序坞（Dock，图标色块 + 运行指示点）。
   全部由 sky_policy 驱动；Windows 形态走 wm_draw_windows_taskbar（原实现）。
   ========================================================================== */
#define DOCK_ICON        42
#define DOCK_GAP         10
#define DOCK_PAD         12
#define DOCK_PILL_H      56
#define DOCK_MAX_ITEMS   12

struct DockItem { int id; int state; const char* title; };

static int dock_collect(DockItem* out, int cap, int appState) {
    if (!out || cap <= 0) return 0;
    DockItem tmp[DOCK_MAX_ITEMS];
    int ns = 0;
    if (appState != 2 && ns < DOCK_MAX_ITEMS) {
        tmp[ns].id = 0;
        tmp[ns].state = (appState == 1) ? 1 : 0;
        tmp[ns].title = "Skyline Console";
        ns++;
    }
    const int cc = wm_client_count();
    for (int i = 0; i < cc && ns < DOCK_MAX_ITEMS; i++) {
        WmClient* c = wm_client_by_order(i);
        if (!c) continue;
        tmp[ns].id = i + 1;
        tmp[ns].state = c->minimized ? 1 : 0;
        tmp[ns].title = c->title ? c->title : "";
        ns++;
    }
    if (ns <= 0) return 0;
    char keys[DOCK_MAX_ITEMS][SKY_POLICY_KEY_MAX];
    const char* keyptrs[DOCK_MAX_ITEMS];
    int ord[DOCK_MAX_ITEMS];
    for (int i = 0; i < ns; i++) {
        SkyPolicyOrderKey(tmp[i].title, keys[i], sizeof(keys[i]));
        keyptrs[i] = keys[i];
    }
    int no = SkyPolicyOrderMap(keyptrs, ns, ord);
    if (no < 1 || no > ns) { no = ns; for (int i = 0; i < ns; i++) ord[i] = i; }
    if (no > cap) no = cap;
    for (int i = 0; i < no; i++) out[i] = tmp[ord[i]];
    return no;
}

static inline void dock_geom(uint32_t W, uint32_t H, int n,
                             int32_t* px, int32_t* py, int32_t* pw) {
    int icons = n > 0 ? n : 1;
    *pw = DOCK_PAD * 2 + icons * DOCK_ICON + (icons > 1 ? (icons - 1) * DOCK_GAP : 0);
    if (*pw > (int32_t)W - 24) *pw = (int32_t)W - 24;
    *px = ((int32_t)W - *pw) / 2;
    if (*px < 8) *px = 8;
    int32_t band = g_sky_policy.dock_h;
    if (band < DOCK_PILL_H + 8) band = DOCK_PILL_H + 8;
    *py = (int32_t)H - band + (band - DOCK_PILL_H) / 2;
    if (*py < g_sky_policy.bar_h + 4) *py = g_sky_policy.bar_h + 4;
}

/* 命中程序坞条目：返回 id（0=控制台，>0=客户端序号），未命中返回 -1。 */
static int dock_item_at(int32_t mx, int32_t my, uint32_t W, uint32_t H,
                        int appState) {
    if (g_sky_policy.shell != SKY_SHELL_MACOS) return -1;
    DockItem items[DOCK_MAX_ITEMS];
    const int n = dock_collect(items, DOCK_MAX_ITEMS, appState);
    if (n <= 0) return -1;
    int32_t px = 0, py = 0, pw = 0;
    dock_geom(W, H, n, &px, &py, &pw);
    if (my < py || my >= py + DOCK_PILL_H) return -1;
    for (int i = 0; i < n; i++) {
        const int32_t ix = px + DOCK_PAD + i * (DOCK_ICON + DOCK_GAP);
        if (mx >= ix && mx < ix + DOCK_ICON && mx < px + pw) return items[i].id;
    }
    return -1;
}

static int dock_drag_entries(SkyDragEntry* out, int cap, uint32_t W, uint32_t H,
                             int appState) {
    DockItem items[DOCK_MAX_ITEMS];
    int n = dock_collect(items, DOCK_MAX_ITEMS, appState);
    if (n <= 0) return 0;
    int32_t px = 0, py = 0, pw = 0;
    dock_geom(W, H, n, &px, &py, &pw);
    (void)py; (void)pw;
    int m = 0;
    for (int i = 0; i < n && m < cap; i++) {
        out[m].x = px + DOCK_PAD + i * (DOCK_ICON + DOCK_GAP);
        out[m].w = DOCK_ICON;
        out[m].id = items[i].id;
        out[m].title = items[i].title;
        m++;
    }
    return m;
}

static void wm_draw_macos_shell(uint32_t* wall, const uint32_t* cleanTop,
                                const uint32_t* cleanBottom,
                                uint32_t W, uint32_t H, int appState,
                                const WmDateTime* dt, bool haveClock) {
    if (!wall || !cleanTop || !cleanBottom) return;
    FrameBuffer lb;
    lb.BaseAddress       = wall;
    lb.BufferSize        = (uint64_t)W * H * sizeof(uint32_t);
    lb.Width = lb.PixelsPerScanLine = W;
    lb.Height            = H;

    const int32_t topH = g_sky_policy.bar_h;
    /* 1) 顶部菜单栏：先还原干净壁纸条带，再按策略做亚克力压暗 */
    memcpy(wall, cleanTop, (size_t)W * (size_t)topH * sizeof(uint32_t));
    for (uint32_t i = 0; i < W * (uint32_t)topH; i++)
        wall[i] = wm_shell_acrylic_pixel(wall[i]);
    DrawFillRect(&lb, 0, (uint32_t)(topH - 1), W, 1u, 0xFF3C3C48u);

    TTF_Font* f = console_font();
    wm_draw_start_button(&lb, H, (uint32_t)topH);

    /* 菜单标题：File / Edit / View / Window / Help（点击不绑定动作，纯策略外观） */
    {
        static const char* kMenus[] = { "File", "Edit", "View", "Window", "Help" };
        int32_t mx = 108;
        for (int i = 0; i < 5; i++) {
            int32_t len = (int32_t)strlen(kMenus[i]);
            if (f) TTF_DrawText(&lb, f, mx, (topH - 22) / 2, kMenus[i], 0xFFE9E9F0u);
            mx += len * 9 + 18;
            if (mx > (int32_t)W - 260) break;
        }
    }

    /* 右上角时钟：Sat Dec 19  13:05 */
    if (haveClock && dt && f) {
        static const char* kWeek[] = { "Sun","Mon","Tue","Wed","Thu","Fri","Sat" };
        static const char* kMon[]  = { "Jan","Feb","Mar","Apr","May","Jun",
                                       "Jul","Aug","Sep","Oct","Nov","Dec" };
        const char* wk = kWeek[dt->wday >= 0 && dt->wday < 7 ? dt->wday : 0];
        const char* mo = kMon[dt->month >= 1 && dt->month <= 12 ? dt->month - 1 : 0];
        char buf[40];
        int n = snprintf(buf, sizeof(buf), "%s %s %d  %02d:%02d",
                         wk, mo, dt->day, dt->hh, dt->mm);
        if (n > 0) {
            int32_t tw = n * 9;
            TTF_DrawText(&lb, f, (int32_t)W - 14 - tw, (topH - 22) / 2,
                         buf, 0xFFE9E9F0u);
        }
    }

    /* 2) 底部程序坞带：还原干净壁纸（不整带压暗，只有胶囊本身有底色） */
    const int32_t dockBand = g_sky_policy.dock_h;
    if (dockBand <= 0) return;
    memcpy(wall + (uint64_t)((int32_t)H - dockBand) * W, cleanBottom,
           (size_t)W * (size_t)dockBand * sizeof(uint32_t));

    DockItem items[DOCK_MAX_ITEMS];
    const int n = dock_collect(items, DOCK_MAX_ITEMS, appState);
    if (n <= 0) return;

    int32_t px = 0, py = 0, pw = 0;
    dock_geom(W, H, n, &px, &py, &pw);
    BasicDraw d(&lb);
    d.DrawRoundedRect((uint64_t)px, (uint64_t)py, (uint64_t)pw,
                      (uint64_t)DOCK_PILL_H, 16,
                      0xF0000000u | (g_sky_policy.dock_rgb & 0x00FFFFFFu), true);
    d.DrawRoundedRect((uint64_t)px, (uint64_t)py, (uint64_t)pw,
                      (uint64_t)DOCK_PILL_H, 16, 0xFF4C4C5Au, false);
    DrawFillRect(&lb, (uint32_t)(px + 18), (uint32_t)(py + 1),
                 (uint32_t)(pw - 36), 1u, 0xFF3C3C4Au);

    const int32_t iy = py + (DOCK_PILL_H - DOCK_ICON) / 2 - 2;
    for (int i = 0; i < n; i++) {
        const int32_t ix = px + DOCK_PAD + i * (DOCK_ICON + DOCK_GAP);
        uint32_t col = tb_app_color(items[i].id);
        if (items[i].state == 1) {
            /* 最小化：图标略暗，运行点变空心感（用暗灰点） */
            col = 0xFF000000u |
                  ((((col >> 16) & 0xFF) * 2 / 3) << 16) |
                  ((((col >> 8) & 0xFF) * 2 / 3) << 8) |
                  ((col & 0xFF) * 2 / 3);
        }
        d.DrawRoundedRect((uint64_t)ix, (uint64_t)iy, DOCK_ICON, DOCK_ICON,
                          10, col, true);
        /* 图标位显示程序名第一个英文单词（首字母大写，按 42px 图标宽度截断）；
           不再用首字母 / 通用占位。 */
        {
            char word[32], capword[32], fit[32];
            skyapplabel::first_word(items[i].title, word, sizeof(word));
            skyapplabel::capitalize(word, capword, sizeof(capword));
            skyapplabel::truncate_pixels(capword, 38, 6, fit, sizeof(fit));
            appicon_log(items[i].title, fit);
            if (f) {
                int32_t tw = skyapplabel::estimated_width(fit, 6);
                int32_t tx = ix + (DOCK_ICON - tw) / 2;
                if (tx < ix + 2) tx = ix + 2;
                TTF_DrawText(&lb, f, tx, iy + 10, fit, 0xFFFFFFFFu);
            }
        }
        /* 运行指示点：可见 = 强调色实心；最小化 = 暗灰 */
        if (items[i].state == 0) {
            d.DrawRoundedRect((uint64_t)(ix + DOCK_ICON / 2 - 2),
                              (uint64_t)(iy + DOCK_ICON + 5), 4, 4, 2,
                              0xFF000000u | (g_sky_policy.accent_rgb & 0xFFFFFFu),
                              true);
        } else {
            d.DrawRoundedRect((uint64_t)(ix + DOCK_ICON / 2 - 2),
                              (uint64_t)(iy + DOCK_ICON + 5), 4, 4, 2,
                              0xFF6A6A78u, true);
        }
    }
    /* 拖拽重排时的插入位置指示线。 */
    if (g_shellDragActive && g_shellDragHost == 1 && n > 0) {
        int slot = g_shellDragTo;
        if (slot < 0) slot = 0;
        if (slot > n) slot = n;
        int32_t tx = (slot < n)
            ? px + DOCK_PAD + slot * (DOCK_ICON + DOCK_GAP) - DOCK_GAP / 2
            : px + DOCK_PAD + (n - 1) * (DOCK_ICON + DOCK_GAP)
                 + DOCK_ICON + DOCK_GAP / 2;
        DrawFillRect(&lb, (uint32_t)(tx - 1), (uint32_t)(iy), 3u,
                     (uint32_t)DOCK_ICON, 0xFF000000u |
                     (g_sky_policy.accent_rgb & 0xFFFFFFu));
    }
}

/* 外壳绘制入口：按当前策略派发到 Windows 任务栏或 macOS 菜单栏+程序坞。 */
static void wm_draw_shell(uint32_t* wall, const uint32_t* cleanTop,
                          const uint32_t* cleanBottom,
                          uint32_t W, uint32_t H, int appState,
                          const WmDateTime* dt, bool haveClock) {
    if (g_sky_policy.shell == SKY_SHELL_MACOS)
        wm_draw_macos_shell(wall, cleanTop, cleanBottom, W, H, appState,
                            dt, haveClock);
    else
        wm_draw_windows_taskbar(wall, cleanBottom, W, H, appState, dt,
                                haveClock);
}

/* Convert the UTC epoch seconds from SYSCALL_TIME into local civil date/time,
   applying the fixed timezone offset. Day conversion is the Howard Hinnant
   civil-from-days algorithm (era/400-year cycle, no per-year loop). */
static bool wm_read_datetime(WmDateTime* dt) {
    int64_t s = (int64_t)syscall(SYSCALL_TIME, 0, 0, 0, 0, 0, 0);
    if (s < 0) return false;
    int64_t ls = s + (int64_t)SKY_LOCAL_TZ_MIN * 60;
    int64_t days = ls / 86400;
    int64_t rem  = ls % 86400;
    if (rem < 0) { rem += 86400; days -= 1; }
    dt->hh = (int)(rem / 3600);
    dt->mm = (int)((rem / 60) % 60);

    int64_t d   = days + 719468;
    int64_t era = (d >= 0 ? d : d - 146096) / 146097;
    int64_t doe = d - era * 146097;
    int64_t y   = (doe - doe / 1460 + doe / 36524 - doe / 146097) / 365;
    int64_t doy = doe - (365 * y + y / 4 - y / 100);
    int64_t mp  = (5 * doy + 2) / 153;
    dt->day   = (int)(doy - (153 * mp + 2) / 5 + 1);
    dt->month = (int)(mp < 10 ? mp + 3 : mp - 9);
    dt->year  = (int)(y + era * 400 + (dt->month <= 2 ? 1 : 0));
    /* weekday: 1970-01-01 was a Thursday (4 with Sunday = 0) */
    int64_t wd = (days + 4) % 7;
    if (wd < 0) wd += 7;
    dt->wday  = (int)wd;
    return true;
}

/* Switch the console window to its rounded NORMAL presentation. When the body
   is still the fixed SKYWIN_W x H it uses the zero-copy shared client surface;
   once it has been resized it uses the WM-owned fixed-pitch rzSurf. Called only
   between synchronous Compose() frames (workers parked on the barrier). */
static void wm_apply_normal(Window* w, const SkyWinPlacement* pl,
                           uint32_t nx, uint32_t ny, uint32_t nw, uint32_t nh,
                           const uint32_t* rzSurf, int32_t rzPitch) {
    w->PosX = nx;  w->PosY = ny;
    if (rzSurf && (nw != SKYWIN_W || nh != SKYWIN_H)) {
        w->SizeX = (uint32_t)rzPitch;
        w->SizeY = nh + 2u * SKYWIN_SHADOW;
        w->FbAddr = (uint64_t)rzSurf;
        w->HasAlpha = 1;
    } else {
        w->SizeX = SKYWIN_SURF_W;
        w->SizeY = SKYWIN_SURF_H;
        w->FbAddr = pl->desk_surf;
        w->HasAlpha = 1;
    }
}

/* Switch the console window to the opaque, full-work-area MAXIMIZED surface. */
static void wm_apply_max(Window* w, const uint32_t* maxSurf,
                        uint32_t mw, uint32_t mh, int32_t top) {
    w->PosX = 0;  w->PosY = top;
    w->SizeX = mw;  w->SizeY = mh;
    w->FbAddr = (uint64_t)maxSurf;
    w->HasAlpha = 0;
}

/* Mirror the client's fixed terminal bitmap 1:1 into a WM-owned presentation
   surface. No scaling, so glyphs stay crisp: the visible content is clipped to
   CONTENT_W x CONTENT_H (a smaller window crops it, a larger one leaves the
   rest as the already-painted black paper). */
static void wm_mirror_content(uint32_t* dst, int32_t dstPitch,
                              int32_t dx, int32_t dy,
                              int32_t bodyW, int32_t bodyH,
                              const uint32_t* normSurf) {
    /* 内容区左右各内缩 SKYWIN_CONTENT_INSET: 两侧 1px 留给 chrome 的发丝边框,
       否则镜像会把边框盖掉 (dst 侧同样内缩)。 */
    int32_t cw = bodyW - 2 * (int32_t)SKYWIN_CONTENT_INSET;
    if (cw > (int32_t)SKYWIN_CONTENT_W) cw = (int32_t)SKYWIN_CONTENT_W;
    int32_t ch = bodyH - (int32_t)SKYWIN_TITLE_H - SkyWinRadius();
    if (ch > SkyWinContentH()) ch = SkyWinContentH();
    if (cw <= 0 || ch <= 0) return;
    for (int32_t r = 0; r < ch; r++) {
        const uint32_t* sp = normSurf
            + (uint64_t)((int32_t)SKYWIN_CONTENT_Y + r) * SKYWIN_SURF_W
            + SKYWIN_CONTENT_X;
        uint32_t* dp = dst + (uint64_t)(dy + r) * (uint32_t)dstPitch
                     + dx + (int32_t)SKYWIN_CONTENT_INSET;
        memcpy(dp, sp, (size_t)cw * sizeof(uint32_t));
    }
}

/* (Re)paint the fixed-pitch resize surface for a body of nw x nh: clear the
   valid rows so a shrink leaves no stale edge, rasterize the rounded chrome at
   the new size, then mirror the latest client text. */
static void wm_rebuild_resize(uint32_t* rzSurf, int32_t rzPitch,
                              int32_t nw, int32_t nh, const uint32_t* normSurf) {
    const int32_t M  = (int32_t)SKYWIN_SHADOW;
    const int32_t rows = nh + 2 * M;
    memset(rzSurf, 0, (size_t)rzPitch * (uint32_t)rows * sizeof(uint32_t));
    FrameBuffer rb;
    rb.BaseAddress       = rzSurf;
    rb.BufferSize        = (uint64_t)rzPitch * rows * sizeof(uint32_t);
    rb.Width = rb.PixelsPerScanLine = rzPitch;
    rb.Height            = rows;
    SkyPaintChromeSized(&rb, rzPitch, rows, nw, nh, 0, "Skyline Console",
                        SkyRGBPaper());
    wm_mirror_content(rzSurf, rzPitch, M, M + (int32_t)SKYWIN_TITLE_H,
                      nw, nh, normSurf);
}

/* Cheap LIVE preview painted on every drag step: flat rectangles, square
   corners, caption glyphs and the 1:1 client mirror, but NO per-pixel SDF and
   NO soft shadow. The full rounded/shadowed chrome is rasterized exactly once
   when the drag ends (wm_rebuild_resize). Keeping the drag frame O(area) with
   only linear fills prevents the heavy SDF raster (which on a slow/emulated
   core starves the PS/2 IRQ and drops movement packets, so the drag would
   lag its own cursor) and matches how mainstream WMs show a lightweight
   outline while resizing. */
static void wm_paint_chrome_live(uint32_t* rzSurf, int32_t rzPitch,
                                 int32_t nw, int32_t nh,
                                 const uint32_t* normSurf) {
    const int32_t M  = (int32_t)SKYWIN_SHADOW;
    const int32_t TH = (int32_t)SKYWIN_TITLE_H;
    const int32_t rows = nh + 2 * M;
    memset(rzSurf, 0, (size_t)rzPitch * (uint32_t)rows * sizeof(uint32_t));
    FrameBuffer lb;
    lb.BaseAddress       = rzSurf;
    lb.BufferSize        = (uint64_t)rzPitch * rows * sizeof(uint32_t);
    lb.Width = lb.PixelsPerScanLine = rzPitch;
    lb.Height            = rows;
    DrawFillRect(&lb, M, M, nw, TH, SkyRGBTitle());                /* title bar */
    DrawFillRect(&lb, M, M + TH, nw, nh - TH, SkyRGBPaper());      /* paper     */
    DrawFillRect(&lb, M, M + TH - 1, nw, 1, SkyRGBSeparator());    /* separator */
    DrawRect(&lb, M, M, nw, nh, SkyRGBBorder());                   /* hair frame*/
    SkyPaintCaptionIcons(&lb, M, M, nw, TH, 0);                    /* glyphs    */
    wm_mirror_content(rzSurf, rzPitch, M, M + TH, nw, nh, normSurf);
}


/* ==========================================================================
   光标线程 (鼠标即图层: 由它独立服务)
   为什么单独开线程: 主循环一次"重活"(整屏合成 10~19ms + 窗口交互/轮询 ~17ms)
   期间完全无法采样鼠标, 指针就会一顿一顿。光标本身只需要重绘它覆盖的那 16 行
   (Compositor::CursorMoveTo), 亚毫秒级 —— 交给独立线程后, 鼠标响应不再取决于
   主线程何时有空。
   并发安全: 所有会写扫描出缓冲或遍历图层/窗口链表的入口都在 Compositor 里
   加了扫描出锁 (CompScanGuard), 光标线程与主线程互斥。
   ========================================================================== */
static volatile ps2_mouse_state_t* g_mouse_page;
/* 主线程发布的"最新光标坐标"（x 高 32 位、y 低 32 位，单条 64 位原子存）。
   光标线程**不直接读内核共享页**：实测同进程内、同一个 VA，主线程能读到
   鼠标更新而 worker 线程长期读到全 0（跨核 TLB/PCID 的陈旧翻译，见
   https://aterminus.github.io/docs/skylinesystem/gui）。改由主线程把采样值写到普通 .bss 全局，两个线程共享
   这份内存是稳定的。 */
static volatile int64_t g_mouse_pos;
/* 光标线程的节拍基准: 由 main() 在 probe_tsc_per_ms() 之后发布, 光标线程
   只读。默认 3 GHz 是"主线程还没跑到"时的兜底, 不会用到 (线程在标定之后
   才启动)。 */
static uint64_t g_cursor_tsc_per_ms = 3000000u;

/* 光标 2ms 节拍的"迟到"统计（最终 t1 − due，含 yield 补时）。
 * 单写者 = 光标线程，读侧用原子加载。 */
static volatile uint64_t g_cursor_late_n;
static volatile uint64_t g_cursor_late_sum;
static volatile uint64_t g_cursor_late_max;
/* sleep 返回时相对 due 的迟到（区分"定时器晚醒"与"yield 重新调度"） */
static volatile uint64_t g_cursor_sleep_n;
static volatile uint64_t g_cursor_sleep_sum;
static volatile uint64_t g_cursor_sleep_max;
/* 尾延迟事件计数: >20ms / >50ms，以及前 8 次带时间戳的日志 */
static volatile uint64_t g_cursor_slow20;
static volatile uint64_t g_cursor_slow50;
static volatile uint32_t g_cursor_slow_logs;

extern "C" void CursorThreadEntry() {
    {
        static const char m[] = "[desktop] cursor thread running\n";
        syscall(SYS_DBGSOUT, (uint64_t)m, (uint64_t)(sizeof(m) - 1), 0, 0, 0, 0);
    }
    int32_t lx = -100000, ly = -100000;
    Compositor& comp = Compositor::Get();
    /* 连续抢锁失败计数。
       "非阻塞丢帧"是对的 (不能自旋占核), 但**不能无限丢**: 主线程一次整屏
       合成要 ~20ms, TryLockScan 只有几微秒的窗口, 密集移动时几乎每帧都失败,
       结果就是光标画不上去 —— 用户看到"鼠标卡死"。
       连续失败到阈值就退化为阻塞版 CursorMoveTo: 它走 LockScan (有界自旋
       + sys_yield 让出), 既不会把核占死, 也保证光标一定被画出来。 */
    uint32_t miss_run = 0;
    uint32_t dbg_samples = 0;
    for (;;) {
        {
            const int64_t packed = __atomic_load_n(&g_mouse_pos, __ATOMIC_ACQUIRE);
            uint32_t s2 = 0;
            int32_t x = (int32_t)(packed >> 32);
            int32_t y = (int32_t)(uint32_t)(packed & 0xFFFFFFFF);
            (void)s2;

            if (x < 0) x = 0;
            if (y < 0) y = 0;
            if (x > 16000) x = 16000;
            if (y > 16000) y = 16000;
            if ((x != lx || y != ly) && dbg_samples < 6u) {
                char b[160];
                int n = snprintf(b, sizeof(b),
                                 "[cursor] pid=%d moved x=%d y=%d lx=%d ly=%d\n",
                                 (int)sys_getpid(), (int)x, (int)y,
                                 (int)lx, (int)ly);
                if (n > 0) syscall(SYS_DBGSOUT, (uint64_t)b, (uint64_t)n, 0, 0, 0, 0);
                dbg_samples++;
            }
            if (x != lx || y != ly) {
                /* 非阻塞: 主线程正在整屏合成时抢不到锁就丢掉这次采样,
                   2ms 后自然重试。**不能**在这里阻塞等锁 —— 自旋会把本核
                   占死, 持锁的主线程反而上不了 CPU, 就是"DOOM 跑一半鼠标
                   卡死"的成因。lx/ly 只在真正画成后推进, 丢采样不会丢位置。 */
                if (comp.CursorMoveToTry(x, y)) {
                    lx = x; ly = y; miss_run = 0;
                } else if (++miss_run >= 4u) {
                    /* 连续 4 次 (≈8ms) 都没抢到 —— 主线程正在长合成。
                       退化为阻塞版, 保证这一次移动被真正画出来。 */
                    comp.CursorMoveTo(x, y);
                    lx = x; ly = y; miss_run = 0;
                }
            }
        }
        /* 2ms 采样 (=500Hz); 真正的上限是鼠标 200Hz 采样率。
           节拍不能只靠 SYSCALL_SLEEP_MS: 内核 Sleep 的实现是"挂进定时器轮
           再 Yield 一次", 被提前调度回来时会直接返回, 于是 2ms 睡眠变成
           几十微秒一次的空转, 白占一个核还把别的线程挤慢。
           做法: 先睡 2ms, 醒来再用 TSC 校验**绝对节拍** —— 睡够了就直接
           继续, 睡不够才用 yield 补剩余 (<2ms)。正常情况零空转。 */
        {
            const uint64_t tick = g_cursor_tsc_per_ms * 2u;
            const uint64_t t0  = rdtsc64();
            const uint64_t due = t0 + tick;
            syscall(SYSCALL_SLEEP_MS, 2, 0, 0, 0, 0, 0);
            const uint64_t t_wake = rdtsc64();
            const uint64_t sl = (t_wake > due) ? (t_wake - due) : 0;
            __atomic_add_fetch(&g_cursor_sleep_n, 1u, __ATOMIC_RELAXED);
            __atomic_add_fetch(&g_cursor_sleep_sum, sl, __ATOMIC_RELAXED);
            uint64_t smx = __atomic_load_n(&g_cursor_sleep_max, __ATOMIC_RELAXED);
            while (sl > smx) {
                if (__atomic_compare_exchange_n(&g_cursor_sleep_max, &smx, sl,
                                                false, __ATOMIC_RELAXED,
                                                __ATOMIC_RELAXED))
                    break;
            }
            while (rdtsc64() < due) sys_yield();
            const uint64_t t1 = rdtsc64();
            const uint64_t late = (t1 > due) ? (t1 - due) : 0;
            if (late > g_cursor_tsc_per_ms * 20u) {
                __atomic_add_fetch(&g_cursor_slow20, 1u, __ATOMIC_RELAXED);
                if (late > g_cursor_tsc_per_ms * 50u)
                    __atomic_add_fetch(&g_cursor_slow50, 1u, __ATOMIC_RELAXED);
                const uint32_t seen =
                    __atomic_fetch_add(&g_cursor_slow_logs, 1u, __ATOMIC_RELAXED);
                if (seen < 8u) {
                    char lb[112];
                    const int ln = snprintf(
                        lb, sizeof(lb), "[cursor] late_us=%llu t_ms=%llu\n",
                        (unsigned long long)(late * 1000ull / g_cursor_tsc_per_ms),
                        (unsigned long long)(t1 / g_cursor_tsc_per_ms));
                    if (ln > 0)
                        syscall(SYS_DBGSOUT, (uint64_t)lb, (uint64_t)ln, 0, 0, 0, 0);
                }
            }
            __atomic_add_fetch(&g_cursor_late_n, 1u, __ATOMIC_RELAXED);
            __atomic_add_fetch(&g_cursor_late_sum, late, __ATOMIC_RELAXED);
            uint64_t mx = __atomic_load_n(&g_cursor_late_max, __ATOMIC_RELAXED);
            while (late > mx) {
                if (__atomic_compare_exchange_n(&g_cursor_late_max, &mx, late,
                                                false, __ATOMIC_RELAXED,
                                                __ATOMIC_RELAXED))
                    break;
            }
        }
    }
}

/* ==========================================================================
   WM 管理的真实对话框窗口（策略无关的机制）
   --------------------------------------------------------------------------
   对话框不是画在客户端画布里的浮层，而是一个独立的顶层窗口：
     - 有自己的标题栏 / 圆角 / 软阴影 / 关闭按钮（SkyPaintDialogChrome）；
     - 居中盖在父窗口上，可拖动标题栏移动，X 或 Esc 取消，Enter 确认；
     - 模态：打开期间键盘焦点钉在 WM 自己的 reader slot，鼠标点击只落在
       对话框内，其它窗口完全收不到输入；
     - 收尾时把结果写回父客户端协议页 [24..26] 并 ++DLG_RSEQ。
   Notepad 的 Open / Close 对话框都走这里；任何窗口化应用以后都可以复用
   SKYWIN_CMD_DIALOG_OPEN 这套通用机制。
   ========================================================================== */
#define DLG_SURF_W      560
#define DLG_SURF_H      480
#define DLG_BODY_W      480
#define DLG_MAX_ROWS      6
#define DLG_ROW_H        34
#define DLG_PAD          16
#define DLG_MSG_H        22
#define DLG_SEARCH_H     32
#define DLG_SEARCH_GAP   10
#define DLG_QUERY_LEN    48
#define DLG_BTN_H        34
#define DLG_BTN_GAP       8
#define DLG_BTN_W_MAX   144

struct WmDialogState {
    bool       open;
    WmClient*  owner;
    volatile uint64_t* proto;
    uint32_t   kind;
    uint32_t   item_count;
    char       title[SKYWIN_DLG_TITLE_LEN];
    char       message[SKYWIN_DLG_MSG_LEN];
    char       items[SKYWIN_DLG_MAX_ITEMS][SKYWIN_DLG_ITEM_LEN];
    char       query[DLG_QUERY_LEN];
    int32_t    filter[SKYWIN_DLG_MAX_ITEMS];  /* 过滤后第 v 行 -> 原始 items 下标 */
    int32_t    filter_count;
    int32_t    sel, scroll, hover_item;
    int32_t    rows, msg_h;
    int32_t    body_x, body_y, body_w, body_h;
    bool       pressed_item, press_close, dragging, scrolling, hover_close;
    int32_t    press_item;
    int32_t    grab_x, grab_y, scroll_grab;
    Window     win;
    CompLayer* layer;
    uint32_t*  surf;
};

static WmDialogState g_dlg;
static KbdShared* g_wmKbd = nullptr;
static int        g_wmKbdSlot = -1;
static void dlg_paint(void);

static bool dlg_is_choice(void) {
    return g_dlg.kind == SKYWIN_DLG_KIND_CHOICE;
}

static int32_t dlg_view_count(void) {
    return dlg_is_choice() ? (int32_t)g_dlg.item_count : g_dlg.filter_count;
}

static int32_t dlg_view_item(int32_t view_idx) {
    if (dlg_is_choice()) return view_idx;
    if (view_idx < 0 || view_idx >= g_dlg.filter_count) return -1;
    return g_dlg.filter[view_idx];
}

static char dlg_ascii_lower(char c) {
    if (c >= 'A' && c <= 'Z') return (char)(c - 'A' + 'a');
    return c;
}

static bool dlg_match_query(const char* text, const char* query) {
    if (!query || !query[0]) return true;
    if (!text) return false;
    for (const char* p = text; *p; p++) {
        const char* a = p;
        const char* b = query;
        while (*a && *b &&
               dlg_ascii_lower(*a) == dlg_ascii_lower(*b)) {
            a++;
            b++;
        }
        if (!*b) return true;
    }
    return false;
}

static int32_t dlg_search_top_rel(void) {
    return (int32_t)SKYWIN_TITLE_H + DLG_PAD + g_dlg.msg_h +
           (g_dlg.msg_h ? 6 : 0);
}

static int32_t dlg_search_top(void) {
    return g_dlg.body_y + dlg_search_top_rel();
}

static int32_t dlg_rows_top(void) {
    return dlg_search_top() + DLG_SEARCH_H + DLG_SEARCH_GAP;
}

/* 重建搜索过滤表；仅改视图，不动原始 items 与返回给客户端的下标。 */
static void dlg_rebuild_filter(void) {
    if (dlg_is_choice()) {
        g_dlg.filter_count = (int32_t)g_dlg.item_count;
        for (uint32_t i = 0; i < g_dlg.item_count; i++)
            g_dlg.filter[i] = (int32_t)i;
        return;
    }
    int32_t n = 0;
    for (uint32_t i = 0; i < g_dlg.item_count; i++) {
        if (dlg_match_query(g_dlg.items[i], g_dlg.query))
            g_dlg.filter[n++] = (int32_t)i;
    }
    g_dlg.filter_count = n;
    if (n <= 0) {
        g_dlg.sel = 0;
        g_dlg.scroll = 0;
        g_dlg.hover_item = -1;
        return;
    }
    if (g_dlg.sel >= n) g_dlg.sel = n - 1;
    if (g_dlg.sel < 0) g_dlg.sel = 0;
    if (g_dlg.hover_item >= n) g_dlg.hover_item = -1;
    if (g_dlg.scroll > n - g_dlg.rows) g_dlg.scroll = n - g_dlg.rows;
    if (g_dlg.scroll < 0) g_dlg.scroll = 0;
}

static void dlg_owner_name(char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!g_dlg.owner || !g_dlg.owner->title) return;
    size_t i = 0;
    while (g_dlg.owner->title[i] && i + 1 < cap) {
        out[i] = g_dlg.owner->title[i];
        i++;
    }
    out[i] = '\0';
}

static void dlg_log_search(void) {
    char owner_name[48];
    dlg_owner_name(owner_name, sizeof(owner_name));
    char m[192];
    int n = snprintf(m, sizeof(m),
                     "[wm] dialog: search owner=%s query=%s matches=%d/%u\n",
                     owner_name, g_dlg.query[0] ? g_dlg.query : "(empty)",
                     (int)g_dlg.filter_count, (unsigned)g_dlg.item_count);
    if (n > 0) syscall(SYS_DBGSOUT, (uint64_t)m, (uint64_t)n, 0, 0, 0, 0);
}

/* 相对 body 左上角的按钮几何；paint 时加 M（表面阴影边距），
   命中测试时加 body_x/body_y 得到屏幕坐标。 */
static void dlg_btn_rel(int32_t i, int32_t* rx, int32_t* ry,
                        int32_t* rw, int32_t* rh) {
    const int32_t n = (int32_t)g_dlg.item_count > 0
                    ? (int32_t)g_dlg.item_count : 1;
    const int32_t avail = g_dlg.body_w - 2 * DLG_PAD;
    int32_t w = (avail - DLG_BTN_GAP * (n - 1)) / n;
    if (w > DLG_BTN_W_MAX) w = DLG_BTN_W_MAX;
    if (w < 72) w = 72;
    const int32_t total = n * w + DLG_BTN_GAP * (n - 1);
    int32_t x = g_dlg.body_w - DLG_PAD - total;
    if (x < DLG_PAD) x = DLG_PAD;
    const int32_t y = (int32_t)SKYWIN_TITLE_H + DLG_PAD + g_dlg.msg_h +
                      (g_dlg.msg_h ? 6 : 0);
    if (rx) *rx = x + i * (w + DLG_BTN_GAP);
    if (ry) *ry = y;
    if (rw) *rw = w;
    if (rh) *rh = DLG_BTN_H;
}

static void dlg_btn_geom(int32_t i, int32_t* bx, int32_t* by,
                         int32_t* bw, int32_t* bh) {
    int32_t rx = 0, ry = 0, rw = 0, rh = 0;
    dlg_btn_rel(i, &rx, &ry, &rw, &rh);
    if (bx) *bx = g_dlg.body_x + rx;
    if (by) *by = g_dlg.body_y + ry;
    if (bw) *bw = rw;
    if (bh) *bh = rh;
}

/* Win11 风格列表区域的细滚动条几何：返回 false 表示当前不需要滚动条。 */
static bool dlg_scrollbar_geom(int32_t* sx, int32_t* sy, int32_t* sw,
                               int32_t* sh, int32_t* ty, int32_t* th) {
    if (dlg_is_choice() || dlg_view_count() <= g_dlg.rows)
        return false;
    const int32_t vc = dlg_view_count();
    const int32_t x = g_dlg.body_x + g_dlg.body_w - DLG_PAD - 1;
    const int32_t y = dlg_rows_top() + 4;
    const int32_t h = g_dlg.rows * DLG_ROW_H - 10;
    const int32_t maxScroll = vc - g_dlg.rows;
    int32_t thumbH = (h * g_dlg.rows) / vc;
    if (thumbH < 24) thumbH = 24;
    if (thumbH > h) thumbH = h;
    int32_t thumbY = y;
    if (maxScroll > 0) {
        int32_t off = g_dlg.scroll;
        if (off < 0) off = 0;
        if (off > maxScroll) off = maxScroll;
        thumbY = y + (h - thumbH) * off / maxScroll;
    }
    if (sx) *sx = x;
    if (sy) *sy = y;
    if (sw) *sw = 6;
    if (sh) *sh = h;
    if (ty) *ty = thumbY;
    if (th) *th = thumbH;
    return true;
}

static bool dlg_scrollbar_hit(int32_t mx, int32_t my, bool* onThumb) {
    int32_t sx = 0, sy = 0, sw = 0, sh = 0, ty = 0, th = 0;
    if (!dlg_scrollbar_geom(&sx, &sy, &sw, &sh, &ty, &th)) return false;
    if (mx < sx - 5 || mx >= sx + sw + 5) return false;
    if (my < sy || my >= sy + sh) return false;
    if (onThumb) *onThumb = (my >= ty && my < ty + th);
    return true;
}

static void dlg_scrollbar_drag_to(int32_t my) {
    int32_t sx = 0, sy = 0, sw = 0, sh = 0, ty = 0, th = 0;
    if (!dlg_scrollbar_geom(&sx, &sy, &sw, &sh, &ty, &th)) return;
    const int32_t maxScroll = dlg_view_count() - g_dlg.rows;
    if (maxScroll <= 0) return;
    const int32_t span = sh - th;
    int32_t top = my - g_dlg.scroll_grab;
    int32_t off = 0;
    if (span > 0) {
        if (top < sy) top = sy;
        if (top > sy + span) top = sy + span;
        off = (top - sy) * maxScroll / span;
    }
    if (off < 0) off = 0;
    if (off > maxScroll) off = maxScroll;
    if (off != g_dlg.scroll) {
        g_dlg.scroll = off;
        dlg_paint();
    }
}

static void dlg_visible_sel(void) {
    if (!g_dlg.open) return;
    const int32_t vc = dlg_view_count();
    if (vc <= 0) {
        g_dlg.sel = 0;
        g_dlg.scroll = 0;
        return;
    }
    if (g_dlg.sel < 0) g_dlg.sel = 0;
    if (g_dlg.sel >= vc) g_dlg.sel = vc - 1;
    if (dlg_is_choice()) {
        g_dlg.scroll = 0;
        return;
    }
    if (g_dlg.sel < g_dlg.scroll) g_dlg.scroll = g_dlg.sel;
    if (g_dlg.sel >= g_dlg.scroll + g_dlg.rows)
        g_dlg.scroll = g_dlg.sel - g_dlg.rows + 1;
    if (g_dlg.scroll < 0) g_dlg.scroll = 0;
    if (g_dlg.scroll > vc - g_dlg.rows) g_dlg.scroll = vc - g_dlg.rows;
    if (g_dlg.scroll < 0) g_dlg.scroll = 0;
}

static void dlg_layout(int32_t scrW, int32_t scrH) {
    g_dlg.msg_h = g_dlg.message[0] ? DLG_MSG_H : 0;
    g_dlg.body_w = DLG_BODY_W;
    if (dlg_is_choice()) {
        g_dlg.rows = (int32_t)g_dlg.item_count;
        if (g_dlg.rows < 1) g_dlg.rows = 1;
        g_dlg.scroll = 0;
        g_dlg.body_h = (int32_t)SKYWIN_TITLE_H + DLG_PAD + g_dlg.msg_h +
                       (g_dlg.msg_h ? 6 : 0) + DLG_BTN_H + DLG_PAD;
    } else {
        int32_t rows = (int32_t)g_dlg.item_count;
        if (rows > DLG_MAX_ROWS) rows = DLG_MAX_ROWS;
        if (rows < 1) rows = 1;
        g_dlg.rows = rows;
        g_dlg.body_h = (int32_t)SKYWIN_TITLE_H + DLG_PAD + g_dlg.msg_h +
                       (g_dlg.msg_h ? 6 : 0) + DLG_SEARCH_H + DLG_SEARCH_GAP +
                       rows * DLG_ROW_H + DLG_PAD;
    }
    int32_t cx = g_dlg.body_x, cy = g_dlg.body_y;
    if (g_dlg.owner) {
        cx = g_dlg.owner->bodyX + (int32_t)g_dlg.owner->bodyW / 2;
        cy = g_dlg.owner->bodyY + (int32_t)g_dlg.owner->bodyH / 2;
    }
    g_dlg.body_x = cx - g_dlg.body_w / 2;
    g_dlg.body_y = cy - g_dlg.body_h / 2;
    const int32_t top = SkyPolicyWorkTop();
    const int32_t bottom = scrH - SkyPolicyWorkBottom(scrH);
    if (g_dlg.body_x < 8) g_dlg.body_x = 8;
    if (g_dlg.body_x + g_dlg.body_w > scrW - 8)
        g_dlg.body_x = scrW - 8 - g_dlg.body_w;
    if (g_dlg.body_x < 0) g_dlg.body_x = 0;
    if (g_dlg.body_y < top + 6) g_dlg.body_y = top + 6;
    if (g_dlg.body_y + g_dlg.body_h > bottom - 6)
        g_dlg.body_y = bottom - 6 - g_dlg.body_h;
    if (g_dlg.body_y < top + 6) g_dlg.body_y = top + 6;
}

static void dlg_text_fit(FrameBuffer* fb, int32_t x, int32_t y,
                         int32_t maxPx, const char* s, uint32_t color) {
    TTF_Font* f = console_font();
    if (!fb || !f || !s) return;
    int32_t maxChars = maxPx / 9;
    if (maxChars < 1) maxChars = 1;
    if (maxChars > 80) maxChars = 80;
    char buf[96];
    int32_t n = 0;
    while (s[n] && n < maxChars && n < 80) { buf[n] = s[n]; n++; }
    bool ellipsis = false;
    if (s[n]) {
        if (n > maxChars - 3) n = maxChars - 3;
        if (n < 0) n = 0;
        buf[n++] = '.'; buf[n++] = '.'; buf[n++] = '.';
        ellipsis = true;
    }
    (void)ellipsis;
    buf[n] = '\0';
    TTF_DrawText(fb, f, x, y, buf, color);
}

static void dlg_text_center(FrameBuffer* fb, int32_t x, int32_t y,
                            int32_t w, const char* s, uint32_t color) {
    TTF_Font* f = console_font();
    if (!fb || !f || !s || !s[0]) return;
    char buf[64];
    size_t n = strlen(s);
    if (n >= sizeof(buf)) n = sizeof(buf) - 1;
    memcpy(buf, s, n);
    buf[n] = '\0';
    int32_t tw = 0, th = 0;
    TTF_GetTextSize(f, buf, &tw, &th);
    while (n > 0 && tw > w - 12) {
        n--;
        while (n > 0 && ((unsigned char)buf[n] & 0xC0u) == 0x80u) n--;
        buf[n] = '\0';
        TTF_GetTextSize(f, buf, &tw, &th);
    }
    int32_t px = x + (w - tw) / 2;
    TTF_DrawText(fb, f, px, y, buf, color);
}

static void dlg_paint(void) {
    if (!g_dlg.open || !g_dlg.surf) return;
    const int32_t M  = (int32_t)SKYWIN_SHADOW;
    const int32_t TH = (int32_t)SKYWIN_TITLE_H;
    FrameBuffer fb;
    fb.BaseAddress       = g_dlg.surf;
    fb.BufferSize        = (uint64_t)DLG_SURF_W * DLG_SURF_H * sizeof(uint32_t);
    fb.Width = fb.PixelsPerScanLine = DLG_SURF_W;
    fb.Height            = DLG_SURF_H;

    memset(g_dlg.surf, 0, (size_t)DLG_SURF_W * DLG_SURF_H * sizeof(uint32_t));
    SkyPaintDialogChromeState(&fb, DLG_SURF_W, DLG_SURF_H, g_dlg.body_w,
                              g_dlg.body_h, g_dlg.title,
                              g_dlg.hover_close ? 1 : 0,
                              g_dlg.press_close ? 1 : 0);

    const uint32_t cText  = SkyDlgRGB(g_sky_dialog.text_rgb);
    const uint32_t cMuted = SkyDlgRGB(g_sky_dialog.muted_rgb);
    const uint32_t cAccent = SkyDlgRGB(g_sky_dialog.accent_rgb);
    const uint32_t cHover = SkyDlgRGB(g_sky_dialog.hover_rgb);
    const uint32_t cSel   = SkyDlgRGB(g_sky_dialog.selected_rgb);
    const uint32_t cTitle = SkyDlgRGB(g_sky_dialog.title_rgb);
    const uint32_t cBorder = SkyDlgRGB(g_sky_dialog.border_rgb);

    int32_t y = M + TH + DLG_PAD;
    if (g_dlg.msg_h > 0) {
        dlg_text_fit(&fb, M + DLG_PAD, y, g_dlg.body_w - 2 * DLG_PAD,
                     g_dlg.message, cMuted);
        y += DLG_MSG_H;
    }

    if (!dlg_is_choice()) {
        /* Win11 风格目录搜索框：圆角输入框 + 放大镜 + 结果实时过滤。 */
        const int32_t sx = M + DLG_PAD;
        const int32_t sy = M + dlg_search_top_rel();
        const int32_t sw = g_dlg.body_w - 2 * DLG_PAD;
        const int32_t sh = DLG_SEARCH_H;
        BasicDraw sd(&fb);
        const uint32_t fieldFill = 0xFFF7F7F7u;
        const uint32_t fieldBorder = g_dlg.query[0] ? cAccent : cBorder;
        sd.DrawRoundedRect((uint64_t)sx, (uint64_t)sy, (uint64_t)sw,
                           (uint64_t)sh, 6, fieldFill, true);
        sd.DrawRoundedRect((uint64_t)sx, (uint64_t)sy, (uint64_t)sw,
                           (uint64_t)sh, 6, fieldBorder, false);
        /* 放大镜图标：小圆环 + 右下短柄，避免依赖图标字体。 */
        sd.DrawRoundedRect((uint64_t)(sx + 12), (uint64_t)(sy + 9),
                           10u, 10u, 5u, cMuted, false);
        sd.DrawRoundedRect((uint64_t)(sx + 20), (uint64_t)(sy + 18),
                           6u, 2u, 1u, cMuted, true);
        sd.DrawRoundedRect((uint64_t)(sx + 24), (uint64_t)(sy + 19),
                           2u, 5u, 1u, cMuted, true);
        const int32_t tx = sx + 32;
        const int32_t ty = sy + (sh - 22) / 2;
        if (g_dlg.query[0]) {
            char qbuf[DLG_QUERY_LEN + 2];
            snprintf(qbuf, sizeof(qbuf), "%s|", g_dlg.query);
            dlg_text_fit(&fb, tx, ty, sw - 32 - 34, qbuf, cText);
            TTF_Font* f = console_font();
            if (f) TTF_DrawText(&fb, f, sx + sw - 25, ty, "x", cMuted);
        } else {
            dlg_text_fit(&fb, tx, ty, sw - 32 - 12, "Search files", cMuted);
        }
    }

    if (dlg_is_choice()) {
        for (int32_t i = 0; i < (int32_t)g_dlg.item_count; i++) {
            int32_t rx = 0, ry = 0, bw = 0, bh = 0;
            dlg_btn_rel(i, &rx, &ry, &bw, &bh);
            const int32_t bx = M + rx, by = M + ry;
            const bool sel = (i == g_dlg.sel);
            const bool hov = (i == g_dlg.hover_item);
            BasicDraw d(&fb);
            if (sel) {
                d.DrawRoundedRect((uint64_t)bx, (uint64_t)by,
                                  (uint64_t)bw, (uint64_t)bh, 6, cAccent, true);
                dlg_text_center(&fb, bx, by + (bh - 22) / 2, bw,
                                g_dlg.items[i], 0xFFFFFFFFu);
            } else {
                uint32_t fill = hov ? cHover : cTitle;
                d.DrawRoundedRect((uint64_t)bx, (uint64_t)by,
                                  (uint64_t)bw, (uint64_t)bh, 6, fill, true);
                d.DrawRoundedRect((uint64_t)bx, (uint64_t)by,
                                  (uint64_t)bw, (uint64_t)bh, 6, cBorder, false);
                dlg_text_center(&fb, bx, by + (bh - 22) / 2, bw,
                                g_dlg.items[i], cText);
            }
        }
        return;
    }

    const int32_t itemX = M + DLG_PAD - 6;
    const int32_t itemW = g_dlg.body_w - 2 * DLG_PAD + 12;
    const int32_t rowsTop = M + dlg_search_top_rel() + DLG_SEARCH_H +
                            DLG_SEARCH_GAP;
    if (g_dlg.filter_count <= 0) {
        dlg_text_center(&fb, itemX, rowsTop + (DLG_ROW_H - 22) / 2, itemW,
                        "No matching files", cMuted);
    }
    for (int32_t r = 0; r < g_dlg.rows; r++) {
        const int32_t v = g_dlg.scroll + r;
        if (v >= g_dlg.filter_count) break;
        const int32_t idx = dlg_view_item(v);
        if (idx < 0) break;
        const int32_t ry = rowsTop + r * DLG_ROW_H;
        const bool sel = (v == g_dlg.sel);
        const bool hov = (v == g_dlg.hover_item) && !sel;
        BasicDraw d(&fb);
        if (sel) {
            d.DrawRoundedRect((uint64_t)itemX, (uint64_t)(ry + 1),
                              (uint64_t)itemW, (uint64_t)(DLG_ROW_H - 4),
                              5, cSel, true);
            d.DrawRoundedRect((uint64_t)(itemX + 3), (uint64_t)(ry + 7),
                              3u, (uint64_t)(DLG_ROW_H - 16), 1, cAccent, true);
        } else if (hov) {
            d.DrawRoundedRect((uint64_t)itemX, (uint64_t)(ry + 1),
                              (uint64_t)itemW, (uint64_t)(DLG_ROW_H - 4),
                              5, cHover, true);
        }
        dlg_text_fit(&fb, itemX + 16, ry + (DLG_ROW_H - 22) / 2,
                     itemW - 28, g_dlg.items[idx], cText);
    }

    int32_t sx = 0, sy = 0, sw = 0, sh = 0, ty = 0, th = 0;
    if (dlg_scrollbar_geom(&sx, &sy, &sw, &sh, &ty, &th)) {
        BasicDraw d(&fb);
        d.DrawRoundedRect((uint64_t)sx, (uint64_t)sy, (uint64_t)sw,
                          (uint64_t)sh, 2, 0xFFE8E8E8u, true);
        d.DrawRoundedRect((uint64_t)sx, (uint64_t)ty, (uint64_t)sw,
                          (uint64_t)th, 2, 0xFF9A9A9Au, true);
    }
}

static int dlg_close_hit(int32_t mx, int32_t my) {
    if (!g_dlg.open) return 0;
    /* Win11 对话框关闭按钮固定在右上角，不随桌面外壳策略（macOS/Windows）
       移动：对话框皮肤是独立的 Win11/Fluent 外观。 */
    const int32_t rx = g_dlg.body_x + g_dlg.body_w - (int32_t)SKYWIN_BTN_W;
    const int32_t rw = (int32_t)SKYWIN_BTN_W;
    return mx >= rx && mx < rx + rw &&
           my >= g_dlg.body_y &&
           my < g_dlg.body_y + (int32_t)SKYWIN_TITLE_H;
}

static bool dlg_search_clear_hit(int32_t mx, int32_t my) {
    if (!g_dlg.open || dlg_is_choice() || !g_dlg.query[0]) return false;
    const int32_t sx = g_dlg.body_x + DLG_PAD;
    const int32_t sy = dlg_search_top();
    const int32_t sw = g_dlg.body_w - 2 * DLG_PAD;
    return mx >= sx + sw - 32 && mx < sx + sw - 4 &&
           my >= sy && my < sy + DLG_SEARCH_H;
}

static int dlg_item_at(int32_t mx, int32_t my) {
    if (!g_dlg.open) return -1;
    if (dlg_is_choice()) {
        for (int32_t i = 0; i < (int32_t)g_dlg.item_count; i++) {
            int32_t bx = 0, by = 0, bw = 0, bh = 0;
            dlg_btn_geom(i, &bx, &by, &bw, &bh);
            if (mx >= bx && mx < bx + bw && my >= by && my < by + bh)
                return i;
        }
        return -1;
    }
    const int32_t x0 = g_dlg.body_x + DLG_PAD - 6;
    const int32_t x1 = g_dlg.body_x + g_dlg.body_w - DLG_PAD + 6;
    if (mx < x0 || mx >= x1) return -1;
    const int32_t rowsTop = dlg_rows_top();
    if (my < rowsTop) return -1;
    const int32_t r = (my - rowsTop) / DLG_ROW_H;
    if (r < 0 || r >= g_dlg.rows) return -1;
    const int32_t v = g_dlg.scroll + r;
    if (v < 0 || v >= g_dlg.filter_count) return -1;
    return v;
}

static int dlg_result_for_view(int view_idx) {
    if (dlg_is_choice()) return view_idx;
    if (view_idx < 0 || view_idx >= g_dlg.filter_count) return -1;
    return g_dlg.filter[view_idx];
}

/* 关闭对话框并把结果写回请求方；reason 仅用于串口审计。 */
static void dlg_close(Compositor& comp, int result, const char* reason) {
    if (!g_dlg.open) return;
    char owner_name[48];
    owner_name[0] = '\0';
    if (g_dlg.owner && g_dlg.owner->title) {
        size_t i = 0;
        while (g_dlg.owner->title[i] && i + 1 < sizeof(owner_name)) {
            owner_name[i] = g_dlg.owner->title[i];
            i++;
        }
        owner_name[i] = '\0';
    }
    if (g_dlg.layer) {
        comp.UnregisterWindow(&g_dlg.win);
        g_dlg.layer = nullptr;
    }
    if (g_dlg.proto) {
        g_dlg.proto[SKYWIN_PROTO_DLG_RESULT] = (uint64_t)(int64_t)result;
        g_dlg.proto[SKYWIN_PROTO_DLG_STATE]  = 0u;
        __atomic_add_fetch(&g_dlg.proto[SKYWIN_PROTO_DLG_RSEQ], 1u,
                           __ATOMIC_RELEASE);
    }
    /* 模态期间堆积的按键全部丢弃：把其它 reader 的消费游标推到 head，
       否则父客户端会补读 Up/Down/Enter/Esc（例如把 Esc 当成退出键）。 */
    if (g_wmKbd) {
        const uint64_t kh = __atomic_load_n(&g_wmKbd->head, __ATOMIC_ACQUIRE);
        for (int s = 0; s < (int)KBD_MAX_READERS; s++) {
            if (s == g_wmKbdSlot) continue;
            if (__atomic_load_n(&g_wmKbd->consumer[s], __ATOMIC_ACQUIRE) != 0)
                kbd_reader_setpos(g_wmKbd, s, kh);
        }
    }
    char m[192];
    int n = snprintf(m, sizeof(m),
                     "[wm] dialog: close owner=%s result=%d reason=%s\n",
                     owner_name, result, reason ? reason : "done");
    if (n > 0) syscall(SYS_DBGSOUT, (uint64_t)m, (uint64_t)n, 0, 0, 0, 0);
    g_dlg.open = false;
    g_dlg.owner = nullptr;
    g_dlg.proto = nullptr;
    g_dlg.pressed_item = false;
    g_dlg.press_close = false;
    g_dlg.dragging = false;
    g_dlg.scrolling = false;
    g_dlg.hover_close = false;
    g_dlg.hover_item = -1;
    comp.ForceFullCompose();
}

static bool dlg_open(Compositor& comp, WmClient* owner,
                     const SkyWinDialogRequest* req,
                     int32_t scrW, int32_t scrH) {
    if (!owner || !req || !owner->place.proto) return false;
    if (g_dlg.open) dlg_close(comp, -1, "replaced");
    memset(&g_dlg, 0, sizeof(g_dlg));
    g_dlg.owner = owner;
    g_dlg.proto = (volatile uint64_t*)(uintptr_t)owner->place.proto;
    g_dlg.kind = req->kind;
    uint32_t cnt = req->item_count;
    if (cnt < 1) cnt = 1;
    if (cnt > SKYWIN_DLG_MAX_ITEMS) cnt = SKYWIN_DLG_MAX_ITEMS;
    g_dlg.item_count = cnt;
    memcpy(g_dlg.title, req->title, sizeof(g_dlg.title));
    g_dlg.title[sizeof(g_dlg.title) - 1] = '\0';
    memcpy(g_dlg.message, req->message, sizeof(g_dlg.message));
    g_dlg.message[sizeof(g_dlg.message) - 1] = '\0';
    for (uint32_t i = 0; i < cnt; i++) {
        memcpy(g_dlg.items[i], req->items[i], SKYWIN_DLG_ITEM_LEN);
        g_dlg.items[i][SKYWIN_DLG_ITEM_LEN - 1] = '\0';
    }
    g_dlg.query[0] = '\0';
    g_dlg.sel = req->selected;
    g_dlg.hover_item = -1;
    g_dlg.hover_close = false;
    g_dlg.scrolling = false;
    g_dlg.body_x = 0; g_dlg.body_y = 0;
    dlg_layout(scrW, scrH);
    dlg_rebuild_filter();
    dlg_visible_sel();

    if (!g_dlg.surf) {
        g_dlg.surf = (uint32_t*)malloc((size_t)DLG_SURF_W * DLG_SURF_H *
                                       sizeof(uint32_t));
        if (!g_dlg.surf) return false;
    }
    /* dlg_paint() 以 g_dlg.open 作为绘制前提：先置位再把首帧画进表面，
       否则首次打开时表面仍是未初始化内存，窗口注册后看起来是空白。 */
    g_dlg.open = true;
    dlg_paint();

    g_dlg.win.PosX = (uint32_t)(g_dlg.body_x - (int32_t)SKYWIN_SHADOW);
    g_dlg.win.PosY = (uint32_t)(g_dlg.body_y - (int32_t)SKYWIN_SHADOW);
    g_dlg.win.SizeX = DLG_SURF_W;
    g_dlg.win.SizeY = DLG_SURF_H;
    g_dlg.win.FrameStartX = 0;
    g_dlg.win.FrameStartY = 0;
    g_dlg.win.FrameEndX = DLG_SURF_W;
    g_dlg.win.FrameEndY = DLG_SURF_H;
    g_dlg.win.FbAddr = (uint64_t)(uintptr_t)g_dlg.surf;
    g_dlg.win.HasAlpha = 1;
    g_dlg.layer = comp.RegisterWindowAuto(&g_dlg.win);
    if (!g_dlg.layer) {
        g_dlg.open = false;
        g_dlg.owner = nullptr;
        g_dlg.proto = nullptr;
        return false;
    }
    if (g_dlg.proto) g_dlg.proto[SKYWIN_PROTO_DLG_STATE] = 1u;
    comp.ForceFullCompose();

    char m[192];
    int n = snprintf(m, sizeof(m),
                     "[wm] dialog: open owner=%s kind=%s items=%u title=%s\n",
                     owner->title ? owner->title : "?",
                     g_dlg.kind == SKYWIN_DLG_KIND_CHOICE ? "choice" : "list",
                     (unsigned)g_dlg.item_count, g_dlg.title);
    if (n > 0) syscall(SYS_DBGSOUT, (uint64_t)m, (uint64_t)n, 0, 0, 0, 0);
    return true;
}

static void dlg_move_to(Compositor& comp, int32_t nx, int32_t ny,
                        int32_t scrW, int32_t scrH) {
    const int32_t top = SkyPolicyWorkTop();
    const int32_t bottom = scrH - SkyPolicyWorkBottom(scrH);
    if (nx < 4) nx = 4;
    if (nx + g_dlg.body_w > scrW - 4) nx = scrW - 4 - g_dlg.body_w;
    if (nx < 4) nx = 4;
    if (ny < top + 2) ny = top + 2;
    if (ny + g_dlg.body_h > bottom - 2) ny = bottom - 2 - g_dlg.body_h;
    if (ny < top + 2) ny = top + 2;
    g_dlg.body_x = nx;
    g_dlg.body_y = ny;
    comp.MoveWindow(&g_dlg.win, (int32_t)(nx - (int32_t)SKYWIN_SHADOW),
                    (int32_t)(ny - (int32_t)SKYWIN_SHADOW));
}

static void dlg_apply_query(Compositor& comp) {
    g_dlg.sel = 0;
    g_dlg.scroll = 0;
    g_dlg.hover_item = -1;
    dlg_rebuild_filter();
    dlg_log_search();
    dlg_paint();
    comp.ForceFullCompose();
}

/* 对话框内的键盘处理（模态：调用方只在 g_dlg.open 时调用）。 */
static void dlg_handle_key(Compositor& comp, uint64_t key, uint8_t mods) {
    if (!g_dlg.open) return;
    const uint8_t ctrlAlt = mods & (KBD_MOD_LCTRL | KBD_MOD_RCTRL |
                                    KBD_MOD_LALT | KBD_MOD_RALT);
    if (dlg_is_choice()) {
        switch (key) {
        case KBD_KEY_UP:
        case KBD_KEY_LEFT:
            g_dlg.sel--; dlg_visible_sel(); dlg_paint();
            comp.ForceFullCompose();
            break;
        case KBD_KEY_DOWN:
        case KBD_KEY_RIGHT:
            g_dlg.sel++; dlg_visible_sel(); dlg_paint();
            comp.ForceFullCompose();
            break;
        case KBD_KEY_HOME:
            g_dlg.sel = 0; dlg_visible_sel(); dlg_paint();
            comp.ForceFullCompose();
            break;
        case KBD_KEY_END:
            g_dlg.sel = (int32_t)g_dlg.item_count - 1;
            dlg_visible_sel(); dlg_paint(); comp.ForceFullCompose();
            break;
        case '\n':
        case '\r':
            if (g_dlg.item_count > 0)
                dlg_close(comp, g_dlg.sel, "enter");
            break;
        case 0x1B:
            dlg_close(comp, -1, "esc");
            break;
        default:
            break;
        }
        return;
    }

    const int32_t vc = dlg_view_count();
    switch (key) {
    case KBD_KEY_UP:
        g_dlg.sel--; dlg_visible_sel(); dlg_paint(); comp.ForceFullCompose();
        break;
    case KBD_KEY_DOWN:
        g_dlg.sel++; dlg_visible_sel(); dlg_paint(); comp.ForceFullCompose();
        break;
    case KBD_KEY_PGUP:
        g_dlg.sel -= g_dlg.rows; dlg_visible_sel(); dlg_paint();
        comp.ForceFullCompose();
        break;
    case KBD_KEY_PGDN:
        g_dlg.sel += g_dlg.rows; dlg_visible_sel(); dlg_paint();
        comp.ForceFullCompose();
        break;
    case KBD_KEY_HOME:
        g_dlg.sel = 0; dlg_visible_sel(); dlg_paint(); comp.ForceFullCompose();
        break;
    case KBD_KEY_END:
        g_dlg.sel = vc - 1;
        dlg_visible_sel(); dlg_paint(); comp.ForceFullCompose();
        break;
    case '\n':
    case '\r':
        if (vc > 0)
            dlg_close(comp, dlg_result_for_view(g_dlg.sel), "enter");
        break;
    case 0x1B:
        if (g_dlg.query[0]) {
            g_dlg.query[0] = '\0';
            dlg_apply_query(comp);
        } else {
            dlg_close(comp, -1, "esc");
        }
        break;
    case 0x08:
    case 0x7F:
    case KBD_KEY_DEL: {
        size_t n = strlen(g_dlg.query);
        if (key == KBD_KEY_DEL) {
            n = 0;
        } else if (n > 0) {
            n--;
            while (n > 0 && ((unsigned char)g_dlg.query[n] & 0xC0u) == 0x80u)
                n--;
        }
        if (n != strlen(g_dlg.query)) {
            g_dlg.query[n] = '\0';
            dlg_apply_query(comp);
        }
        break;
    }
    default:
        if (!ctrlAlt && key >= 0x20u && key < 0x7Fu) {
            size_t n = strlen(g_dlg.query);
            if (n + 1 < sizeof(g_dlg.query)) {
                g_dlg.query[n] = (char)key;
                g_dlg.query[n + 1] = '\0';
                dlg_apply_query(comp);
            }
        }
        break;
    }
}

int main(){
    const uint64_t boot_t0 = rdtsc64();
    /* 第一件事: 打开串口自检通道。用固定字符串 (不经过 snprintf), 排除
       "格式化函数本身出问题"导致日志缺失的可能。 */
    {
        static const char probe[] = "[desktop] main reached, start probe\n";
        syscall(SYS_DBGSOUT, (uint64_t)probe, (uint64_t)(sizeof(probe) - 1),
                0, 0, 0, 0);
    }

    /* ---- 帧缓冲初始化 -------------------------------------------------
       MapFB() 走 sys_dev_mmap: 内核把 FB 映射进本进程并返回目标 VA
       (内核日志 "Framebuffer mapped to VADDR: 0x..." 即此); 几何信息走
       GetFBInfo() 的 sys_dev_ioctl。
       这两条路径曾因为系统调用返回值根本回不到用户态而返回全 0, 桌面于是
       在 "framebuffer info failed" 上自杀 —— 根因是 user.asm 收尾写的是
       %rax 而不是帧槽 (见 https://aterminus.github.io/docs/skylinesystem/debug-hang-2026-10-11 第 11 节), 已修。
       这里保留逐个字段的兜底: 万一某个字段为 0, 用 ioctl 再取一次。 */
    FrameBuffer fb = GetFBInfo();
    fb.BaseAddress = (void*)MapFB();
    if (fb.Width == 0)
        fb.Width = syscall(SYSCALL_DEV_IOCTL, DEV_TYPE_FRAMEBUFFER, 0, 4, 0, 0, 0);
    if (fb.Height == 0)
        fb.Height = syscall(SYSCALL_DEV_IOCTL, DEV_TYPE_FRAMEBUFFER, 0, 2, 0, 0, 0);
    if (fb.PixelsPerScanLine == 0)
        fb.PixelsPerScanLine = syscall(SYSCALL_DEV_IOCTL, DEV_TYPE_FRAMEBUFFER, 0, 3, 0, 0, 0);
    if (fb.BufferSize == 0)
        fb.BufferSize = syscall(SYSCALL_DEV_IOCTL, DEV_TYPE_FRAMEBUFFER, 0, 1, 0, 0, 0);
    uint64_t FbAddr = (uint64_t)fb.BaseAddress;

    /* 启动自检日志: 桌面进程一旦"自己退了", 日志必须说清是哪一步。
       (实测: PROC 7 曾以 code=1 静默退出, 内核只知道"它调了 sys_exit(1)",
       不知道是 malloc 失败还是 compositor 初始化失败 —— 靠这里点名。) */
    char boot_msg[192];
    int bn = snprintf(boot_msg, sizeof(boot_msg),
                      "[desktop] start: fb=%llx %llux%llu psl=%llu bufsz=%llu\n",
                      (unsigned long long)FbAddr,
                      (unsigned long long)fb.Width,
                      (unsigned long long)fb.Height,
                      (unsigned long long)fb.PixelsPerScanLine,
                      (unsigned long long)fb.BufferSize);
    if (bn > 0) syscall(SYS_DBGSOUT, (uint64_t)boot_msg, (uint64_t)bn, 0, 0, 0, 0);

    /* 所有 "启动失败 -> return 1" 的地方统一走这个报告器: 之前静默退出
       让"桌面为什么没了"完全无法从日志回答。 */
    auto boot_fatal = [&](const char *what, unsigned long long bytes) -> int {
        int n = snprintf(boot_msg, sizeof(boot_msg),
                         "[desktop] FATAL: %s failed (bytes=%llu, %llux%llu) -> exit\n",
                         what, bytes, (unsigned long long)fb.Width,
                         (unsigned long long)fb.Height);
        if (n > 0) syscall(SYS_DBGSOUT, (uint64_t)boot_msg, (uint64_t)n, 0, 0, 0, 0);
        return 1;
    };

    uint32_t scrW = (uint32_t)fb.Width;
    uint32_t scrH = (uint32_t)fb.Height;
    if (scrW == 0 || scrH == 0 || FbAddr == 0)
        return boot_fatal("framebuffer info", (unsigned long long)FbAddr);

    size_t wallBytes = (size_t)scrW * scrH * sizeof(uint32_t);
    uint32_t* wallBuf = (uint32_t*)malloc(wallBytes);
    if (wallBuf == nullptr) {
        /* 降级而不是退出: 壁纸/合成缓冲各约 8MB@1080p, 一次分配失败不应
           让唯一的窗口管理器整体消失。这里退到 1/4 面积再试一次。 */
        wallBuf = (uint32_t*)malloc((wallBytes = wallBytes / 4));
        if (wallBuf == nullptr)
            return boot_fatal("wallpaper malloc", (unsigned long long)wallBytes);
    }

    /* 外壳几何由当前策略决定（Windows: 底栏 44px；macOS: 顶栏 28px + 底部
       程序坞带 84px）。barH 是**底部内缩**，策略重载后会刷新。 */
    int32_t barH = SkyPolicyWorkBottom((int32_t)scrH);

    /* 桌面内嵌 Lua：把壁纸 framebuffer 交给脚本绘制（sky.wallpaper_*），
       C++ 不解析渐变/颜色配置；脚本在创建窗口之前完成绘制。 */
    SkyLuaInit(wallBuf, scrW, scrH);
    barH = SkyPolicyWorkBottom((int32_t)scrH);

    /* 外壳条带的干净壁纸副本：Windows 只有底栏一条；macOS 顶栏与底部坞带
       各一份（每条最多 160px，按策略带高使用前若干行）。 */
    const int32_t SHELL_BAND_CAP = 160;
    uint32_t* cleanTop = (uint32_t*)malloc((size_t)scrW * SHELL_BAND_CAP * sizeof(uint32_t));
    uint32_t* cleanBottom = (uint32_t*)malloc((size_t)scrW * SHELL_BAND_CAP * sizeof(uint32_t));
    auto shell_sync_clean = [&]() {
        const int32_t tb = (g_sky_policy.bar_pos == SKY_BAR_TOP) ? g_sky_policy.bar_h : 0;
        const int32_t bb = (g_sky_policy.bar_pos == SKY_BAR_BOTTOM)
                               ? g_sky_policy.bar_h : g_sky_policy.dock_h;
        if (cleanTop && tb > 0 && tb <= SHELL_BAND_CAP)
            memcpy(cleanTop, wallBuf, (size_t)scrW * (size_t)tb * sizeof(uint32_t));
        if (cleanBottom && bb > 0 && bb <= SHELL_BAND_CAP)
            memcpy(cleanBottom, wallBuf + (uint64_t)((int32_t)scrH - bb) * scrW,
                   (size_t)scrW * (size_t)bb * sizeof(uint32_t));
    };
    auto shell_redraw = [&](int st, const WmDateTime* d, bool have) {
        if (!cleanTop || !cleanBottom) return;
        wm_draw_shell(wallBuf, cleanTop, cleanBottom, scrW, scrH, st, d, have);
    };
    shell_sync_clean();

    Compositor& comp = Compositor::Get();
    if (!comp.Init((FrameBuffer*)&fb)) {
        /* 同样先降级: compositor 的后台缓冲是 malloc 出来的, 失败时
           报告具体字节数, 便于判断是"内存不够"还是"参数非法"。 */
        return boot_fatal("Compositor::Init",
                          (unsigned long long)((uint64_t)scrW * scrH * 4u));
    }

    /* 把壁纸交给合成器当背景层。原来没人调用 SetBackground, 于是每一行都
       先 memset 成黑色、再把壁纸窗口整行 memcpy 上去 —— 每帧白扔一整屏
       (1280x800x4 ≈ 4 MB) 的黑写 + 一次多余拷贝。 */
    comp.SetBackground(wallBuf);

    /* 外壳条带永远重画: 外壳绘制就地改写壁纸缓冲，增量合成必须知道这些
       行每帧都可能变 (否则时钟停在旧时间)。Windows 一条底带；macOS 顶栏 +
       底部程序坞带两条。 */
    auto apply_dyn_rows = [&]() {
        const int32_t topBand = (g_sky_policy.bar_pos == SKY_BAR_TOP)
                                    ? g_sky_policy.bar_h : 0;
        const int32_t botBand = (g_sky_policy.bar_pos == SKY_BAR_BOTTOM)
                                    ? g_sky_policy.bar_h : g_sky_policy.dock_h;
        comp.SetDynamicRows(0, topBand);
        comp.SetDynamicRows2((int32_t)scrH - botBand, (int32_t)scrH);
    };
    apply_dyn_rows();

    /* Start compositor workers BEFORE spawning any client app: the other
       cores are idle now, so the pinned workers execute their entry ack
       immediately. The workers just spin until the first frame once windows
       are registered. */
    comp.StartWorkers();

    /* 启动自检: 确认 spawn worker 之后主线程的 TCB 自指针 ([fs:0] 就是运行期
       的 %fs 值) 没有被破坏。
       背景: 动态链接调试期间, 桌面曾在 StartWorkers 之后崩在 malloc 的
       `%fs` 访问上; 真正原因是内核侧 TPOFF64 公式算错 (见
       https://aterminus.github.io/docs/skylinesystem/dynamic-linking-plan), 但这条日志在定位过程中很有用,
       留下来作为回归检查 —— 它每进程只打一行。 */
    {
        uint64_t fsv = 0;
        __asm__ volatile("movq %%fs:0, %0" : "=r"(fsv));
        char m[160];
        int k = snprintf(m, sizeof(m),
                         "[desktop] after StartWorkers: fs(tcb)=0x%llx\n",
                         (unsigned long long)fsv);
        if (k > 0) syscall(SYS_DBGSOUT, (uint64_t)m, (uint64_t)k, 0, 0, 0, 0);
    }

    bn = snprintf(boot_msg, sizeof(boot_msg),
                  "[desktop] compositor up, workspace allocated; spawning console\n");
    if (bn > 0) syscall(SYS_DBGSOUT, (uint64_t)boot_msg, (uint64_t)bn, 0, 0, 0, 0);

    WmDateTime bootDT;
    bool haveClock = wm_read_datetime(&bootDT);
    shell_redraw(0, &bootDT, haveClock);

    static Window wallpaperWin;
    wallpaperWin.PosX = wallpaperWin.PosY = 0;
    wallpaperWin.SizeX = scrW;
    wallpaperWin.SizeY = scrH;
    wallpaperWin.FrameStartX = wallpaperWin.FrameStartY = 0;
    wallpaperWin.FrameEndX = scrW;
    wallpaperWin.FrameEndY = scrH;
    wallpaperWin.FbAddr = (uint64_t)wallBuf;

    static SkyWinPlacement place;
    uint64_t consoleSurf = TLoad(&fb, &place);

    /* ---- auto layers: registration order == initial stacking order -----
       Wallpaper first (bottom), console next, then every spawned client —
       no hand-numbered z values anywhere. The console keeps a layer handle
       only for the topmost-hit z comparison in the input loop. */
    comp.RegisterWindowAuto(&wallpaperWin);
    CompLayer* consoleLayer = nullptr;

    static Window consoleWin;
    if (consoleSurf && place.desk_surf) {
        consoleWin.PosX = place.x;
        consoleWin.PosY = place.y;
        consoleWin.SizeX = place.w;
        consoleWin.SizeY = place.h;
        consoleWin.FrameStartX = SKYWIN_CONTENT_X;
        consoleWin.FrameStartY = SKYWIN_CONTENT_Y;
        consoleWin.FrameEndX   = SKYWIN_CONTENT_X + SKYWIN_CONTENT_W;
        consoleWin.FrameEndY   = SKYWIN_CONTENT_Y + SkyWinContentH();
        consoleWin.FbAddr = place.desk_surf;
        consoleWin.HasAlpha = 1;   /* rounded corners + soft drop shadow */
        consoleLayer = comp.RegisterWindowAuto(&consoleWin);
    }

    /* ---- generic windowed clients ---------------------------------------
       Notepad is down to spawn PARAMETERS now: title, body size, paper
       colour, stacking offset. Caption drag / close / click-to-front /
       dead-process cleanup are app-agnostic (wm_client.cpp); adding
       another windowed app is one more wm_client_spawn() line.
       低内存（<80MiB）下优先常驻 Console，Notepad/Settings 延迟。 */
    const uint64_t bootMemMB = wm_total_mem_mb();
    const bool lowMemMode = (bootMemMB && bootMemMB < 80);
    /* 低内存（<80MiB）下 Notepad/Settings 延迟，
       用户可随时 Ctrl+Alt+N / Ctrl+Alt+S 打开。 */
    if (!lowMemMode) {
        wm_client_spawn(comp, &fb, "/mp/notepad.elf", "Notepad",
                        560u, 420u, 0xFF0F0F12u, 90u, 70u);
    } else {
        char nm[112];
        int nn = snprintf(nm, sizeof(nm),
                          "[desktop] Notepad deferred (mem=%lu MiB; Ctrl+Alt+N)\n",
                          (unsigned long)bootMemMB);
        if (nn > 0) syscall(SYS_DBGSOUT, (uint64_t)nm, (uint64_t)nn, 0, 0, 0, 0);
    }

    /* 内存分档（QEMU -m64M 时总量约 56MiB）。 */

    /* ---- Installer / Settings ------------------------------------------------
       Installer 不随桌面自动启动：首启时 Settings 窗口显示 "press I to run
       Installer"，用户按 I（或 Ctrl+Alt+I）再拉起它。这样安装写盘发生在桌面
       完成启动之后，避免与启动期大量并发 FS 读（字体/程序加载）
       叠在一起；安装完成后 Settings 重新读 index。
       Settings: 自动拉起并置顶（桌面设置 + .lua 加载界面）。低内存下优先保证
       桌面应用常驻。 */
    WmClient* bootSettingsClient = nullptr;
    if (!lowMemMode) {
        bootSettingsClient =
            wm_client_spawn(comp, &fb, "/mp/settings.elf", "Settings",
                            620u, 360u, 0xFF121218u, 40u, 40u);
        /* Linux GUI 演示：开机自动拉起一次（syscall 402 tool_id=1）。窗口要等
         * SSFL 桥 ENUM 上报后才由 linuxgui_tick 挂载；此处只负责启动进程。
         * 便于 QEMU 冒烟自动化：串口关键字 "[linuxgui] demo launched"。 */
        linuxgui_start_demo();
        /* 演示之后自动拉起 X11 / Wayland 两套协议栈（tool 2/3 服务端，4/5
         * 客户端）；串口打点 "[linuxgui] x11 stack launched" 与
         * "[linuxgui] wayland stack launched"。 */
        linuxgui_start_protocol_stacks();
    } else {
        char dm[112];
        int dn = snprintf(dm, sizeof(dm),
                          "[desktop] Settings deferred (mem=%lu MiB; Ctrl+Alt+S)\n",
                          (unsigned long)bootMemMB);
        if (dn > 0) syscall(SYS_DBGSOUT, (uint64_t)dm, (uint64_t)dn, 0, 0, 0, 0);
    }

    /* Desktop-owned (NOT shared with the client) full-work-area surface used
       only while maximized: opaque, no rounded shadow margin. The live text is
       mirrored in from the normal shared surface each frame.

       2026-10 内存: 原来在启动时就 malloc 整块 (~4MiB), 但绝大多数会话从不
       最大化。改成**第一次最大化时才分配** —— 64MiB 目标下这 4MiB 是硬开销。 */
    const uint32_t maxW = scrW;
    uint32_t maxH = scrH - (uint32_t)barH - (uint32_t)SkyPolicyWorkTop();
    int32_t  maxTop = SkyPolicyWorkTop();
    uint32_t* maxSurf = nullptr;
    uint32_t maxSurfRows = 0;
    auto max_paint = [&]() {
        if (!maxSurf) return;
        FrameBuffer mb;
        mb.BaseAddress       = maxSurf;
        mb.BufferSize        = (uint64_t)maxW * maxH * sizeof(uint32_t);
        mb.Width = mb.PixelsPerScanLine = maxW;
        mb.Height            = maxH;
        SkyPaintMaximizedChrome(&mb, (int32_t)maxW, (int32_t)maxH,
                                "Skyline Console");
    };
    auto ensure_max_surf = [&]() -> uint32_t* {
        if (maxSurf && maxSurfRows == maxH) {
            max_paint();                 /* 策略/主题可能刚变: 重画 chrome */
            return maxSurf;
        }
        free(maxSurf);
        maxSurf = (uint32_t*)malloc((size_t)maxW * maxH * sizeof(uint32_t));
        if (!maxSurf) { maxSurfRows = 0; return nullptr; }
        maxSurfRows = maxH;
        max_paint();
        return maxSurf;
    };

    /* WM-owned fixed-pitch surface used after an interactive edge resize. Its
       pitch is the maximum work-area width (plus shadow margin) so a drag that
       changes width never reallocates; unused right-hand columns stay alpha 0
       and are skipped by the alpha blender. */
    const int32_t M  = (int32_t)SKYWIN_SHADOW;
    const int32_t rzPitch = (int32_t)maxW + 2 * M;
    const int32_t rzCapRows = (int32_t)scrH + 2 * M;
    uint32_t* rzSurf = nullptr;

    for (int warm = 0; warm < 8; warm++) {
        comp.Compose();
        sys_yield();
    }

    MouseInit();

    /* WM-side keyboard channel: map the same shared event ring (the notepad
       app is the text consumer; the WM reads global keys / future focus). */
    static KbdShared* wmKbd = nullptr;
    uint64_t kbdAddr = syscall(SYSCALL_DEV_MMAP, (uint64_t)KBD_DEV_TYPE,
                               0, 0, 0, 0, 0);
    if ((int64_t)kbdAddr > 0) wmKbd = (KbdShared*)kbdAddr;
    int wmKbdSlot = wmKbd ? kbd_reader_register(wmKbd, (int32_t)sys_getpid()) : -1;
    uint64_t wmKbdCursor = wmKbdSlot >= 0 ? kbd_reader_pos(wmKbd, wmKbdSlot) : 0;
    g_wmKbd = wmKbd;
    g_wmKbdSlot = wmKbdSlot;

    const uint64_t tsc_per_ms = probe_tsc_per_ms();
    g_cursor_tsc_per_ms = tsc_per_ms;   /* 光标线程的 2 ms 节拍基准 */
    const uint64_t move_gap   = 8u   * tsc_per_ms;   /* pointer overlay ~120Hz */
    const uint64_t scene_gap  = 33u  * tsc_per_ms;   /* recompose scene ~30Hz */
    const uint64_t idle_gap   = 50u  * tsc_per_ms;   /* scene refresh, still  */
    const uint64_t chrome_gap = 16u  * tsc_per_ms;   /* live-resize repaint  */
    const uint64_t clock_gap  = 500u * tsc_per_ms;   /* poll RTC at 2 Hz */
    (void)move_gap;   /* 保留的调参常量: 光标/空闲节流已由 CursorThread 接管 */
    (void)idle_gap;

    /* 进桌面耗时 (main 入口 -> 主循环就绪): 把"卡"的入口段单独量化 */
    {
        char pm[160];
        int pn = snprintf(pm, sizeof(pm),
                          "[perf] desktop ready in %llums (fb %llux%llu, barH=%llu)\n",
                          (unsigned long long)((rdtsc64() - boot_t0) / tsc_per_ms),
                          (unsigned long long)scrW, (unsigned long long)scrH,
                          (unsigned long long)barH);
        if (pn > 0) syscall(SYS_DBGSOUT, (uint64_t)pm, (uint64_t)pn, 0, 0, 0, 0);
    }
    /* 桌面就绪: 清掉启动期长关中断对 tick-gap 统计的污染；光标慢事件
     * 也从此开始计数，只看稳定期尾延迟。 */
    syscall(32, 22, 0, 0, 0, 0, 0);
    g_cursor_slow20 = 0;
    g_cursor_slow50 = 0;
    g_cursor_slow_logs = 0;
    uint64_t pf_loops = 0, pf_last_report = 0;

    int32_t prev_x = -100;
    int32_t prev_y = -100;

    int32_t fb_width = (int32_t)fb.Width;
    int32_t fb_height = (int32_t)fb.Height;

    ps2_mouse_state_t *p = (ps2_mouse_state_t*)mouse_addr;

    uint32_t seq1, seq2;
    int32_t mx, my;
    uint64_t last_move  = rdtsc64();   /* 旧主线程贴图路径遗留时间戳 */
    uint64_t last_scene = rdtsc64();   /* 场景节流时间戳 (保留供诊断) */
    uint64_t last_chrome = 0;
    uint64_t last_clock = 0;
    uint64_t last_client_seq = 0;   /* 控制台 OUT_SEQ 监视 (dirty 标记) */
    (void)last_move;    /* 光标已由独立线程贴图, 主线程不再使用 */
    (void)last_scene;

    /* ---- window-manager interaction state ---- */
    enum { WM_NORMAL = 0, WM_MAX = 1, WM_MIN = 2, WM_CLOSED = 3 } wmMode = WM_NORMAL;
    int wm_prior = WM_NORMAL;   /* 最小化先态 */
    uint32_t normX = place.x, normY = place.y;   /* NORMAL surface top-left   */
    uint32_t normW = SKYWIN_W, normH = SKYWIN_H; /* NORMAL body size          */
    bool     prevLeft = false, dragging = false, resizing = false;
    bool     clientResizing = false;   /* a generic client owns the edge drag  */
    WmClient* rzClient = nullptr;      /* the client being resized             */
    int32_t  grabDX = 0, grabDY = 0;
    uint8_t  rzDir = 0;   /* edge resize directions: bit0 L,1 R,2 T,3 B       */
    int32_t  rsX = 0, rsY = 0, rsW = 0, rsH = 0, rsMX = 0, rsMY = 0;
    int      pressHit = 0;   /* 0 none,1 caption,2 min,3 max,4 close,5 tb,6 rz,8 content;
                                generic-client presses are owned by wm_client_* */
    int      tbPressId = -1; /* taskbar pill id under the current press        */
    /* 点击焦点: 按下命中某个窗口时记录它的 pid。焦点不再只看 z 序 ——
       DOOM 一启动就在最上层, 按 z 序它会永久抢走键盘, 于是点开 Console
       敲字却一个都收不到, 表现就是输入卡死。 */
    static uint64_t press_focus_pid = 0;
    uint8_t  ml = 0;         /* left-button snapshot from the seqlock block    */
    uint8_t  mr = 0;         /* right-button snapshot (鼠标投递给客户端用)     */

    /* ---- focus routing (keyboard delivery follows click-to-front) ----
       显式焦点 = 用户最后按下的窗口 (press_focus_pid)；它必须仍可见/未最小化/
       未关闭才有效，否则回退到"最高可见 z"窗口（console 与 client 统一比较
       layer->z）。press edge / 任务栏 restore/raise 都在同一帧调用
       wm_refocus()/wm_focus_immediate()，不再依赖下一帧自愈。 */
    auto wm_focus_pid = [&](uint64_t pid) {
        if (!wmKbd) return;
        if (!pid) { kbd_focus_broadcast(wmKbd); return; }
        int s = kbd_slot_for_pid(wmKbd, (int32_t)pid);
        if (s >= 0) kbd_focus_set_slot(wmKbd, s);
        /* slot not registered yet: leave the current owner, retried next frame */
    };
    /* pid 对应的窗口现在是否可接收键盘焦点（可见、未最小化、未关闭）。 */
    auto wm_pid_focusable = [&](uint64_t pid) -> bool {
        if (!pid) return false;
        if (place.client_pid == pid)
            return (wmMode == WM_NORMAL || wmMode == WM_MAX) &&
                   consoleLayer != nullptr;
        const int nc = wm_client_count();
        for (int i = 0; i < nc; i++) {
            WmClient* c = wm_client_by_order(i);
            if (c && c->place.client_pid == pid)
                return c->used && c->layer != nullptr && !c->minimized;
        }
        return false;
    };
    /* pid 的窗口是否是当前最高可见窗口（console 与 client 统一按 layer->z）。 */
    auto wm_pid_is_top = [&](uint64_t pid) -> bool {
        if (!pid) return false;
        const bool consVis = (wmMode == WM_NORMAL || wmMode == WM_MAX) &&
                             consoleLayer != nullptr;
        WmClient* tc = wm_client_top_visible();
        if (consVis && (!tc || consoleLayer->z >= tc->layer->z))
            return place.client_pid == pid;
        return tc && tc->place.client_pid == pid;
    };
    auto wm_refocus = [&]() {
        if (!wmKbd) return;
        /* 开始菜单打开时把键盘焦点钉在 WM 自己的 reader slot：所有客户端
           （含 console）都收不到键，菜单独占 Up/Down/Enter/Esc，按 Esc 不会
           把当前应用关掉、Enter 不会误触发设置项。关闭菜单后 wm_refocus()
           自动回到"显式焦点 -> 最高可见窗口"的正常路径。 */
        if (g_loginOpen || g_startOpen || g_dlg.open || g_tvOpen) {
            if (wmKbdSlot >= 0) kbd_focus_set_slot(wmKbd, wmKbdSlot);
            return;
        }
        /* 1) 显式焦点优先 —— 但必须仍可见/未最小化/未关闭，否则键盘会留在
              隐藏窗口上（最小化后打不进字 / 关窗后按键丢失）。 */
        if (press_focus_pid != 0) {
            if (wm_pid_focusable(press_focus_pid)) {
                const int fs = kbd_slot_for_pid(wmKbd, (int32_t)press_focus_pid);
                if (fs >= 0) kbd_focus_set_slot(wmKbd, fs);
                /* slot 尚未注册（刚 spawn 的客户端）: 保持当前 owner，
                   下一帧 wm_refocus 会补上，避免焦点闪回其它窗口。 */
                return;
            }
            press_focus_pid = 0;   /* 焦点窗口已最小化/关闭: 立即失效 */
        }
        /* 2) 回退: 最高可见窗口（console 与 client 统一比较 layer->z）。 */
        const bool consVis = (wmMode == WM_NORMAL || wmMode == WM_MAX) &&
                             consoleLayer != nullptr;
        WmClient* tc = wm_client_top_visible();
        if (consVis && (!tc || consoleLayer->z >= tc->layer->z))
            wm_focus_pid(place.client_pid);
        else if (tc)
            wm_focus_pid(tc->place.client_pid);
        else
            kbd_focus_broadcast(wmKbd);
    };
    /* 立即请求焦点: 记录显式焦点并在同一帧设置 kbd_focus_set_slot。 */
    auto wm_focus_immediate = [&](uint64_t pid) {
        press_focus_pid = pid;
        wm_refocus();
        /* 无头门禁用焦点切换证据（只在目标变化时打一行）。 */
        static uint64_t focus_logged = ~0ull;
        if (pid != focus_logged) {
            focus_logged = pid;
            char fm[80];
            int fn = snprintf(fm, sizeof(fm), "[wm] focus pid=%llu\n",
                              (unsigned long long)pid);
            if (fn > 0)
                syscall(SYS_DBGSOUT, (uint64_t)fm, (uint64_t)fn, 0, 0, 0, 0);
        }
    };

    /* 启动时最后 spawn 的 Settings 是初始焦点（WM 会把它置顶）；若它的
       键盘 reader slot 还没注册，wm_refocus 会在后续帧自动补上。 */
    if (bootSettingsClient)
        wm_focus_immediate(bootSettingsClient->place.client_pid);

    /* ---- 全局快捷键（Ctrl+Alt+S/N/I/E/D/T/C/B）：聚焦/拉起各应用/菜单。
       键盘事件环是广播/焦点投递之外的同一份事件，WM 自己始终能收到这些组合键，
       所以即使当前焦点在 Notepad/DOOM 上也能用快捷键切回设置界面。 */
    auto raise_or_spawn = [&](const char* title, const char* elf,
                              uint32_t bw, uint32_t bh, uint32_t paper,
                              uint32_t dx, uint32_t dy, bool externalTool = false) -> bool {
        WmClient* c = wm_client_find_title(title);
        if (!c && (elf || externalTool)) {
            c = externalTool ? wm_client_spawn_external(comp, &fb, title, bw, bh, paper, dx, dy)
                             : wm_client_spawn(comp, &fb, elf, title, bw, bh, paper, dx, dy);
        }
        if (!c) return false;
        if (c->minimized) {
            bool d = false;
            wm_client_restore(comp, c, fb_width, fb_height, (int32_t)barH, &d);
        }
        comp.RaiseWindow(&c->win);
        wm_focus_immediate(c->place.client_pid);   /* 立即切焦点，不等下一帧 */
        return true;
    };

    /* ---- 开始菜单状态机 --------------------------------------------------
       只捕获 main 作用域的 comp / wallBuf / cleanBar / scrW / scrH / barH 等；
       wmDirty 是每帧局部变量，统一由调用点置位（快捷键走 shortcutDirty）。 */
    auto start_menu_taskbar = [&]() {
        WmDateTime sdt;
        const bool have = wm_read_datetime(&sdt);
        const int st = (wmMode == WM_MIN) ? 1 : (wmMode == WM_CLOSED ? 2 : 0);
        shell_redraw(st, &sdt, have);
    };
    auto start_menu_open = [&]() {
        if (g_startOpen) return;
        if (!g_startSurf) {
            g_startSurf = (uint32_t*)malloc((size_t)SKY_START_MENU_W *
                                            SKY_START_MENU_H * sizeof(uint32_t));
            if (!g_startSurf) return;
        }
        g_startOpen = true;
        g_startAbout = false;
        g_startSel = 0;
        wm_paint_start_menu(scrH, (uint32_t)barH);
        g_startWin.PosX = (uint32_t)g_startX;
        g_startWin.PosY = (uint32_t)g_startY;
        g_startWin.SizeX = SKY_START_MENU_W;
        g_startWin.SizeY = SKY_START_MENU_H;
        g_startWin.FrameStartX = 0; g_startWin.FrameStartY = 0;
        g_startWin.FrameEndX = SKY_START_MENU_W;
        g_startWin.FrameEndY = SKY_START_MENU_H;
        g_startWin.FbAddr = (uint64_t)(uintptr_t)g_startSurf;
        g_startWin.HasAlpha = 1;
        g_startLayer = comp.RegisterWindowAuto(&g_startWin);
        if (!g_startLayer) {         /* 注册失败：不留半开状态 */
            g_startOpen = false;
            return;
        }
        start_menu_taskbar();        /* 开始按钮切到高亮态 */
        wm_refocus();                /* 键盘焦点钉在 WM slot（菜单独占按键） */
        comp.ForceFullCompose();
        char m[96];
        int n = snprintf(m, sizeof(m), "[wm] start menu: open items=%d\n",
                         SKY_START_ITEMS);
        if (n > 0)
            syscall(SYS_DBGSOUT, (uint64_t)(uintptr_t)m, (uint64_t)n, 0,0,0,0);
    };
    auto start_menu_close = [&]() {
        if (!g_startOpen) return;
        g_startOpen = false;
        g_startAbout = false;
        g_startPressIdx = -1;
        if (g_startLayer) {
            comp.UnregisterWindow(&g_startWin);  /* auto layer 随之退役 */
            g_startLayer = nullptr;
        }
        /* 菜单独占输入：把其它 reader 的消费游标推进到当前 head，丢弃菜单
           期间堆积的按键。否则关闭菜单后旧焦点窗口会"补读"这些 Enter/Esc
           （实测 Settings 把菜单的 Enter 当成"应用主题"、Esc 直接退出）。 */
        if (wmKbd) {
            const uint64_t kh = __atomic_load_n(&wmKbd->head, __ATOMIC_ACQUIRE);
            for (int s = 0; s < (int)KBD_MAX_READERS; s++) {
                if (s == wmKbdSlot) continue;
                if (__atomic_load_n(&wmKbd->consumer[s], __ATOMIC_ACQUIRE) != 0)
                    kbd_reader_setpos(wmKbd, s, kh);
            }
        }
        start_menu_taskbar();
        wm_refocus();                /* 恢复正常焦点路由 */
        comp.ForceFullCompose();
        /* 用本地缓冲 + snprintf 的返回值作为长度（与 open/select 日志同一
           条已验证可输出路径）；直接对字符串常量求 strlen 的写法在这个
           freestanding libc 下实测没有输出。 */
        char cm[80];
        int cn = snprintf(cm, sizeof(cm), "[wm] start menu: close\n");
        if (cn > 0)
            syscall(SYS_DBGSOUT, (uint64_t)(uintptr_t)cm, (uint64_t)cn,
                    0,0,0,0);
    };
    auto start_menu_toggle = [&]() -> bool {
        if (g_startOpen) start_menu_close();
        else start_menu_open();
        char tm[96];
        int tn = snprintf(tm, sizeof(tm), "[wm] start menu: toggle %s\n",
                          g_startOpen ? "open" : "close");
        if (tn > 0)
            syscall(SYS_DBGSOUT, (uint64_t)(uintptr_t)tm, (uint64_t)tn,
                    0,0,0,0);
        return true;
    };
    auto start_menu_repaint = [&]() {
        wm_paint_start_menu(scrH, (uint32_t)barH);
        comp.ForceFullCompose();
    };
    auto start_menu_activate = [&](int idx) -> bool {
        if (idx < 0 || idx >= SKY_START_ITEMS) return false;
        const StartItem* it = &kStartItems[idx];
        {
            char m[128];
            int n = snprintf(m, sizeof(m),
                             "[wm] start menu: select=%d label=%s\n",
                             idx, it->label);
            if (n > 0)
                syscall(SYS_DBGSOUT, (uint64_t)(uintptr_t)m, (uint64_t)n,
                        0,0,0,0);
        }
        if (it->kind == 2) {         /* About：切换页面，不关闭菜单 */
            g_startAbout = !g_startAbout;
            start_menu_repaint();
            return true;
        }
        if (it->kind == 4 || it->kind == 5) {  /* 锁定 / 切换用户 */
            start_menu_close();
            g_requestLogout = true;
            return true;
        }
        /* 必须先关菜单再启动：关闭后 wm_refocus 走常规路径，
           raise_or_spawn 的 wm_focus_immediate 才能落到新窗口上。 */
        start_menu_close();
        if (it->kind == 1) {         /* Console：恢复/置顶/聚焦 */
            if (consoleLayer) {
                if (wmMode == WM_MIN) {
                    wmMode = (decltype(wmMode))wm_prior;
                    if (wmMode == WM_MAX && ensure_max_surf())
                        wm_apply_max(&consoleWin, maxSurf, maxW, maxH, maxTop);
                    else {
                        wmMode = WM_NORMAL;
                        wm_apply_normal(&consoleWin, &place, normX, normY,
                                        normW, normH, rzSurf, rzPitch);
                    }
                    comp.SetVisible(&consoleWin, true);
                }
                comp.RaiseWindow(&consoleWin);
                wm_focus_immediate(place.client_pid);
            }
            char lm[96];
            int ln = snprintf(lm, sizeof(lm),
                              "[wm] start menu: launch=Console\n");
            if (ln > 0)
                syscall(SYS_DBGSOUT, (uint64_t)(uintptr_t)lm, (uint64_t)ln,
                        0,0,0,0);
        } else {
            raise_or_spawn(it->title, it->elf, it->w, it->h,
                           it->paper, it->dx, it->dy, it->kind == 3);
            char m[128];
            int n = snprintf(m, sizeof(m), "[wm] start menu: launch=%s\n",
                             it->title);
            if (n > 0)
                syscall(SYS_DBGSOUT, (uint64_t)(uintptr_t)m, (uint64_t)n,
                        0,0,0,0);
        }
        return true;
    };

    /* ================================================================== */
    /* 任务视图（Task View）：全屏 ARGB overlay，枚举全部已打开窗口做网格鸟瞰。 */
    /* ================================================================== */
    /* 枚举 Console + 全部 WmClient（含最小化）；最小化窗口也列出，点击即恢复。 */
    auto tv_enumerate = [&]() {
        g_tvCount = 0;
        if (consoleLayer && wmMode != WM_CLOSED) {
            g_tvEntries[g_tvCount].is_console = true;
            g_tvEntries[g_tvCount].client = nullptr;
            g_tvEntries[g_tvCount].title = "Skyline Console";
            g_tvCount++;
        }
        const int cc = wm_client_count();
        for (int i = 0; i < cc && g_tvCount < TV_MAX_CARDS; i++) {
            WmClient* c = wm_client_by_order(i);
            if (!c || !c->used) continue;
            g_tvEntries[g_tvCount].is_console = false;
            g_tvEntries[g_tvCount].client = c;
            g_tvEntries[g_tvCount].title = c->title ? c->title : "";
            g_tvCount++;
        }
    };

    /* 取某条目当前内容表面（供缩略图采样）。失败返回 nullptr。 */
    auto tv_source = [&](const TvEntry* e, const uint32_t** src, int32_t* pitch,
                         int32_t* sX, int32_t* sY, int32_t* sW, int32_t* sH) {
        *src = nullptr; *pitch = 0; *sX = 0; *sY = 0; *sW = 0; *sH = 0;
        if (e->is_console) {
            if (!place.desk_surf) return;
            *src = (const uint32_t*)place.desk_surf;
            *pitch = (int32_t)place.w;
            *sX = SKYWIN_CONTENT_X; *sY = SKYWIN_CONTENT_Y;
            *sW = SKYWIN_CONTENT_W; *sH = SkyWinContentH();
            return;
        }
        WmClient* cl = e->client;
        if (!cl) return;
        if (linuxgui_is_linux(cl)) {
            *src = (const uint32_t*)cl->linux_surface_va;
            *pitch = (int32_t)(cl->linux_pitch / 4u);
            *sX = 0; *sY = 0;
            *sW = (int32_t)cl->linux_w; *sH = (int32_t)cl->linux_h;
            return;
        }
        if (!cl->place.desk_surf) return;
        *src = (const uint32_t*)cl->place.desk_surf;
        *pitch = (int32_t)cl->place.w;
        *sX = (int32_t)SKYWIN_SHADOW + (int32_t)SKYWIN_CONTENT_INSET;
        *sY = (int32_t)SKYWIN_SHADOW + (int32_t)SKYWIN_TITLE_H;
        *sW = (int32_t)cl->place.w - 2 * (int32_t)SKYWIN_SHADOW
             - 2 * (int32_t)SKYWIN_CONTENT_INSET;
        *sH = (int32_t)cl->place.h - 2 * (int32_t)SKYWIN_SHADOW
             - (int32_t)SKYWIN_TITLE_H - SkyWinRadius();
    };

    /* 重绘鸟瞰图 overlay surface（WM 独占，不经过任何客户端协议页）。 */
    auto tv_paint = [&]() {
        if (!g_tvSurf) return;
        const int32_t W = (int32_t)scrW, H = (int32_t)scrH;
        FrameBuffer fb;
        fb.BaseAddress       = g_tvSurf;
        fb.BufferSize        = (uint64_t)W * H * sizeof(uint32_t);
        fb.Width = W; fb.PixelsPerScanLine = W; fb.Height = H;
        memset(g_tvSurf, 0, (size_t)W * H * sizeof(uint32_t));
        /* 半透明暗化桌面背景（Win11 鸟瞰观感）。 */
        for (uint32_t i = 0; i < (uint32_t)W * (uint32_t)H; i++)
            g_tvSurf[i] = 0xC8101014u;

        BasicDraw d(&fb);
        TTF_Font* f = console_font();
        const uint32_t INK    = 0xFFE9E9EFu;
        const uint32_t DIM    = 0xFF9AA0A8u;
        const uint32_t ACCENT = 0xFF000000u | (g_sky_policy.accent_rgb & 0xFFFFFFu);
        if (f) {
            TTF_DrawText(&fb, f, 24, 26, "Task View", ACCENT);
            TTF_DrawText(&fb, f, 24, 48, "点击卡片切换窗口 · 卡片右上角关闭窗口 · Esc 返回", DIM);
        }

        tv_layout_cards(g_tvCount, W, H, (int32_t)barH, g_tvCards, TV_MAX_CARDS);

        for (int i = 0; i < g_tvCount; i++) {
            const TvCard* c = &g_tvCards[i];
            const TvEntry* e = &g_tvEntries[i];
            const bool hov = (i == g_tvHover);
            const uint64_t pid = e->is_console
                ? place.client_pid
                : e->client->place.client_pid;
            const bool active = (pid == press_focus_pid);
            d.DrawRoundedRect(c->x, c->y, c->w, c->h, 10, 0xFF20242Eu, true);
            const uint32_t rim = hov ? 0xFFFFFFFFu
                              : (active ? ACCENT : 0xFF3A4250u);
            d.DrawRoundedRect(c->x, c->y, c->w, c->h, 10, rim, false);

            const uint32_t* src = nullptr;
            int32_t pitch = 0, sX = 0, sY = 0, sW = 0, sH = 0;
            tv_source(e, &src, &pitch, &sX, &sY, &sW, &sH);
            if (src && sW > 0 && sH > 0) {
                tv_sample_region(g_tvSurf, W, c->tx, c->ty, c->tw, c->th,
                                 src, pitch, sX, sY, sW, sH);
            } else {
                DrawFillRect(&fb, c->tx, c->ty, c->tw, c->th, 0xFF101318u);
            }

            char tbuf[40];
            tv_elide(e->title, 28, tbuf, sizeof(tbuf));
            if (f)
                TTF_DrawText(&fb, f, c->x + 8, c->ty + c->th + 5, tbuf, INK);

            /* 卡片右上角关闭按钮 */
            d.DrawRoundedRect(c->cx, c->cy, c->cw, c->ch, 5, 0xFF2A2E36u, true);
            const uint32_t xc = hov ? 0xFFFFFFFFu : 0xFFD8D8DEu;
            DrawLine(&fb, c->cx + 7, c->cy + 7,
                     c->cx + c->cw - 7, c->cy + c->ch - 7, xc);
            DrawLine(&fb, c->cx + c->cw - 7, c->cy + 7,
                     c->cx + 7, c->cy + c->ch - 7, xc);
        }

        if (g_tvCount == 0 && f)
            TTF_DrawText(&fb, f, W / 2 - 60, H / 2, "无打开的窗口", DIM);
    };

    auto tv_open = [&]() {
        if (g_tvOpen) return;
        if (g_startOpen) start_menu_close();   /* 与开始菜单互斥 */
        if (!g_tvSurf)
            g_tvSurf = (uint32_t*)malloc((size_t)scrW * scrH * sizeof(uint32_t));
        if (!g_tvSurf) return;
        tv_enumerate();
        g_tvOpen = true;
        g_tvHover = -1; g_tvPressIdx = -1; g_tvPressClose = false;
        tv_paint();
        g_tvWin.PosX = 0; g_tvWin.PosY = 0;
        g_tvWin.SizeX = scrW; g_tvWin.SizeY = scrH;
        g_tvWin.FrameStartX = 0; g_tvWin.FrameStartY = 0;
        g_tvWin.FrameEndX   = scrW; g_tvWin.FrameEndY = scrH;
        g_tvWin.FbAddr = (uint64_t)(uintptr_t)g_tvSurf;
        g_tvWin.HasAlpha = 1;
        g_tvLayer = comp.RegisterWindowAuto(&g_tvWin);
        if (!g_tvLayer) { g_tvOpen = false; return; }
        g_tvLastCount = g_tvCount;
        for (int i = 0; i < g_tvCount; i++)
            g_tvLastPids[i] = g_tvEntries[i].is_console
                ? place.client_pid
                : g_tvEntries[i].client->place.client_pid;
        comp.ForceFullCompose();
        char m[96];
        int n = snprintf(m, sizeof(m), "[taskview] open n=%d\n", g_tvCount);
        if (n > 0)
            syscall(SYS_DBGSOUT, (uint64_t)m, (uint64_t)n, 0, 0, 0, 0);
    };

    auto tv_close = [&](const char* reason) {
        if (!g_tvOpen) return;
        g_tvOpen = false;
        g_tvHover = -1; g_tvPressIdx = -1; g_tvPressClose = false;
        if (g_tvLayer) {
            comp.UnregisterWindow(&g_tvWin);   /* auto layer 随之退役 */
            g_tvLayer = nullptr;
        }
        /* 模态期间堆积的按键全部丢弃：推到其它 reader 的当前 head，避免关闭后
           旧焦点窗口补读这些 Esc / 方向键（同 start_menu_close 路径）。 */
        if (g_wmKbd) {
            const uint64_t kh = __atomic_load_n(&g_wmKbd->head, __ATOMIC_ACQUIRE);
            for (int s = 0; s < (int)KBD_MAX_READERS; s++) {
                if (s == g_wmKbdSlot) continue;
                if (__atomic_load_n(&g_wmKbd->consumer[s], __ATOMIC_ACQUIRE) != 0)
                    kbd_reader_setpos(g_wmKbd, s, kh);
            }
        }
        comp.ForceFullCompose();
        char m[96];
        int n = snprintf(m, sizeof(m), "[taskview] close reason=%s\n",
                         reason ? reason : "unknown");
        if (n > 0)
            syscall(SYS_DBGSOUT, (uint64_t)m, (uint64_t)n, 0, 0, 0, 0);
    };

    auto tv_toggle = [&]() {
        if (g_tvOpen) tv_close("toggle");
        else          tv_open();
    };

    /* 鸟瞰图打开期间的键盘路由：Esc 关闭；其它键吞掉，不透传给底层窗口。
       返回 true 表示已被鸟瞰图消费。 */
    auto tv_key = [&](uint16_t key) -> bool {
        if (!g_tvOpen) return false;
        if (key == 0x1B) { tv_close("esc"); return true; }
        return true;
    };

    auto tv_press = [&](int32_t mx, int32_t my) {
        g_tvPressIdx = -1; g_tvPressClose = false;
        for (int i = 0; i < g_tvCount; i++) {
            if (tv_close_hit(&g_tvCards[i], mx, my)) {
                g_tvPressIdx = i; g_tvPressClose = true; return;
            }
        }
        for (int i = 0; i < g_tvCount; i++) {
            if (tv_card_hit(&g_tvCards[i], mx, my)) {
                g_tvPressIdx = i; g_tvHover = i;
                tv_paint(); comp.ForceFullCompose(); return;
            }
        }
        /* 点在遮罩空白处：关闭鸟瞰图。 */
        tv_close("outside");
    };

    auto tv_release = [&](int32_t mx, int32_t my) {
        if (!g_tvOpen) { g_tvPressIdx = -1; g_tvPressClose = false; return; }
        if (g_tvPressIdx >= 0 && g_tvPressIdx < g_tvCount) {
            const TvCard* c = &g_tvCards[g_tvPressIdx];
            const TvEntry* e = &g_tvEntries[g_tvPressIdx];
            if (g_tvPressClose) {
                /* 卡片关闭按钮：走现有 close/reap 路径，鸟瞰图保持打开并重排。 */
                if (tv_close_hit(c, mx, my)) {
                    char lm[96];
                    int ln = snprintf(lm, sizeof(lm),
                                      "[taskview] close_window title=%s\n",
                                      e->title ? e->title : "?");
                    if (ln > 0)
                        syscall(SYS_DBGSOUT, (uint64_t)lm, (uint64_t)ln,
                                0, 0, 0, 0);
                    if (e->is_console) {
                        if (place.client_pid) sys_kill(place.client_pid, 9);
                        comp.UnregisterWindow(&consoleWin);
                        wm_console_release(&place);
                        consoleLayer = nullptr;
                        if (press_focus_pid == place.client_pid)
                            press_focus_pid = 0;
                        wmMode = WM_CLOSED;
                        wm_refocus();
                        WmDateTime dt;
                        bool dtHave = wm_read_datetime(&dt);
                        shell_redraw(2, &dt, dtHave);
                        g_forceDirty = true;
                    } else if (e->client) {
                        wm_client_close(comp, e->client);
                        if (press_focus_pid != 0 &&
                            !wm_pid_focusable(press_focus_pid)) {
                            press_focus_pid = 0;
                            wm_refocus();
                        }
                    }
                    tv_enumerate();
                    tv_paint();
                    comp.ForceFullCompose();
                }
            } else if (tv_card_hit(c, mx, my)) {
                /* 卡片本体：聚焦 / 恢复 / 置顶，然后关闭鸟瞰图。 */
                char lm[96];
                int ln = snprintf(lm, sizeof(lm),
                                  "[taskview] focus title=%s\n",
                                  e->title ? e->title : "?");
                if (ln > 0)
                    syscall(SYS_DBGSOUT, (uint64_t)lm, (uint64_t)ln, 0, 0, 0, 0);
                if (e->is_console) {
                    if (consoleLayer) {
                        if (wmMode == WM_MIN) {
                            wmMode = (decltype(wmMode))wm_prior;
                            if (wmMode == WM_MAX && ensure_max_surf())
                                wm_apply_max(&consoleWin, maxSurf, maxW, maxH, maxTop);
                            else {
                                wmMode = WM_NORMAL;
                                wm_apply_normal(&consoleWin, &place, normX, normY,
                                                normW, normH, rzSurf, rzPitch);
                            }
                            comp.SetVisible(&consoleWin, true);
                        }
                        comp.RaiseWindow(&consoleWin);
                        wm_focus_immediate(place.client_pid);
                    }
                } else if (e->client) {
                    WmClient* cl = e->client;
                    if (cl->used) {
                        if (cl->minimized) {
                            bool d = false;
                            wm_client_restore(comp, cl, fb_width, fb_height,
                                              (int32_t)barH, &d);
                        }
                        comp.RaiseWindow(&cl->win);
                        wm_focus_immediate(cl->place.client_pid);
                    }
                }
                tv_close("focus");
            }
        }
        g_tvPressIdx = -1; g_tvPressClose = false;
    };

    auto tv_hover = [&](int32_t mx, int32_t my) {
        if (!g_tvOpen) return;
        int h = -1;
        for (int i = 0; i < g_tvCount; i++) {
            if (tv_card_hit(&g_tvCards[i], mx, my)) { h = i; break; }
        }
        if (h != g_tvHover) {
            g_tvHover = h;
            tv_paint();
            comp.ForceFullCompose();
        }
    };

    /* 每帧轮询：窗口集合（数量 + pid 序列）变化时重枚举重绘，只在变化时打
       layout 日志。 */
    auto tv_poll = [&]() {
        if (!g_tvOpen) return;
        tv_enumerate();
        bool changed = (g_tvCount != g_tvLastCount);
        if (!changed) {
            for (int i = 0; i < g_tvCount; i++) {
                uint64_t pid = g_tvEntries[i].is_console
                    ? place.client_pid
                    : g_tvEntries[i].client->place.client_pid;
                if (pid != g_tvLastPids[i]) { changed = true; break; }
            }
        }
        if (changed) {
            g_tvLastCount = g_tvCount;
            for (int i = 0; i < g_tvCount; i++)
                g_tvLastPids[i] = g_tvEntries[i].is_console
                    ? place.client_pid
                    : g_tvEntries[i].client->place.client_pid;
            tv_paint();
            comp.ForceFullCompose();
            char m[96];
            int n = snprintf(m, sizeof(m), "[taskview] layout n=%d\n", g_tvCount);
            if (n > 0)
                syscall(SYS_DBGSOUT, (uint64_t)m, (uint64_t)n, 0, 0, 0, 0);
        }
    };

    /* ================================================================== */
    /* 登录门禁：首启 / 锁定 / 切换用户共用同一模态覆盖层。                    */
    /* ================================================================== */
    auto login_card_geom = [&](int32_t *cx, int32_t *cy, int32_t *cw, int32_t *ch) {
        *cw = 400; *ch = 316;
        *cx = (int32_t)scrW / 2 - *cw / 2;
        *cy = (int32_t)scrH / 2 - *ch / 2;
    };

    auto login_paint = [&]() {
        if (!g_loginSurf) return;
        const int32_t W = (int32_t)scrW, H = (int32_t)scrH;
        FrameBuffer fb;
        fb.BaseAddress       = g_loginSurf;
        fb.BufferSize        = (uint64_t)W * H * sizeof(uint32_t);
        fb.Width = W; fb.PixelsPerScanLine = W; fb.Height = H;
        memset(g_loginSurf, 0, (size_t)W * H * sizeof(uint32_t));
        /* 半透明暗化桌面背景 */
        for (uint32_t i = 0; i < (uint32_t)W * (uint32_t)H; i++)
            g_loginSurf[i] = 0xC0101014u;

        int32_t cx, cy, cw, ch; login_card_geom(&cx, &cy, &cw, &ch);
        BasicDraw d(&fb);
        d.DrawRoundedRect(cx, cy, cw, ch, 14, 0xFF1B1F27u, true);
        d.DrawRoundedRect(cx, cy, cw, ch, 14, 0xFF4A5260u, false);

        TTF_Font *f = console_font();
        const uint32_t INK    = 0xFFE9E9EFu;
        const uint32_t DIM    = 0xFF9AA0A8u;
        const uint32_t ACCENT = 0xFF000000u | (g_sky_policy.accent_rgb & 0xFFFFFFu);
        const uint32_t WARN   = 0xFFF06292u;

        if (f) TTF_DrawText(&fb, f, cx + 24, cy + 20, "登录 SkylineSystem", ACCENT);

        /* 内置账户行（单选） */
        const int32_t rowY = cy + 60, rowH = 30;
        for (int i = 0; i < g_accountCount; i++) {
            const int32_t ry = rowY + i * rowH;
            const bool sel = i == g_loginSel;
            if (sel)
                d.DrawRoundedRect(cx + 16, ry, cw - 32, 26, 6, 0xFF2B3644u, true);
            d.DrawRoundedRect(cx + 28, ry + 8, 12, 12, 6,
                              sel ? ACCENT : 0xFF7A8494u, true);
            if (f) {
                char buf[64];
                snprintf(buf, sizeof(buf), "%s  (%u)", g_accounts[i].name,
                         g_accounts[i].uid);
                TTF_DrawText(&fb, f, cx + 52, ry + 4, buf,
                             sel ? 0xFFFFFFFFu : INK);
            }
        }

        /* 用户名 / 密码框 */
        const int32_t boxX = cx + 24, boxW = cw - 48;
        const int32_t uy = cy + 168, py = cy + 208, boxH = 32;
        auto paint_field = [&](int field, int32_t y, const char *label,
                               const char *val, bool secret) {
            if (f) TTF_DrawText(&fb, f, boxX, y - 16, label, DIM);
            const uint32_t border = g_loginField == field ? ACCENT : 0xFF3A3A42u;
            d.DrawRoundedRect(boxX, y, boxW, boxH, 6, 0xFF1F1F23u, true);
            d.DrawRoundedRect(boxX, y, boxW, boxH, 6, border, false);
            if (f) {
                char shown[32];
                if (secret) {
                    size_t n = strlen(val);
                    for (size_t k = 0; k < n && k < 31; k++) shown[k] = '*';
                    shown[n < 31 ? n : 31] = '\0';
                } else {
                    sky_str_copy(shown, sizeof(shown), val);
                }
                TTF_DrawText(&fb, f, boxX + 12, y + (boxH - 22) / 2,
                             shown[0] ? shown : (field == 0 ? "用户名" : "密码"),
                             shown[0] ? INK : DIM);
            }
        };
        paint_field(0, uy, "用户名", g_loginUser, false);
        paint_field(1, py, "密码",   g_loginPass, true);

        /* 错误提示 */
        if (g_loginErr[0] && f)
            TTF_DrawText(&fb, f, boxX, cy + 250, g_loginErr, WARN);

        /* 登录按钮 + 提示 */
        d.DrawRoundedRect(cx + 24, cy + 282, 120, 30, 7, ACCENT, true);
        if (f) TTF_DrawText(&fb, f, cx + 24 + 34, cy + 288, "登录", 0xFF101014u);
        if (f) TTF_DrawText(&fb, f, cx + 160, cy + 288,
                            "Enter 登录 · Esc 取消", DIM);
    };

    auto login_open = [&](bool boot) {
        g_loginBoot = boot;
        cred_load_accounts();
        if (!g_loginSurf)
            g_loginSurf = (uint32_t*)malloc((size_t)scrW * scrH * sizeof(uint32_t));
        g_loginSel = 0; g_loginField = 0;
        g_loginUser[0] = '\0'; g_loginPass[0] = '\0'; g_loginErr[0] = '\0';
        if (g_loginSurf) {
            g_loginWin.PosX = 0; g_loginWin.PosY = 0;
            g_loginWin.SizeX = scrW; g_loginWin.SizeY = scrH;
            g_loginWin.FrameStartX = 0; g_loginWin.FrameStartY = 0;
            g_loginWin.FrameEndX = scrW; g_loginWin.FrameEndY = scrH;
            g_loginWin.FbAddr = (uint64_t)(uintptr_t)g_loginSurf;
            g_loginWin.HasAlpha = 1;
            g_loginLayer = comp.RegisterWindowAuto(&g_loginWin);
        }
        g_loginOpen = true;
        login_paint();
        comp.ForceFullCompose();
        wm_refocus();
    };

    auto login_close = [&]() {
        g_loginOpen = false;
        if (g_loginLayer) {
            comp.UnregisterWindow(&g_loginWin);
            g_loginLayer = nullptr;
        }
        comp.ForceFullCompose();
        g_forceDirty = true;
    };

    auto login_submit = [&]() {
        const char *user = g_loginUser[0] ? g_loginUser
                                         : g_accounts[g_loginSel].name;
        int rc = sky_cred_login(user, g_loginPass, "console");
        if (rc >= 1) {
            cred_current_refresh();
            char m[96];
            int n = snprintf(m, sizeof(m),
                             "[desktop] login ok user=%s uid=%u sid=%d\n",
                             g_curName, g_curUid, rc);
            if (n > 0)
                syscall(SYS_DBGSOUT, (uint64_t)(uintptr_t)m, (uint64_t)n,
                        0, 0, 0, 0);
            login_close();
        } else {
            switch (rc) {
            case -SKY_EACCES:
                sky_str_copy(g_loginErr, sizeof(g_loginErr), "密码错误"); break;
            case -SKY_ENOENT:
                sky_str_copy(g_loginErr, sizeof(g_loginErr), "用户不存在"); break;
            case -SKY_EAGAIN:
                sky_str_copy(g_loginErr, sizeof(g_loginErr), "会话已满，请稍后再试"); break;
            case -SKY_EBUSY:
                sky_str_copy(g_loginErr, sizeof(g_loginErr), "账户已锁定，请稍后再试"); break;
            case -SKY_EPERM:
                sky_str_copy(g_loginErr, sizeof(g_loginErr), "登录失败：权限不足"); break;
            default:
                snprintf(g_loginErr, sizeof(g_loginErr), "登录失败 (%d)", rc);
            }
            login_paint();
            comp.ForceFullCompose();
        }
    };

    auto login_handle_key = [&](uint16_t key) {
        if (key == '\n' || key == '\r') { login_submit(); return; }
        if (key == 0x1B) {               /* Esc：取消，停留在门禁 */
            g_loginErr[0] = '\0';
            login_paint(); comp.ForceFullCompose(); return;
        }
        if (key == KBD_KEY_UP) {
            g_loginSel = (g_loginSel + g_accountCount - 1) % g_accountCount;
            login_paint(); comp.ForceFullCompose(); return;
        }
        if (key == KBD_KEY_DOWN) {
            g_loginSel = (g_loginSel + 1) % g_accountCount;
            login_paint(); comp.ForceFullCompose(); return;
        }
        if (key == '\t' || key == KBD_KEY_LEFT || key == KBD_KEY_RIGHT) {
            g_loginField ^= 1;
            login_paint(); comp.ForceFullCompose(); return;
        }
        if (key == 0x08 || key == 0x7F) {
            char *fld = g_loginField == 0 ? g_loginUser : g_loginPass;
            size_t n = strlen(fld);
            if (n > 0) fld[n - 1] = '\0';
            login_paint(); comp.ForceFullCompose(); return;
        }
        if (key >= 0x20u && key < 0x7Fu) {
            char *fld = g_loginField == 0 ? g_loginUser : g_loginPass;
            size_t n = strlen(fld);
            if (n + 1 < 32) {
                char c = (char)key;
                if (g_loginField == 0 && c >= 'A' && c <= 'Z')
                    c = (char)(c - 'A' + 'a');
                fld[n] = c; fld[n + 1] = '\0';
            }
            login_paint(); comp.ForceFullCompose();
        }
    };

    auto login_press = [&](int32_t mx, int32_t my) {
        int32_t cx, cy, cw, ch; login_card_geom(&cx, &cy, &cw, &ch);
        const int32_t rowY = cy + 60, rowH = 30;
        for (int i = 0; i < g_accountCount; i++) {
            if (my >= rowY + i * rowH && my < rowY + i * rowH + 26) {
                g_loginSel = i; login_paint(); comp.ForceFullCompose(); return;
            }
        }
        const int32_t boxX = cx + 24, boxW = cw - 48;
        const int32_t uy = cy + 168, py = cy + 208, boxH = 32;
        if (mx >= boxX && mx < boxX + boxW && my >= uy && my < uy + boxH) {
            g_loginField = 0; login_paint(); comp.ForceFullCompose(); return;
        }
        if (mx >= boxX && mx < boxX + boxW && my >= py && my < py + boxH) {
            g_loginField = 1; login_paint(); comp.ForceFullCompose(); return;
        }
        if (mx >= cx + 24 && mx < cx + 144 && my >= cy + 282 && my < cy + 312)
            login_submit();
    };

    /* 注销当前会话并回到登录门禁（锁定 / 切换用户共用）。 */
    auto login_logout = [&]() {
        int rc = sky_cred_logout(0);
        cred_current_refresh();
        char m[96];
        int n = snprintf(m, sizeof(m), "[desktop] logout rc=%d uid=%u\n",
                         rc, g_curUid);
        if (n > 0)
            syscall(SYS_DBGSOUT, (uint64_t)(uintptr_t)m, (uint64_t)n, 0, 0, 0, 0);
        login_open(false);
    };

    bool wmForceFullCompose = false;
    (void)wmForceFullCompose;   /* 兼容旧路径的置位: 合成器内部已自行管理整屏标志 */
    comp.SetCursor(0, 0, true);

    /* 重新应用 .lua 主题后，用当前运行期 theme 重绘控制台 chrome；内容区
       像素先保存/恢复，避免把控制台文字抹掉。 */
    auto repaint_console_chrome = [&]() {
        if (!place.desk_surf) return;
        const int32_t surfW = (int32_t)SKYWIN_SURF_W;
        const int32_t surfH = (int32_t)SKYWIN_SURF_H;
        const uint32_t cw = (uint32_t)SKYWIN_CONTENT_W;
        const uint32_t ch = (uint32_t)SkyWinContentH();
        if (cw == 0u || ch == 0u) return;
        uint32_t* base = (uint32_t*)place.desk_surf;
        uint32_t* tmp = (uint32_t*)malloc((size_t)cw * ch * sizeof(uint32_t));
        if (!tmp) return;
        for (uint32_t r = 0; r < ch; r++) {
            const uint32_t* sp = base
                + (uint64_t)(SKYWIN_CONTENT_Y + r) * (uint32_t)surfW
                + SKYWIN_CONTENT_X;
            memcpy(tmp + (uint64_t)r * cw, sp, (size_t)cw * sizeof(uint32_t));
        }
        FrameBuffer s;
        s.BaseAddress       = base;
        s.BufferSize        = (uint64_t)surfW * surfH * sizeof(uint32_t);
        s.Width             = (uint64_t)surfW;
        s.PixelsPerScanLine = (uint64_t)surfW;
        s.Height            = (uint64_t)surfH;
        SkyPaintChromeSized(&s, surfW, surfH, (int32_t)SKYWIN_W,
                            (int32_t)SKYWIN_H, 0, "Skyline Console",
                            SkyRGBPaper());
        for (uint32_t r = 0; r < ch; r++) {
            uint32_t* dp = base
                + (uint64_t)(SKYWIN_CONTENT_Y + r) * (uint32_t)surfW
                + SKYWIN_CONTENT_X;
            memcpy(dp, tmp + (uint64_t)r * cw, (size_t)cw * sizeof(uint32_t));
        }
        free(tmp);
        /* 缩放态/最大化态各自呈现的是 WM 自己的 surface，也要重绘 chrome。 */
        if (maxSurf) max_paint();
        if (rzSurf && (normW != SKYWIN_W || normH != SKYWIN_H))
            wm_rebuild_resize(rzSurf, rzPitch, (int32_t)normW, (int32_t)normH,
                              base);
    };

    /* 光标线程: 见 CursorThreadEntry 的说明。必须在 SetCursor 之后启动,
       否则第一帧可能先被线程画一次再被初始化覆盖。 */
    g_mouse_page = p;
    {
        char mm[128];
        int mn = snprintf(mm, sizeof(mm),
                          "[desktop] mouse_addr=0x%llx p=%p g_mouse_page=%p\n",
                          (unsigned long long)mouse_addr, (void*)p,
                          (void*)g_mouse_page);
        if (mn > 0) syscall(SYS_DBGSOUT, (uint64_t)mm, (uint64_t)mn, 0, 0, 0, 0);
    }
    {
        /* hint=0 (固定 CPU0)。试过 hint=UINT64_MAX 让内核按负载选核：
         * DOOM 满载下 cursor 平均 2.2ms / 最大 140ms，比固定 CPU0 的
         * 1.2ms / 150ms 更差，所以保留固定放置。尾延迟的根因在定时器
         * 唤醒被长内核段/关中断段拖住，不是选核。 */
        const long cursor_rc = (long)sys_thread_launch((uint64_t)CursorThreadEntry, 0);
        char cm[96];
        const int cn = snprintf(cm, sizeof(cm),
                                "[desktop] cursor thread launch rc=%ld\n", cursor_rc);
        if (cn > 0)
            syscall(SYS_DBGSOUT, (uint64_t)cm, (uint64_t)cn, 0, 0, 0, 0);
        if (cursor_rc < 0) {
            /* 启动失败就退回主线程贴图 (老路径), 保证光标仍可用 */
            g_mouse_page = nullptr;
        }
    }
    /* 光标位置/可见性是"结构性"状态: 之后的第一次合成必须整屏 (局部行带可能
       根本不含光标所在行, 那样屏幕上就没有箭头)。 */
    wmForceFullCompose = true;

    bool wmShortcutDirty = false;

    /* 首启登录门禁：先刷新当前身份快照，再进入登录界面。
       "desktop ready" 打点已在上游发出，无头冒烟不受门禁阻塞。 */
    cred_current_refresh();
    login_open(true);

    for(;;){
        /* take the newest available mouse snapshot (seqlock retry) */
        while (true) {
            seq1 = __atomic_load_n(&p->seq, __ATOMIC_ACQUIRE);
            if (seq1 & 1) continue;
            mx = p->x;
            my = p->y;
            ml = p->left;
            mr = p->right;
            seq2 = __atomic_load_n(&p->seq, __ATOMIC_ACQUIRE);
            if (seq1 == seq2) break;
        }

        if (mx < 0) mx = 0;
        if (my < 0) my = 0;
        if (mx >= fb_width - 16) mx = fb_width - 16;
        if (my >= fb_height - 16) my = fb_height - 16;
        /* 把采样值发布给光标线程（单条 64 位原子存，x 高 32 位 / y 低 32 位）。
           不写回内核共享页 —— 那会和驱动更新竞争（见下）。 */
        __atomic_store_n(&g_mouse_pos,
                         ((int64_t)(uint32_t)mx << 32) | (uint32_t)my,
                         __ATOMIC_RELEASE);
        /* 注意: 这里**不要**把夹紧后的坐标写回共享状态。
           曾经这么做过, 结果是一场竞态: 桌面每个循环都写回, 而驱动随时可能
           刚更新了位置 —— 写回会把新位置覆盖成旧值, 单次移动很容易被抹掉
           (实测光标直接卡在原地不动)。
           死区问题已经在内核侧解决: 驱动累加时就夹紧到 [0, 16384]
           (见 mouse.cpp), 指针不可能再跑到负数或无穷远。 */

        /* Drain the WM keyboard cursor (multi-reader ring; notepad has its
           own). 这里只处理**全局快捷键**；普通文本输入仍由焦点客户端自己
           从同一事件环读取。 */
        if (wmKbd) {
            bool shortcutDirty = false;
            uint64_t kh = __atomic_load_n(&wmKbd->head, __ATOMIC_ACQUIRE);
            wmKbdCursor = kbd_reader_resync(wmKbd, wmKbdCursor);
            while (wmKbdCursor < kh) {
                KbdEvent ke = wmKbd->ring[wmKbdCursor & (KBD_RING_CAP - 1u)];
                /* 任务视图在本次按键开始时是否处于打开态：Esc 关闭后
                   g_tvOpen 已变 false，但这次按键仍属于模态消费，不能
                   透传给底层 Linux 窗口（否则会误关 Linux 应用）。 */
                const bool tvWasOpen = g_tvOpen;
                if (ke.action == KBD_ACTION_DOWN) {
                    /* 登录门禁模态独占键盘：任何键先交给门禁，不落到
                       对话框/开始菜单/全局快捷键/客户端。 */
                    if (g_loginOpen) {
                        login_handle_key(ke.key);
                        shortcutDirty = true;
                        wmKbdCursor++;
                        continue;
                    }
                    /* 对话框模态独占键盘：任何键都先交给对话框，不落到
                       开始菜单/全局快捷键/客户端。 */
                    if (g_dlg.open) {
                        dlg_handle_key(comp, ke.key, ke.mods);
                        shortcutDirty = true;
                        wmKbdCursor++;
                        continue;
                    }
                    const bool ctrl = (ke.mods & (KBD_MOD_LCTRL | KBD_MOD_RCTRL)) != 0;
                    const bool alt  = (ke.mods & (KBD_MOD_LALT | KBD_MOD_RALT)) != 0;

                    /* 开始菜单独占键盘：wm_refocus 已把焦点钉在 WM 自己的
                       reader slot，客户端不会同时收到这些键（Esc 不会误关
                       应用、Enter 不会误触发设置项）。 */
                    if (g_startOpen && !ctrl && !alt) {
                        switch (ke.key) {
                        case KBD_KEY_UP:
                            g_startSel = (g_startSel + SKY_START_ITEMS - 1) % SKY_START_ITEMS;
                            start_menu_repaint(); shortcutDirty = true; break;
                        case KBD_KEY_DOWN:
                            g_startSel = (g_startSel + 1) % SKY_START_ITEMS;
                            start_menu_repaint(); shortcutDirty = true; break;
                        case KBD_KEY_HOME:
                            g_startSel = 0;
                            start_menu_repaint(); shortcutDirty = true; break;
                        case KBD_KEY_END:
                            g_startSel = SKY_START_ITEMS - 1;
                            start_menu_repaint(); shortcutDirty = true; break;
                        case '\n':
                        case '\r':
                            if (g_startAbout) {
                                g_startAbout = false;
                                start_menu_repaint();
                                shortcutDirty = true;
                            } else {
                                shortcutDirty |= start_menu_activate(g_startSel);
                            }
                            break;
                        case 0x1B:
                            if (g_startAbout) {
                                g_startAbout = false;
                                start_menu_repaint();
                            } else {
                                start_menu_close();
                            }
                            shortcutDirty = true;
                            break;
                        default: break;
                        }
                    }

                    /* 任务视图独占键盘：wm_refocus 已把焦点钉在 WM slot；
                       Esc 关闭，其它键吞掉不透传底层窗口。Ctrl+Alt+Tab 的打开/
                       关闭切换由下面的全局 ctrl+alt 分支统一处理。 */
                    if (g_tvOpen) {
                        if (tv_key(ke.key)) {
                            shortcutDirty = true;
                        }
                    }

                    if (ctrl && alt) {
                        const char k = (char)ke.key;
                        if (ke.key == TV_TOGGLE_KEY) {
                            tv_toggle();
                            shortcutDirty = true;
                        }
                        else if (k == 'g' || k == 'G') {
                            /* Linux GUI 演示：先确保进程已启动，再把已挂载的
                             * Linux 窗口置顶 / 聚焦；窗口本体由 ENUM 挂载。 */
                            linuxgui_start_demo();
                            WmClient* lc = nullptr;
                            const int nc = wm_client_count();
                            for (int li = 0; li < nc; li++) {
                                WmClient* x = wm_client_by_order(li);
                                if (x && x->is_linux) { lc = x; break; }
                            }
                            if (lc) {
                                if (lc->minimized) {
                                    bool ld = false;
                                    wm_client_restore(comp, lc, fb_width,
                                        fb_height, (int32_t)barH, &ld);
                                }
                                comp.RaiseWindow(&lc->win);
                                wm_focus_immediate(lc->place.client_pid);
                            }
                            shortcutDirty = true;
                        }
                        else if (k == 'b' || k == 'B')
                            shortcutDirty |= start_menu_toggle();
                        else if (k == 'e' || k == 'E') {
                            /* 无鼠标/无头门禁的直达入口；菜单开着时先关掉，
                               否则新窗口的焦点会被菜单的黑洞路由吃掉。 */
                            if (g_startOpen) start_menu_close();
                            shortcutDirty |= raise_or_spawn("Explorer",
                                    "/mp/explorer.elf", 640u, 460u,
                                    0xFF0F0F12u, 110u, 50u);
                        }
                        else if (k == 's' || k == 'S')
                            shortcutDirty |= raise_or_spawn("Settings", "/mp/settings.elf",
                                                            620u, 360u, 0xFF121218u, 40u, 40u);
                        else if (k == 'n' || k == 'N')
                            shortcutDirty |= raise_or_spawn("Notepad", "/mp/notepad.elf",
                                                            560u, 420u, 0xFF0F0F12u, 90u, 70u);
                        else if (k == 'i' || k == 'I')
                            shortcutDirty |= raise_or_spawn("Installer", "/mp/installer.elf",
                                                            560u, 380u, 0xFF14141Au, 70u, 60u);
                        /* DOS 控制台固定用 T。 */
                        else if (k == 't' || k == 'T')
                            shortcutDirty |= raise_or_spawn("DOS", "/mp/dos.elf",
                                                            660u, 272u, 0xFF000000u, 90u, 60u);
                        else if (k == 'c' || k == 'C') {
                            /* 聚焦/恢复 Console（无鼠标时的键盘入口）。 */
                            if (consoleLayer) {
                                if (wmMode == WM_MIN) {
                                    wmMode = (decltype(wmMode))wm_prior;
                                    if (wmMode == WM_MAX && ensure_max_surf()) {
                                        wm_apply_max(&consoleWin, maxSurf, maxW, maxH, maxTop);
                                    } else {
                                        wmMode = WM_NORMAL;
                                        wm_apply_normal(&consoleWin, &place,
                                                        normX, normY, normW, normH,
                                                        rzSurf, rzPitch);
                                    }
                                    comp.SetVisible(&consoleWin, true);
                                }
                                comp.RaiseWindow(&consoleWin);
                                wm_focus_immediate(place.client_pid);
                                shortcutDirty = true;
                            }
                        } else if (k == 'm' || k == 'M') {
                            /* 切换焦点窗口的最大化状态（键盘可达的最小化/最大化验证）。 */
                            WmClient* fc = wm_client_find_pid(press_focus_pid);
                            if (!fc && press_focus_pid == place.client_pid &&
                                (wmMode == WM_NORMAL || wmMode == WM_MAX)) {
                                if (wmMode == WM_NORMAL && ensure_max_surf()) {
                                    wmMode = WM_MAX;
                                    wm_apply_max(&consoleWin, maxSurf, maxW, maxH, maxTop);
                                } else if (wmMode == WM_MAX) {
                                    wmMode = WM_NORMAL;
                                    wm_apply_normal(&consoleWin, &place,
                                                    normX, normY, normW, normH,
                                                    rzSurf, rzPitch);
                                }
                                comp.RaiseWindow(&consoleWin);
                                shortcutDirty = true;
                            } else if (fc && !fc->minimized) {
                                bool d = false;
                                wm_client_toggle_max(fc, fb_width, fb_height,
                                                     (int32_t)barH, &d);
                                comp.RaiseWindow(&fc->win);
                                wm_focus_immediate(fc->place.client_pid);
                                shortcutDirty |= d;
                            }
                        } else if (k == 'h' || k == 'H') {
                            /* 最小化焦点窗口：稍后 Ctrl+Alt+<窗口快捷键> 恢复时必须
                               回到最小化前的最大化状态。 */
                            WmClient* fc = wm_client_find_pid(press_focus_pid);
                            if (!fc && press_focus_pid == place.client_pid &&
                                wmMode != WM_MIN) {
                                wm_prior = wmMode;
                                wmMode = WM_MIN;
                                comp.SetVisible(&consoleWin, false);
                                press_focus_pid = 0;
                                wm_refocus();
                                shortcutDirty = true;
                            } else if (fc && !fc->minimized) {
                                wm_client_minimize(comp, fc);
                                if (press_focus_pid == fc->place.client_pid)
                                    press_focus_pid = 0;
                                wm_refocus();
                                shortcutDirty = true;
                            }
                        }
                    }
                }
                /* Linux 窗口键盘转发：焦点在 Linux 窗口时经 403 INPUT 投递；
                 * 对话框 / 开始菜单 / 任务视图 / 门禁独占期间不转发，避免泄漏。 */
                if (!g_dlg.open && !g_startOpen && !g_loginOpen && !g_tvOpen && !tvWasOpen)
                    linuxgui_keyboard(&ke);
                wmKbdCursor++;
            }
            if (wmKbdSlot >= 0) kbd_reader_setpos(wmKbd, wmKbdSlot, wmKbdCursor);
            wmShortcutDirty = shortcutDirty;
        }

        uint64_t now = rdtsc64();
        /* ---- 临时性能统计: 每 2s 打出循环速率 / 合成耗时 / 光标耗时 ---- */
        {
            ++pf_loops;
            if (pf_last_report == 0) pf_last_report = now;
            if (now - pf_last_report >= tsc_per_ms * 2000u) {
                uint64_t cc, cn, bc, bn, lm;
                comp_perf_take(&cc, &cn, &bc, &bn, &lm);
                const uint64_t el_ms = (now - pf_last_report) / tsc_per_ms;
                char pm[900];
                const long preq   = (long)syscall(32, 4, 0, 0, 0, 0, 0);
                const long pfire  = (long)syscall(32, 5, 0, 0, 0, 0, 0);
                const long pself  = (long)syscall(32, 6, 0, 0, 0, 0, 0);
                const long pipi   = (long)syscall(32, 7, 0, 0, 0, 0, 0);
                const long pcons  = (long)syscall(32, 8, 0, 0, 0, 0, 0);
                const long ptick  = (long)syscall(32, 9, 0, 0, 0, 0, 0);
                const long wcnt   = (long)syscall(32, 10, 0, 0, 0, 0, 0);
                const long wsum   = (long)syscall(32, 11, 0, 0, 0, 0, 0);
                const long wmax   = (long)syscall(32, 12, 0, 0, 0, 0, 0);
                const long icnt   = (long)syscall(32, 13, 0, 0, 0, 0, 0);
                const long isum   = (long)syscall(32, 14, 0, 0, 0, 0, 0);
                const long imax   = (long)syscall(32, 15, 0, 0, 0, 0, 0);
                const unsigned long long wavg_us =
                    (wcnt > 0 && tsc_per_ms)
                        ? (unsigned long long)((uint64_t)wsum / (uint64_t)wcnt) * 1000ull / tsc_per_ms
                        : 0ull;
                const unsigned long long wmax_us =
                    (wmax > 0 && tsc_per_ms)
                        ? (unsigned long long)wmax * 1000ull / tsc_per_ms
                        : 0ull;
                const unsigned long long iavg_us =
                    (icnt > 0 && tsc_per_ms)
                        ? (unsigned long long)((uint64_t)isum / (uint64_t)icnt) * 1000ull / tsc_per_ms
                        : 0ull;
                const unsigned long long imax_us =
                    (imax > 0 && tsc_per_ms)
                        ? (unsigned long long)imax * 1000ull / tsc_per_ms
                        : 0ull;
                const unsigned long long cln =
                    __atomic_load_n(&g_cursor_late_n, __ATOMIC_RELAXED);
                const unsigned long long cls =
                    __atomic_load_n(&g_cursor_late_sum, __ATOMIC_RELAXED);
                const unsigned long long clm =
                    __atomic_load_n(&g_cursor_late_max, __ATOMIC_RELAXED);
                const unsigned long long cavg_us =
                    (cln > 0 && tsc_per_ms)
                        ? (cls / cln) * 1000ull / tsc_per_ms
                        : 0ull;
                const unsigned long long cmax_us =
                    (clm > 0 && tsc_per_ms)
                        ? clm * 1000ull / tsc_per_ms
                        : 0ull;
                const unsigned long long csn =
                    __atomic_load_n(&g_cursor_sleep_n, __ATOMIC_RELAXED);
                const unsigned long long css =
                    __atomic_load_n(&g_cursor_sleep_sum, __ATOMIC_RELAXED);
                const unsigned long long csm =
                    __atomic_load_n(&g_cursor_sleep_max, __ATOMIC_RELAXED);
                const unsigned long long csavg_us =
                    (csn > 0 && tsc_per_ms) ? (css / csn) * 1000ull / tsc_per_ms : 0ull;
                const unsigned long long csmax_us =
                    (csm > 0 && tsc_per_ms) ? csm * 1000ull / tsc_per_ms : 0ull;
                const unsigned long long slow20 =
                    __atomic_load_n(&g_cursor_slow20, __ATOMIC_RELAXED);
                const unsigned long long slow50 =
                    __atomic_load_n(&g_cursor_slow50, __ATOMIC_RELAXED);
                const long tgc = (long)syscall(32, 19, 0, 0, 0, 0, 0);
                const long tgs = (long)syscall(32, 20, 0, 0, 0, 0, 0);
                const long tgm = (long)syscall(32, 21, 0, 0, 0, 0, 0);
                const unsigned long long tgavg_us =
                    (tgc > 0) ? (unsigned long long)(tgs / tgc) : 0ull;
                const unsigned long long tgmax_us =
                    (tgm > 0) ? (unsigned long long)tgm : 0ull;
                const long ssc = (long)syscall(32, 23, 0, 0, 0, 0, 0);
                unsigned long long sched_ctx = 0, sched_steal = 0, sched_steal_att = 0;
                unsigned long long sched_push = 0, sched_push_att = 0;
                unsigned long long runq[4] = {0, 0, 0, 0};
                for (int sc = 0; sc < 4; sc++) {
                    long sv = (long)syscall(32, 28, sc, 0, 0, 0, 0);
                    if (sv > 0) sched_ctx += (unsigned long long)sv;
                    sv = (long)syscall(32, 29, sc, 0, 0, 0, 0);
                    if (sv > 0) {
                        sched_steal += (unsigned long long)((unsigned long)sv >> 32);
                        sched_steal_att += (unsigned long long)((unsigned long)sv & 0xFFFFFFFFu);
                    }
                    sv = (long)syscall(32, 30, sc, 0, 0, 0, 0);
                    if (sv > 0) {
                        sched_push += (unsigned long long)((unsigned long)sv >> 32);
                        sched_push_att += (unsigned long long)((unsigned long)sv & 0xFFFFFFFFu);
                    }
                    sv = (long)syscall(32, 31, sc, 0, 0, 0, 0);
                    if (sv > 0) runq[sc] = (unsigned long long)((unsigned long)sv >> 32);
                }
                int pn = snprintf(pm, sizeof(pm),
                    "[perf] loops=%llu/s comp=%llu avg_us=%llu | cur=%llu avg_us=%llu lockfail=%llu preempt=%ld/%ld/%ld/%ld/%ld/%ld wake=%llu/%llu ipi=%llu/%llu cursor=%llu/%llu csleep=%llu/%llu slow=%llu/%llu tgap=%llu/%llu sslow=%ld sched=%llu/%llu:%llu/%llu:%llu runq=%llu,%llu,%llu,%llu\n",
                    (unsigned long long)(el_ms ? pf_loops * 1000ull / el_ms : 0),
                    (unsigned long long)cn,
                    (unsigned long long)(cn ? (cc * 1000ull / tsc_per_ms) / cn : 0),
                    (unsigned long long)bn,
                    (unsigned long long)(bn ? (bc * 1000ull / tsc_per_ms) / bn : 0),
                    (unsigned long long)lm, preq, pfire, pself, pipi, pcons, ptick,
                    wavg_us, wmax_us, iavg_us, imax_us, cavg_us, cmax_us,
                    csavg_us, csmax_us, slow20, slow50, tgavg_us, tgmax_us, ssc,
                    sched_ctx, sched_steal, sched_steal_att,
                    sched_push, sched_push_att,
                    runq[0], runq[1], runq[2], runq[3]);
                if (pn > 0) syscall(SYS_DBGSOUT, (uint64_t)pm, (uint64_t)pn, 0, 0, 0, 0);
                pf_loops = 0;
                pf_last_report = now;
            }
        }
        bool moved = (mx != prev_x || my != prev_y);
        /* 损伤行带 (本轮的局部合成区域, 半开区间 [dmg_y0, dmg_y1))。
           哨兵是 INF/-INF 表示"本轮还没有人申报损伤" —— 以前这里是 0,0,
           于是第一个申报者 (wm_clients_poll_output) 的 `top < *py0` 永远
           不成立, 带只能从屏幕顶端长出来, 局部合成因此比整屏还贵。所有
           申报点一律按 min/max 并入, 不再直接覆盖。 */
        int32_t dmg_y0 = 0x7FFFFFFF, dmg_y1 = -1;


        /* ------------------------------------------------------------------
           输入优先 (响应速度的核心): 鼠标位置一有新值就**立刻**贴上光标,
           这一步只是重贴 16x16 方块, 亚毫秒级。

           然后把"重活" (窗口交互、客户端轮询、整屏合成) 限速到 ~30Hz:
           实测重活一段要 10~33ms (合成 10~19ms + 交互/轮询 ~17ms), 如果每轮
           都跑, 鼠标采样就被拖到 30~260ms 一次 —— 手感就是"指针跟不上手"。
           限速后输入链路每轮都走, 采样间隔只取决于空转让出, 通常 1~3ms。
           ------------------------------------------------------------------ */
        /* ---- 鼠标投递给客户端 (P1) --------------------------------------
           **必须放在重活限速之前**: 主线程每轮都读一次鼠标共享页, 如果把
           这段放进 30Hz 重活循环, 两次点击之间的 press/release 可能落在
           同一个 33ms 采样窗口内被合并 —— 双击的第二个按下沿就丢了
           (实测 M2 门禁 2/6 假失败)。这里只在位置/按键**变化**时才写
           协议页, 每轮只是几次整数比较, 开销可忽略。
           坐标由 wm_client_push_mouse() 换算成 content-local; 客户端轮询
           协议页 [16] mouse_seq 取事件。不广播: 其它窗口收不到不属于自己的点击。 */
        {
            static int32_t  lastMx = -1, lastMy = -1;
            static uint32_t lastBtn = 0xFFFFFFFFu;
            static uint64_t lastMlog = 0;
            const uint32_t btn = (uint32_t)((ml ? 1u : 0u) | (mr ? 2u : 0u) |
                                            (p->middle ? 4u : 0u));
            WmClient* mc = g_tvOpen ? nullptr : wm_client_hit(mx, my);
            if (g_tvOpen) {
                lastMx = -1; lastMy = -1; lastBtn = 0xFFFFFFFFu;
            } else if (!mc) {
                lastMx = -1; lastMy = -1; lastBtn = 0xFFFFFFFFu;
            } else if (mx != lastMx || my != lastMy || btn != lastBtn) {
                const bool btnEdge = (btn != lastBtn);
                lastMx = mx; lastMy = my; lastBtn = btn;
                if (linuxgui_is_linux(mc)) {
                    /* Linux 窗口：内容事件走 403 INPUT 桥（无协议页鼠标槽）。 */
                    linuxgui_mouse(mc, mx, my, btn, 0u);
                } else if (wm_client_push_mouse(mc, mx, my, btn)) {
                    /* 串口打点: 按键沿必打 (门禁用), 纯移动最多 2 Hz, 免得刷屏。 */
                    if (btnEdge || now - lastMlog >= tsc_per_ms * 500u) {
                        char mm[112];
                        int mn = snprintf(mm, sizeof(mm),
                                          "[wm] mouse->client pid=%llu x=%d y=%d btn=%u\n",
                                          (unsigned long long)mc->place.client_pid,
                                          (int)(mx - mc->bodyX),
                                          (int)(my - mc->bodyY - (int32_t)SKYWIN_TITLE_H),
                                          (unsigned)btn);
                        if (mn > 0)
                            syscall(SYS_DBGSOUT, (uint64_t)mm, (uint64_t)mn, 0, 0, 0, 0);
                        lastMlog = now;
                    }
                }
            }
        }

        /* 光标由 CursorThreadEntry 独立线程贴图 (见上面的说明), 主线程不再做,
           这样即使本轮重活跑了几十毫秒, 指针也是跟手的。
           重活限速放在鼠标投递**之后**: 输入事件已经先被采走, 不会被合并。 */
        {
            static uint64_t last_heavy;
            static uint64_t last_frame_compose = 0;
            /* 输入即上屏: 任意客户端刚提交新帧 (OUT_SEQ 变化) 时本轮
               跳过 30Hz 限速直接走完合成, 打完字不必等下一轮重活。
               16ms 冷却把连续渲染客户端 (DOOM) 的新帧合成为 ~60Hz 上限,
               避免重活占满 CPU 又把鼠标采样拖涩。 */
            bool clientFrame = wm_clients_new_frame() != 0;
            if (linuxgui_has_new_frame()) clientFrame = true;
            if (place.proto) {
                uint64_t cs = *(volatile uint64_t*)(place.proto +
                                                    SKYWIN_PROTO_OUT_SEQ * 8u);
                if (cs != last_client_seq) clientFrame = true;
            }
            if (clientFrame &&
                now - last_frame_compose < 16ull * (uint64_t)tsc_per_ms)
                clientFrame = false;
            if (last_heavy && now - last_heavy < scene_gap && !clientFrame) {
                /* 让出 CPU 等下一轮重活窗口。
                   注意: 这里**不能**换成 SYSCALL_SLEEP_MS —— QEMU 实测该
                   内核的 Sleep 对 1~2ms 的短睡眠不会按时唤醒, 桌面主循环
                   会整体睡死 (loops 归零, DOOM 停在某一帧), 且因线程处于
                   睡眠态不触发 STALL WATCHDOG, 极难定位。
                   yield 虽然空转, 但绝不会丢唤醒。 */
                sys_yield();
                continue;
            }
            if (clientFrame) last_frame_compose = now;
            last_heavy = now;
        }

        /* ---- 开始菜单 hover 高亮 (鼠标可用性) ----------------------------
           菜单打开时, 指针停在哪个条目上就把选中项移过去 —— 键盘 Up/Down
           仍然可用, 两者共用 g_startSel。 */
        if (g_startOpen && !g_startAbout && ml == 0) {
            const int hover = start_item_at(mx, my, scrH, (uint32_t)barH);
            if (hover >= 0 && hover != g_startSel) {
                g_startSel = hover;
                start_menu_repaint();
                wmShortcutDirty = true;
            }
        }
        /* 对话框列表/按钮 hover 与右上角关闭按钮 hover：只改视觉态，
           不再用悬停偷偷移动键盘选中项（Win11 的 hover 与 selection 分离）。 */
        if (g_dlg.open && !g_dlg.dragging && !g_dlg.scrolling && ml == 0) {
            const int hover = dlg_item_at(mx, my);
            const bool closeH = dlg_close_hit(mx, my) != 0;
            if (hover != g_dlg.hover_item || closeH != g_dlg.hover_close) {
                g_dlg.hover_item = hover;
                g_dlg.hover_close = closeH;
                dlg_paint();
                comp.ForceFullCompose();
                wmShortcutDirty = true;
            }
            /* 任务视图卡片 hover 高亮（只改视觉态，与选中/点击分离）。 */
            if (g_tvOpen && ml == 0)
                tv_hover(mx, my);
        }


        /* ==================== Window-manager interaction ==================== */
        const bool leftDown = (ml != 0);
        const int32_t th = (int32_t)SKYWIN_TITLE_H;

        /* Current BODY rectangle on screen (the visible rect). */
        int32_t bx, by, bw, bh;
        if (wmMode == WM_MAX) { bx = 0; by = maxTop; bw = (int32_t)maxW; bh = (int32_t)maxH; }
        else { bx = (int32_t)normX + M; by = (int32_t)normY + M;
               bw = (int32_t)normW;   bh = (int32_t)normH; }

        /* taskbar app-pill hit rectangle (matches wm_draw_taskbar layout) */
        const int32_t tbY0 = fb_height - (int32_t)barH + 7;
        const int32_t tbH  = (int32_t)barH - 14;
        auto inBox = [&](int32_t x0, int32_t y0, int32_t ww, int32_t hh) {
            return mx >= x0 && mx < x0 + ww && my >= y0 && my < y0 + hh;
        };
        /* ---- cursor shape: resize glyphs over (or dragging) an edge band -- */
        {
            uint32_t want = SKY_CURSOR_ARROW;
            if (clientResizing && rzClient)
                want = cursor_shape_for(rzClient->rzDir);
            else if (resizing)
                want = cursor_shape_for(rzDir);
            else if (!leftDown) {
                uint8_t d = 0;
                if (wm_client_edge_at(mx, my, &d) && d) {
                    want = cursor_shape_for(d);
                } else if (wmMode == WM_NORMAL && consoleLayer) {
                    const int32_t OUT = 4, RB = (int32_t)SKYWIN_RESIZE_BORDER;
                    bool spanX = mx >= bx - OUT && mx < bx + bw + OUT;
                    bool spanY = my >= by - OUT && my < by + bh + OUT;
                    uint8_t cd = 0;
                    if (spanY && (mx - bx) >= -OUT && (mx - bx) < RB)      cd |= 1;
                    if (spanY && (bx + bw - 1 - mx) >= -OUT &&
                                 (bx + bw - 1 - mx) < RB)                  cd |= 2;
                    if (spanX && (my - by) >= -OUT && (my - by) < RB)      cd |= 4;
                    if (spanX && (by + bh - 1 - my) >= -OUT &&
                                 (by + bh - 1 - my) < RB)                  cd |= 8;
                    if (cd) want = cursor_shape_for(cd);
                }
            }
            comp.SetCursorShape(want);
        }

        bool wmDirty = wmShortcutDirty || g_forceDirty;
        g_forceDirty = false;
        if (g_requestLogout) {
            g_requestLogout = false;
            login_logout();
        }

        if (leftDown && !prevLeft) {                 /* press edge: classify  */
            pressHit = 0; rzDir = 0;

            if (g_loginOpen) {
                /* 门禁模态：点击全部交给门禁，不穿透到下面的外壳/客户端。 */
                login_press(mx, my);
            } else if (g_tvOpen) {
                /* 任务视图模态：点击全部交给 TV，不穿透到任务栏/窗口/客户端。 */
                if (tv_btn_hit(mx, my, scrH, (uint32_t)barH)) {
                    pressHit = 12;                  /* release 时 toggle */
                } else {
                    tv_press(mx, my);
                    pressHit = 13;
                }
            } else {
            /* 模态对话框最优先：打开期间任何点击都由它独占，外面的点击
               直接吞掉，不穿透到开始菜单/任务栏/其它窗口。 */
            bool dlgClaim = false;
            if (g_dlg.open) {
                dlgClaim = true;
                pressHit = 11;
                g_dlg.pressed_item = false;
                g_dlg.press_close = false;
                g_dlg.dragging = false;
                g_dlg.scrolling = false;
                if (dlg_close_hit(mx, my)) {
                    g_dlg.press_close = true;
                    dlg_paint();
                    comp.ForceFullCompose();
                    wmDirty = true;
                } else if (dlg_search_clear_hit(mx, my)) {
                    g_dlg.query[0] = '\0';
                    g_dlg.sel = 0;
                    g_dlg.scroll = 0;
                    g_dlg.hover_item = -1;
                    dlg_rebuild_filter();
                    dlg_log_search();
                    dlg_paint();
                    comp.ForceFullCompose();
                    wmDirty = true;
                } else {
                    bool onThumb = false;
                    int32_t sx = 0, sy = 0, sw = 0, sh = 0, ty = 0, th = 0;
                    if (dlg_scrollbar_hit(mx, my, &onThumb) &&
                        dlg_scrollbar_geom(&sx, &sy, &sw, &sh, &ty, &th)) {
                        g_dlg.scrolling = true;
                        g_dlg.scroll_grab = onThumb ? (my - ty) : (th / 2);
                        dlg_scrollbar_drag_to(my);
                        dlg_paint();
                        comp.ForceFullCompose();
                        wmDirty = true;
                    } else {
                        const int idx = dlg_item_at(mx, my);
                        if (idx >= 0) {
                            g_dlg.pressed_item = true;
                            g_dlg.press_item = idx;
                            g_dlg.sel = idx;
                            g_dlg.hover_item = idx;
                            dlg_visible_sel();
                            dlg_paint();
                            comp.ForceFullCompose();
                            wmDirty = true;
                        } else if (my >= g_dlg.body_y &&
                                   my < g_dlg.body_y + th &&
                                   mx >= g_dlg.body_x &&
                                   mx < g_dlg.body_x + g_dlg.body_w) {
                            g_dlg.dragging = true;
                            g_dlg.grab_x = mx - g_dlg.body_x;
                            g_dlg.grab_y = my - g_dlg.body_y;
                        }
                    }
                }
            }

            /* 开始按钮 / 开始菜单优先于一切窗口命中测试：菜单是最高 z 的
               overlay，点菜单外部只用于关闭，不穿透到下层窗口。 */
            bool startClaim = false;
            if (dlgClaim) {
                startClaim = true;           /* 吞掉，不进入其它分支 */
            } else if (start_btn_hit(mx, my, scrH, (uint32_t)barH)) {
                pressHit = 10;                   /* release 时 toggle */
                startClaim = true;
            } else if (tv_btn_hit(mx, my, scrH, (uint32_t)barH)) {
                pressHit = 12;                   /* release 时 toggle TV */
                startClaim = true;
            } else if (g_startOpen) {
                int32_t sx = 0, sy = 0;
                start_menu_geom(scrH, (uint32_t)barH, &sx, &sy);
                if (mx >= sx && mx < sx + (int32_t)SKY_START_MENU_W &&
                    my >= sy && my < sy + (int32_t)SKY_START_MENU_H) {
                    pressHit = 9;
                    g_startPressIdx = start_item_at(mx, my, scrH,
                                                    (uint32_t)barH);
                } else {
                    start_menu_close();
                    pressHit = 8;                /* 吞掉本次点击 */
                    wmDirty = true;
                }
                startClaim = true;
            }

            /* ---- topmost-window hit test --------------------------------
               Every window (console + generic clients) sits on its own
               auto-created layer, so stacking order == layer z. Whichever
               covering window has the HIGHEST z owns the press; a press on
               the visible top window is never stolen from underneath. */
            WmClient* cTop = wm_client_hit(mx, my);

            /* Console grab region = body plus a few px outside (the resize
               band below reaches over the shadow, corners included). */
            const int32_t OUT = 4;
            bool inConsole = (wmMode == WM_NORMAL || wmMode == WM_MAX) &&
                             consoleLayer != nullptr &&
                             mx >= bx - OUT && mx < bx + bw + OUT &&
                             my >= by - OUT && my < by + bh + OUT;
            bool consoleTop = inConsole &&
                              (!cTop || consoleLayer->z >= cTop->layer->z);

            if (!startClaim && consoleTop) {
                /* Win11 click-to-front: a press anywhere on the body (caption,
                   border band or content) raises it above every other window. */
                comp.RaiseWindow(&consoleWin);

                int32_t minL, minW, maxL, maxW2, closeL, closeW;
                SkyCtrlRect(bw, 0, &minL, &minW);
                SkyCtrlRect(bw, 1, &maxL, &maxW2);
                SkyCtrlRect(bw, 2, &closeL, &closeW);
                if      (inBox(bx + closeL, by, closeW, th)) pressHit = 4;
                else if (inBox(bx + maxL,   by, maxW2, th))  pressHit = 3;
                else if (inBox(bx + minL,   by, minW, th))   pressHit = 2;
                else if (wmMode == WM_NORMAL) {
                    /* edge/corner resize band takes precedence over caption  */
                    int32_t dL = mx - bx, dR = bx + bw - 1 - mx;
                    int32_t dT = my - by, dB = by + bh - 1 - my;
                    const int32_t RB = (int32_t)SKYWIN_RESIZE_BORDER;
                    bool spanX = mx >= bx - OUT && mx < bx + bw + OUT;
                    bool spanY = my >= by - OUT && my < by + bh + OUT;
                    bool onL = spanY && dL >= -OUT && dL < RB;
                    bool onR = spanY && dR >= -OUT && dR < RB;
                    bool onT = spanX && dT >= -OUT && dT < RB;
                    bool onB = spanX && dB >= -OUT && dB < RB;
                    if (onL || onR || onT || onB) {
                        rzDir = (uint8_t)((onL?1:0)|(onR?2:0)|(onT?4:0)|(onB?8:0));
                        pressHit = 6;
                        resizing = true;
                        rsX = (int32_t)normX; rsY = (int32_t)normY;
                        rsW = (int32_t)normW; rsH = (int32_t)normH;
                        rsMX = mx; rsMY = my;
                        last_chrome = 0;         /* repaint immediately   */
                    } else if (inBox(bx, by, bw, th)) {
                        pressHit = 1;            /* caption empty area    */
                        /* 点中 Console 标题栏: 抬到所有客户端之上并抢焦点 */
                        press_focus_pid = place.client_pid;
                        comp.RaiseWindow(&consoleWin);
                        dragging = true;
                        grabDX = mx - (int32_t)normX;
                        grabDY = my - (int32_t)normY;
                    }
                }
                /* Plain content press only raised the window; claim it so it
                   cannot fall through to the taskbar. */
                if (pressHit == 0 && mx >= bx && mx < bx + bw &&
                                        my >= by && my < by + bh)
                    pressHit = 8;
                /* 按下（caption/内容/按钮/缩放带任一处）= 立即置顶 + 抢键盘焦点，
                   不再等下一帧 wm_refocus。 */
                wm_focus_immediate(place.client_pid);
            } else if (!startClaim && cTop) {
                /* Generic client press: raise + arm close/drag — all client
                   interaction lives in wm_client.cpp (the old notepad
                   special cases pressHit 7 / 9 used to be inline here).
                   The edge/corner resize band wins over the caption, exactly
                   like the console window. */
                uint8_t dir = 0;
                WmClient* rz = wm_client_edge_at(mx, my, &dir);
                if (rz && dir) {
                    wm_client_resize_begin(rz, mx, my, dir);
                    clientResizing = true;
                    rzClient = rz;
                    /* 按在缩放带也是"按下该窗口": 置顶 + 立即抢焦点。 */
                    comp.RaiseWindow(&rz->win);
                    wm_focus_immediate(rz->place.client_pid);
                } else {
                    wm_client_press(comp, cTop, mx, my);
                    /* 按下客户端窗口 = 切到它: 置顶 + 立即接管键盘。
                       不这样做的话键盘只按 z 序走, 点哪个窗口都换不了焦点。 */
                    if (cTop) {
                        comp.RaiseWindow(&cTop->win);
                        wm_focus_immediate(cTop->place.client_pid);
                    }
                }
            }

            if (pressHit == 0 && !wm_client_pressed()) {
                if (g_sky_policy.shell == SKY_SHELL_MACOS) {
                    /* macOS 形态：命中底部 Dock 的图标（id 语义与
                       Windows 任务栏 pill 一致：0=Console，>0=客户端顺序）。 */
                    const int appState = (wmMode == WM_CLOSED) ? 2
                                       : ((wmMode == WM_MIN) ? 1 : 0);
                    const int did = dock_item_at(mx, my, scrW, scrH, appState);
                    if (did >= 0) { pressHit = 5; tbPressId = did; }
                } else if (my >= tbY0 && my < tbY0 + tbH) {
                    /* Hit whichever taskbar pill (console + generic clients)
                       is under the pointer; record its window id for release. */
                    TBRect tr[12];
                    int nt = tb_layout(tr, 12, wmMode == WM_CLOSED, wmMode == WM_MIN,
                                       console_font(),
                                       (int32_t)scrW - TB_LEFT_MARGIN - SKY_TRAY_RESERVE);
                    for (int i = 0; i < nt; i++)
                        if (mx >= tr[i].x && mx < tr[i].x + tr[i].w) {
                            pressHit = 5; tbPressId = tr[i].id; break;
                        }
                }
            }
            /* 命中底栏条目：启动拖拽判定状态机（阈值内松手仍按点击处理）。 */
            if (pressHit == 5) {
                if (!g_shellDragInit) {
                    SkyDragInit(&g_shellDrag);
                    g_shellDragInit = true;
                }
                const bool mac = (g_sky_policy.shell == SKY_SHELL_MACOS);
                const int appState = (wmMode == WM_CLOSED) ? 2
                                   : ((wmMode == WM_MIN) ? 1 : 0);
                SkyDragEntry de[SKY_DRAG_ENT_MAX];
                int dn = mac
                    ? dock_drag_entries(de, SKY_DRAG_ENT_MAX, scrW, scrH, appState)
                    : tb_drag_entries(de, SKY_DRAG_ENT_MAX, wmMode == WM_CLOSED,
                                      wmMode == WM_MIN, console_font(),
                                      (int32_t)scrW - TB_LEFT_MARGIN - SKY_TRAY_RESERVE);
                const char* ptitle = "";
                for (int i = 0; i < dn; i++)
                    if (de[i].id == tbPressId) { ptitle = de[i].title; break; }
                SkyDragSetEntries(&g_shellDrag, de, dn);
                SkyDragBegin(&g_shellDrag,
                             mac ? SKY_DRAG_HOST_DOCK : SKY_DRAG_HOST_TASKBAR,
                             tbPressId, ptitle, mx, my);
                SkyPolicyOrderKey(ptitle, g_shellDragKey, sizeof(g_shellDragKey));
                g_shellDragHost = mac ? 1 : 0;
                g_shellDragActive = false;
                g_shellDragBeginLogged = false;
                g_shellDragTo = -1;
                g_shellDragSnap = -1;
            }
            }
        }

        if (leftDown && pressHit == 5 && g_shellDragInit) {
            const bool mac = (g_sky_policy.shell == SKY_SHELL_MACOS);
            const int appState = (wmMode == WM_CLOSED) ? 2
                               : ((wmMode == WM_MIN) ? 1 : 0);
            SkyDragEntry de[SKY_DRAG_ENT_MAX];
            int dn = mac
                ? dock_drag_entries(de, SKY_DRAG_ENT_MAX, scrW, scrH, appState)
                : tb_drag_entries(de, SKY_DRAG_ENT_MAX, wmMode == WM_CLOSED,
                                  wmMode == WM_MIN, console_font(),
                                  (int32_t)scrW - TB_LEFT_MARGIN - SKY_TRAY_RESERVE);
            SkyDragSetEntries(&g_shellDrag, de, dn);
            const int curPos = (g_sky_policy.bar_pos == SKY_BAR_TOP)
                             ? SKY_SNAP_TOP : SKY_SNAP_BOTTOM;
            SkyDragResult dr = SkyDragUpdate(&g_shellDrag, mx, my, (int32_t)scrH, curPos);
            if (dr.cancelled) {
                SkyDragCancel(&g_shellDrag);
                g_shellDragActive = false;
            } else if (dr.active) {
                g_shellDragActive = true;
                g_shellDragTo = dr.to_slot;
                g_shellDragSnap = dr.snap;
                if (!g_shellDragBeginLogged) {
                    shell_serial("[shell] drag begin\n");
                    g_shellDragBeginLogged = true;
                }
                comp.ForceFullCompose();
                wmDirty = true;
            } else {
                g_shellDragActive = false;
            }
        }

        if (leftDown && dragging && wmMode == WM_NORMAL) {       /* caption move */
            int32_t nx = mx - grabDX, ny = my - grabDY;
            const int32_t xLo = -((int32_t)normW + 2 * M - 120);
            const int32_t xHi = fb_width  - 120;
            const int32_t yLo = -M;
            const int32_t yHi = fb_height - (int32_t)barH - th - M;
            if (nx < xLo) { nx = xLo; }
            if (nx > xHi) { nx = xHi; }
            if (ny < yLo) { ny = yLo; }
            if (ny > yHi) { ny = yHi; }
            normX = (uint32_t)nx; normY = (uint32_t)ny;
            comp.MoveWindow(&consoleWin, normX, normY);
        }

        if (leftDown && g_dlg.open && g_dlg.dragging)
            dlg_move_to(comp, mx - g_dlg.grab_x, my - g_dlg.grab_y,
                        fb_width, fb_height);

        if (leftDown && g_dlg.open && g_dlg.scrolling) {
            dlg_scrollbar_drag_to(my);
            comp.ForceFullCompose();
            wmDirty = true;
        }

        /* Generic client caption drags — one shared path for every spawned
           app (replaces the notepad-only noteDrag block). */
        if (leftDown && !g_dlg.open)
            wm_client_drag_all(comp, mx, my, fb_width, fb_height, (int32_t)barH);

        /* Generic-client edge/corner resize (same 8 directions as the
           console). Rate-limited by the caller's compose cadence. */
        if (leftDown && clientResizing && rzClient) {
            bool dirty = false;
            wm_client_resize_drag(rzClient, mx, my, fb_width, fb_height,
                                  (int32_t)barH, &dirty);
            if (dirty) { comp.Compose(); last_scene = now; }
        }

        if (leftDown && resizing && wmMode == WM_NORMAL) {      /* edge resize */
            int32_t dx = mx - rsMX, dy = my - rsMY;
            int32_t nw = rsW, nh = rsH, nx = rsX, ny = rsY;
            if (rzDir & 2) nw = rsW + dx;                       /* right      */
            if (rzDir & 8) nh = rsH + dy;                       /* bottom     */
            if (rzDir & 1) { nw = rsW - dx; nx = rsX + dx; }    /* left       */
            if (rzDir & 4) { nh = rsH - dy; ny = rsY + dy; }    /* top        */
            const int32_t minW = (int32_t)SKYWIN_MIN_W, minH = (int32_t)SKYWIN_MIN_H;
            if (nw < minW) { if (rzDir & 1) nx -= (minW - nw); nw = minW; }
            if (nh < minH) { if (rzDir & 4) ny -= (minH - nh); nh = minH; }
            if (nw > (int32_t)maxW) nw = (int32_t)maxW;
            if (nh > (int32_t)maxH) nh = (int32_t)maxH;
            if (nx < -M) { nw += (nx + M); nx = -M; if (nw < minW) nw = minW; }
            if (ny < -M) { nh += (ny + M); ny = -M; if (nh < minH) nh = minH; }

            normX = (uint32_t)nx; normY = (uint32_t)ny;
            normW = (uint32_t)nw; normH = (uint32_t)nh;
            if (!rzSurf)
                rzSurf = (uint32_t*)malloc((size_t)rzPitch * rzCapRows * sizeof(uint32_t));
            /* Repaint at a bounded rate; the pointer overlay still runs at
               its own 60 Hz, so the hand never stutters between resizes. */
            if (rzSurf && place.desk_surf &&
                (now - last_chrome >= chrome_gap || last_chrome == 0)) {
                wm_paint_chrome_live(rzSurf, rzPitch, nw, nh,
                                     (const uint32_t*)place.desk_surf);
                wm_apply_normal(&consoleWin, &place, normX, normY, normW, normH,
                                rzSurf, rzPitch);
                last_chrome = now;
                comp.Compose();
                last_scene = now;
            }
        }

        if (!leftDown && prevLeft) {                 /* release edge: action  */
            bool fire = false;
            if (pressHit == 11 && g_dlg.open) {
                /* 对话框点击收尾：关闭按钮 / 列表项都要求按下与释放落在
                   同一目标上；拖过标题栏松手不算点击。 */
                if (g_dlg.press_close && dlg_close_hit(mx, my)) {
                    g_dlg.press_close = false;
                    dlg_close(comp, -1, "close-button");
                    wmDirty = true;
                } else if (g_dlg.pressed_item) {
                    const int idx = dlg_item_at(mx, my);
                    g_dlg.pressed_item = false;
                    if (idx >= 0 && idx == g_dlg.press_item) {
                        dlg_close(comp, dlg_result_for_view(idx), "click");
                        wmDirty = true;
                    } else {
                        dlg_paint();
                        comp.ForceFullCompose();
                        wmDirty = true;
                    }
                } else if (g_dlg.press_close) {
                    g_dlg.press_close = false;
                    dlg_paint();
                    comp.ForceFullCompose();
                    wmDirty = true;
                }
                g_dlg.dragging = false;
                g_dlg.scrolling = false;
                pressHit = 0;
            } else if (pressHit == 10) {
                /* 开始按钮：释放仍在同一按钮上才 toggle。 */
                fire = start_btn_hit(mx, my, scrH, (uint32_t)barH);
            } else if (pressHit == 12) {
                /* TV 按钮：释放仍在同一按钮上才 toggle。 */
                fire = tv_btn_hit(mx, my, scrH, (uint32_t)barH);
            } else if (pressHit == 13) {
                /* TV 卡片/遮罩：释放交给 TV 收尾，不进入下面的窗口/客户端。 */
                tv_release(mx, my);
                pressHit = 0;
            } else if (pressHit == 9) {
                /* 菜单项：按下与释放必须落在同一项上，避免拖动误启动应用。 */
                const int idx = start_item_at(mx, my, scrH, (uint32_t)barH);
                fire = (idx >= 0 && idx == g_startPressIdx);
            } else if (pressHit >= 2 && pressHit <= 4 &&
                (wmMode == WM_NORMAL || wmMode == WM_MAX)) {
                int32_t lx = 0, lw = 0;
                SkyCtrlRect(bw, pressHit - 2, &lx, &lw);
                fire = inBox(bx + lx, by, lw, th);
            } else if (pressHit == 5) {
                bool dragHandled = false;
                if (g_shellDragInit) {
                    const bool mac = (g_sky_policy.shell == SKY_SHELL_MACOS);
                    const int appState = (wmMode == WM_CLOSED) ? 2
                                       : ((wmMode == WM_MIN) ? 1 : 0);
                    SkyDragEntry de[SKY_DRAG_ENT_MAX];
                    int dn = mac
                        ? dock_drag_entries(de, SKY_DRAG_ENT_MAX, scrW, scrH, appState)
                        : tb_drag_entries(de, SKY_DRAG_ENT_MAX, wmMode == WM_CLOSED,
                                          wmMode == WM_MIN, console_font(),
                                          (int32_t)scrW - TB_LEFT_MARGIN - SKY_TRAY_RESERVE);
                    SkyDragSetEntries(&g_shellDrag, de, dn);
                    const int curPos = (g_sky_policy.bar_pos == SKY_BAR_TOP)
                                     ? SKY_SNAP_TOP : SKY_SNAP_BOTTOM;
                    SkyDragResult dr = SkyDragEnd(&g_shellDrag, mx, my,
                                                  (int32_t)scrH, curPos);
                    g_shellDragActive = false;
                    g_shellDragTo = -1;
                    g_shellDragSnap = -1;
                    if (dr.cancelled) {
                        shell_serial("[shell] drag cancel\n");
                        dragHandled = true;
                        comp.ForceFullCompose();
                        wmDirty = true;
                    } else if (dr.active) {
                        if (!g_shellDragBeginLogged) {
                            shell_serial("[shell] drag begin\n");
                            g_shellDragBeginLogged = true;
                        }
                        dragHandled = true;
                        bool orderChanged = false;
                        if (dr.from_slot >= 0 && dr.to_slot >= 0 &&
                            dr.from_slot != dr.to_slot && g_shellDragKey[0]) {
                            char keys[SKY_DRAG_ENT_MAX][SKY_POLICY_KEY_MAX];
                            const char* ptrs[SKY_DRAG_ENT_MAX];
                            int kn = 0;
                            for (int i = 0; i < dn && kn < SKY_DRAG_ENT_MAX; i++) {
                                SkyPolicyOrderKey(de[i].title, keys[kn], sizeof(keys[0]));
                                ptrs[kn] = keys[kn];
                                kn++;
                            }
                            if (kn > 0) {
                                SkyPolicyOrderCommitDrag(ptrs, kn, g_shellDragKey,
                                                         dr.to_slot);
                                SkyPolicySaveShellCfg(NULL);
                                char msg[128];
                                int k = snprintf(msg, sizeof(msg),
                                    "[shell] reorder id=%d from=%d to=%d\n",
                                    tbPressId, dr.from_slot, dr.to_slot);
                                if (k > 0) syscall(SYS_DBGSOUT, (uint64_t)msg,
                                                   (uint64_t)k, 0, 0, 0, 0);
                                orderChanged = true;
                            }
                        }
                        if (g_shellDragHost == 0 &&
                            (dr.snap == SKY_SNAP_TOP || dr.snap == SKY_SNAP_BOTTOM)) {
                            const int newpos = (dr.snap == SKY_SNAP_TOP)
                                             ? SKY_BAR_TOP : SKY_BAR_BOTTOM;
                            if ((int)g_sky_policy.bar_pos != newpos) {
                                g_sky_policy.bar_pos = (SkyBarPos)newpos;
                                g_sky_persist.has_bar_pos = 1;
                                g_sky_persist.bar_pos = (int32_t)newpos;
                                SkyPolicySaveShellCfg(NULL);
                                char msg[64];
                                int k = snprintf(msg, sizeof(msg),
                                    "[shell] bar_pos=%s saved\n",
                                    newpos == SKY_BAR_TOP ? "top" : "bottom");
                                if (k > 0) syscall(SYS_DBGSOUT, (uint64_t)msg,
                                                   (uint64_t)k, 0, 0, 0, 0);
                                barH = SkyPolicyWorkBottom((int32_t)scrH);
                                maxH = scrH - (uint32_t)barH - (uint32_t)SkyPolicyWorkTop();
                                maxTop = SkyPolicyWorkTop();
                                shell_sync_clean();
                                apply_dyn_rows();
                                {
                                    WmDateTime dDT;
                                    bool dHave = wm_read_datetime(&dDT);
                                    shell_redraw((wmMode == WM_CLOSED) ? 2
                                                 : ((wmMode == WM_MIN) ? 1 : 0),
                                                 &dDT, dHave);
                                }
                                if (consoleLayer && wmMode == WM_MAX && ensure_max_surf())
                                    wm_apply_max(&consoleWin, maxSurf, maxW, maxH, maxTop);
                                repaint_console_chrome();
                                const int nc = wm_client_count();
                                for (int ci = 0; ci < nc; ci++) {
                                    WmClient* wc = wm_client_by_order(ci);
                                    if (!wc) continue;
                                    bool cd = false;
                                    wm_client_apply_policy(wc, fb_width, fb_height,
                                                           (int32_t)barH, &cd);
                                    if (cd) wmDirty = true;
                                    wm_client_repaint_chrome(wc, &wmDirty);
                                }
                                dmg_y0 = 0;
                                dmg_y1 = (int32_t)fb_height;
                            }
                        }
                        if (orderChanged) {
                            WmDateTime dDT;
                            bool dHave = wm_read_datetime(&dDT);
                            shell_redraw((wmMode == WM_CLOSED) ? 2
                                         : ((wmMode == WM_MIN) ? 1 : 0),
                                         &dDT, dHave);
                        }
                        comp.ForceFullCompose();
                        wmDirty = true;
                    } else {
                        /* 未越阈值：按普通点击处理（释放仍在同一药丸/图标上）。 */
                        if (mac) {
                            const int did = dock_item_at(mx, my, scrW, scrH, appState);
                            fire = (did >= 0 && did == tbPressId);
                        } else {
                            TBRect tr[12];
                            int nt = tb_layout(tr, 12, wmMode == WM_CLOSED,
                                               wmMode == WM_MIN, console_font(),
                                               (int32_t)scrW - TB_LEFT_MARGIN - SKY_TRAY_RESERVE);
                            for (int i = 0; i < nt; i++)
                                if (tr[i].id == tbPressId && mx >= tr[i].x &&
                                    mx < tr[i].x + tr[i].w &&
                                    my >= tbY0 && my < tbY0 + tbH)
                                    fire = true;
                        }
                    }
                } else {
                    /* 状态机未初始化（不应发生）：沿用旧的同条目释放判定。 */
                    if (g_sky_policy.shell == SKY_SHELL_MACOS) {
                        const int appState = (wmMode == WM_CLOSED) ? 2
                                           : ((wmMode == WM_MIN) ? 1 : 0);
                        const int did = dock_item_at(mx, my, scrW, scrH, appState);
                        fire = (did >= 0 && did == tbPressId);
                    } else {
                        TBRect tr[12];
                        int nt = tb_layout(tr, 12, wmMode == WM_CLOSED, wmMode == WM_MIN,
                                           console_font(),
                                           (int32_t)scrW - TB_LEFT_MARGIN - SKY_TRAY_RESERVE);
                        for (int i = 0; i < nt; i++)
                            if (tr[i].id == tbPressId && mx >= tr[i].x &&
                                mx < tr[i].x + tr[i].w && my >= tbY0 && my < tbY0 + tbH)
                                fire = true;
                    }
                }
                (void)dragHandled;
            }

            /* Generic-client release (old pressHit 7/9): fire an armed close
               button only if the release is still inside it; every armed
               client drag ends here as well. Runs between Compose() frames,
               so the unregister/kill inside is worker-park safe. */
            bool relDirty = false;
            if (pressHit != 13)
                wm_client_release(comp, mx, my, fb_width, fb_height,
                                  (int32_t)barH, &relDirty);
            if (relDirty) wmDirty = true;
            /* 客户端 close/minimize 之后: 若显式焦点窗口已不可见(被关/被最小化),
               立即转移焦点到最高可见窗口, 不等下一轮 wm_refocus。 */
            if (press_focus_pid != 0 && !wm_pid_focusable(press_focus_pid)) {
                press_focus_pid = 0;
                wm_refocus();
            }

            /* Finish a generic-client resize: repaint the real chrome once at
               the release geometry (the drag only showed a flat preview). */
            if (clientResizing && rzClient) {
                bool dirty = false;
                wm_client_resize_end(rzClient, fb_width, fb_height,
                                     (int32_t)barH, &dirty);
                if (dirty) wmDirty = true;
            }
            clientResizing = false;
            rzClient = nullptr;

            /* Finish a live resize at the exact release geometry. */
            if (resizing) {
                if (!rzSurf)
                    rzSurf = (uint32_t*)malloc((size_t)rzPitch * rzCapRows * sizeof(uint32_t));
                if (rzSurf && place.desk_surf) {
                    wm_rebuild_resize(rzSurf, rzPitch, (int32_t)normW, (int32_t)normH,
                                      (const uint32_t*)place.desk_surf);
                    wm_apply_normal(&consoleWin, &place, normX, normY, normW, normH,
                                    rzSurf, rzPitch);
                    wmDirty = true;
                }
            }
            dragging = false;
            resizing = false;

            if (fire) {
                WmDateTime fireDT;
                bool haveDT = wm_read_datetime(&fireDT);
                int tbState = (wmMode == WM_MIN) ? 1 : 0;
                if (pressHit == 10) {                       /* Start button      */
                    start_menu_toggle();
                    wmDirty = true;
                } else if (pressHit == 12) {                 /* Task View button */
                    tv_toggle();
                    wmDirty = true;
                } else if (pressHit == 9) {                  /* Start menu item  */
                    start_menu_activate(g_startPressIdx);
                    wmDirty = true;
                } else if (pressHit == 2) {                  /* minimize         */
                    /* 最小化先态: caption 最小化按钮与任务栏 pill 走同一套
                       wm_prior 记录, 恢复时才能回到 MAX/NORMAL。 */
                    if (wmMode == WM_NORMAL || wmMode == WM_MAX)
                        wm_prior = wmMode;
                    wmMode = WM_MIN;
                    comp.SetVisible(&consoleWin, false);
                    if (press_focus_pid == place.client_pid)
                        press_focus_pid = 0;
                    wm_refocus();   /* 焦点立即转移到下一个可见窗口 */
                    shell_redraw(1, &fireDT, haveDT);
                    wmDirty = true;
                } else if (pressHit == 4) {                 /* close: kill + unregister */
                    wmMode = WM_CLOSED;
                    /* Audit: signal 9 actually terminates the client; signal 0
                       is only a liveness probe and left the button dead. */
                    if (place.client_pid) sys_kill(place.client_pid, 9);
                    comp.UnregisterWindow(&consoleWin);
                    /* 立刻归还桌面 pagemap 里的两张共享页 (surface + 协议页)。
                       后面 child-exit 事件如果又走到这里, wm_console_release
                       是幂等的 (别名已清 0)。 */
                    wm_console_release(&place);
                    consoleLayer = nullptr;   /* auto layer retired with it */
                    if (press_focus_pid == place.client_pid)
                        press_focus_pid = 0;
                    wm_refocus();   /* 焦点立即转移 (console 已关闭) */
                    shell_redraw(2, &fireDT, haveDT);
                    wmDirty = true;
                } else if (pressHit == 3 && wmMode != WM_MIN &&
                           (ensure_max_surf())) {    /* maximize toggle  */
                    if (wmMode == WM_NORMAL) {
                        wmMode = WM_MAX;
                        wm_apply_max(&consoleWin, maxSurf, maxW, maxH, maxTop);
                    } else if (wmMode == WM_MAX) {
                        wmMode = WM_NORMAL;
                        wm_apply_normal(&consoleWin, &place, normX, normY,
                                        normW, normH, rzSurf, rzPitch);
                    }
                    wmDirty = true;
                } else if (pressHit == 5) {                 /* taskbar toggle   */
                    if (tbPressId == 0) {
                        /* Console pill:
                           - 最小化 -> 按 wm_prior 还原到 MAX/NORMAL，raise+立即聚焦；
                           - 可见且已是最上层/焦点 -> 切换为最小化（保存先态）并
                             立即转移焦点；
                           - 可见但被压在后面 -> raise + 立即聚焦（不误最小化）。 */
                        if (wmMode == WM_MIN) {
                            /* restore the pre-minimize mode */
                            if (wm_prior == WM_MAX && maxSurf) {
                                wmMode = WM_MAX;
                                wm_apply_max(&consoleWin, maxSurf, maxW, maxH, maxTop);
                            } else {
                                wmMode = WM_NORMAL;
                                wm_prior = WM_NORMAL;
                                wm_apply_normal(&consoleWin, &place, normX, normY,
                                                normW, normH, rzSurf, rzPitch);
                            }
                            comp.SetVisible(&consoleWin, true);
                            comp.RaiseWindow(&consoleWin);   /* 恢复即置顶 */
                            wm_focus_immediate(place.client_pid);
                            tbState = 0;
                        } else if (wmMode == WM_NORMAL || wmMode == WM_MAX) {
                            if (wm_pid_is_top(place.client_pid)) {
                                /* 已是焦点/最上层: 切换为最小化 (保存先态) */
                                wm_prior = wmMode;   /* 所有最小化路径都保存 */
                                wmMode = WM_MIN;
                                comp.SetVisible(&consoleWin, false);
                                if (press_focus_pid == place.client_pid)
                                    press_focus_pid = 0;
                                wm_refocus();   /* 焦点立即转移 */
                                tbState = 1;
                            } else {
                                /* 可见但在后面: raise + 立即聚焦 */
                                comp.RaiseWindow(&consoleWin);
                                wm_focus_immediate(place.client_pid);
                                tbState = 0;
                            }
                        }
                        shell_redraw(tbState, &fireDT, haveDT);
                        wmDirty = true;
                    } else if (tbPressId >= 1) {
                        /* Generic-client pill:
                           - 最小化 -> restore(按 pre_minimized_max 还原几何/最大化)
                             + raise + 立即聚焦；
                           - 可见且已是最上层/焦点 -> 最小化 + 立即转移焦点；
                           - 可见但在后面 -> raise + 立即聚焦。 */
                        WmClient* cc = wm_client_by_order(tbPressId - 1);
                        if (cc) {
                            bool dirty2 = false;
                            if (cc->minimized) {
                                wm_client_restore(comp, cc, fb_width, fb_height,
                                                  (int32_t)barH, &dirty2);
                                comp.RaiseWindow(&cc->win);   /* 恢复即置顶 */
                                wm_focus_immediate(cc->place.client_pid);
                            } else if (wm_pid_is_top(cc->place.client_pid)) {
                                wm_client_minimize(comp, cc);
                                if (press_focus_pid == cc->place.client_pid)
                                    press_focus_pid = 0;
                                wm_refocus();   /* 焦点立即转移 */
                            } else {
                                comp.RaiseWindow(&cc->win);
                                wm_focus_immediate(cc->place.client_pid);
                            }
                            if (dirty2) wmDirty = true;
                        }
                        const int cs = (wmMode == WM_CLOSED) ? 2
                                       : ((wmMode == WM_MIN) ? 1 : 0);
                        shell_redraw(cs, &fireDT, haveDT);
                        wmDirty = true;
                    }
                }
                /* notepad close (old pressHit 9) was handled above inside
                   wm_client_release() — nothing left to do here. */

                /* 卡死修复: 任务栏切换是点击触发的最重栅格化 (圆角 pill +
                   SDF 文本)。本内核的 IRQ 下半部依赖 idle 线程, 而 WM 主
                   循环可长期 RUNNABLE —— 让出一次, 给 PS/2 鼠标/键盘中断
                   处理喘息, 避免慢速/模拟核心上点击后输入看起来冻死。 */
                sys_yield();
            }
            pressHit = 0;
            tbPressId = -1;
        }
        prevLeft = leftDown;

        /* Keep the mirrored presentation surfaces in step with the client.
           只在客户端**真的产出新内容** (OUT_SEQ 变化) 或几何变化时才搬运。
           原实现在每次重活循环里无条件 memcpy 620x~350x4 ≈ 0.9 MB ——
           内容没变时这一遍完全是白搬的, 而重活循环是 30Hz。 */
        {
            static uint64_t last_mirror_seq  = ~0ull;
            static int32_t  last_mirror_w = -1, last_mirror_h = -1;
            static int      last_mirror_mode = -1;
            uint64_t mseq = 0;
            if (place.proto)
                mseq = *(volatile uint64_t*)(place.proto + SKYWIN_PROTO_OUT_SEQ * 8u);
            const int32_t mw = (wmMode == WM_MAX) ? (int32_t)maxW : (int32_t)normW;
            const int32_t mh = (wmMode == WM_MAX) ? (int32_t)maxH : (int32_t)normH;
            /* place.desk_surf 在控制台窗口销毁时会被 wm_console_release()
               清成 0 —— 这里必须判空, 否则下面 memcpy 的源地址是 NULL
               (内核 #PF)。 */
            if (place.desk_surf &&
                (mseq != last_mirror_seq || wmMode != last_mirror_mode ||
                 mw != last_mirror_w || mh != last_mirror_h)) {
                last_mirror_seq  = mseq;
                last_mirror_mode = wmMode;
                last_mirror_w    = mw;
                last_mirror_h    = mh;
                if (wmMode == WM_MAX && maxSurf)
                    wm_mirror_content(maxSurf, (int32_t)maxW, 0,
                                      (int32_t)SKYWIN_TITLE_H,
                                      (int32_t)maxW, (int32_t)maxH,
                                      (const uint32_t*)place.desk_surf);
                else if (wmMode == WM_NORMAL && rzSurf &&
                         (normW != SKYWIN_W || normH != SKYWIN_H))
                    wm_mirror_content(rzSurf, rzPitch, M, M + th,
                                      (int32_t)normW, (int32_t)normH,
                                      (const uint32_t*)place.desk_surf);
            }
        }

        /* 审计卫生: 实际为 2 Hz (clock_gap = 500ms) */
        if (cleanTop && cleanBottom && now - last_clock >= clock_gap) {
            last_clock = now;
            WmDateTime ndt;
            if (wm_read_datetime(&ndt)) {
                int tstate = (wmMode == WM_MIN) ? 1 : (wmMode == WM_CLOSED ? 2 : 0);
                shell_redraw(tstate, &ndt, true);
                /* 只有时钟所在的外壳条带变了 -> 局部合成即可 */
                {
                    const int32_t ty0 = SkyPolicyClockBarTop((int32_t)scrH);
                    const int32_t ty1 = ty0 + SkyPolicyClockBarH();
                    if (ty0 < dmg_y0) dmg_y0 = ty0;
                    if (ty1 > dmg_y1) dmg_y1 = ty1;
                }
                wmDirty = true;
            }
        }

        /* 分配器健康自检 (排查 "日志停在一行中间" 类整机停摆):
           deferred-free 链表一旦被写坏, 加固后的 walker 会累加这个计数。
           非 0 就说明"堆链表损坏"这个 bug 还存在 (只是不再把桌面打死),
           把计数与坏指针打到串口, 便于定位根因。

           动态链接注意: 这里**不能**用 `extern uint64_t g_alloc_...` 直接读 ——
           那两个变量住在 libsky.so 里, 主程序直接引用会生成 R_X86_64_COPY
           重定位 (链接器在主程序 BSS 里再留一份副本), 于是"读的人"和"写的人"
           看到的不是同一块内存, 计数永远是 0。改为通过导出函数取值。 */
        {
            static uint64_t alloc_check_at = 0;
            static uint64_t alloc_reported = 0;
            if (now - alloc_check_at > tsc_per_ms * 2000) {
                alloc_check_at = now;
                uint64_t corrupt = alloc_scb_list_corrupt_count();
                if (corrupt && corrupt != alloc_reported) {
                    alloc_reported = corrupt;
                    char msg[160];
                    int n = snprintf(msg, sizeof(msg),
                                     "[alloc] deferred-free list corrupt: "
                                     "count=%llu bad_ptr=0x%llx\n",
                                     (unsigned long long)corrupt,
                                     (unsigned long long)alloc_scb_list_bad_ptr_value());
                    if (n > 0)
                        syscall(SYS_DBGSOUT, (uint64_t)msg, (uint64_t)n,
                                0, 0, 0, 0);
                }
            }
        }

        /* 子进程退出事件（syscall 31）：每帧有界 drain，收到即回收窗口。
           不再用 500ms kill(pid,0) 轮询；2s 低频 sweep 只兜底 ring 溢出/丢失。 */
        {
            struct ChildExit { int32_t pid; int32_t code; } ev;
            for (int drains = 0; drains < 16; drains++) {
                int64_t r = (int64_t)syscall(SYSCALL_CHILD_EVENT,
                                             (uint64_t)&ev, 0, 0, 0, 0, 0);
                if (r <= 0) break;
                char cm[96];
                int cn = snprintf(cm, sizeof(cm),
                                  "[wm] child pid=%d code=%d\n",
                                  (int)ev.pid, (int)ev.code);
                if (cn > 0)
                    syscall(SYS_DBGSOUT, (uint64_t)cm, (uint64_t)cn, 0, 0, 0, 0);

                /* 对话框主人退出：先静默关掉对话框（此时 owner 槽还保留标题），
                   再摘窗口，避免对话框变成没有主的空壳。 */
                if (g_dlg.open && g_dlg.owner &&
                    (int32_t)g_dlg.owner->place.client_pid == ev.pid) {
                    dlg_close(comp, -1, "owner-exit");
                    wmDirty = true;
                }
                if (!wm_client_reap_pid(comp, ev.pid, &wmDirty)) {
                    if (place.client_pid &&
                        (int32_t)place.client_pid == ev.pid) {
                    comp.UnregisterWindow(&consoleWin);
                        wm_console_release(&place);   /* 归还两张共享页 */
                        place.client_pid = 0;
                        consoleLayer = nullptr;  /* auto layer retired */
                        wmDirty = true;
                    }
                }
                /* 退出窗口若正好是键盘焦点，立即把焦点交给下一个可见窗口。 */
                wm_refocus();
            }
            static uint64_t dead_check_at = 0;
            if (now - dead_check_at > tsc_per_ms * 2000) {
                dead_check_at = now;
                int64_t rConsole = place.client_pid ? sys_kill(place.client_pid, 0) : 1;
                if (place.client_pid && rConsole < 0) {
                    comp.UnregisterWindow(&consoleWin);
                    wm_console_release(&place);
                    place.client_pid = 0;
                    consoleLayer = nullptr;
                    wmDirty = true;
                }
                wm_clients_sweep(comp, &wmDirty);  /* 兜底：事件丢失/溢出 */
                if (g_dlg.open && g_dlg.owner &&
                    (!g_dlg.owner->used ||
                     g_dlg.owner->place.client_pid == 0)) {
                    dlg_close(comp, -1, "owner-gone");
                    wmDirty = true;
                }
            }
        }

        /* 客户端输出立即标记 dirty —— 监视协议页 OUT_SEQ,
           任何新字符触发重合成 (不再依赖 2Hz 时钟, 迟到输出秒上屏);
           任务栏时钟的 2Hz 重合成仍作为空闲兜底 */
        /* 轮询之前 wmDirty 是否已经为真: 为真说明本轮有**结构性**变化
           (点击/窗口增删移动缩放/模式切换), 必须整屏合成; 否则才可以只重绘
           轮询给出的损伤行带。 */
        const bool dirty_pre_polls = wmDirty;

        if (place.proto) {
            uint64_t seq = *(volatile uint64_t *)(place.proto +
                                                  SKYWIN_PROTO_OUT_SEQ * 8u);
            if (seq != last_client_seq) {
                last_client_seq = seq;
                wmDirty = true;
                const int32_t cy0 = (int32_t)consoleWin.PosY - 8;
                const int32_t cy1 = (int32_t)(consoleWin.PosY + consoleWin.SizeY) + 8;
                if (cy0 < dmg_y0) dmg_y0 = cy0;
                if (cy1 > dmg_y1) dmg_y1 = cy1;
            }
        }

        /* Same frame ping for the generic (non-console) clients: DOOM bumps
           OUT_SEQ once per rendered frame, so a continuous-render client is
           recomposed at its own pace instead of the 2 Hz idle fallback. */
        wm_clients_poll_output(&wmDirty, &dmg_y0, &dmg_y1);

        /* Linux GUI 适配器：ENUM 新窗口 / 挂载 / 脏带镜像 / 损伤带并入。 */
        linuxgui_tick(comp, &fb, &wmDirty, &dmg_y0, &dmg_y1);

        /* 任务视图：窗口集合增删时重枚举重排（仅变化时打 layout 日志）。 */
        tv_poll();

        /* ---- client -> WM command mailbox (Settings / Installer) ----------
           Settings 选择 /mp/theme_*.lua 后发 SKYWIN_CMD_LOAD_LUA；这里直接
           重跑 Lua（壁纸 framebuffer + 运行期窗口样式都被脚本更新），然后
           刷新任务栏、重绘所有窗口 chrome 并整屏合成。 */
        {
            WmClient* cmdClient = nullptr;
            uint64_t cmd = 0u;
            char cmdArg[64];
            while (wm_client_poll_command(&cmdClient, &cmd, cmdArg, sizeof(cmdArg))) {
                char log[224];
                if (cmd == SKYWIN_CMD_LOAD_LUA || cmd == SKYWIN_CMD_RELOAD_DESKTOP) {
                    const char* path = (cmd == SKYWIN_CMD_LOAD_LUA)
                                           ? cmdArg : "/mp/desktop.lua";
                    int rc = (cmd == SKYWIN_CMD_LOAD_LUA)
                                 ? SkyLuaLoadConfigFile(path)
                                 : SkyLuaReloadDesktop();
                    int n = snprintf(log, sizeof(log),
                                     "[desktop] theme: load path=%s rc=%d radius=%u\n",
                                     path, rc, (unsigned)g_sky_style.win_radius);
                    if (n > 0)
                        syscall(SYS_DBGSOUT, (uint64_t)log, (uint64_t)n, 0, 0, 0, 0);

                    /* 壁纸/样式/桌面策略已更新：按新策略重算工作区底部内缩、外壳
                       条带、动态行带与最大化几何，再重画所有窗口 chrome。 */
                    barH = SkyPolicyWorkBottom((int32_t)scrH);
                    maxH = scrH - (uint32_t)barH - (uint32_t)SkyPolicyWorkTop();
                    maxTop = SkyPolicyWorkTop();
                    if (g_startOpen) start_menu_close();
                    if (g_dlg.open) dlg_close(comp, -1, "policy");
                    if (g_tvOpen) tv_close("policy");
                    shell_sync_clean();
                    apply_dyn_rows();
                    {
                        WmDateTime thDT;
                        bool thHave = wm_read_datetime(&thDT);
                        shell_redraw(0, &thDT, thHave);
                    }
                    if (consoleLayer && wmMode == WM_MAX && ensure_max_surf())
                        wm_apply_max(&consoleWin, maxSurf, maxW, maxH, maxTop);
                    repaint_console_chrome();
                    const int nc = wm_client_count();
                    for (int ci = 0; ci < nc; ci++) {
                        WmClient* wc = wm_client_by_order(ci);
                        if (!wc) continue;
                        bool cd = false;
                        wm_client_apply_policy(wc, fb_width, fb_height,
                                               (int32_t)barH, &cd);
                        if (cd) wmDirty = true;
                        wm_client_repaint_chrome(wc, &wmDirty);
                    }
                    /* 壁纸内容是在原缓冲里就地改写的（指针不变），必须显式
                       要求整屏重组，否则增量合成会继续显示旧的壁纸行。 */
                    comp.ForceFullCompose();
                    wmDirty = true;
                    /* 局部合成路径也一并封死: 把损伤带铺满整屏, 后面的
                       bandH 判据自然退回 Compose()。 */
                    dmg_y0 = 0;
                    dmg_y1 = (int32_t)fb_height;
                } else if (cmd == SKYWIN_CMD_DIALOG_OPEN) {
                    /* 客户端在自己的协议页里放好 SkyWinDialogRequest，WM
                       打开一个真正属于自己的顶层对话框窗口（独立标题栏、
                       圆角阴影、关闭键、模态输入）。 */
                    if (cmdClient && cmdClient->place.proto) {
                        SkyWinDialogRequest req;
                        const volatile uint64_t* q =
                            (const volatile uint64_t*)(uintptr_t)cmdClient->place.proto;
                        uint8_t* dstb = (uint8_t*)&req;
                        const uint32_t nbytes = (uint32_t)sizeof(req);
                        for (uint32_t bi = 0; bi < nbytes; bi++) {
                            const uint64_t w =
                                q[SKYWIN_PROTO_DLG_PAYLOAD + (bi >> 3)];
                            dstb[bi] = (uint8_t)(w >> ((bi & 7u) * 8u));
                        }
                        if (g_startOpen) start_menu_close();
                        if (dlg_open(comp, cmdClient, &req, fb_width,
                                     fb_height)) {
                            wm_refocus();
                            wmDirty = true;
                            dmg_y0 = 0;
                            dmg_y1 = (int32_t)fb_height;
                        } else {
                            /* 打开失败也要回一个结果，不能让请求方死等。 */
                            volatile uint64_t* pq =
                                (volatile uint64_t*)(uintptr_t)cmdClient->place.proto;
                            pq[SKYWIN_PROTO_DLG_RESULT] = (uint64_t)(int64_t)-1;
                            pq[SKYWIN_PROTO_DLG_STATE] = 0u;
                            __atomic_add_fetch(&pq[SKYWIN_PROTO_DLG_RSEQ], 1u,
                                               __ATOMIC_RELEASE);
                        }
                    }
                } else if (cmd == SKYWIN_CMD_DIALOG_CANCEL) {
                    if (g_dlg.open && g_dlg.owner == cmdClient) {
                        dlg_close(comp, -1, "client-cancel");
                        wm_refocus();
                        wmDirty = true;
                    }
                } else if (cmd == SKYWIN_CMD_SPAWN_INSTALLER) {
                    /* 打开 Installer: 已存在则 restore/raise/聚焦, 不存在则 spawn
                       后立即置顶+聚焦 (命令发起后焦点应落在新窗口上)。 */
                    WmClient* inst = wm_client_find_title("Installer");
                    if (!inst) {
                        inst = wm_client_spawn(comp, &fb, "/mp/installer.elf",
                                               "Installer", 560u, 380u,
                                               0xFF14141Au, 70u, 60u);
                    }
                    if (inst) {
                        if (inst->minimized) {
                            bool d = false;
                            wm_client_restore(comp, inst, fb_width, fb_height,
                                              (int32_t)barH, &d);
                        }
                        comp.RaiseWindow(&inst->win);
                        wm_focus_immediate(inst->place.client_pid);
                        wmDirty = true;
                        /* 新窗口出现 = 结构变化, 必须整屏 (局部带会漏掉它) */
                        dmg_y0 = 0;
                        dmg_y1 = (int32_t)fb_height;
                    }
                } else if (cmd == SKY_CMD_LOGOUT) {
                    /* Settings 请求：注销当前会话并回到登录门禁（锁定/切换用户）。 */
                    login_logout();
                }
            }
        }

        /* 登录门禁是全屏模态层：Linux GUI 等客户端每帧可能 RaiseWindow 把
           自己抬到登录卡片之上，这里在合成前把门禁重新抬到最高层，保证
           卡片可见且鼠标/键盘不会穿透到下层窗口。 */
        if (g_loginOpen && g_loginLayer) comp.RaiseWindow(&g_loginWin);
        wm_refocus();   /* keyboard focus tracks the topmost visible window */
        /* Linux 窗口焦点变迁：向离开/进入的对端投递 FOCUS_OUT/IN。 */
        linuxgui_focus_poll(wm_client_find_pid(press_focus_pid));

        /* 重活段期间到达的新帧必须在这里再查一次。
           循环开头那次 clientFrame 探测发生在窗口交互/上一次合成**之前**;
           键盘若在那几十毫秒里到达, 那次探测已经过期, 不补这一查这一帧就
           得等下一轮 (最坏被 scene_gap 再拦 33 ms)。wm_clients_new_frame()
           是只读探测 (不动 last_seq), 重复调用安全。 */
        if (wm_clients_new_frame() != 0) wmDirty = true;

        /* 合成: 能局部就局部, 不能才整屏。
           整屏 Compose() 有 allow_skip 快路 (静态背景行整行跳过), 所以它
           并不真的搬 4 MB; ComposeRows 没有快路, 逐行都要遍历层。判据因此
           是"损伤带比整屏有内容的行数更窄": 打字的 17 行稳赢, 半屏以上的
           损伤带退回整屏。
           dirty_pre_polls 为真 = 交互段里发生过结构性变化 (拖动/缩放/菜单/
           增删窗口), 必须整屏; 只有"纯客户端内容更新"才允许走行带。 */
        wmForceFullCompose = false;
        if (wmDirty) {
            const int32_t bandH = dmg_y1 - dmg_y0;
            const bool local = (!dirty_pre_polls && bandH > 0 &&
                                bandH <= (int32_t)fb_height / 2);
            /* 合成耗时打点: 每 256 次汇总一行到串口。
               local=1 是"只重画损伤行带", local=0 是整屏 Compose。
               这两列直接回答"局部合成到底省了多少" —— 不用猜。 */
            const uint64_t tc0 = rdtsc64();
            if (local) comp.ComposeRows(dmg_y0, dmg_y1);
            else       comp.Compose();
            static uint64_t cAcc = 0, cN = 0, cLocalN = 0;
            cAcc += rdtsc64() - tc0;
            cN++;
            if (local) cLocalN++;
            if (cN >= 256) {
                char cl[128];
                const int cn = snprintf(
                    cl, sizeof(cl),
                    "[desktop] compose n=%llu local=%llu avg=%llums rows=%d\n",
                    (unsigned long long)cN, (unsigned long long)cLocalN,
                    (unsigned long long)(cAcc / cN / tsc_per_ms),
                    (int)(local ? bandH : 0));
                if (cn > 0)
                    syscall(SYS_DBGSOUT, (uint64_t)cl, (uint64_t)cn, 0, 0, 0, 0);
                cAcc = 0; cN = 0; cLocalN = 0;
            }
            last_scene = rdtsc64();
        }

        if (moved) {
            prev_x = mx;
            prev_y = my;
            /* 只有**几何变化** (拖动/缩放) 才需要强制重组 (光标已在上方贴好)。 */
            if (dragging || resizing || g_dlg.dragging || wm_client_any_drag()) {
                comp.Compose();
                last_scene = now;
            }
        } else {
            /* 指针静止: 不重绘 (场景变化有 wmDirty 路径), 让出 CPU。
               同上一处: 不可用 SYSCALL_SLEEP_MS (会睡死且不触发 STALL)。 */
            sys_yield();
        }

    }
    syscall(9, 0, 0, 0, 0, 0, 0);
    return 0;
}