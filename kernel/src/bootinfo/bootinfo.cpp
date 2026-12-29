//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
/*
 * AArch64 FDT (DTB) -> skyboot_info bridge.
 *
 * Zero-dependency freestanding FDT parser. It walks the device tree handed
 * over by the stub, extracts the /memory reg property and builds the static
 * memmap consumed by PMM. Every stored pointer is a HHDM virtual address.
 *
 * The DTB itself is read through the low identity mapping installed by the
 * early MMU bootstrap; no HHDM translation is needed to parse it.
 */

#include <boot/skyboot.h>
#include <boot/aarch64_bootinfo.h>
#include <klib/klib.h>

namespace {

constexpr uint64_t KERNEL_VMA_BASE  = 0xFFFFFFFF80000000ULL;
constexpr uint64_t KERNEL_PHY_BASE   = 0x40000000ULL;
constexpr uint64_t HHDM_OFFSET      = 0xFFFF000000000000ULL;

constexpr uint32_t FDT_MAGIC         = 0xD00DFEEDu;
constexpr uint32_t FDT_BEGIN_NODE    = 1u;
constexpr uint32_t FDT_END_NODE      = 2u;
constexpr uint32_t FDT_PROP          = 3u;
constexpr uint32_t FDT_NOP           = 4u;
constexpr uint32_t FDT_END           = 9u;

constexpr size_t MAX_ENTRIES = 8;

struct skyboot_info              g_info;
struct skyboot_memmap_response   g_memmap;
struct skyboot_memmap_entry      g_entries[MAX_ENTRIES];
struct skyboot_memmap_entry     *g_entry_ptrs[MAX_ENTRIES];

/* Linker-provided kernel physical extent (Agent A linker script). */
extern uint64_t __kernel_phys_end;

static inline uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] <<  8) |  (uint32_t)p[3];
}

static inline uint64_t align4(uint64_t v) { return (v + 3u) & ~3ULL; }

/* Translate a kernel-image virtual address to its HHDM virtual address. */
static uint64_t hhdm_of(uint64_t va) {
    uint64_t pa = va - KERNEL_VMA_BASE + KERNEL_PHY_BASE;
    return pa + HHDM_OFFSET;
}

struct fdt_parse {
    const uint8_t *fdt;
    const uint8_t *strings;
    uint32_t struct_off;
    uint32_t struct_end;
    int      addr_cells;
    int      size_cells;
    uint64_t mem_base;
    uint64_t mem_len;
    bool     found_memory;
};

static const char *prop_name(const fdt_parse *p, uint32_t nameoff) {
    return (const char *)(p->strings + nameoff);
}

/* Read one reg tuple (address, size) from a property value. */
static bool read_reg(const fdt_parse *p, const uint8_t *val, uint32_t len,
                     uint64_t *addr, uint64_t *size) {
    const int ac = p->addr_cells, sc = p->size_cells;
    if (len < (uint32_t)((ac + sc) * 4)) return false;
    uint64_t a = 0, s = 0;
    for (int i = 0; i < ac; i++) a = (a << 32) | be32(val + (uint32_t)i * 4);
    for (int i = 0; i < sc; i++) s = (s << 32) | be32(val + (uint32_t)(ac + i) * 4);
    *addr = a; *size = s;
    return true;
}

static void parse_memory_node(fdt_parse *p, const uint8_t *prop_val, uint32_t len) {
    uint64_t addr, size;
    if (read_reg(p, prop_val, len, &addr, &size)) {
        p->mem_base = addr;
        p->mem_len  = size;
        p->found_memory = true;
    }
}

static void walk(fdt_parse *p) {
    uint64_t off = p->struct_off;
    bool in_memory = false;
    /* Depth-tracked walker: node name is only meaningful for the current node. */
    while (off < p->struct_end) {
        uint32_t token = be32(p->fdt + off);
        off += 4;

        if (token == FDT_BEGIN_NODE) {
            const char *name = (const char *)(p->fdt + off);
            off = align4(off + (uint64_t)__builtin_strlen(name) + 1);
            in_memory = (__builtin_strncmp(name, "memory", 6) == 0);
        } else if (token == FDT_END_NODE) {
            in_memory = false;
        } else if (token == FDT_PROP) {
            uint32_t plen  = be32(p->fdt + off);
            uint32_t noff  = be32(p->fdt + off + 4);
            const uint8_t *val = p->fdt + off + 8;
            off = align4(off + 8 + plen);

            const char *nm = prop_name(p, noff);
            if (__builtin_strcmp(nm, "#address-cells") == 0 && plen == 4) {
                p->addr_cells = (int)be32(val);
            } else if (__builtin_strcmp(nm, "#size-cells") == 0 && plen == 4) {
                p->size_cells = (int)be32(val);
            } else if (in_memory && __builtin_strcmp(nm, "reg") == 0) {
                parse_memory_node(p, val, plen);
            } else if (in_memory && __builtin_strcmp(nm, "device_type") == 0) {
                /* device_type == "memory" is already implied by the node name;
                 * the reg property above is what we actually consume. */
            }
        } else if (token == FDT_NOP) {
            /* no-op */
        } else if (token == FDT_END) {
            break;
        }
    }
}

static bool parse_fdt(uint64_t dtb_pa, fdt_parse *out) {
    const uint8_t *fdt = (const uint8_t *)dtb_pa;
    if (be32(fdt + 0) != FDT_MAGIC) return false;

    fdt_parse p{};
    p.fdt         = fdt;
    p.struct_off  = be32(fdt + 8);
    p.strings     = fdt + be32(fdt + 12);
    p.struct_end  = p.struct_off + be32(fdt + 36);
    p.addr_cells  = 2;
    p.size_cells  = 2;
    p.mem_base    = 0;
    p.mem_len     = 0;
    p.found_memory = false;

    walk(&p);
    *out = p;
    return p.found_memory && p.mem_len != 0;
}

static void fill_memmap(uint64_t mem_base, uint64_t mem_len) {
    uint64_t kend = (uint64_t)&__kernel_phys_end;
    if (kend <= KERNEL_PHY_BASE || kend > mem_base + mem_len)
        kend = mem_base + mem_len;

    size_t n = 0;
    /* USABLE: whole RAM span; PMM keeps non-USABLE ranges allocated. */
    g_entries[n].base   = mem_base;
    g_entries[n].length = mem_len;
    g_entries[n].type   = SKYBOOT_MEMMAP_USABLE;
    n++;

    /* Kernel image and its modules. */
    if (kend > 0x40100000u) {
        g_entries[n].base   = 0x40100000u;
        g_entries[n].length = kend - 0x40100000u;
        g_entries[n].type   = SKYBOOT_MEMMAP_KERNEL_AND_MODULES;
        n++;
    }

    g_memmap.revision     = 1;
    g_memmap.entry_count  = n;
    g_memmap.entries      = hhdm_of((uint64_t)&g_entry_ptrs[0]);
    for (size_t i = 0; i < n; i++)
        g_entry_ptrs[i] = (struct skyboot_memmap_entry *)hhdm_of((uint64_t)&g_entries[i]);
}

} // namespace

extern "C" void aarch64_bootinfo_init(uint64_t dtb_pa) {
    uint64_t mem_base = 0x40000000ULL;
    uint64_t mem_len  = 0x10000000ULL;   /* 256 MiB, QEMU virt default */
    bool parsed = false;

    fdt_parse p{};
    if (dtb_pa != 0 && parse_fdt(dtb_pa, &p)) {
        mem_base = p.mem_base;
        mem_len  = p.mem_len;
        parsed   = true;
    }

    if (!parsed)
        kwarnln("bootinfo: FDT unavailable or unreadable, falling back to "
                "fixed 256 MiB QEMU virt layout");

    fill_memmap(mem_base, mem_len);

    g_info.magic              = SKYBOOT_MAGIC;
    g_info.version            = SKYBOOT_VERSION;
    g_info.size               = sizeof(struct skyboot_info);
    g_info.hhdm_offset        = HHDM_OFFSET;
    g_info.kernel_virtual_base= KERNEL_VMA_BASE;
    g_info.kernel_physical_base = KERNEL_PHY_BASE;
    g_info.paging_mode        = SKYBOOT_PAGING_MODE_4LVL;
    g_info.rsdp               = 0;
    g_info.boot_time          = 0;
    g_info.entry              = 0;
    g_info.memmap             = hhdm_of((uint64_t)&g_memmap);
    g_info.modules            = 0;
    g_info.module_count       = 0;
    g_info.mp                 = 0;
    g_info.boot_loader_name   = 0;
    g_info.cmdline            = 0;
    g_info.fb                 = {};

    extern volatile uint64_t hhdm_offset;
    hhdm_offset = HHDM_OFFSET;

    skyboot_boot_info_ptr = &g_info;

    kinfoln("bootinfo: RAM=0x%lx..0x%lx (%lu MiB), entries=%lu%s",
            (unsigned long)mem_base, (unsigned long)(mem_base + mem_len),
            (unsigned long)(mem_len >> 20), (unsigned long)g_memmap.entry_count,
            parsed ? "" : " (fallback)");
}
