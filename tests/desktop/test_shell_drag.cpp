//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
/* ============================================================================
 * tests/desktop/test_shell_drag.cpp —— 桌面拖拽状态机 + 策略持久化宿主单测
 *
 * 纯逻辑宿主测试：不链接 Lua / 帧缓冲 / 内核运行时，只编译
 *   programs/desktop/sky_shell_drag.cpp
 *   programs/desktop/sky_policy.cpp
 * 用最简 g++ 命令即可跑（见同目录 CMakeLists.txt 或回报里的命令行）。
 *
 * 覆盖：
 *   - 6px 阈值：小位移不进拖拽态；越阈值进入 ACTIVE；
 *   - 点击不触发拖拽：未越阈值释放 -> was_click；
 *   - 槽位重排：SlotAt 中线命中 + CommitDrag 顺序提交；
 *   - 上下吸附：top/bottom 判定 + 中性带回退 NONE；
 *   - 持久化 round-trip：Save -> Load 保持 bar_pos/顺序；
 *   - 坏配置 / 缺失配置安全回退默认；
 *   - 主题切换兼容：预设覆盖后回写保存的 bar_pos；OrderMap 保序 + 新条目追加
 *     + 悬空键丢弃；
 *   - 拖拽中条目被关闭：End 上报 cancelled，不留悬空。
 * ==========================================================================*/
#include "sky_shell_drag.h"
#include "sky_policy.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int g_fail = 0;
static int g_checks = 0;

#define CHECK(cond, msg) do {                                              \
    g_checks++;                                                            \
    if (!(cond)) { g_fail++; printf("FAIL: %s (%s)\n", msg, #cond); }     \
} while (0)

/* ---- 条目构造：三条，宽 80，依次排开 ---------------------------------- */
static void mk_entries(SkyDragEntry *e, int n)
{
    for (int i = 0; i < n; i++) {
        e[i].x = i * 80;
        e[i].w = 80;
        e[i].id = i + 1;
        static const char *names[] = { "Alpha", "Beta", "Gamma" };
        e[i].title = names[i];
    }
}

static void test_threshold_click(void)
{
    SkyShellDrag d;
    SkyDragInit(&d);
    SkyDragEntry e[3];
    mk_entries(e, 3);
    SkyDragSetEntries(&d, e, 3);

    /* 按下后只移动 4px：仍在阈值内，不算拖拽。 */
    SkyDragBegin(&d, SKY_DRAG_HOST_TASKBAR, 2, "Beta", 100, 10);
    SkyDragResult r = SkyDragUpdate(&d, 104, 12, 768, SKY_BAR_BOTTOM);
    CHECK(!r.active, "threshold: 4px stays inactive");
    r = SkyDragEnd(&d, 104, 12, 768, SKY_BAR_BOTTOM);
    CHECK(r.was_click && !r.active, "threshold: small release is a click");

    /* 横向 6px：越阈值，进入 ACTIVE。 */
    SkyDragBegin(&d, SKY_DRAG_HOST_TASKBAR, 2, "Beta", 100, 10);
    r = SkyDragUpdate(&d, 106, 10, 768, SKY_BAR_BOTTOM);
    CHECK(r.active, "threshold: 6px activates drag");
    CHECK(r.from_slot == 1, "threshold: from_slot locates pressed entry");
    SkyDragCancel(&d);
}

static void test_slot_reorder(void)
{
    SkyDragEntry e[3];
    mk_entries(e, 3);
    /* 中线：40 / 120 / 200。 */
    CHECK(SkyDragSlotAt(e, 3, 10)  == 0, "slot: left of first center");
    CHECK(SkyDragSlotAt(e, 3, 60)  == 1, "slot: between A/B centers");
    CHECK(SkyDragSlotAt(e, 3, 160) == 2, "slot: between B/C centers");
    CHECK(SkyDragSlotAt(e, 3, 260) == 3, "slot: past last center");

    SkyShellDrag d;
    SkyDragInit(&d);
    SkyDragSetEntries(&d, e, 3);
    SkyDragBegin(&d, SKY_DRAG_HOST_DOCK, 1, "Alpha", 10, 10);
    SkyDragResult r = SkyDragUpdate(&d, 160, 10, 768, SKY_BAR_BOTTOM);
    /* 摘出 Alpha 后剩余 Beta(120)/Gamma(200)，x=160 落在两者之间 -> 槽 1。 */
    CHECK(r.active && r.to_slot == 1, "slot: active update reports target slot");
    r = SkyDragEnd(&d, 160, 10, 768, SKY_BAR_BOTTOM);
    CHECK(r.active && r.to_slot == 1 && !r.cancelled, "slot: end commits slot");

    /* 中间条目向右拖到末尾：摘出 Beta 后剩余 Alpha(40)/Gamma(200)，x=260 越过
     * Gamma 中线 -> 槽 2（剩余列表末尾）。 */
    SkyDragInit(&d);
    SkyDragSetEntries(&d, e, 3);
    SkyDragBegin(&d, SKY_DRAG_HOST_DOCK, 2, "Beta", 100, 10);
    r = SkyDragUpdate(&d, 260, 10, 768, SKY_BAR_BOTTOM);
    CHECK(r.active && r.to_slot == 2 && r.from_slot == 1,
          "slot: middle entry drag to end");
    r = SkyDragEnd(&d, 260, 10, 768, SKY_BAR_BOTTOM);
    CHECK(r.active && r.to_slot == 2, "slot: end commits rightward drag");
}

static void test_snap(void)
{
    /* 768 高，中线 384，中性带 24：[360, 408] 保持当前。 */
    CHECK(SkyDragSnapAt(100, 768, 24, SKY_BAR_BOTTOM) == SKY_BAR_TOP,
          "snap: top half -> top");
    CHECK(SkyDragSnapAt(700, 768, 24, SKY_BAR_TOP) == SKY_BAR_BOTTOM,
          "snap: bottom half -> bottom");
    CHECK(SkyDragSnapAt(384, 768, 24, SKY_BAR_BOTTOM) == SKY_BAR_BOTTOM,
          "snap: neutral band keeps current");

    /* 状态机：吸附方向与当前一致时上报 NONE（宿主不写 bar_pos）。 */
    SkyShellDrag d;
    SkyDragInit(&d);
    SkyDragEntry e[3];
    mk_entries(e, 3);
    SkyDragSetEntries(&d, e, 3);

    SkyDragBegin(&d, SKY_DRAG_HOST_TASKBAR, 1, "Alpha", 10, 10);
    SkyDragResult r = SkyDragUpdate(&d, 20, 100, 768, SKY_BAR_BOTTOM);
    CHECK(r.active && r.snap == SKY_SNAP_TOP, "snap: update reports top snap");
    SkyDragCancel(&d);

    SkyDragBegin(&d, SKY_DRAG_HOST_TASKBAR, 1, "Alpha", 10, 10);
    r = SkyDragUpdate(&d, 20, 384, 768, SKY_BAR_BOTTOM);
    CHECK(r.active && r.snap == SKY_SNAP_NONE, "snap: neutral reports NONE");
    SkyDragCancel(&d);

    SkyDragBegin(&d, SKY_DRAG_HOST_TASKBAR, 1, "Alpha", 10, 10);
    SkyDragUpdate(&d, 20, 700, 768, SKY_BAR_TOP);
    r = SkyDragEnd(&d, 20, 700, 768, SKY_BAR_TOP);
    CHECK(r.active && r.snap == SKY_SNAP_BOTTOM, "snap: end reports bottom snap");
}

static void test_entry_closed_cancel(void)
{
    SkyShellDrag d;
    SkyDragInit(&d);
    SkyDragEntry e[3];
    mk_entries(e, 3);
    SkyDragSetEntries(&d, e, 3);

    SkyDragBegin(&d, SKY_DRAG_HOST_DOCK, 3, "Gamma", 160, 10);
    SkyDragUpdate(&d, 166, 10, 768, SKY_BAR_BOTTOM);

    /* 拖拽中 Gamma 被关闭：列表只剩 A/B。 */
    SkyDragEntry e2[2];
    e2[0] = e[0]; e2[1] = e[1];
    SkyDragSetEntries(&d, e2, 2);

    SkyDragResult r = SkyDragEnd(&d, 160, 10, 768, SKY_BAR_BOTTOM);
    CHECK(r.cancelled && !r.active, "cancel: closed entry drag is void");
}

/* ---- 策略持久化 -------------------------------------------------------- */

static const char *kTestCfg = "./desktop_shell_test.cfg";

static void test_persist_roundtrip(void)
{
    /* 先写一份：bar_pos=top，顺序 console,Beta,Alpha。 */
    SkyPolicyReset();
    SkyPolicyOrderSet(NULL, 0);
    g_sky_persist.has_bar_pos = 1;
    g_sky_persist.bar_pos = SKY_BAR_TOP;
    const char *keys[3] = { "console", "Beta", "Alpha" };
    SkyPolicyOrderSet(keys, 3);
    CHECK(SkyPolicySaveShellCfg(kTestCfg) == 0, "persist: save ok");

    /* 重置后再读回。 */
    SkyPolicyReset();
    SkyPolicyOrderSet(NULL, 0);
    CHECK(SkyPolicyLoadShellCfg(kTestCfg) == 0, "persist: load ok");
    CHECK(g_sky_policy.bar_pos == SKY_BAR_TOP, "persist: bar_pos round-trips");
    CHECK(g_sky_persist.order_count == 3, "persist: order count round-trips");
    CHECK(strcmp(g_sky_persist.order[0], "console") == 0, "persist: order[0]");
    CHECK(strcmp(g_sky_persist.order[1], "Beta") == 0, "persist: order[1]");
    CHECK(strcmp(g_sky_persist.order[2], "Alpha") == 0, "persist: order[2]");

    remove(kTestCfg);
}

static void test_persist_corrupt(void)
{
    FILE *f = fopen(kTestCfg, "w");
    CHECK(f != NULL, "corrupt: open for write");
    if (f) {
        fputs("# garbage\n===not a cfg===\nbar_pos=sideways\norder=,,\n", f);
        fclose(f);
    }
    SkyPolicyReset();
    CHECK(SkyPolicyLoadShellCfg(kTestCfg) == 0, "corrupt: unreadable lines skipped");
    CHECK(g_sky_policy.bar_pos == SKY_BAR_BOTTOM, "corrupt: bad bar_pos falls back");
    CHECK(g_sky_persist.order_count == 0, "corrupt: bad order falls back empty");
    remove(kTestCfg);
}

static void test_persist_missing(void)
{
    SkyPolicyReset();
    SkyPolicyOrderSet(NULL, 0);
    CHECK(SkyPolicyLoadShellCfg("./no_such_desktop_shell.cfg") < 0,
          "missing: absent file returns <0");
    CHECK(g_sky_policy.bar_pos == SKY_BAR_BOTTOM, "missing: default kept");
    CHECK(g_sky_persist.order_count == 0, "missing: empty order kept");
}

/* ---- 主题切换兼容 ------------------------------------------------------ */

static void test_theme_compat_order(void)
{
    /* 保存顺序 {Beta, Alpha}；当前出现 A,B,C。 */
    const char *saved[2] = { "Beta", "Alpha" };
    SkyPolicyOrderSet(saved, 2);
    const char *cur[3] = { "Alpha", "Beta", "Gamma" };
    int out[3];
    int n = SkyPolicyOrderMap(cur, 3, out);
    CHECK(n == 3, "theme: map keeps all current entries");
    CHECK(out[0] == 1 && out[1] == 0 && out[2] == 2,
          "theme: saved order preserved, newcomer appended");

    /* 悬空键 X：当前只有 A,B -> X 丢弃，B 按保存序在前。 */
    const char *orphan[2] = { "X", "Beta" };
    SkyPolicyOrderSet(orphan, 2);
    const char *cur2[2] = { "Alpha", "Beta" };
    int out2[2];
    n = SkyPolicyOrderMap(cur2, 2, out2);
    CHECK(n == 2 && out2[0] == 1 && out2[1] == 0,
          "theme: orphan key dropped, live order kept");
}

static void test_theme_compat_barpos(void)
{
    /* macOS 预设 -> top；保存覆盖为 bottom；回写后策略为 bottom。 */
    SkyPolicyApplyPreset(SKY_SHELL_MACOS);
    CHECK(g_sky_policy.bar_pos == SKY_BAR_TOP, "theme: macos preset top");
    g_sky_persist.has_bar_pos = 1;
    g_sky_persist.bar_pos = SKY_BAR_BOTTOM;
    SkyPolicyApplyPersistOverrides();
    CHECK(g_sky_policy.bar_pos == SKY_BAR_BOTTOM, "theme: saved override wins");

    /* 再切回 Windows 预设（Reset），覆盖层仍在，回写后仍是 bottom。 */
    SkyPolicyApplyPreset(SKY_SHELL_WINDOWS);
    CHECK(g_sky_policy.bar_pos == SKY_BAR_BOTTOM, "theme: windows preset bottom");
    SkyPolicyApplyPersistOverrides();
    CHECK(g_sky_policy.bar_pos == SKY_BAR_BOTTOM, "theme: override survives reset");
}

static void test_commit_drag(void)
{
    SkyPolicyOrderSet(NULL, 0);
    const char *visible[3] = { "Alpha", "Beta", "Gamma" };
    SkyPolicyOrderCommitDrag(visible, 3, "Beta", 2);
    /* 摘出 Beta -> [Alpha, Gamma]，插到槽 2 -> [Alpha, Gamma, Beta]。 */
    CHECK(g_sky_persist.order_count == 3, "commit: count after drag");
    CHECK(strcmp(g_sky_persist.order[0], "Alpha") == 0, "commit: [0] Alpha");
    CHECK(strcmp(g_sky_persist.order[1], "Gamma") == 0, "commit: [1] Gamma");
    CHECK(strcmp(g_sky_persist.order[2], "Beta") == 0, "commit: [2] Beta");

    /* 映射回当前列表，顺序即提交结果。 */
    int out[3];
    int n = SkyPolicyOrderMap(visible, 3, out);
    CHECK(n == 3 && out[0] == 0 && out[1] == 2 && out[2] == 1,
          "commit: map reflects committed order");
}

int main(void)
{
    test_threshold_click();
    test_slot_reorder();
    test_snap();
    test_entry_closed_cancel();
    test_persist_roundtrip();
    test_persist_corrupt();
    test_persist_missing();
    test_theme_compat_order();
    test_theme_compat_barpos();
    test_commit_drag();

    printf("desktop shell drag tests: %d checks, %d failures\n",
           g_checks, g_fail);
    return g_fail ? 1 : 0;
}
