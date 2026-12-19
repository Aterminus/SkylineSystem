/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only */
#include "boot.h"

#define BIOS_REGS_ADDR   0x9E00UL
#define BIOS_INTNO_ADDR  0x9D24UL
#define BIOS_DAP_ADDR    0x9D00UL
#define BIOS_BOOTDRIVE   (*(volatile uint8_t *)0x9FF0UL)
#define BIOS_E820_COUNT  (*(volatile uint32_t *)0x9FF4UL)
#define BIOS_VBE_OK      (*(volatile uint8_t *)0x9FFAUL)
#define BIOS_MEDIUM_CD   (*(volatile uint8_t *)0x9D3BUL)
#define BIOS_VBE_MODEINFO 0x2200UL
#define BIOS_E820_BUF    0x1000UL
#define BIOS_EDD_BUF     0x9D50UL

struct bios_regs {
    uint32_t eax, ebx, ecx, edx, esi, edi, ebp, eflags;
};

static struct raw_mem_entry g_raw[MAX_RAW_MEMMAP];
static int g_raw_count;
static uint64_t g_alloc_cursor = 16ULL * 1024 * 1024;
static uint64_t g_pml4_phys;
static int g_block_size = 512;
static uint8_t g_boot_drive;

static uint16_t rd16(const void *p) { const uint8_t *b = p; return (uint16_t)(b[0] | (b[1] << 8)); }
static uint32_t rd32(const void *p) {
    const uint8_t *b = p;
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}
static uint64_t rd64(const void *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32((const uint8_t *)p + 4) << 32);
}
static void wr16(void *p, uint16_t v) { uint8_t *b = p; b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); }
static void wr32(void *p, uint32_t v) {
    uint8_t *b = p;
    b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); b[2] = (uint8_t)(v >> 16); b[3] = (uint8_t)(v >> 24);
}
static void wr64(void *p, uint64_t v) { wr32(p, (uint32_t)v); wr32((uint8_t *)p + 4, (uint32_t)(v >> 32)); }

static void pic_remap_and_mask(void) {
    /* Put the legacy 8259s at the usual 0x20/0x28 vectors and mask every
     * line before handing control to the kernel.  SeaBIOS leaves IRQ0 at
     * vector 0x08, which would otherwise be delivered as a bogus double
     * fault once the kernel enables interrupts before taking over the APIC. */
    boot_outb(0x20, 0x11);
    boot_outb(0xA0, 0x11);
    boot_outb(0x21, 0x20);
    boot_outb(0xA1, 0x28);
    boot_outb(0x21, 0x04);
    boot_outb(0xA1, 0x02);
    boot_outb(0x21, 0x01);
    boot_outb(0xA1, 0x01);
    boot_outb(0x21, 0xFF);
    boot_outb(0xA1, 0xFF);
}

static void bios_call(uint8_t intno) {
    *(volatile uint32_t *)(uintptr_t)BIOS_INTNO_ADDR = intno;
    ((void (*)(void))(uintptr_t)0x8200UL)();
}

void platform_init(void) {
    pic_remap_and_mask();
    boot_reserve(0, 0x100000ULL, SKYBOOT_MEMMAP_RESERVED);

    /* E820 map collected by stage 2 */
    uint32_t cnt = BIOS_E820_COUNT;
    if (cnt > 64) cnt = 64;
    g_raw_count = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        const uint8_t *e = (const uint8_t *)(uintptr_t)(BIOS_E820_BUF + i * 24);
        uint64_t base = rd64(e);
        uint64_t len = rd64(e + 8);
        uint32_t type = rd32(e + 16);
        if (!len) continue;
        uint32_t sk;
        switch (type) {
        case 1: sk = SKYBOOT_MEMMAP_USABLE; break;
        case 2: sk = SKYBOOT_MEMMAP_RESERVED; break;
        case 3: sk = SKYBOOT_MEMMAP_ACPI_RECLAIMABLE; break;
        case 4: sk = SKYBOOT_MEMMAP_ACPI_NVS; break;
        case 5: sk = SKYBOOT_MEMMAP_BAD_MEMORY; break;
        default: sk = SKYBOOT_MEMMAP_RESERVED; break;
        }
        if (g_raw_count >= MAX_RAW_MEMMAP) break;
        g_raw[g_raw_count].base = base;
        g_raw[g_raw_count].length = len;
        g_raw[g_raw_count].type = sk;
        g_raw[g_raw_count].pad = 0;
        g_raw_count++;
    }
    boot_set_raw_memmap(g_raw, g_raw_count);

    /* Framebuffer from VBE mode info block */
    memset(&g_fb, 0, sizeof(g_fb));
    if (BIOS_VBE_OK) {
        const uint8_t *mi = (const uint8_t *)(uintptr_t)BIOS_VBE_MODEINFO;
        uint32_t pa = rd32(mi + 40);
        uint16_t w = rd16(mi + 18), h = rd16(mi + 20), pitch = rd16(mi + 16);
        if (pa && w && h && mi[25] == 32 && mi[27] == 6) {
            g_fb.phys = pa;
            g_fb.width = w;
            g_fb.height = h;
            g_fb.pitch = pitch ? pitch : (uint64_t)w * 4;
            g_fb.bpp = 32;
            g_fb.memory_model = 1;
            g_fb.r_size = mi[31]; g_fb.r_shift = mi[32];
            g_fb.g_size = mi[33]; g_fb.g_shift = mi[34];
            g_fb.b_size = mi[35]; g_fb.b_shift = mi[36];
        }
    }

    /* Query EDD parameters for the boot drive */
    memset((void *)(uintptr_t)BIOS_EDD_BUF, 0, 32);
    wr16((void *)(uintptr_t)BIOS_EDD_BUF, 0x1E);
    struct bios_regs *r = (struct bios_regs *)(uintptr_t)BIOS_REGS_ADDR;
    memset(r, 0, sizeof(*r));
    r->eax = 0x4800;
    r->edx = BIOS_BOOTDRIVE;
    r->esi = BIOS_EDD_BUF;
    bios_call(0x13);
    uint16_t bps = 0;
    uint64_t total = 0;
    if (!(r->eflags & 1)) {
        bps = rd16((void *)(uintptr_t)(BIOS_EDD_BUF + 24));
        total = rd64((void *)(uintptr_t)(BIOS_EDD_BUF + 16));
    }
    g_boot_drive = BIOS_BOOTDRIVE;
    if (bps == 512 || bps == 2048) g_block_size = bps;
    else g_block_size = BIOS_MEDIUM_CD ? 2048 : 512;
    if (bps != 512 && bps != 2048 && BIOS_MEDIUM_CD) g_block_size = 2048;

    boot_log("bios: E820 %d entries, VBE %s, drive=%02x bps=%u total=%llu\n",
             g_raw_count, g_fb.phys ? "active" : "off", g_boot_drive, (unsigned)bps,
             (unsigned long long)total);

    g_blk_dev_count = platform_enumerate_blocks(g_blk_devs, MAX_BLOCK_DEVS);
    boot_log("bios: enumerated %d block device(s)\n", g_blk_dev_count);
}

int platform_enumerate_blocks(struct blk_dev *devs, int max_devs) {
    if (max_devs <= 0) return 0;
    memset(&devs[0], 0, sizeof(devs[0]));
    if (g_block_size == 2048) {
        strcpy(devs[0].name, "cd0");
        devs[0].flags = 1;
    } else {
        strcpy(devs[0].name, "hda");
        devs[0].flags = 0;
    }
    devs[0].block_size = (uint32_t)g_block_size;
    devs[0].block_count = 0x7FFFFFFFULL;
    devs[0].ctx = g_boot_drive;
    return 1;
}

int platform_read_blocks(struct blk_dev *dev, uint64_t lba, uint32_t count, void *buf) {
    uint32_t bs = dev->block_size;
    if (bs != 512 && bs != 2048) return -1;
    uint8_t *dst = (uint8_t *)buf;
    while (count) {
        uint32_t p = (uint32_t)(uintptr_t)dst;
        uint32_t to_boundary = 0x10000u - (p & 0xFFFFu);
        uint32_t maxb = to_boundary / bs;
        if (maxb == 0) {
            /* fall back to a low bounce buffer chunk */
            return -1;
        }
        uint32_t chunk = count < maxb ? count : maxb;
        if (chunk > 0xFFFF) chunk = 0xFFFF;

        volatile uint8_t *dap = (volatile uint8_t *)(uintptr_t)BIOS_DAP_ADDR;
        dap[0] = 0x10; dap[1] = 0;
        wr16((void *)(uintptr_t)(BIOS_DAP_ADDR + 2), (uint16_t)chunk);
        wr16((void *)(uintptr_t)(BIOS_DAP_ADDR + 4), (uint16_t)(p & 0xF));
        wr16((void *)(uintptr_t)(BIOS_DAP_ADDR + 6), (uint16_t)(p >> 4));
        wr64((void *)(uintptr_t)(BIOS_DAP_ADDR + 8), lba);

        struct bios_regs *r = (struct bios_regs *)(uintptr_t)BIOS_REGS_ADDR;
        memset(r, 0, sizeof(*r));
        r->eax = 0x4200;
        r->edx = dev->ctx ? (uint32_t)dev->ctx : (uint32_t)g_boot_drive;
        r->esi = BIOS_DAP_ADDR;
        bios_call(0x13);
        if (r->eflags & 1) {
            boot_log("bios: int13 read failed lba=%llu count=%u err=%02x\n",
                     (unsigned long long)lba, chunk, (unsigned)(r->eax & 0xFF));
            return -1;
        }
        dst += (uint64_t)chunk * bs;
        lba += chunk;
        count -= chunk;
    }
    return 0;
}

uint64_t platform_alloc_pages(uint64_t size, uint64_t max_addr) {
    size = (size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (!size) size = PAGE_SIZE;
    uint64_t limit = (max_addr == 0 || max_addr >= 0xFFFFFFFFULL) ? 0x100000000ULL : max_addr;
    if (limit > 0x100000000ULL) limit = 0x100000000ULL;
    for (int i = 0; i < g_raw_count; i++) {
        if (g_raw[i].type != SKYBOOT_MEMMAP_USABLE) continue;
        uint64_t rb = g_raw[i].base;
        uint64_t re = rb + g_raw[i].length;
        if (re > 0x100000000ULL) re = 0x100000000ULL;
        if (re <= 16ULL * 1024 * 1024) continue;
        if (rb >= limit) continue;
        if (re > limit) re = limit;
        uint64_t b = rb;
        if (b < 16ULL * 1024 * 1024) b = 16ULL * 1024 * 1024;
        if (b < g_alloc_cursor) b = g_alloc_cursor;
        b = (b + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        while (b + size <= re) {
            if (!boot_is_reserved(b, size)) {
                g_alloc_cursor = b + size;
                return b;
            }
            b += PAGE_SIZE;
        }
    }
    return 0;
}

int platform_claim_range(uint64_t base, uint64_t len) {
    boot_reserve(base, len, SKYBOOT_MEMMAP_RESERVED);
    return 0;
}

static int acpi_checksum(const uint8_t *p, int len) {
    uint8_t s = 0;
    for (int i = 0; i < len; i++) s = (uint8_t)(s + p[i]);
    return s == 0;
}

uint64_t platform_get_rsdp(void) {
    uint16_t ebda = *(volatile uint16_t *)(uintptr_t)0x40EUL;
    uint64_t start = (uint64_t)ebda << 4;
    if (start >= 0x400 && start < 0xA0000) {
        for (uint64_t p = start; p < start + 1024; p += 16) {
            const uint8_t *q = (const uint8_t *)(uintptr_t)p;
            if (memcmp(q, "RSD PTR ", 8) == 0 && acpi_checksum(q, 20)) return p;
        }
    }
    for (uint64_t p = 0xE0000; p < 0x100000; p += 16) {
        const uint8_t *q = (const uint8_t *)(uintptr_t)p;
        if (memcmp(q, "RSD PTR ", 8) == 0 && acpi_checksum(q, 20)) return p;
    }
    return 0;
}

static uint8_t cmos_read(uint8_t reg) {
    boot_outb(0x70, (uint8_t)(0x80 | reg));
    return boot_inb(0x71);
}
static uint8_t bcd_to_bin(uint8_t v) { return (uint8_t)((v & 0x0F) + ((v >> 4) * 10)); }

uint64_t platform_get_boot_time(void) {
    for (uint32_t i = 0; i < 1000000; i++) {
        if (!(cmos_read(0x0A) & 0x80)) break;
    }
    uint8_t sec = cmos_read(0x00), min = cmos_read(0x02), raw_hour = cmos_read(0x04);
    uint8_t day = cmos_read(0x07), month = cmos_read(0x08), year = cmos_read(0x09);
    uint8_t regb = cmos_read(0x0B);
    int pm = (raw_hour & 0x80) != 0;
    uint8_t hour = (uint8_t)(raw_hour & 0x7F);
    if (!(regb & 0x04)) { /* BCD */
        sec = bcd_to_bin(sec); min = bcd_to_bin(min); hour = bcd_to_bin(hour);
        day = bcd_to_bin(day); month = bcd_to_bin(month); year = bcd_to_bin(year);
    }
    if (!(regb & 0x02)) { /* 12-hour mode */
        if (hour == 12) hour = pm ? 12 : 0;
        else if (pm) hour = (uint8_t)(hour + 12);
    }
    if (month == 0 || month > 12 || day == 0) return 0;
    int full_year = 2000 + year;
    static const int mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    uint64_t days = 0;
    for (int y = 1970; y < full_year; y++) {
        int leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
        days += leap ? 366 : 365;
    }
    for (int m = 1; m < month; m++) {
        days += mdays[m - 1];
        if (m == 2 && (full_year % 4 == 0 && (full_year % 100 != 0 || full_year % 400 == 0))) days++;
    }
    days += (uint64_t)(day - 1);
    return days * 86400ULL + (uint64_t)hour * 3600ULL + (uint64_t)min * 60ULL + sec;
}

int platform_wait_key(uint32_t timeout_ms) {
    uint32_t elapsed = 0;
    for (;;) {
        struct bios_regs *r = (struct bios_regs *)(uintptr_t)BIOS_REGS_ADDR;
        memset(r, 0, sizeof(*r));
        r->eax = 0x0100;
        bios_call(0x16);
        if (!(r->eflags & 0x40)) {
            memset(r, 0, sizeof(*r));
            r->eax = 0x0000;
            bios_call(0x16);
            uint8_t al = (uint8_t)(r->eax & 0xFF);
            uint8_t ah = (uint8_t)((r->eax >> 8) & 0xFF);
            if (al == 0) {
                if (ah == 0x48) return 0x80;
                if (ah == 0x50) return 0x81;
                return 0;
            }
            return al;
        }
        if (elapsed >= timeout_ms) return 0;
        uint32_t step = 10;
        if (elapsed + step > timeout_ms) step = timeout_ms - elapsed;
        boot_pit_delay_us(step * 1000);
        elapsed += step;
    }
}

void platform_wait_ms(uint32_t ms) {
    while (ms) {
        uint32_t chunk = ms > 50 ? 50 : ms;
        boot_pit_delay_us(chunk * 1000);
        ms -= chunk;
    }
}

void platform_prepare_ap(uint64_t pml4_phys) { (void)pml4_phys; }

void platform_boot_prepare(uint64_t pml4_phys) {
    g_pml4_phys = pml4_phys;
    __asm__ __volatile__("cli" ::: "memory");
}

extern void bios_enter_long_native(uint32_t pml4);
extern void bios_jump_multiboot(uint32_t magic, uint32_t entry, uint32_t mbi);

void platform_boot_native(uint64_t entry, uint64_t info_hhdm) {
    *(volatile uint64_t *)(uintptr_t)0x9D40UL = entry;
    *(volatile uint64_t *)(uintptr_t)0x9D48UL = info_hhdm;
    bios_enter_long_native((uint32_t)g_pml4_phys);
    for (;;) __asm__ __volatile__("hlt");
}

void platform_boot_multiboot(uint32_t magic, uint32_t entry, uint32_t mbi_phys) {
    bios_jump_multiboot(magic, entry, mbi_phys);
    for (;;) __asm__ __volatile__("hlt");
}

const char *platform_name(void) { return "BIOS"; }
int platform_paging_supported(void) { return (int)boot_cpu_has_long_mode(); }
