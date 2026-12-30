//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT

// sky_policy.cpp — 桌面外壳策略默认值、Windows/macOS 预设与用户拖拽持久化层。
#include "sky_policy.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

SkyShellPolicy g_sky_policy;
SkyShellPersist g_sky_persist;

/* ------------------------------------------------------------------ */
/* 基础预设（与历史行为保持一致：Reset/ApplyPreset 只写 g_sky_policy） */
/* ------------------------------------------------------------------ */

void SkyPolicyReset(void) {
    g_sky_policy.shell         = SKY_SHELL_WINDOWS;
    g_sky_policy.bar_pos       = SKY_BAR_BOTTOM;
    g_sky_policy.bar_h         = (int32_t)SKYWIN_TASKBAR_H;
    g_sky_policy.dock_h        = 0;
    g_sky_policy.controls_left = 0;
    g_sky_policy.control_style = SKY_CTRL_GLYPHS;
    g_sky_policy.accent_rgb    = 0x60CDFFu;
    g_sky_policy.bar_rgb       = 0x1B1B21u;
    g_sky_policy.bar_keep      = 26u;
    g_sky_policy.dock_rgb      = 0x23232Du;
}

void SkyPolicyApplyPreset(int32_t shell) {
    if (shell == SKY_SHELL_MACOS) {
        g_sky_policy.shell         = SKY_SHELL_MACOS;
        g_sky_policy.bar_pos       = SKY_BAR_TOP;
        g_sky_policy.bar_h         = 28;
        g_sky_policy.dock_h        = 84;
        g_sky_policy.controls_left = 1;
        g_sky_policy.control_style = SKY_CTRL_TRAFFIC;
        g_sky_policy.accent_rgb    = 0x0A84FFu;
        g_sky_policy.bar_rgb       = 0x1C1C24u;
        g_sky_policy.bar_keep      = 92u;
        g_sky_policy.dock_rgb      = 0x24242Eu;
    } else {
        SkyPolicyReset();
    }
}

const char* SkyPolicyShellName(void) {
    return g_sky_policy.shell == SKY_SHELL_MACOS ? "macos" : "windows";
}

const char* SkyPolicyBarPosName(void) {
    return g_sky_policy.bar_pos == SKY_BAR_TOP ? "top" : "bottom";
}

const char* SkyPolicyControlSideName(void) {
    return g_sky_policy.controls_left ? "left" : "right";
}

const char* SkyPolicyControlStyleName(void) {
    return g_sky_policy.control_style == SKY_CTRL_TRAFFIC ? "traffic_lights"
                                                          : "glyphs";
}

int32_t SkyPolicyWorkTop(void) {
    return g_sky_policy.bar_pos == SKY_BAR_TOP ? g_sky_policy.bar_h : 0;
}

int32_t SkyPolicyWorkBottom(int32_t scrH) {
    (void)scrH;
    if (g_sky_policy.bar_pos == SKY_BAR_BOTTOM) return g_sky_policy.bar_h;
    return g_sky_policy.dock_h;
}

int32_t SkyPolicyClockBarTop(int32_t scrH) {
    if (g_sky_policy.bar_pos == SKY_BAR_TOP) return 0;
    return scrH - g_sky_policy.bar_h;
}

int32_t SkyPolicyClockBarH(void) {
    return g_sky_policy.bar_h;
}

/* ================================================================== */
/* 用户拖拽结果持久化覆盖层（bar_pos + 条目顺序）                       */
/* ================================================================== */

const char* SkyPolicyCfgPrimary(void)  { return "/mp/desktop_shell.cfg"; }
const char* SkyPolicyCfgFallback(void) { return "/tmp/desktop_shell.cfg"; }
const char* SkyPolicyConsoleKey(void)  { return "console"; }

void SkyPolicyOrderKey(const char* title, char* out, size_t outsz) {
    if (!out || outsz == 0) return;
    out[0] = '\0';
    if (!title || !title[0]) return;
    if (strcmp(title, "Skyline Console") == 0) {
        strncpy(out, SkyPolicyConsoleKey(), outsz - 1);
        out[outsz - 1] = '\0';
        return;
    }
    strncpy(out, title, outsz - 1);
    out[outsz - 1] = '\0';
    /* 顺序键以逗号分隔，标题里若带逗号会破坏 cfg 序列化，替换为下划线。 */
    for (char *p = out; *p; p++)
        if (*p == ',') *p = '_';
}

/* 去掉首尾空白（空格 / 制表 / 回车 / 换行），就地修改，返回指向串首的指针。 */
static char *persist_trim(char *s) {
    if (!s) return s;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' ||
                       end[-1] == '\r' || end[-1] == '\n')) {
        end[-1] = '\0';
        end--;
    }
    return s;
}

static void persist_reset(SkyShellPersist *p) {
    if (!p) return;
    p->has_bar_pos = 0;
    p->bar_pos     = SKY_BAR_BOTTOM;
    p->order_count = 0;
    memset(p->order, 0, sizeof(p->order));
}

/* 定长安全拷贝：显式截断并保证 NUL 终止。 */
static void copy_key(char *out, size_t outsz, const char *in)
{
    if (!out || outsz == 0) return;
    if (!in) { out[0] = '\0'; return; }
    size_t n = strlen(in);
    if (n >= outsz) n = outsz - 1;
    memcpy(out, in, n);
    out[n] = '\0';
}

void SkyPolicyApplyPersistOverrides(void) {
    if (g_sky_persist.has_bar_pos)
        g_sky_policy.bar_pos = g_sky_persist.bar_pos;
}

/* 解析 order= 逗号分隔列表，写入 persist.order。坏键/空键跳过。 */
static void persist_parse_order(const char *val) {
    g_sky_persist.order_count = 0;
    if (!val || !val[0]) return;
    char buf[SKY_POLICY_KEY_MAX * SKY_POLICY_ENT_MAX + SKY_POLICY_ENT_MAX];
    strncpy(buf, val, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    char *tok = buf;
    while (tok && *tok) {
        char *comma = strchr(tok, ',');
        if (comma) *comma = '\0';
        char *k = persist_trim(tok);
        if (k[0] && g_sky_persist.order_count < SKY_POLICY_ENT_MAX) {
            strncpy(g_sky_persist.order[g_sky_persist.order_count], k,
                    SKY_POLICY_KEY_MAX - 1);
            g_sky_persist.order[g_sky_persist.order_count][SKY_POLICY_KEY_MAX - 1] = '\0';
            g_sky_persist.order_count++;
        }
        if (!comma) break;
        tok = comma + 1;
    }
}

int SkyPolicyLoadShellCfg(const char *path) {
    persist_reset(&g_sky_persist);

    const char *cand[2];
    int nc = 0;
    if (path && path[0]) {
        cand[nc++] = path;
    } else {
        cand[nc++] = SkyPolicyCfgPrimary();
        cand[nc++] = SkyPolicyCfgFallback();
    }

    FILE *f = NULL;
    for (int i = 0; i < nc; i++) {
        f = fopen(cand[i], "r");
        if (f) break;
    }
    if (!f) {
        /* 无文件：覆盖层保持空，回退预设默认值。 */
        SkyPolicyApplyPersistOverrides();
        return -1;
    }

    char line[128];
    while (fgets(line, (int)sizeof(line), f)) {
        char *trimmed = persist_trim(line);
        if (!trimmed[0] || trimmed[0] == '#') continue;
        char *eq = strchr(trimmed, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = persist_trim(trimmed);
        char *val = persist_trim(eq + 1);
        if (key[0] == '\0') continue;

        if (strcmp(key, "bar_pos") == 0) {
            if (strcmp(val, "top") == 0) {
                g_sky_persist.has_bar_pos = 1;
                g_sky_persist.bar_pos     = SKY_BAR_TOP;
            } else if (strcmp(val, "bottom") == 0) {
                g_sky_persist.has_bar_pos = 1;
                g_sky_persist.bar_pos     = SKY_BAR_BOTTOM;
            }
            /* 坏值：不写覆盖，保持默认 */
        } else if (strcmp(key, "order") == 0) {
            persist_parse_order(val);
        }
        /* 未知键忽略：新旧版本 cfg 前向/后向兼容。 */
    }
    fclose(f);

    SkyPolicyApplyPersistOverrides();
    return 0;
}

int SkyPolicySaveShellCfg(const char *path) {
    const char *primary = (path && path[0]) ? path : SkyPolicyCfgPrimary();
    FILE *f = fopen(primary, "w");
    if (!f && !path) {
        primary = SkyPolicyCfgFallback();
        f = fopen(primary, "w");
    }
    if (!f) return -1;

    fprintf(f, "# SkylineSystem desktop shell persisted state (auto-generated)\n");
    fprintf(f, "version=1\n");
    if (g_sky_persist.has_bar_pos) {
        const char *pos = g_sky_persist.bar_pos == SKY_BAR_TOP ? "top" : "bottom";
        fprintf(f, "bar_pos=%s\n", pos);
    }
    fprintf(f, "order=");
    for (int i = 0; i < g_sky_persist.order_count; i++) {
        fprintf(f, "%s%s", i ? "," : "", g_sky_persist.order[i]);
    }
    fprintf(f, "\n");
    fclose(f);
    return 0;
}

int SkyPolicyOrderMap(const char *const *keys, int n, int *out_idx) {
    if (n <= 0 || !keys || !out_idx) return 0;
    if (n > SKY_POLICY_ENT_MAX) n = SKY_POLICY_ENT_MAX;

    int used[SKY_POLICY_ENT_MAX];
    memset(used, 0, sizeof(used));
    int o = 0;

    /* 1) 保存顺序中仍存在的条目，按保存顺序排前面。 */
    for (int i = 0; i < g_sky_persist.order_count; i++) {
        for (int j = 0; j < n; j++) {
            if (used[j] || !keys[j]) continue;
            if (strcmp(keys[j], g_sky_persist.order[i]) == 0) {
                out_idx[o++] = j;
                used[j] = 1;
                break;
            }
        }
    }
    /* 2) 新出现（或保存顺序里没有）的条目按 spawn 顺序追加末尾。 */
    for (int j = 0; j < n; j++) {
        if (!used[j] && keys[j])
            out_idx[o++] = j;
    }
    return o;
}

void SkyPolicyOrderCommitDrag(const char *const *visible, int n,
                              const char *pressed, int to_slot) {
    if (n <= 0 || !visible || !pressed || !pressed[0]) return;
    if (n > SKY_POLICY_ENT_MAX) n = SKY_POLICY_ENT_MAX;

    char rest[SKY_POLICY_ENT_MAX][SKY_POLICY_KEY_MAX];
    int rest_cnt = 0;
    for (int j = 0; j < n; j++) {
        if (!visible[j]) continue;
        if (strcmp(visible[j], pressed) == 0) continue;   /* 摘出被拖条目 */
        copy_key(rest[rest_cnt], SKY_POLICY_KEY_MAX, visible[j]);
        rest_cnt++;
    }

    int slot = to_slot;
    if (slot < 0) slot = 0;
    if (slot > rest_cnt) slot = rest_cnt;

    g_sky_persist.order_count = 0;
    for (int i = 0; i < slot && g_sky_persist.order_count < SKY_POLICY_ENT_MAX; i++)
        copy_key(g_sky_persist.order[g_sky_persist.order_count++],
                 SKY_POLICY_KEY_MAX, rest[i]);
    if (g_sky_persist.order_count < SKY_POLICY_ENT_MAX)
        copy_key(g_sky_persist.order[g_sky_persist.order_count++],
                 SKY_POLICY_KEY_MAX, pressed);
    for (int i = slot; i < rest_cnt &&
         g_sky_persist.order_count < SKY_POLICY_ENT_MAX; i++)
        copy_key(g_sky_persist.order[g_sky_persist.order_count++],
                 SKY_POLICY_KEY_MAX, rest[i]);
}

void SkyPolicyOrderSet(const char *const *keys, int n) {
    g_sky_persist.order_count = 0;
    if (n <= 0 || !keys) return;
    if (n > SKY_POLICY_ENT_MAX) n = SKY_POLICY_ENT_MAX;
    for (int i = 0; i < n; i++) {
        if (!keys[i]) continue;
        copy_key(g_sky_persist.order[g_sky_persist.order_count],
                 SKY_POLICY_KEY_MAX, keys[i]);
        g_sky_persist.order_count++;
    }
}

int SkyPolicyOrderSnapshot(char out[][SKY_POLICY_KEY_MAX], int cap) {
    if (!out || cap <= 0) return 0;
    int n = g_sky_persist.order_count < cap ? g_sky_persist.order_count : cap;
    for (int i = 0; i < n; i++)
        strncpy(out[i], g_sky_persist.order[i], SKY_POLICY_KEY_MAX - 1);
    return n;
}
