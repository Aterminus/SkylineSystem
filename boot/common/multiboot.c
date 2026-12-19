/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only */
#include "boot.h"

#define MB1_BOOTLOADER_MAGIC 0x2BADB002u
#define MB2_BOOTLOADER_MAGIC 0x36d76289u
#define MB_INFO_BLOCK_SIZE   (24 * 1024)
#define MB_MAX_MMAP_ENTRIES  MAX_FINAL_MEMMAP

struct mb_state {
    int proto;
    uint64_t block_phys;
    uint8_t *block;
    char cmdline[256];
    char loader[64];
    struct mb_module_input mods[MAX_MODULES];
    int mod_count;
    char mod_cmdlines[MAX_MODULES][256];
    uint64_t rsdp_phys;
    int valid;
};

static struct mb_state mb;

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t map_type(uint64_t sky_type) {
    switch (sky_type) {
    case SKYBOOT_MEMMAP_USABLE: return 1;
    case SKYBOOT_MEMMAP_ACPI_RECLAIMABLE: return 3;
    case SKYBOOT_MEMMAP_ACPI_NVS: return 4;
    case SKYBOOT_MEMMAP_BAD_MEMORY: return 5;
    default: return 2;
    }
}

static void basic_meminfo(uint32_t *lower_kb, uint32_t *upper_kb) {
    uint64_t lower = 0, upper = 0;
    for (int i = 0; i < g_final_memmap_count; i++) {
        struct skyboot_memmap_entry *e = &g_memmap_entries[i];
        if (e->type != SKYBOOT_MEMMAP_USABLE) continue;
        uint64_t b = e->base, end = e->base + e->length;
        if (b < 0x100000ULL) {
            uint64_t e1 = end < 0x100000ULL ? end : 0x100000ULL;
            if (e1 > b) lower += e1 - b;
        }
        if (end > 0x100000ULL) {
            uint64_t b1 = b > 0x100000ULL ? b : 0x100000ULL;
            upper += end - b1;
        }
    }
    lower >>= 10;
    upper >>= 10;
    *lower_kb = lower > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (uint32_t)lower;
    *upper_kb = upper > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (uint32_t)upper;
}

int multiboot_prepare(int proto, const char *cmdline, const char *loader_name,
                      struct mb_module_input *mods, int mod_count,
                      uint32_t *magic_out) {
    memset(&mb, 0, sizeof(mb));
    mb.proto = proto;
    if (proto != PROTO_MULTIBOOT1 && proto != PROTO_MULTIBOOT2) return -1;
    if (mod_count > MAX_MODULES) mod_count = MAX_MODULES;
    mb.mod_count = mod_count;
    for (int i = 0; i < mod_count; i++) {
        mb.mods[i].phys = mods[i].phys;
        mb.mods[i].size = mods[i].size;
        strncpy(mb.mod_cmdlines[i], mods[i].cmdline ? mods[i].cmdline : "", 255);
        mb.mods[i].cmdline = mb.mod_cmdlines[i];
    }
    strncpy(mb.cmdline, cmdline ? cmdline : "", sizeof(mb.cmdline) - 1);
    strncpy(mb.loader, loader_name ? loader_name : SKYBOOT_BOOTLOADER_NAME, sizeof(mb.loader) - 1);
    mb.rsdp_phys = platform_get_rsdp();
    mb.block_phys = boot_alloc(MB_INFO_BLOCK_SIZE, SKYBOOT_MEMMAP_BOOTLOADER_RECLAIMABLE, 0xFFFFFFFFULL);
    if (!mb.block_phys) return -1;
    mb.block = (uint8_t *)phys_to_ptr(mb.block_phys);
    memset(mb.block, 0, MB_INFO_BLOCK_SIZE);
    mb.valid = 1;
    *magic_out = (proto == PROTO_MULTIBOOT1) ? MB1_BOOTLOADER_MAGIC : MB2_BOOTLOADER_MAGIC;
    return 0;
}

static int mb1_build(uint32_t entry, uint32_t *mbi_out) {
    (void)entry;
    uint8_t *blk = mb.block;
    uint32_t base = (uint32_t)mb.block_phys;
    uint32_t off = 0;
    uint32_t info_off = off;
    off += 116; /* struct multiboot_info */

    uint32_t cmdline_off = 0, loader_off = 0;
    if (mb.cmdline[0]) {
        cmdline_off = off;
        strcpy((char *)blk + off, mb.cmdline);
        off += (uint32_t)strlen(mb.cmdline) + 1;
    }
    loader_off = off;
    strcpy((char *)blk + off, mb.loader);
    off += (uint32_t)strlen(mb.loader) + 1;
    while (off & 3) blk[off++] = 0;

    uint32_t mods_off = 0;
    if (mb.mod_count > 0) {
        mods_off = off;
        off += (uint32_t)mb.mod_count * 16;
        while (off & 3) blk[off++] = 0;
        for (int i = 0; i < mb.mod_count; i++) {
            uint32_t cmd_off = off;
            const char *cmd = mb.mods[i].cmdline;
            strcpy((char *)blk + off, cmd ? cmd : "");
            off += (uint32_t)strlen(cmd ? cmd : "") + 1;
            uint8_t *me = blk + mods_off + i * 16;
            uint32_t start = (uint32_t)mb.mods[i].phys;
            uint32_t end = start + mb.mods[i].size;
            memcpy(me + 0, &start, 4);
            memcpy(me + 4, &end, 4);
            memcpy(me + 8, &cmd_off, 4);
            uint32_t z = 0;
            memcpy(me + 12, &z, 4);
        }
        while (off & 3) blk[off++] = 0;
    }

    uint32_t mmap_off = off;
    uint32_t mmap_len = 0;
    if (off + (uint32_t)sizeof(uint32_t) * 2 + MB_MAX_MMAP_ENTRIES * 24 > MB_INFO_BLOCK_SIZE)
        return -1;
    for (int i = 0; i < g_final_memmap_count; i++) {
        struct skyboot_memmap_entry *e = &g_memmap_entries[i];
        uint8_t *me = blk + off;
        uint32_t size = 20;
        uint64_t addr = e->base, len = e->length;
        uint32_t type = map_type(e->type);
        memcpy(me + 0, &size, 4);
        memcpy(me + 4, &addr, 8);
        memcpy(me + 12, &len, 8);
        memcpy(me + 20, &type, 4);
        off += 24;
        mmap_len += 24;
    }

    uint32_t lower = 0, upper = 0;
    basic_meminfo(&lower, &upper);

    uint32_t flags = 0;
    if (mb.cmdline[0]) flags |= (1u << 2);
    if (mb.mod_count) flags |= (1u << 3);
    flags |= (1u << 6);  /* mmap */
    flags |= (1u << 9);  /* boot loader name */
    int have_fb = (g_fb.phys && g_fb.bpp == 32 && g_fb.width && g_fb.height);
    if (have_fb) flags |= (1u << 12);

    memset(blk + info_off, 0, 116);
    memcpy(blk + info_off + 0, &flags, 4);
    memcpy(blk + info_off + 4, &lower, 4);
    memcpy(blk + info_off + 8, &upper, 4);
    if (mb.cmdline[0]) {
        uint32_t p = base + cmdline_off;
        memcpy(blk + info_off + 16, &p, 4);
    }
    if (mb.mod_count) {
        uint32_t cnt = (uint32_t)mb.mod_count;
        uint32_t p = base + mods_off;
        memcpy(blk + info_off + 20, &cnt, 4);
        memcpy(blk + info_off + 24, &p, 4);
    }
    {
        uint32_t p = base + mmap_off;
        memcpy(blk + info_off + 44, &mmap_len, 4);
        memcpy(blk + info_off + 48, &p, 4);
    }
    {
        uint32_t p = base + loader_off;
        memcpy(blk + info_off + 64, &p, 4);
    }
    if (have_fb) {
        uint64_t pa = g_fb.phys;
        uint32_t pitch = (uint32_t)g_fb.pitch;
        uint32_t w = (uint32_t)g_fb.width, h = (uint32_t)g_fb.height;
        uint8_t bpp = 32, ftype = 1;
        uint8_t ci[6];
        ci[0] = g_fb.r_shift; ci[1] = g_fb.r_size;
        ci[2] = g_fb.g_shift; ci[3] = g_fb.g_size;
        ci[4] = g_fb.b_shift; ci[5] = g_fb.b_size;
        memcpy(blk + info_off + 88, &pa, 8);
        memcpy(blk + info_off + 96, &pitch, 4);
        memcpy(blk + info_off + 100, &w, 4);
        memcpy(blk + info_off + 104, &h, 4);
        memcpy(blk + info_off + 108, &bpp, 1);
        memcpy(blk + info_off + 109, &ftype, 1);
        memcpy(blk + info_off + 110, ci, 6);
    }
    *mbi_out = base;
    return 0;
}

static uint32_t mb2_align8(uint32_t v) { return (v + 7) & ~7u; }

static void mb2_tag_hdr(uint8_t *blk, uint32_t off, uint32_t type, uint32_t size) {
    memcpy(blk + off, &type, 4);
    memcpy(blk + off + 4, &size, 4);
}

static int mb2_build(uint32_t entry, uint32_t *mbi_out) {
    (void)entry;
    uint8_t *blk = mb.block;
    uint32_t total_off = 0;
    uint32_t reserved = 0;
    total_off = 8; /* total_size + reserved */
    blk[0] = blk[1] = blk[2] = blk[3] = 0;
    blk[4] = blk[5] = blk[6] = blk[7] = 0;

    /* type 1: command line */
    if (mb.cmdline[0]) {
        uint32_t len = (uint32_t)strlen(mb.cmdline) + 1;
        uint32_t size = mb2_align8(8 + len);
        if (total_off + size > MB_INFO_BLOCK_SIZE) return -1;
        mb2_tag_hdr(blk, total_off, 1, size);
        memcpy(blk + total_off + 8, mb.cmdline, len);
        total_off += size;
    }
    /* type 2: boot loader name */
    {
        uint32_t len = (uint32_t)strlen(mb.loader) + 1;
        uint32_t size = mb2_align8(8 + len);
        if (total_off + size > MB_INFO_BLOCK_SIZE) return -1;
        mb2_tag_hdr(blk, total_off, 2, size);
        memcpy(blk + total_off + 8, mb.loader, len);
        total_off += size;
    }
    /* type 3: modules */
    for (int i = 0; i < mb.mod_count; i++) {
        const char *cmd = mb.mods[i].cmdline ? mb.mods[i].cmdline : "";
        uint32_t len = (uint32_t)strlen(cmd) + 1;
        uint32_t size = mb2_align8(16 + len);
        if (total_off + size > MB_INFO_BLOCK_SIZE) return -1;
        uint32_t start = (uint32_t)mb.mods[i].phys;
        uint32_t end = start + mb.mods[i].size;
        mb2_tag_hdr(blk, total_off, 3, size);
        memcpy(blk + total_off + 8, &start, 4);
        memcpy(blk + total_off + 12, &end, 4);
        memcpy(blk + total_off + 16, cmd, len);
        total_off += size;
    }
    /* type 4: basic meminfo */
    {
        uint32_t lower, upper;
        basic_meminfo(&lower, &upper);
        if (total_off + 16 > MB_INFO_BLOCK_SIZE) return -1;
        mb2_tag_hdr(blk, total_off, 4, 16);
        memcpy(blk + total_off + 8, &lower, 4);
        memcpy(blk + total_off + 12, &upper, 4);
        total_off += 16;
    }
    /* type 6: memory map */
    {
        uint32_t count = (uint32_t)g_final_memmap_count;
        uint32_t size = 16 + count * 24;
        if (total_off + size + 8 > MB_INFO_BLOCK_SIZE) return -1;
        mb2_tag_hdr(blk, total_off, 6, size);
        uint32_t esz = 24, ver = 0;
        memcpy(blk + total_off + 8, &esz, 4);
        memcpy(blk + total_off + 12, &ver, 4);
        uint32_t p = total_off + 16;
        for (uint32_t i = 0; i < count; i++) {
            struct skyboot_memmap_entry *e = &g_memmap_entries[i];
            uint64_t addr = e->base, len = e->length;
            uint32_t type = map_type(e->type);
            uint32_t zero = 0;
            memcpy(blk + p, &addr, 8);
            memcpy(blk + p + 8, &len, 8);
            memcpy(blk + p + 16, &type, 4);
            memcpy(blk + p + 20, &zero, 4);
            p += 24;
        }
        total_off += size;
    }
    /* type 8: framebuffer */
    if (g_fb.phys && g_fb.bpp == 32 && g_fb.width && g_fb.height) {
        uint32_t size = mb2_align8(40);
        if (total_off + size > MB_INFO_BLOCK_SIZE) return -1;
        mb2_tag_hdr(blk, total_off, 8, size);
        uint64_t pa = g_fb.phys;
        uint32_t pitch = (uint32_t)g_fb.pitch;
        uint32_t w = (uint32_t)g_fb.width, h = (uint32_t)g_fb.height;
        uint8_t bpp = 32, ftype = 1;
        uint16_t res = 0;
        memcpy(blk + total_off + 8, &pa, 8);
        memcpy(blk + total_off + 16, &pitch, 4);
        memcpy(blk + total_off + 20, &w, 4);
        memcpy(blk + total_off + 24, &h, 4);
        memcpy(blk + total_off + 28, &bpp, 1);
        memcpy(blk + total_off + 29, &ftype, 1);
        memcpy(blk + total_off + 30, &res, 2);
        blk[total_off + 32] = g_fb.r_shift;
        blk[total_off + 33] = g_fb.r_size;
        blk[total_off + 34] = g_fb.g_shift;
        blk[total_off + 35] = g_fb.g_size;
        blk[total_off + 36] = g_fb.b_shift;
        blk[total_off + 37] = g_fb.b_size;
        total_off += size;
    }
    /* ACPI RSDP tags */
    if (mb.rsdp_phys) {
        const uint8_t *rsdp = (const uint8_t *)(uintptr_t)mb.rsdp_phys;
        if (memcmp(rsdp, "RSD PTR ", 8) == 0) {
            uint32_t size14 = mb2_align8(8 + 20);
            if (total_off + size14 <= MB_INFO_BLOCK_SIZE) {
                mb2_tag_hdr(blk, total_off, 14, size14);
                memcpy(blk + total_off + 8, rsdp, 20);
                total_off += size14;
            }
            uint8_t rev = rsdp[15];
            if (rev >= 2) {
                uint32_t len = rd32(rsdp + 20);
                if (len < 36) len = 36;
                if (len > 128) len = 128;
                uint32_t size15 = mb2_align8(8 + len);
                if (total_off + size15 <= MB_INFO_BLOCK_SIZE) {
                    mb2_tag_hdr(blk, total_off, 15, size15);
                    memcpy(blk + total_off + 8, rsdp, len);
                    total_off += size15;
                }
            }
        }
    }
    /* end tag */
    if (total_off + 8 > MB_INFO_BLOCK_SIZE) return -1;
    mb2_tag_hdr(blk, total_off, 0, 8);
    total_off += 8;
    memcpy(blk, &total_off, 4);
    memcpy(blk + 4, &reserved, 4);
    *mbi_out = (uint32_t)mb.block_phys;
    return 0;
}

int multiboot_finish(uint32_t entry, uint32_t *mbi_out) {
    if (!mb.valid) return -1;
    if (mb.proto == PROTO_MULTIBOOT1) return mb1_build(entry, mbi_out);
    return mb2_build(entry, mbi_out);
}
