/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only */
#include "boot.h"

static struct raw_mem_entry g_raw[MAX_RAW_MEMMAP];
static int g_raw_count;

static struct reservation g_res[MAX_RESERVATIONS];
static int g_res_count;

struct skyboot_memmap_response *g_memmap_response;
struct skyboot_memmap_entry *g_memmap_entries;
uint64_t *g_memmap_ptrs;
int g_final_memmap_count;

void boot_set_raw_memmap(const struct raw_mem_entry *entries, int count) {
    if (count > MAX_RAW_MEMMAP) count = MAX_RAW_MEMMAP;
    memcpy(g_raw, entries, (size_t)count * sizeof(*entries));
    g_raw_count = count;
}

void boot_add_raw_memmap(uint64_t base, uint64_t length, uint32_t type) {
    if (g_raw_count >= MAX_RAW_MEMMAP || !length) return;
    g_raw[g_raw_count].base = base;
    g_raw[g_raw_count].length = length;
    g_raw[g_raw_count].type = type;
    g_raw[g_raw_count].pad = 0;
    g_raw_count++;
}

static void add_reservation_raw(uint64_t base, uint64_t length, uint32_t type) {
    if (g_res_count >= MAX_RESERVATIONS) {
        boot_log("boot: WARNING: reservation table full (%d)\n", MAX_RESERVATIONS);
        return;
    }
    g_res[g_res_count].base = base;
    g_res[g_res_count].length = length;
    g_res[g_res_count].type = type;
    g_res[g_res_count].pad = 0;
    g_res_count++;
}

void boot_reserve(uint64_t base, uint64_t length, uint32_t type) {
    if (!length) return;
    uint64_t end = base + length;
    uint64_t b = base & ~(PAGE_SIZE - 1);
    uint64_t e = (end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (e <= b) return;
    add_reservation_raw(b, e - b, type);
}

uint64_t boot_alloc(uint64_t size, uint32_t type, uint64_t max_addr) {
    if (!size) size = PAGE_SIZE;
    size = (size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (max_addr == 0) max_addr = ~0ULL;
    uint64_t pa = platform_alloc_pages(size, max_addr);
    if (!pa) {
        boot_log("boot: allocation failed size=%lu max=%p\n",
                 (unsigned long)size, (void *)(uintptr_t)max_addr);
        return 0;
    }
    boot_reserve(pa, size, type);
    return pa;
}

void *boot_alloc_ptr(uint64_t size, uint32_t type, uint64_t max_addr) {
    uint64_t pa = boot_alloc(size, type, max_addr);
    return pa ? phys_to_ptr(pa) : NULL;
}

int boot_mem_init(void) {
    /* always keep the real-mode IVT/BDA/zero page out of the allocator */
    boot_reserve(0, PAGE_SIZE, SKYBOOT_MEMMAP_RESERVED);
    g_memmap_response = (struct skyboot_memmap_response *)
        boot_alloc_ptr(sizeof(struct skyboot_memmap_response), SKYBOOT_MEMMAP_BOOTLOADER_RECLAIMABLE, 0);
    g_memmap_entries = (struct skyboot_memmap_entry *)
        boot_alloc_ptr(sizeof(struct skyboot_memmap_entry) * MAX_FINAL_MEMMAP, SKYBOOT_MEMMAP_BOOTLOADER_RECLAIMABLE, 0);
    g_memmap_ptrs = (uint64_t *)
        boot_alloc_ptr(sizeof(uint64_t) * MAX_FINAL_MEMMAP, SKYBOOT_MEMMAP_BOOTLOADER_RECLAIMABLE, 0);
    if (!g_memmap_response || !g_memmap_entries || !g_memmap_ptrs) return -1;
    return 0;
}


int boot_is_reserved(uint64_t base, uint64_t length) {
    uint64_t end = base + length;
    for (int i = 0; i < g_res_count; i++) {
        uint64_t rb = g_res[i].base;
        uint64_t rend = rb + g_res[i].length;
        if (base < rend && end > rb) return 1;
    }
    return 0;
}

uint64_t boot_max_ram_top(void) {
    uint64_t top = 0x100000000ULL; /* at least map the low 4 GiB */
    for (int i = 0; i < g_raw_count; i++) {
        uint32_t t = g_raw[i].type;
        if (t == SKYBOOT_MEMMAP_RESERVED || t == SKYBOOT_MEMMAP_BAD_MEMORY ||
            t == SKYBOOT_MEMMAP_RESERVED_MAPPED)
            continue;
        uint64_t end = g_raw[i].base + g_raw[i].length;
        if (end > top) top = end;
    }
    for (int i = 0; i < g_res_count; i++) {
        uint64_t end = g_res[i].base + g_res[i].length;
        if (end > top) top = end;
    }
    if (g_fb.phys) {
        uint64_t fb_end = g_fb.phys + g_fb.pitch * g_fb.height;
        if (fb_end > top) top = fb_end;
    }
    return top;
}

struct tmp_entry { uint64_t base, length, type; };

static int cmp_tmp(const struct tmp_entry *a, const struct tmp_entry *b) {
    if (a->base < b->base) return -1;
    if (a->base > b->base) return 1;
    return 0;
}

static int sort_reservations(void) {
    /* insertion sort by base */
    for (int i = 1; i < g_res_count; i++) {
        struct reservation key = g_res[i];
        int j = i - 1;
        while (j >= 0 && g_res[j].base > key.base) {
            g_res[j + 1] = g_res[j];
            j--;
        }
        g_res[j + 1] = key;
    }
    /* merge same-type adjacent/overlapping reservations */
    int out = 0;
    for (int i = 0; i < g_res_count; i++) {
        struct reservation r = g_res[i];
        if (out > 0) {
            struct reservation *p = &g_res[out - 1];
            uint64_t pend = p->base + p->length;
            if (p->type == r.type && r.base <= pend) {
                uint64_t rend = r.base + r.length;
                if (rend > pend) p->length = rend - p->base;
                continue;
            }
            if (r.base < pend) {
                /* different type overlap: clip new reservation */
                boot_log("boot: WARNING: overlapping reservations %p+%lx (%u) / %p+%lx (%u)\n",
                         (void *)(uintptr_t)p->base, (unsigned long)p->length, p->type,
                         (void *)(uintptr_t)r.base, (unsigned long)r.length, r.type);
                if (r.base + r.length <= pend) continue;
                uint64_t delta = pend - r.base;
                r.base = pend;
                r.length -= delta;
            }
        }
        g_res[out++] = r;
    }
    g_res_count = out;
    return 0;
}

static int add_final(struct tmp_entry *list, int count, uint64_t base, uint64_t length, uint64_t type) {
    if (count >= MAX_FINAL_MEMMAP || !length) return count;
    list[count].base = base;
    list[count].length = length;
    list[count].type = type;
    return count + 1;
}

int boot_build_memmap(void) {
    struct tmp_entry raw[MAX_RAW_MEMMAP];
    int nraw = 0;
    for (int i = 0; i < g_raw_count; i++) {
        uint64_t b = g_raw[i].base;
        uint64_t len = g_raw[i].length;
        if (!len) continue;
        uint32_t t = g_raw[i].type;
        if (t == SKYBOOT_MEMMAP_USABLE) {
            b = (b + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
            uint64_t e = (b + len) & ~(PAGE_SIZE - 1);
            if (e <= b) continue;
            raw[nraw].base = b;
            raw[nraw].length = e - b;
            raw[nraw].type = t;
        } else if (t == SKYBOOT_MEMMAP_BAD_MEMORY) {
            uint64_t b2 = b & ~(PAGE_SIZE - 1);
            uint64_t e2 = (b + len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
            raw[nraw].base = b2;
            raw[nraw].length = e2 - b2;
            raw[nraw].type = t;
        } else {
            uint64_t b2 = b & ~(PAGE_SIZE - 1);
            uint64_t e2 = (b + len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
            raw[nraw].base = b2;
            raw[nraw].length = e2 - b2;
            raw[nraw].type = t;
        }
        nraw++;
    }
    /* sort raw */
    for (int i = 1; i < nraw; i++) {
        struct tmp_entry key = raw[i];
        int j = i - 1;
        while (j >= 0 && cmp_tmp(&raw[j], &key) > 0) { raw[j + 1] = raw[j]; j--; }
        raw[j + 1] = key;
    }
    /* merge adjacent same type raw entries */
    int m = 0;
    for (int i = 0; i < nraw; i++) {
        if (m > 0 && raw[m - 1].type == raw[i].type &&
            raw[m - 1].base + raw[m - 1].length == raw[i].base) {
            raw[m - 1].length += raw[i].length;
        } else {
            raw[m++] = raw[i];
        }
    }
    nraw = m;

    sort_reservations();

    static struct tmp_entry fin[MAX_FINAL_MEMMAP];
    int n = 0;
    for (int i = 0; i < nraw; i++) {
        uint64_t cur = raw[i].base;
        uint64_t end = cur + raw[i].length;
        for (int r = 0; r < g_res_count && cur < end; r++) {
            uint64_t rb = g_res[r].base;
            uint64_t rend = rb + g_res[r].length;
            if (rend <= cur) continue;
            if (rb >= end) break;
            if (rb > cur) n = add_final(fin, n, cur, rb - cur, raw[i].type);
            if (rend > cur) cur = rend;
        }
        if (cur < end) n = add_final(fin, n, cur, end - cur, raw[i].type);
    }
    for (int i = 0; i < g_res_count; i++) {
        n = add_final(fin, n, g_res[i].base, g_res[i].length, g_res[i].type);
    }
    /* sort final */
    for (int i = 1; i < n; i++) {
        struct tmp_entry key = fin[i];
        int j = i - 1;
        while (j >= 0 && cmp_tmp(&fin[j], &key) > 0) { fin[j + 1] = fin[j]; j--; }
        fin[j + 1] = key;
    }
    /* merge adjacent same type (and overlapping same type) */
    m = 0;
    for (int i = 0; i < n; i++) {
        if (m > 0 && fin[m - 1].type == fin[i].type &&
            fin[i].base <= fin[m - 1].base + fin[m - 1].length) {
            uint64_t e = fin[i].base + fin[i].length;
            uint64_t pe = fin[m - 1].base + fin[m - 1].length;
            if (e > pe) fin[m - 1].length = e - fin[m - 1].base;
        } else {
            fin[m++] = fin[i];
        }
    }
    n = m;
    if (n > MAX_FINAL_MEMMAP) n = MAX_FINAL_MEMMAP;

    if ((uint64_t)n * sizeof(struct skyboot_memmap_entry) >
        sizeof(struct skyboot_memmap_entry) * MAX_FINAL_MEMMAP) {
        boot_log("boot: memmap overflow\n");
        return -1;
    }

    uint64_t entries_phys = ptr_to_phys(g_memmap_entries);
    uint64_t ptrs_phys = ptr_to_phys(g_memmap_ptrs);
    for (int i = 0; i < n; i++) {
        g_memmap_entries[i].base = fin[i].base;
        g_memmap_entries[i].length = fin[i].length;
        g_memmap_entries[i].type = fin[i].type;
        g_memmap_ptrs[i] = HHDM_OFFSET + entries_phys + (uint64_t)i * sizeof(struct skyboot_memmap_entry);
    }
    g_memmap_response->revision = 0;
    g_memmap_response->entry_count = (uint64_t)n;
    g_memmap_response->entries = HHDM_OFFSET + ptrs_phys;
    g_final_memmap_count = n;
    return 0;
}
