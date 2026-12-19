/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only */
#include "boot.h"

#define PML4_IDX(v) (((v) >> 39) & 0x1FF)
#define PDPT_IDX(v) (((v) >> 30) & 0x1FF)
#define PD_IDX(v)   (((v) >> 21) & 0x1FF)
#define PT_IDX(v)   (((v) >> 12) & 0x1FF)
#define PTE_ADDR_MASK 0x000FFFFFFFFFF000ULL

static uint64_t g_pml4_phys;

static uint64_t alloc_table(void) {
    uint64_t pa = boot_alloc(PAGE_SIZE, SKYBOOT_MEMMAP_BOOTLOADER_RECLAIMABLE, 0);
    if (pa) memset(phys_to_ptr(pa), 0, PAGE_SIZE);
    return pa;
}

static uint64_t ensure_table(uint64_t table_phys, int idx) {
    uint64_t *tbl = (uint64_t *)phys_to_ptr(table_phys);
    if (!(tbl[idx] & 1)) {
        uint64_t next = alloc_table();
        if (!next) return 0;
        tbl[idx] = next | 0x3; /* present | rw */
    }
    return tbl[idx] & PTE_ADDR_MASK;
}

static int map_2mb(uint64_t pml4_phys, uint64_t virt, uint64_t phys) {
    uint64_t pdpt = ensure_table(pml4_phys, PML4_IDX(virt));
    if (!pdpt) return -1;
    uint64_t pd = ensure_table(pdpt, PDPT_IDX(virt));
    if (!pd) return -1;
    uint64_t *pdt = (uint64_t *)phys_to_ptr(pd);
    pdt[PD_IDX(virt)] = (phys & ~(PAGE_2MB - 1)) | 0x83; /* present | rw | ps */
    return 0;
}

static int map_4k(uint64_t pml4_phys, uint64_t virt, uint64_t phys) {
    uint64_t pdpt = ensure_table(pml4_phys, PML4_IDX(virt));
    if (!pdpt) return -1;
    uint64_t pd = ensure_table(pdpt, PDPT_IDX(virt));
    if (!pd) return -1;
    uint64_t pt = ensure_table(pd, PD_IDX(virt));
    if (!pt) return -1;
    uint64_t *ptt = (uint64_t *)phys_to_ptr(pt);
    ptt[PT_IDX(virt)] = (phys & PTE_ADDR_MASK) | 0x3; /* present | rw */
    return 0;
}

uint64_t paging_init(uint64_t max_phys_top, uint64_t fb_phys, uint64_t fb_size) {
    uint64_t top = boot_max_ram_top();
    if (max_phys_top > top) top = max_phys_top;
    if (fb_phys) {
        uint64_t fb_end = fb_phys + fb_size;
        if (fb_end > top) top = fb_end;
    }
    if (top < 0x100000000ULL) top = 0x100000000ULL;
    top = (top + PAGE_2MB - 1) & ~(PAGE_2MB - 1);

    g_pml4_phys = alloc_table();
    if (!g_pml4_phys) return 0;
    /* identity map (needed for loader, AP trampoline & MMIO including LAPIC) */
    for (uint64_t p = 0; p < top; p += PAGE_2MB) {
        if (map_2mb(g_pml4_phys, p, p) != 0) return 0;
    }
    /* HHDM */
    for (uint64_t p = 0; p < top; p += PAGE_2MB) {
        if (map_2mb(g_pml4_phys, HHDM_OFFSET + p, p) != 0) return 0;
    }
    boot_log("boot: page tables at %p, identity+HHDM cover 0..%lu MiB\n",
             (void *)(uintptr_t)g_pml4_phys, (unsigned long)(top >> 20));
    return g_pml4_phys;
}

int paging_map_kernel(uint64_t virt, uint64_t phys, uint64_t size, int flags) {
    (void)flags;
    uint64_t off = 0;
    while (off < size) {
        if (map_4k(g_pml4_phys, virt + off, phys + off) != 0) return -1;
        off += PAGE_SIZE;
    }
    return 0;
}
