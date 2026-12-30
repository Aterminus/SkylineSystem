//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
/* sky_shell_drag.cpp —— 桌面底栏拖拽 / 吸附纯状态机实现（见 sky_shell_drag.h）。 */
#include "sky_shell_drag.h"

#include <string.h>

enum {
    DRAG_IDLE    = 0,
    DRAG_PRESSED = 1,
    DRAG_ACTIVE  = 2,
};

static void drag_copy_entries(SkyShellDrag *d, const SkyDragEntry *ents, int n)
{
    d->n_entries = 0;
    if (!ents || n <= 0)
        return;
    if (n > SKY_DRAG_ENT_MAX)
        n = SKY_DRAG_ENT_MAX;
    for (int i = 0; i < n; i++) {
        d->entries[i] = ents[i];
        /* title 寿命由宿主保证（字符串字面量/自有拷贝）；状态机内不保存字符串，
           只在匹配时按值比较，避免悬空指针长期驻留。 */
        d->entries[i].title = ents[i].title;
    }
    d->n_entries = n;
}

static int drag_title_match(const char *a, const char *b)
{
    if (a == b) return 1;
    if (!a || !b) return 0;
    return strcmp(a, b) == 0;
}

void SkyDragInit(SkyShellDrag *d)
{
    if (!d) return;
    memset(d, 0, sizeof(*d));
    d->state           = DRAG_IDLE;
    d->threshold_px    = SKY_DRAG_THRESHOLD_PX;
    d->snap_neutral_px = SKY_DRAG_SNAP_NEUTRAL;
    d->press_id        = -1;
}

void SkyDragSetEntries(SkyShellDrag *d, const SkyDragEntry *ents, int n)
{
    if (!d) return;
    drag_copy_entries(d, ents, n);
}

int SkyDragEntryAlive(const SkyShellDrag *d, int id, const char *title)
{
    if (!d) return 0;
    for (int i = 0; i < d->n_entries; i++) {
        if (d->entries[i].id == id &&
            drag_title_match(d->entries[i].title, title))
            return 1;
    }
    return 0;
}

static int drag_find_slot(const SkyShellDrag *d, int id, const char *title)
{
    for (int i = 0; i < d->n_entries; i++) {
        if (d->entries[i].id == id &&
            drag_title_match(d->entries[i].title, title))
            return i;
    }
    return -1;
}

void SkyDragBegin(SkyShellDrag *d, SkyDragHost host, int id, const char *title,
                  int32_t x, int32_t y)
{
    if (!d) return;
    d->state    = DRAG_PRESSED;
    d->host     = host;
    d->press_id = id;
    d->press_x  = x;
    d->press_y  = y;
    d->last_x   = x;
    d->last_y   = y;
    d->press_title[0] = '\0';
    if (title) {
        strncpy(d->press_title, title, SKY_DRAG_TITLE_MAX - 1);
        d->press_title[SKY_DRAG_TITLE_MAX - 1] = '\0';
    }
}

int SkyDragSlotAt(const SkyDragEntry *ents, int n, int32_t x)
{
    if (!ents || n <= 0) return 0;
    if (n > SKY_DRAG_ENT_MAX) n = SKY_DRAG_ENT_MAX;
    for (int i = 0; i < n; i++) {
        const int32_t center = ents[i].x + (ents[i].w > 0 ? ents[i].w / 2 : 0);
        if (x < center)
            return i;
    }
    return n;
}

/* 摘出被拖条目后的剩余列表坐标槽位：与 SkyDragSlotAt 同中线规则，但扫描时
 * 跳过 pressed 条目。返回值即「把 pressed 插到剩余列表哪个下标」，宿主提交
 * 重排时无需再做摘出/回填的下标修正。 */
static int drag_slot_at_excluding(const SkyShellDrag *d, int id,
                                  const char *title, int32_t x)
{
    int rest = 0;
    for (int i = 0; i < d->n_entries; i++) {
        if (d->entries[i].id == id &&
            drag_title_match(d->entries[i].title, title))
            continue;
        const int32_t center = d->entries[i].x +
                               (d->entries[i].w > 0 ? d->entries[i].w / 2 : 0);
        if (x < center)
            return rest;
        rest++;
    }
    return rest;
}

int SkyDragSnapAt(int32_t my, int32_t scrH, int32_t neutral_px, int current_pos)
{
    if (scrH <= 0) return current_pos;
    const int32_t mid = scrH / 2;
    if (my < mid - neutral_px)  return SKY_SNAP_TOP;
    if (my > mid + neutral_px)  return SKY_SNAP_BOTTOM;
    return current_pos;   /* 中性带：回退当前位置，不吸附 */
}

static SkyDragResult drag_idle_result(void)
{
    SkyDragResult r;
    r.active     = 0;
    r.was_click  = 0;
    r.cancelled  = 0;
    r.from_slot  = -1;
    r.to_slot    = -1;
    r.snap       = SKY_SNAP_NONE;
    return r;
}

static int drag_over_threshold(const SkyShellDrag *d, int32_t x, int32_t y)
{
    /* Chebyshev 阈值：横向或纵向任一方向越界即算拖拽，避免斜向小位移被
       误判；阈值取 d->threshold_px（默认 6px）。 */
    const int32_t dx = x - d->press_x;
    const int32_t dy = y - d->press_y;
    const int32_t t  = d->threshold_px > 0 ? d->threshold_px
                                           : SKY_DRAG_THRESHOLD_PX;
    const int32_t adx = dx < 0 ? -dx : dx;
    const int32_t ady = dy < 0 ? -dy : dy;
    return (adx >= t || ady >= t);
}

static SkyDragResult drag_commit_result(SkyShellDrag *d, int32_t x, int32_t y,
                                         int32_t scrH, int current_pos)
{
    SkyDragResult r;
    r.active     = 1;
    r.was_click  = 0;
    r.cancelled  = 0;
    r.from_slot  = drag_find_slot(d, d->press_id, d->press_title);
    r.to_slot    = drag_slot_at_excluding(d, d->press_id, d->press_title, x);
    const int snap = SkyDragSnapAt(y, scrH, d->snap_neutral_px, current_pos);
    /* 中性带回退：吸附方向与当前一致时上报 NONE，宿主不写 bar_pos。 */
    r.snap = (snap == current_pos) ? SKY_SNAP_NONE : snap;
    return r;
}

SkyDragResult SkyDragUpdate(SkyShellDrag *d, int32_t x, int32_t y,
                            int32_t scrH, int current_pos)
{
    SkyDragResult r = drag_idle_result();
    if (!d || d->state == DRAG_IDLE) return r;

    d->last_x = x;
    d->last_y = y;

    if (d->state == DRAG_PRESSED) {
        if (!drag_over_threshold(d, x, y))
            return r;   /* 仍在阈值内：等待，宿主可继续按点击预览 */
        d->state = DRAG_ACTIVE;
    }
    return drag_commit_result(d, x, y, scrH, current_pos);
}

SkyDragResult SkyDragEnd(SkyShellDrag *d, int32_t x, int32_t y, int32_t scrH,
                         int current_pos)
{
    SkyDragResult r = drag_idle_result();
    if (!d || d->state == DRAG_IDLE) return r;

    d->last_x = x;
    d->last_y = y;

    if (d->state == DRAG_PRESSED) {
        /* 未越阈值：视为点击，不产生重排/吸附。 */
        r.was_click = 1;
        d->state = DRAG_IDLE;
        return r;
    }

    /* ACTIVE 释放：先确认被拖条目仍然存活（窗口可能在拖拽中被关闭）。 */
    if (!SkyDragEntryAlive(d, d->press_id, d->press_title)) {
        r.cancelled = 1;
        d->state = DRAG_IDLE;
        return r;
    }

    r = drag_commit_result(d, x, y, scrH, current_pos);
    d->state = DRAG_IDLE;
    return r;
}

void SkyDragCancel(SkyShellDrag *d)
{
    if (!d) return;
    d->state = DRAG_IDLE;
    d->press_id = -1;
    d->press_title[0] = '\0';
}
