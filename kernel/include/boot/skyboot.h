/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception */
/*
 * Skyline Boot Protocol (SBP) version 1
 * -------------------------------------
 * Handoff ABI between SkylineBoot and the native SkylineSystem kernel.
 *
 * The bootloader enters the kernel in 64-bit long mode with the kernel image
 * mapped at its link-time (or relocated) virtual address, a direct map at
 * hhdm_offset, and RDI pointing at a struct skyboot_info placed in the direct
 * map. All addresses stored in this structure are virtual addresses in the
 * HHDM unless a field name says otherwise.
 *
 * Every structure here is packed so that the 32-bit BIOS loader, the 64-bit
 * UEFI loader and the 64-bit kernel agree on the exact byte layout.
 */
#ifndef SKYBOOT_H
#define SKYBOOT_H

#include <stdint.h>

#define SKYBOOT_MAGIC   0x31544F4F42594B53ULL /* "SKYBOOT1" little-endian */
#define SKYBOOT_VERSION 1u

#define SKYBOOT_BOOTLOADER_NAME "SkylineBoot 1.0"

/* Paging modes (only 4-level is currently produced for x86_64). */
#define SKYBOOT_PAGING_MODE_4LVL 4ULL
#define SKYBOOT_PAGING_MODE_5LVL 5ULL

/* Memory map entry types. */
#define SKYBOOT_MEMMAP_USABLE               0
#define SKYBOOT_MEMMAP_RESERVED             1
#define SKYBOOT_MEMMAP_ACPI_RECLAIMABLE     2
#define SKYBOOT_MEMMAP_ACPI_NVS             3
#define SKYBOOT_MEMMAP_BAD_MEMORY           4
#define SKYBOOT_MEMMAP_BOOTLOADER_RECLAIMABLE 5
#define SKYBOOT_MEMMAP_KERNEL_AND_MODULES   6
#define SKYBOOT_MEMMAP_FRAMEBUFFER          7
#define SKYBOOT_MEMMAP_RESERVED_MAPPED      8

struct __attribute__((packed)) skyboot_framebuffer {
    uint64_t address;             /* HHDM virtual address of linear framebuffer */
    uint64_t physical;            /* physical address of linear framebuffer */
    uint64_t width;               /* pixels */
    uint64_t height;              /* pixels */
    uint64_t pitch;               /* bytes per scanline */
    uint16_t bpp;                 /* bits per pixel */
    uint8_t  memory_model;        /* 1 = direct RGB */
    uint8_t  red_mask_size;
    uint8_t  red_mask_shift;
    uint8_t  green_mask_size;
    uint8_t  green_mask_shift;
    uint8_t  blue_mask_size;
    uint8_t  blue_mask_shift;
    uint8_t  reserved;
};

struct __attribute__((packed)) skyboot_module {
    uint64_t address;             /* HHDM virtual address of module data */
    uint64_t physical;
    uint64_t size;
    char     path[128];           /* NUL-terminated boot path */
};

struct __attribute__((packed)) skyboot_mp_info {
    uint32_t processor_id;
    uint32_t lapic_id;
    uint64_t reserved;            /* bootloader-owned (AP stack pointer) */
    uint64_t goto_address;        /* kernel sets; AP jumps there when non-zero */
    uint64_t extra_argument;      /* passed in RDI to goto_address */
};

struct __attribute__((packed)) skyboot_mp_response {
    uint64_t revision;
    uint32_t flags;
    uint32_t bsp_lapic_id;
    uint64_t cpu_count;
    uint64_t cpus;                /* HHDM ptr to array of HHDM ptrs to mp_info */
};

struct __attribute__((packed)) skyboot_memmap_entry {
    uint64_t base;
    uint64_t length;
    uint64_t type;
};

struct __attribute__((packed)) skyboot_memmap_response {
    uint64_t revision;
    uint64_t entry_count;
    uint64_t entries;             /* HHDM ptr to array of HHDM ptrs to entries */
};

struct __attribute__((packed)) skyboot_info {
    uint64_t magic;
    uint32_t version;
    uint32_t size;
    uint64_t hhdm_offset;
    uint64_t kernel_virtual_base;
    uint64_t kernel_physical_base;
    uint64_t paging_mode;
    uint64_t rsdp;                /* HHDM virtual address of ACPI RSDP */
    uint64_t boot_time;           /* UTC seconds since Unix epoch */
    uint64_t entry;               /* kernel entry virtual address */
    uint64_t memmap;              /* HHDM ptr to skyboot_memmap_response */
    uint64_t modules;             /* HHDM ptr to skyboot_module[] */
    uint64_t module_count;
    uint64_t mp;                  /* HHDM ptr to skyboot_mp_response */
    uint64_t boot_loader_name;    /* HHDM ptr to NUL-terminated string */
    uint64_t cmdline;             /* HHDM ptr to NUL-terminated string */
    struct skyboot_framebuffer fb;
    uint8_t  pad[6];
};

#ifdef __cplusplus
#define SKYBOOT_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define SKYBOOT_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

SKYBOOT_STATIC_ASSERT(sizeof(struct skyboot_framebuffer) == 50, "skyboot fb layout");
SKYBOOT_STATIC_ASSERT(sizeof(struct skyboot_module) == 152, "skyboot module layout");
SKYBOOT_STATIC_ASSERT(sizeof(struct skyboot_mp_info) == 32, "skyboot mp_info layout");
SKYBOOT_STATIC_ASSERT(sizeof(struct skyboot_memmap_entry) == 24, "skyboot memmap_entry layout");
SKYBOOT_STATIC_ASSERT(sizeof(struct skyboot_info) == 176, "skyboot_info layout");

#ifndef SKYBOOT_BOOTLOADER
#ifdef __cplusplus
extern "C" {
#endif
/* Written by the kernel's _start before switching stacks; points at the
 * skyboot_info structure passed in RDI by the bootloader. */
extern struct skyboot_info *skyboot_boot_info_ptr;
#ifdef __cplusplus
}
#endif
#endif

#endif /* SKYBOOT_H */
