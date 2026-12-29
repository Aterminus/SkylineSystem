//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/*
 * AArch64 early MMU bring-up.
 *
 * Runs with the MMU still disabled, executing from the low identity alias
 * (LMA = VMA = 0x40100000). It builds the static early page tables, programs
 * MAIR/TCR/TTBR, enables the MMU and branches to the high-half kernel entry.
 *
 * Layout (4 KiB granule, 48-bit VA, 4 levels, T0SZ=T1SZ=16):
 *   TTBR0 (low identity)
 *     - 0x40000000 .. 0x7FFFFFFF : 1 GiB Normal WB block (RAM)
 *     - 0x08000000 GICD  64 KiB device nGnRnE
 *     - 0x080A0000 GICR  512 KiB device nGnRnE
 *     - 0x09000000 PL011 4 KiB  device nGnRnE
 *   TTBR1 (high half)
 *     - 0xFFFFFFFF80000000 : kernel 1 GiB block, phys 0x40000000, Normal WB
 *     - 0xFFFF0000040000000: HHDM  1 GiB block, phys 0x40000000, Normal WB
 *
 * This TU must stay free of C++ global constructors and dynamic allocation:
 * everything is built from the static pool below.
 */

#include <stdint.h>
#include <stddef.h>

namespace {

/* ---- 4 KiB granule level indices ---- */
#define L0_IDX(v) (((v) >> 39) & 0x1FFu)
#define L1_IDX(v) (((v) >> 30) & 0x1FFu)
#define L2_IDX(v) (((v) >> 21) & 0x1FFu)
#define L3_IDX(v) (((v) >> 12) & 0x1FFu)

/* ---- descriptor bits ---- */
constexpr uint64_t D_VALID   = 1ULL << 0;
constexpr uint64_t D_TABLE   = 1ULL << 1;   /* table / page descriptor */
constexpr uint64_t D_BLOCK   = 0ULL;        /* block descriptor (L1)  */
constexpr uint64_t D_AF      = 1ULL << 10;  /* access flag             */
constexpr uint64_t D_SH_IS   = 3ULL << 8;   /* inner shareable         */
constexpr uint64_t D_ATTR_NORM  = 0ULL;     /* MAIR attr0: Normal WB   */
constexpr uint64_t D_ATTR_DEV   = 1ULL << 2;/* MAIR attr1: Device      */

constexpr size_t   PT_ENTRIES = 512;
constexpr unsigned PT_COUNT   = 24;         /* enough for the early map */

/* Every helper below runs before the MMU is on, so it must stay in the low
 * identity-mapped .text.boot segment; a high-half .text address would prefetch
 * abort on the first call. */
#define BOOTFN __attribute__((section(".text.boot"), noinline))

/* 10 tables x 512 entries x 8 bytes = 40 KiB, 16 KiB aligned. Placed in the
 * low boot-data segment so it is reachable before the MMU is enabled. */
__attribute__((aligned(16384), section(".boot_data")))
static uint64_t g_pt_pool[PT_COUNT][PT_ENTRIES];

/* Also kept in the low boot-data segment: this is read/written before the
 * MMU is on, so a high-half .bss address would fault pre-MMU. */
__attribute__((section(".boot_data")))
static size_t g_pt_next = 0;

BOOTFN static uint64_t *alloc_table(void) {
    /* Guard against pool exhaustion: a 4 KiB-per-table MMIO map would run
     * past PT_COUNT and silently corrupt .boot_data. Coarse 2 MiB device
     * blocks are used below precisely to stay within this pool. */
    if (g_pt_next >= PT_COUNT) {
        while (1) { }
    }
    uint64_t *t = g_pt_pool[g_pt_next];
    for (size_t i = 0; i < PT_ENTRIES; i++) t[i] = 0;
    g_pt_next++;
    return t;
}

BOOTFN static uint64_t tbl_phys(const uint64_t *t) {
    /* Pre-MMU the pool address is its physical identity address. */
    return (uint64_t)t;
}

/* Return the child table of `parent[idx]`, allocating and wiring a new one
 * when the entry is not valid. Reuses an existing chain on later calls. */
BOOTFN static uint64_t *ensure_table(uint64_t *parent, size_t idx) {
    if (parent[idx] & D_VALID)
        return (uint64_t *)(parent[idx] & ~0xFFFull);
    uint64_t *t = alloc_table();
    parent[idx] = tbl_phys(t) | D_VALID | D_TABLE;
    return t;
}

/* Map a 1 GiB block (level-1 descriptor). Walk: root -> level1 table,
 * block entry in that table. */
BOOTFN static void map_1g(uint64_t *root, uint64_t va, uint64_t pa, uint64_t attr) {
    uint64_t *l1 = ensure_table(root, L0_IDX(va));

    const uint64_t block_pa = pa & ~((1ULL << 30) - 1);
    l1[L1_IDX(va)] = block_pa | D_VALID | D_BLOCK | D_AF | D_SH_IS | attr;
}

/* Map a 2 MiB block (level-2 descriptor). Walk: root -> level1 table ->
 * level2 table, block entry in that table. */
BOOTFN static void map_2m(uint64_t *root, uint64_t va, uint64_t pa, uint64_t attr) {
    uint64_t *l1 = ensure_table(root, L0_IDX(va));
    uint64_t *l2 = ensure_table(l1, L1_IDX(va));

    l2[L2_IDX(va)] = (pa & ~((1ULL << 21) - 1)) | D_VALID | D_BLOCK | D_AF |
                     D_SH_IS | attr;
}

/* Map a single 4 KiB page. */
BOOTFN static void map_4k(uint64_t *root, uint64_t va, uint64_t pa, uint64_t attr) {
    uint64_t *l0 = ensure_table(root, L0_IDX(va));
    uint64_t *l1 = ensure_table(l0, L1_IDX(va));
    uint64_t *l2 = ensure_table(l1, L2_IDX(va));
    uint64_t *l3 = ensure_table(l2, L3_IDX(va));

    l3[L3_IDX(va)] = (pa & ~0xFFFull) | D_VALID | D_TABLE | D_AF | D_SH_IS | attr;
}

/* Map a contiguous range of 4 KiB pages. */
BOOTFN static void map_pages(uint64_t *root, uint64_t va, uint64_t pa, size_t pages,
                      uint64_t attr) {
    for (size_t i = 0; i < pages; i++)
        map_4k(root, va + i * 4096, pa + i * 4096, attr);
}

BOOTFN static void write_mair_el1(uint64_t v) {
    asm volatile("msr mair_el1, %0" :: "r"(v));
}

BOOTFN static void write_tcr_el1(uint64_t v) {
    asm volatile("msr tcr_el1, %0" :: "r"(v));
}

BOOTFN static void write_ttbr0_el1(uint64_t v) {
    asm volatile("msr ttbr0_el1, %0" :: "r"(v));
}

BOOTFN static void write_ttbr1_el1(uint64_t v) {
    asm volatile("msr ttbr1_el1, %0" :: "r"(v));
}

} // namespace

extern "C" {

/* High-half entry provided by the arch startup code (Agent A). */
void aarch64_high_entry(uint64_t dtb_pa);

/* Saved DTB physical address across the MMU switch. The inline asm below
 * references this symbol by its unmangled name, so it must keep C linkage. */
volatile uint64_t g_boot_dtb_pa
    __attribute__((section(".boot_data")));

__attribute__((section(".text.boot")))
void aarch64_mmu_bootstrap(uint64_t dtb_pa) {
    g_boot_dtb_pa = dtb_pa;

    /* ---- zero the pool ---- */
    for (size_t i = 0; i < PT_COUNT; i++)
        for (size_t j = 0; j < PT_ENTRIES; j++)
            g_pt_pool[i][j] = 0;
    g_pt_next = 0;

    uint64_t *root0 = alloc_table();
    uint64_t *root1 = alloc_table();

    /* ---- TTBR0: low identity ---- */
    /* RAM: 2 MiB blocks over the first 256 MiB of RAM (0x40000000). The
     * boot image, stack and early page tables all live in this window. */
    for (uint64_t pa = 0x40000000; pa < 0x50000000; pa += (1ULL << 21))
        map_2m(root0, pa, pa, D_ATTR_NORM);

    /* MMIO device regions, nGnRnE, mapped with coarse 2 MiB blocks. A
     * per-4 KiB page map would allocate one L3 table per page and overflow
     * the early pool (GICR alone is 128 pages). */
    map_2m(root0, 0x08000000, 0x08000000, D_ATTR_DEV); /* GICD  */
    map_2m(root0, 0x080A0000, 0x080A0000, D_ATTR_DEV); /* GICR  */
    map_2m(root0, 0x09000000, 0x09000000, D_ATTR_DEV); /* PL011 */

    /* ---- TTBR1: high half ---- */
    /* Kernel image: cover the linked high-half image with 2 MiB blocks, VA
     * 0xFFFFFFFF80000000+off -> phys __kernel_phys_start+off. The linker
     * aligns the image LMA to 2 MiB, so block offsets line up. */
    extern char __kernel_phys_start[];
    extern char __kernel_phys_end[];
    uint64_t kpa  = (uint64_t)__kernel_phys_start;
    uint64_t kend = (uint64_t)__kernel_phys_end;
    uint64_t kva  = 0xFFFFFFFF80000000ULL;
    while (kpa < kend) {
        map_2m(root1, kva, kpa, D_ATTR_NORM);
        kva  += (1ULL << 21);
        kpa  += (1ULL << 21);
    }
    /* HHDM: 0xFFFF0000040000000 -> phys 0x40000000, 1 GiB block. */
    map_1g(root1, 0xFFFF000000000000ULL + 0x40000000, 0x40000000, D_ATTR_NORM);
    /* HHDM aliases for the early MMIO windows, device nGnRnE. The whole
     * 0x08000000 .. 0x081FFFFF 2 MiB block holds GICD and both GICR
     * frames; PL011 sits in its own 2 MiB block at 0x09000000. */
    const uint64_t hhdm = 0xFFFF000000000000ULL;
    map_2m(root1, hhdm + 0x08000000, 0x08000000, D_ATTR_DEV); /* GICD + GICR0/1 */
    map_2m(root1, hhdm + 0x09000000, 0x09000000, D_ATTR_DEV); /* PL011 */

    /* ---- MAIR_EL1: attr0 Normal WB (0xFF), attr1 Device nGnRnE (0x00) ---- */
    write_mair_el1(0xFFULL);

    /* ---- TCR_EL1 ----
     * T0SZ=16, T1SZ=16, TG0=4KiB, TG1=4KiB, SH=inner, ORGN/IRGN=Normal,
     * IPS=40-bit, EPD0/EPD1=0, TBI=0. */
    const uint64_t tcr =
        (16ULL << 0)    | /* T0SZ  */
        (1ULL << 8)     | /* IRGN0 */
        (1ULL << 10)    | /* ORGN0 */
        (3ULL << 12)    | /* SH0   */
        (0ULL << 14)    | /* TG0   */
        (16ULL << 16)   | /* T1SZ  */
        (1ULL << 24)    | /* IRGN1 */
        (1ULL << 26)    | /* ORGN1 */
        (3ULL << 28)    | /* SH1   */
        (0ULL << 30)    | /* TG1 = 4 KiB */
        (2ULL << 32);    /* IPS = 40-bit */
    write_tcr_el1(tcr);

    write_ttbr0_el1(tbl_phys(root0));
    write_ttbr1_el1(tbl_phys(root1));

    asm volatile("dsb ish; isb" ::: "memory");

    /* ---- enable the MMU (SCTLR_EL1.M | C | I) ---- */
    uint64_t sctlr;
    asm volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= (1ULL << 0)  | /* M */
             (1ULL << 2)  | /* C */
             (1ULL << 12);  /* I */
    asm volatile("msr sctlr_el1, %0" :: "r"(sctlr));

    asm volatile(
        "tlbi vmalle1\n"
        "dsb ish\n"
        "isb" ::: "memory");

    /* ---- branch to the high-half kernel entry, x0 = DTB physical ---- */
    asm volatile(
        "ldr x0, =g_boot_dtb_pa\n"
        "ldr x0, [x0]\n"
        "ldr x1, =aarch64_high_entry\n"
        "br x1"
        : : : "x0", "x1", "memory");
}

} // extern "C"
