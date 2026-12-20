/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only */
#include "boot.h"

uint64_t g_kernel_entry_virt;
uint64_t g_boot_info_hhdm;
uint64_t g_boot_info_phys;
uint32_t g_mb_magic;
uint32_t g_mb_entry;
uint32_t g_mb_mbi_phys;

static struct boot_config g_cfg;
static struct fs_vol g_vol;
static struct fs_file g_kfile;
static struct skyboot_module g_mods[MAX_MODULES];
static char g_mb_modcmd[MAX_MODULES][256];
static struct mb_module_input g_mb_mods[MAX_MODULES];

static void boot_fail(const char *msg) __attribute__((noreturn));
static void boot_fail(const char *msg) {
    boot_log("boot: FATAL: %s\n", msg);
    for (;;) {
        __asm__ __volatile__("hlt");
    }
}

static void draw_menu(int sel, int remaining) {
    boot_log("\n=== SkylineBoot Menu ===\n");
    for (int i = 0; i < g_cfg.entry_count; i++) {
        const char *proto = g_cfg.entries[i].protocol == PROTO_SKYLINE ? "skyline" :
                            g_cfg.entries[i].protocol == PROTO_MULTIBOOT1 ? "multiboot1" : "multiboot2";
        boot_log("%c %d. %s [%s]\n", i == sel ? '>' : ' ', i + 1,
                 g_cfg.entries[i].name, proto);
    }
    if (remaining > 0) boot_log("Booting in %d s (Enter=default, Up/Down=select, digits=choose)\n", remaining);
    else boot_log("Select an entry (Up/Down, digits, Enter)\n");
}

static int select_entry(void) {
    int sel = g_cfg.default_index;
    if (g_cfg.timeout <= 0 || g_cfg.entry_count <= 1) return sel;

    int remaining = g_cfg.timeout;
    draw_menu(sel, remaining);
    for (;;) {
        int key = platform_wait_key(1000);
        if (key) {
            if (key == '\r' || key == '\n') return sel;
            if (key == 0x80 && sel > 0) sel--;
            else if (key == 0x81 && sel + 1 < g_cfg.entry_count) sel++;
            else if (key >= '1' && key <= '9') {
                int idx = key - '1';
                if (idx < g_cfg.entry_count) { sel = idx; return sel; }
            } else if (key == 13) return sel;
            draw_menu(sel, -1);
            remaining = g_cfg.timeout;
            continue;
        }
        if (remaining > 0) remaining--;
        if (remaining <= 0) return sel;
        draw_menu(sel, remaining);
    }
}

static struct fs_vol *find_kernel_volume(const char *path) {
    for (int i = 0; i < g_blk_dev_count; i++) {
        if (fs_mount(&g_vol, &g_blk_devs[i]) != 0) continue;
        if (fs_open(&g_vol, path, &g_kfile) == 0) {
            boot_log("boot: kernel %s on %s (%lu bytes)\n", path, g_blk_devs[i].name,
                     (unsigned long)g_kfile.size);
            return &g_vol;
        }
    }
    return NULL;
}

static int read_file_all(struct fs_file *f, void *dst) {
    if (f->size > 0xFFFFFFFFULL) return -1;
    return fs_read_at(f, 0, (uint32_t)f->size, dst);
}

static void boot_native(struct boot_entry *e, struct fs_vol *vol) {
    struct loaded_kernel lk;
    if (elf64_load_native(&g_kfile, e->kaslr, &lk) != 0) boot_fail("ELF64 kernel load failed");
    boot_log("boot: kernel loaded entry=0x%llx virt_base=0x%llx phys=0x%llx size=%lu slide=0x%llx\n",
             (unsigned long long)lk.entry, (unsigned long long)lk.virt_base,
             (unsigned long long)lk.phys_base, (unsigned long)lk.image_size,
             (unsigned long long)lk.slide);

    int mod_total = 0;
    for (int i = 0; i < e->module_count && i < MAX_MODULES; i++) {
        struct fs_file mf;
        if (fs_open(vol, e->modules[i].path, &mf) != 0) {
            boot_log("boot: WARNING: module %s not found, skipping\n", e->modules[i].path);
            continue;
        }
        if (mf.size == 0 || mf.size > 0xFFFFFFFFULL) {
            boot_log("boot: WARNING: module %s has invalid size %lu\n", e->modules[i].path,
                     (unsigned long)mf.size);
            continue;
        }
        uint64_t pa = boot_alloc(mf.size, SKYBOOT_MEMMAP_KERNEL_AND_MODULES, 0);
        if (!pa) boot_fail("module allocation failed");
        if (read_file_all(&mf, phys_to_ptr(pa)) != 0) boot_fail("module read failed");
        memset(&g_mods[mod_total], 0, sizeof(g_mods[mod_total]));
        g_mods[mod_total].physical = pa;
        g_mods[mod_total].address = HHDM_OFFSET + pa;
        g_mods[mod_total].size = mf.size;
        strncpy(g_mods[mod_total].path, e->modules[i].path, sizeof(g_mods[mod_total].path) - 1);
        boot_log("boot: module %s loaded at 0x%llx size=%lu\n", e->modules[i].path,
                 (unsigned long long)pa, (unsigned long)mf.size);
        mod_total++;
    }

    uint64_t bi_pa = boot_alloc(PAGE_SIZE, SKYBOOT_MEMMAP_BOOTLOADER_RECLAIMABLE, 0);
    if (!bi_pa) boot_fail("boot info allocation failed");
    memset(phys_to_ptr(bi_pa), 0, PAGE_SIZE);
    uint8_t *bi_raw = (uint8_t *)phys_to_ptr(bi_pa);
    const char *loader = SKYBOOT_BOOTLOADER_NAME;
    uint32_t loader_off = 256;
    uint32_t cmdline_off = 256 + (uint32_t)strlen(loader) + 1;
    if (cmdline_off > 512) cmdline_off = 512;
    strcpy((char *)(bi_raw + loader_off), loader);
    strncpy((char *)(bi_raw + cmdline_off), e->cmdline, PAGE_SIZE - cmdline_off - 1);

    uint64_t mods_pa = 0;
    if (mod_total > 0) {
        mods_pa = boot_alloc(sizeof(struct skyboot_module) * (uint64_t)mod_total,
                             SKYBOOT_MEMMAP_BOOTLOADER_RECLAIMABLE, 0);
        if (!mods_pa) boot_fail("module table allocation failed");
        memcpy(phys_to_ptr(mods_pa), g_mods, sizeof(struct skyboot_module) * (size_t)mod_total);
    }

    uint64_t rsdp_phys = platform_get_rsdp();
    acpi_discover_cpus(rsdp_phys);

    uint64_t fb_size = g_fb.phys ? g_fb.pitch * g_fb.height : 0;
    uint64_t pml4 = paging_init(boot_max_ram_top(), g_fb.phys, fb_size);
    if (!pml4) boot_fail("page table setup failed");
    if (paging_map_kernel(lk.virt_base, lk.phys_base, lk.image_size, 0) != 0)
        boot_fail("kernel mapping failed");

    if (ap_init_data(pml4) != 0) boot_fail("AP data allocation failed");
    if (boot_build_memmap() != 0) boot_fail("final memory map build failed");

    struct skyboot_info *bi = (struct skyboot_info *)bi_raw;
    bi->magic = SKYBOOT_MAGIC;
    bi->version = SKYBOOT_VERSION;
    bi->size = sizeof(*bi);
    bi->hhdm_offset = HHDM_OFFSET;
    bi->kernel_virtual_base = lk.virt_base;
    bi->kernel_physical_base = lk.phys_base;
    bi->paging_mode = SKYBOOT_PAGING_MODE_4LVL;
    bi->rsdp = rsdp_phys ? HHDM_OFFSET + rsdp_phys : 0;
    bi->boot_time = platform_get_boot_time();
    bi->entry = lk.entry;
    bi->memmap = HHDM_OFFSET + ptr_to_phys(g_memmap_response);
    bi->modules = mods_pa ? HHDM_OFFSET + mods_pa : 0;
    bi->module_count = (uint64_t)mod_total;
    bi->mp = HHDM_OFFSET + ptr_to_phys(ap_get_response());
    bi->boot_loader_name = HHDM_OFFSET + bi_pa + loader_off;
    bi->cmdline = HHDM_OFFSET + bi_pa + cmdline_off;

    memset(&bi->fb, 0, sizeof(bi->fb));
    if (g_fb.phys) {
        bi->fb.address = HHDM_OFFSET + g_fb.phys;
        bi->fb.physical = g_fb.phys;
        bi->fb.width = g_fb.width;
        bi->fb.height = g_fb.height;
        bi->fb.pitch = g_fb.pitch;
        bi->fb.bpp = g_fb.bpp;
        bi->fb.memory_model = g_fb.memory_model;
        bi->fb.red_mask_size = g_fb.r_size;
        bi->fb.red_mask_shift = g_fb.r_shift;
        bi->fb.green_mask_size = g_fb.g_size;
        bi->fb.green_mask_shift = g_fb.g_shift;
        bi->fb.blue_mask_size = g_fb.b_size;
        bi->fb.blue_mask_shift = g_fb.b_shift;
    }

    g_kernel_entry_virt = lk.entry;
    g_boot_info_hhdm = HHDM_OFFSET + bi_pa;
    g_boot_info_phys = bi_pa;

    boot_log("boot: handing off to native kernel %s\n", platform_name());
    platform_boot_prepare(pml4);
    ap_start_all();
    platform_boot_native(lk.entry, g_boot_info_hhdm);
    boot_fail("platform_boot_native returned");
}

static void boot_multiboot(struct boot_entry *e, struct fs_vol *vol) {
    if (g_kfile.size == 0 || g_kfile.size > 0xFFFFFFFFULL)
        boot_fail("invalid multiboot kernel size");
    uint64_t kpa = boot_alloc(g_kfile.size, SKYBOOT_MEMMAP_KERNEL_AND_MODULES, 0xFFFFFFFFULL);
    if (!kpa) boot_fail("multiboot kernel buffer allocation failed");
    uint8_t *kbuf = (uint8_t *)phys_to_ptr(kpa);
    if (read_file_all(&g_kfile, kbuf) != 0) boot_fail("multiboot kernel read failed");

    struct elf32_image img;
    if (elf32_parse(kbuf, g_kfile.size, &img) != 0) boot_fail("ELF32 kernel parse failed");
    boot_log("boot: ELF32 kernel entry=%p, %d segment(s), top=%p\n",
             (void *)(uintptr_t)img.entry, img.seg_count, (void *)(uintptr_t)img.highest);

    int mod_total = 0;
    for (int i = 0; i < e->module_count && i < MAX_MODULES; i++) {
        struct fs_file mf;
        if (fs_open(vol, e->modules[i].path, &mf) != 0) {
            boot_log("boot: WARNING: multiboot module %s not found, skipping\n", e->modules[i].path);
            continue;
        }
        if (mf.size == 0 || mf.size > 0xFFFFFFFFULL) continue;
        uint64_t mpa = boot_alloc(mf.size, SKYBOOT_MEMMAP_KERNEL_AND_MODULES, 0xFFFFFFFFULL);
        if (!mpa) boot_fail("multiboot module allocation failed");
        if (read_file_all(&mf, phys_to_ptr(mpa)) != 0) boot_fail("multiboot module read failed");
        g_mb_mods[mod_total].phys = mpa;
        g_mb_mods[mod_total].size = (uint32_t)mf.size;
        if (e->modules[i].args[0])
            boot_snprintf(g_mb_modcmd[mod_total], sizeof(g_mb_modcmd[mod_total]),
                          "%s %s", e->modules[i].path, e->modules[i].args);
        else
            boot_snprintf(g_mb_modcmd[mod_total], sizeof(g_mb_modcmd[mod_total]),
                          "%s", e->modules[i].path);
        g_mb_mods[mod_total].cmdline = g_mb_modcmd[mod_total];
        boot_log("boot: multiboot module %s at %p size=%lu\n", e->modules[i].path,
                 (void *)(uintptr_t)mpa, (unsigned long)mf.size);
        mod_total++;
    }

    uint64_t pml4 = paging_init(boot_max_ram_top(), g_fb.phys, g_fb.phys ? g_fb.pitch * g_fb.height : 0);
    if (!pml4) boot_fail("multiboot paging setup failed");

    uint32_t magic = 0;
    if (multiboot_prepare(e->protocol, e->cmdline, SKYBOOT_BOOTLOADER_NAME,
                          g_mb_mods, mod_total, &magic) != 0)
        boot_fail("multiboot info allocation failed");

    if (boot_build_memmap() != 0) boot_fail("multiboot memory map build failed");

    uint32_t mbi_phys = 0;
    if (multiboot_finish(img.entry, &mbi_phys) != 0) boot_fail("multiboot info build failed");
    boot_log("boot: multiboot%c handoff entry=%p mbi=%p magic=%p\n",
             e->protocol == PROTO_MULTIBOOT1 ? '1' : '2',
             (void *)(uintptr_t)img.entry, (void *)(uintptr_t)mbi_phys, (void *)(uintptr_t)magic);

    g_mb_magic = magic;
    g_mb_entry = img.entry;
    g_mb_mbi_phys = mbi_phys;

    platform_boot_prepare(pml4);
    if (elf32_place(&img, kbuf, g_kfile.size) != 0) boot_fail("ELF32 placement failed");
    platform_boot_multiboot(magic, img.entry, mbi_phys);
    boot_fail("platform_boot_multiboot returned");
}

void boot_main(void) {
    serial_init();
    platform_init();
    console_init();
    boot_log("\nSkylineBoot 1.0 (%s)\n", platform_name());
    if (boot_mem_init() != 0) boot_fail("boot memory init failed");

    if (cfg_load(&g_cfg) != 0) boot_fail("config parsing failed");
    boot_log("boot: %d entr%s configured, timeout=%d\n", g_cfg.entry_count,
             g_cfg.entry_count == 1 ? "y" : "ies", g_cfg.timeout);

    int idx = select_entry();
    struct boot_entry *e = &g_cfg.entries[idx];
    const char *proto = e->protocol == PROTO_SKYLINE ? "skyline" :
                        e->protocol == PROTO_MULTIBOOT1 ? "multiboot1" : "multiboot2";
    boot_log("boot: selected entry %d '%s' (%s)\n", idx, e->name, proto);

    struct fs_vol *vol = find_kernel_volume(e->kernel);
    if (!vol) boot_fail("kernel file not found on any block device");

    if (e->protocol == PROTO_SKYLINE) boot_native(e, vol);
    else if (e->protocol == PROTO_MULTIBOOT1 || e->protocol == PROTO_MULTIBOOT2) boot_multiboot(e, vol);
    else boot_fail("unsupported boot protocol");
    boot_fail("unreachable");
}
