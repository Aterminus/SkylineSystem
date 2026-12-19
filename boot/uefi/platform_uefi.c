/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only */
#include "boot.h"
#include "efi.h"

_Static_assert(offsetof(struct efi_system_table, con_in) == 48, "EFI SystemTable ConIn offset");
_Static_assert(offsetof(struct efi_system_table, boot_services) == 96, "EFI SystemTable BootServices offset");
_Static_assert(offsetof(struct efi_system_table, configuration_table) == 112, "EFI SystemTable config offset");
_Static_assert(offsetof(struct efi_boot_services, allocate_pages) == 40, "EFI AllocatePages offset");
_Static_assert(offsetof(struct efi_boot_services, get_memory_map) == 56, "EFI GetMemoryMap offset");
_Static_assert(offsetof(struct efi_boot_services, free_pool) == 72, "EFI FreePool offset");
_Static_assert(offsetof(struct efi_boot_services, handle_protocol) == 152, "EFI HandleProtocol offset");
_Static_assert(offsetof(struct efi_boot_services, exit_boot_services) == 232, "EFI ExitBootServices offset");
_Static_assert(offsetof(struct efi_boot_services, set_watchdog_timer) == 256, "EFI SetWatchdogTimer offset");
_Static_assert(offsetof(struct efi_boot_services, locate_handle_buffer) == 312, "EFI LocateHandleBuffer offset");
_Static_assert(offsetof(struct efi_boot_services, locate_protocol) == 320, "EFI LocateProtocol offset");
_Static_assert(sizeof(struct efi_block_io_media) == 32, "EFI BlockIoMedia size");
_Static_assert(offsetof(struct efi_block_io_protocol, read_blocks) == 24, "EFI ReadBlocks offset");
_Static_assert(offsetof(struct efi_graphics_output_protocol, mode) == 24, "GOP Mode offset");
_Static_assert(offsetof(struct efi_gop_mode, framebuffer_base) == 24, "GOP framebuffer offset");

static efi_handle g_image_handle;
static struct efi_system_table *g_st;
static struct efi_boot_services *g_bs;
static void *g_blk_io[MAX_BLOCK_DEVS];
static uint64_t g_rsdp_phys;
static uint64_t g_boot_time_cached;
static struct raw_mem_entry g_raw[MAX_RAW_MEMMAP];
static int g_raw_count;
static uint8_t g_mmap_buf[131072] __attribute__((aligned(4096)));

static const struct efi_guid g_guid_block_io = {
    0x964e5b21, 0x6459, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}
};
static const struct efi_guid g_guid_gop = {
    0x9042a9de, 0x23dc, 0x4a38, {0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a}
};
static const struct efi_guid g_guid_acpi20 = {
    0x8868e871, 0xe4f1, 0x11d3, {0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81}
};
static const struct efi_guid g_guid_acpi10 = {
    0xeb9d2d30, 0x2d88, 0x11d3, {0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d}
};

typedef efi_status (EFIAPI *fn_allocate_pages_t)(uint32_t, uint32_t, uint64_t, uint64_t *);
typedef efi_status (EFIAPI *fn_get_memory_map_t)(uint64_t *, void *, uint64_t *, uint64_t *, uint32_t *);
typedef efi_status (EFIAPI *fn_exit_boot_services_t)(efi_handle, uint64_t);
typedef efi_status (EFIAPI *fn_set_watchdog_timer_t)(uint64_t, uint64_t, uint64_t, void *);
typedef efi_status (EFIAPI *fn_locate_handle_buffer_t)(uint32_t, const struct efi_guid *, void *, uint64_t *, void **);
typedef efi_status (EFIAPI *fn_handle_protocol_t)(efi_handle, const struct efi_guid *, void **);
typedef efi_status (EFIAPI *fn_locate_protocol_t)(const struct efi_guid *, void *, void **);
typedef efi_status (EFIAPI *fn_free_pool_t)(void *);
typedef efi_status (EFIAPI *fn_read_blocks_t)(void *, uint32_t, uint64_t, uint64_t, void *);
typedef efi_status (EFIAPI *fn_read_key_t)(void *, struct efi_input_key *);

static uint8_t cmos_read(uint8_t reg) {
    boot_outb(0x70, (uint8_t)(0x80 | reg));
    return boot_inb(0x71);
}
static uint8_t bcd2bin(uint8_t v) { return (uint8_t)((v & 0x0F) + ((v >> 4) * 10)); }

static uint64_t read_rtc_time(void) {
    for (uint32_t i = 0; i < 1000000; i++) {
        if (!(cmos_read(0x0A) & 0x80)) break;
    }
    uint8_t sec = cmos_read(0x00), min = cmos_read(0x02), raw_hour = cmos_read(0x04);
    uint8_t day = cmos_read(0x07), month = cmos_read(0x08), year = cmos_read(0x09);
    uint8_t regb = cmos_read(0x0B);
    int pm = (raw_hour & 0x80) != 0;
    uint8_t hour = (uint8_t)(raw_hour & 0x7F);
    if (!(regb & 0x04)) { /* BCD */
        sec = bcd2bin(sec); min = bcd2bin(min); hour = bcd2bin(hour);
        day = bcd2bin(day); month = bcd2bin(month); year = bcd2bin(year);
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

static uint32_t map_uefi_type(uint32_t t) {
    switch (t) {
    case 7: return SKYBOOT_MEMMAP_USABLE;                 /* ConventionalMemory */
    case 1: case 2: case 3: case 4:
        return SKYBOOT_MEMMAP_BOOTLOADER_RECLAIMABLE;     /* Loader and BootServices memory */
    case 9: return SKYBOOT_MEMMAP_ACPI_RECLAIMABLE;
    case 10: return SKYBOOT_MEMMAP_ACPI_NVS;
    case 11: case 12: return SKYBOOT_MEMMAP_RESERVED_MAPPED; /* MMIO */
    default: return SKYBOOT_MEMMAP_RESERVED;
    }
}

static uint32_t mask_shift(uint32_t m) {
    if (!m) return 0;
    uint32_t s = 0;
    while (!(m & 1)) { m >>= 1; s++; }
    return s;
}
static uint32_t mask_size(uint32_t m) {
    uint32_t n = 0;
    while (m) { n += (m & 1); m >>= 1; }
    return n;
}

static uint64_t find_rsdp(void) {
    if (!g_st) return 0;
    uint64_t fallback = 0;
    for (uint64_t i = 0; i < g_st->number_of_table_entries; i++) {
        struct efi_configuration_table *ct = &g_st->configuration_table[i];
        if (memcmp(&ct->vendor_guid, &g_guid_acpi20, sizeof(struct efi_guid)) == 0 &&
            ct->vendor_table) {
            return (uint64_t)(uintptr_t)ct->vendor_table;
        }
        if (memcmp(&ct->vendor_guid, &g_guid_acpi10, sizeof(struct efi_guid)) == 0 &&
            ct->vendor_table) {
            fallback = (uint64_t)(uintptr_t)ct->vendor_table;
        }
    }
    return fallback;
}

static void uefi_setup_gop(void) {
    if (!g_bs) return;
    void *iface = NULL;
    if (((fn_locate_protocol_t)g_bs->locate_protocol)(&g_guid_gop, NULL, &iface) != EFI_SUCCESS ||
        !iface) return;
    struct efi_graphics_output_protocol *gop = (struct efi_graphics_output_protocol *)iface;
    if (!gop->mode || !gop->mode->info) return;
    struct efi_gop_mode_info *mi = gop->mode->info;
    memset(&g_fb, 0, sizeof(g_fb));
    g_fb.phys = gop->mode->framebuffer_base;
    g_fb.width = mi->horizontal_resolution;
    g_fb.height = mi->vertical_resolution;
    g_fb.pitch = (uint64_t)mi->pixels_per_scan_line * 4ULL;
    g_fb.bpp = 32;
    g_fb.memory_model = 1;
    switch (mi->pixel_format) {
    case 0: /* PixelRedGreenBlueReserved8BitPerColor (RGBX) */
        g_fb.r_shift = 0; g_fb.g_shift = 8; g_fb.b_shift = 16;
        g_fb.r_size = g_fb.g_size = g_fb.b_size = 8;
        break;
    case 2: /* PixelBitMask */
        g_fb.r_shift = (uint8_t)mask_shift(mi->red_mask);
        g_fb.g_shift = (uint8_t)mask_shift(mi->green_mask);
        g_fb.b_shift = (uint8_t)mask_shift(mi->blue_mask);
        g_fb.r_size = (uint8_t)mask_size(mi->red_mask);
        g_fb.g_size = (uint8_t)mask_size(mi->green_mask);
        g_fb.b_size = (uint8_t)mask_size(mi->blue_mask);
        break;
    default: /* PixelBlueGreenRedReserved8BitPerColor (BGRX) */
        g_fb.r_shift = 16; g_fb.g_shift = 8; g_fb.b_shift = 0;
        g_fb.r_size = g_fb.g_size = g_fb.b_size = 8;
        break;
    }
    if (g_fb.phys && gop->mode->framebuffer_size) {
        boot_reserve(g_fb.phys, gop->mode->framebuffer_size, SKYBOOT_MEMMAP_FRAMEBUFFER);
    }
    boot_log("uefi: GOP %ux%u pitch=%llu fmt=%u fb=%llx size=%llu\n",
             (unsigned)g_fb.width, (unsigned)g_fb.height, (unsigned long long)g_fb.pitch,
             (unsigned)mi->pixel_format, (unsigned long long)g_fb.phys,
             (unsigned long long)gop->mode->framebuffer_size);
}

void platform_init(void) {
    if (!g_st || !g_bs) return;
    ((fn_set_watchdog_timer_t)g_bs->set_watchdog_timer)(0, 0, 0, NULL);

    boot_reserve(0x7000, PAGE_SIZE, SKYBOOT_MEMMAP_RESERVED);
    boot_reserve(0x8000, PAGE_SIZE, SKYBOOT_MEMMAP_RESERVED);

    g_raw_count = 0;
    uint64_t mapsz = sizeof(g_mmap_buf);
    uint64_t key = 0, dsz = 0;
    uint32_t dver = 0;
    efi_status st = ((fn_get_memory_map_t)g_bs->get_memory_map)(&mapsz, g_mmap_buf, &key, &dsz, &dver);
    if (st == EFI_SUCCESS && dsz >= 32) {
        for (uint64_t off = 0; off + dsz <= mapsz && g_raw_count < MAX_RAW_MEMMAP; off += dsz) {
            const uint8_t *d = g_mmap_buf + off;
            uint32_t type = *(const uint32_t *)(d + 0);
            uint64_t pstart = *(const uint64_t *)(d + 8);
            uint64_t pages = *(const uint64_t *)(d + 24);
            if (!pages) continue;
            uint64_t len = pages * PAGE_SIZE;
            g_raw[g_raw_count].base = pstart;
            g_raw[g_raw_count].length = len;
            g_raw[g_raw_count].type = map_uefi_type(type);
            g_raw[g_raw_count].pad = 0;
            g_raw_count++;
        }
    } else {
        boot_log("uefi: GetMemoryMap failed status=%llx size=%llu\n",
                 (unsigned long long)st, (unsigned long long)mapsz);
    }
    boot_set_raw_memmap(g_raw, g_raw_count);

    uefi_setup_gop();
    g_blk_dev_count = platform_enumerate_blocks(g_blk_devs, MAX_BLOCK_DEVS);
    g_rsdp_phys = find_rsdp();
    g_boot_time_cached = read_rtc_time();
    boot_log("uefi: mmap=%d entries, %d block dev(s), rsdp=%llx\n",
             g_raw_count, g_blk_dev_count, (unsigned long long)g_rsdp_phys);
}

int platform_enumerate_blocks(struct blk_dev *devs, int max_devs) {
    if (!g_bs || max_devs <= 0) return 0;
    void *handles = NULL;
    uint64_t count = 0;
    efi_status st = ((fn_locate_handle_buffer_t)g_bs->locate_handle_buffer)(
        2 /* ByProtocol */, &g_guid_block_io, NULL, &count, &handles);
    if (st != EFI_SUCCESS || !handles) return 0;
    int out = 0;
    efi_handle *ha = (efi_handle *)handles;
    for (uint64_t i = 0; i < count && out < max_devs; i++) {
        void *iface = NULL;
        if (((fn_handle_protocol_t)g_bs->handle_protocol)(ha[i], &g_guid_block_io, &iface) != EFI_SUCCESS)
            continue;
        if (!iface) continue;
        struct efi_block_io_protocol *bio = (struct efi_block_io_protocol *)iface;
        if (!bio->media || !bio->media->media_present || bio->media->logical_partition) continue;
        if (bio->media->block_size == 0) continue;
        memset(&devs[out], 0, sizeof(devs[out]));
        boot_snprintf(devs[out].name, sizeof(devs[out].name), "efi%d", out);
        devs[out].block_size = bio->media->block_size;
        devs[out].block_count = bio->media->last_block + 1;
        devs[out].flags = (bio->media->block_size == 2048) ? 1 : 0;
        devs[out].ctx = out;
        g_blk_io[out] = iface;
        out++;
    }
    ((fn_free_pool_t)g_bs->free_pool)(handles);
    return out;
}

int platform_read_blocks(struct blk_dev *dev, uint64_t lba, uint32_t count, void *buf) {
    if (!g_bs || !dev || dev->ctx < 0 || dev->ctx >= MAX_BLOCK_DEVS) return -1;
    void *iface = g_blk_io[dev->ctx];
    if (!iface) return -1;
    struct efi_block_io_protocol *bio = (struct efi_block_io_protocol *)iface;
    uint64_t bytes = (uint64_t)count * dev->block_size;
    efi_status st = ((fn_read_blocks_t)bio->read_blocks)(iface, bio->media->media_id, lba, bytes, buf);
    return st == EFI_SUCCESS ? 0 : -1;
}

uint64_t platform_alloc_pages(uint64_t size, uint64_t max_addr) {
    if (!g_bs) return 0;
    size = (size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (!size) size = PAGE_SIZE;
    uint64_t pages = size / PAGE_SIZE;
    uint64_t addr = 0;
    uint32_t atype = 0; /* AllocateAnyPages */
    if (max_addr != 0 && max_addr < 0xFFFFFFFFULL) {
        if (max_addr <= size) return 0;
        atype = 1; /* AllocateMaxAddress */
        addr = (max_addr - size) & ~(PAGE_SIZE - 1);
    } else if (max_addr == 0xFFFFFFFFULL) {
        atype = 1;
        addr = (0x100000000ULL - size) & ~(PAGE_SIZE - 1);
    }
    efi_status st = ((fn_allocate_pages_t)g_bs->allocate_pages)(atype, 2 /* EfiLoaderData */, pages, &addr);
    if (st != EFI_SUCCESS || !addr) return 0;
    return addr;
}

int platform_claim_range(uint64_t base, uint64_t len) {
    boot_reserve(base, len, SKYBOOT_MEMMAP_RESERVED);
    return 0;
}

uint64_t platform_get_rsdp(void) { return g_rsdp_phys; }
uint64_t platform_get_boot_time(void) { return g_boot_time_cached; }

int platform_wait_key(uint32_t timeout_ms) {
    if (!g_st || !g_st->con_in) return 0;
    struct efi_simple_text_input_protocol *conin =
        (struct efi_simple_text_input_protocol *)g_st->con_in;
    uint32_t elapsed = 0;
    for (;;) {
        struct efi_input_key key;
        memset(&key, 0, sizeof(key));
        efi_status st = ((fn_read_key_t)conin->read_key_stroke)(conin, &key);
        if (st == EFI_SUCCESS) {
            if (key.unicode_char) {
                if (key.unicode_char == '\r' || key.unicode_char == '\n') return 13;
                if (key.unicode_char < 128) return key.unicode_char;
                continue;
            }
            if (key.scan_code == 0x01) return 0x80;
            if (key.scan_code == 0x02) return 0x81;
            continue;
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

static void exit_boot_services(void) {
    if (!g_bs) return;
    uint64_t key = 0;
    for (int tries = 0; tries < 16; tries++) {
        uint64_t mapsz = sizeof(g_mmap_buf);
        uint64_t dsz = 0;
        uint32_t dver = 0;
        efi_status st = ((fn_get_memory_map_t)g_bs->get_memory_map)(
            &mapsz, g_mmap_buf, &key, &dsz, &dver);
        if (st != EFI_SUCCESS) {
            boot_log("uefi: GetMemoryMap before exit failed %llx\n", (unsigned long long)st);
            continue;
        }
        st = ((fn_exit_boot_services_t)g_bs->exit_boot_services)(g_image_handle, key);
        if (st == EFI_SUCCESS) {
            g_bs = NULL;
            return;
        }
    }
    boot_log("uefi: FATAL: ExitBootServices failed\n");
    for (;;) __asm__ __volatile__("hlt");
}

struct gdt_desc64 {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

static uint64_t g_gdt[3] = {
    0x0000000000000000ULL,
    0x00AF9A000000FFFFULL, /* 0x08 code64 */
    0x00CF92000000FFFFULL  /* 0x10 data64 */
};

extern void uefi_switch_gdt_cr3(void *gdt_desc, uint64_t pml4);
extern void uefi_boot_native(uint64_t entry, uint64_t info_hhdm);
extern void uefi_enter_mb_stub(void);
extern const uint8_t mb_stub_blob[];
extern const uint8_t mb_stub_blob_end[];

void platform_boot_prepare(uint64_t pml4_phys) {
    exit_boot_services();
    if (boot_cpu_has_nx()) {
        uint64_t efer = boot_rdmsr(0xC0000080u);
        boot_wrmsr(0xC0000080u, efer | (1ULL << 11));
    }
    struct gdt_desc64 gd;
    gd.limit = 23;
    gd.base = (uint64_t)(uintptr_t)&g_gdt[0];
    uefi_switch_gdt_cr3(&gd, pml4_phys);
}

void platform_boot_native(uint64_t entry, uint64_t info_hhdm) {
    uefi_boot_native(entry, info_hhdm);
    for (;;) __asm__ __volatile__("hlt");
}

void platform_boot_multiboot(uint32_t magic, uint32_t entry, uint32_t mbi_phys) {
    uint64_t sz = (uint64_t)(mb_stub_blob_end - mb_stub_blob);
    if (sz > 4096) sz = 4096;
    memcpy((void *)(uintptr_t)0x8000, mb_stub_blob, (size_t)sz);
    *(volatile uint32_t *)(uintptr_t)0x8100 = magic;
    *(volatile uint32_t *)(uintptr_t)0x8104 = entry;
    *(volatile uint32_t *)(uintptr_t)0x8108 = mbi_phys;
    uefi_enter_mb_stub();
    for (;;) __asm__ __volatile__("hlt");
}

const char *platform_name(void) { return "UEFI"; }
int platform_paging_supported(void) { return 1; }

efi_status efi_main(void *image_handle, struct efi_system_table *st) {
    g_image_handle = (efi_handle)(uintptr_t)image_handle;
    g_st = st;
    g_bs = st ? st->boot_services : NULL;
    boot_main();
    for (;;) __asm__ __volatile__("hlt");
    return EFI_SUCCESS;
}
