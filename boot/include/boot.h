/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SKYBOOT_BOOT_H
#define SKYBOOT_BOOT_H

#define SKYBOOT_BOOTLOADER 1
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdbool.h>
#include <boot/skyboot.h>

#define PAGE_SIZE 4096ULL
#define PAGE_2MB  (2ULL * 1024ULL * 1024ULL)
#define HHDM_OFFSET 0xffff888000000000ULL

#define MAX_RAW_MEMMAP 160
#define MAX_RESERVATIONS 256
#define MAX_FINAL_MEMMAP 320
#define MAX_BLOCK_DEVS 12
#define MAX_BOOT_ENTRIES 6
#define MAX_MODULES 8
#define MAX_CPUS 64

#define PROTO_SKYLINE   0
#define PROTO_MULTIBOOT1 1
#define PROTO_MULTIBOOT2 2

/* ---- memory map ---- */
struct raw_mem_entry {
    uint64_t base;
    uint64_t length;
    uint32_t type;
    uint32_t pad;
};

struct reservation {
    uint64_t base;
    uint64_t length;
    uint32_t type;
    uint32_t pad;
};

void boot_set_raw_memmap(const struct raw_mem_entry *entries, int count);
void boot_add_raw_memmap(uint64_t base, uint64_t length, uint32_t type);
void boot_reserve(uint64_t base, uint64_t length, uint32_t type);
uint64_t boot_alloc(uint64_t size, uint32_t type, uint64_t max_addr);
void *boot_alloc_ptr(uint64_t size, uint32_t type, uint64_t max_addr);
int boot_mem_init(void);
uint64_t boot_max_ram_top(void);
int boot_build_memmap(void);
extern struct skyboot_memmap_response *g_memmap_response;
extern struct skyboot_memmap_entry *g_memmap_entries;
extern uint64_t *g_memmap_ptrs;
extern int g_final_memmap_count;

/* ---- block devices ---- */
struct blk_dev {
    char name[24];
    uint32_t block_size;
    uint64_t block_count;
    uint32_t flags;      /* bit0: CD-ROM */
    int ctx;             /* BIOS drive number or UEFI handle index */
};

extern struct blk_dev g_blk_devs[MAX_BLOCK_DEVS];
extern int g_blk_dev_count;
int blk_read_bytes(struct blk_dev *dev, uint64_t byte_off, uint32_t len, void *dst);
int platform_read_blocks(struct blk_dev *dev, uint64_t lba, uint32_t count, void *buf);

/* ---- filesystem ---- */
enum fs_type { FS_NONE = 0, FS_ISO9660, FS_FAT };

struct iso_vol {
    uint32_t block_size;
    uint32_t root_extent;
    uint32_t root_size;
    uint64_t part_offset; /* bytes (0 for raw ISO) */
};

struct fat_vol {
    uint32_t bytes_per_sector;
    uint32_t sectors_per_cluster;
    uint32_t reserved_sectors;
    uint32_t num_fats;
    uint32_t root_entry_count;
    uint32_t total_sectors;
    uint32_t fat_size;
    uint32_t root_cluster;
    uint32_t root_dir_sectors;
    uint32_t data_start_sector;
    uint32_t cluster_count;
    int fat_bits; /* 12, 16, 32 */
    uint64_t part_offset;
};

struct fs_vol {
    struct blk_dev *dev;
    enum fs_type type;
    union {
        struct iso_vol iso;
        struct fat_vol fat;
    } u;
};

struct fs_file {
    struct fs_vol *vol;
    uint64_t size;
    uint32_t iso_extent;    /* ISO9660 extent in blocks */
    uint32_t fat_first_cluster;
    int is_dir;
};

int fs_mount(struct fs_vol *vol, struct blk_dev *dev);
int fs_open(struct fs_vol *vol, const char *path, struct fs_file *out);
int fs_read_at(struct fs_file *f, uint64_t offset, uint32_t len, void *buf);

/* ---- console / logging ---- */
struct fb_info {
    uint64_t phys;
    uint64_t width;
    uint64_t height;
    uint64_t pitch;
    uint16_t bpp;
    uint8_t  r_size, r_shift;
    uint8_t  g_size, g_shift;
    uint8_t  b_size, b_shift;
    uint8_t  memory_model;
};
extern struct fb_info g_fb;
extern int g_console_ready;

void serial_init(void);
void serial_putc(char c);
void console_init(void);
void console_clear(void);
void console_putc(char c);
void console_puts(const char *s);
void console_set_attr(uint32_t fg, uint32_t bg);
void boot_log(const char *fmt, ...);
void boot_printf(const char *fmt, ...);
void boot_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);
void boot_snprintf(char *buf, size_t size, const char *fmt, ...);

/* ---- config ---- */
struct boot_module_req {
    char path[128];
    char args[128];
};

struct boot_entry {
    char name[64];
    int protocol;
    char kernel[128];
    struct boot_module_req modules[MAX_MODULES];
    int module_count;
    char cmdline[256];
    int kaslr;
};

struct boot_config {
    int timeout;
    int default_index;
    int resolution_w;
    int resolution_h;
    int entry_count;
    struct boot_entry entries[MAX_BOOT_ENTRIES];
};

int cfg_parse(const char *text, size_t len, struct boot_config *cfg);
int cfg_load(struct boot_config *cfg);

/* ---- ELF ---- */
struct loaded_kernel {
    uint64_t entry;
    uint64_t virt_base;
    uint64_t phys_base;
    uint64_t image_size;
    uint64_t slide;
    int is_dyn;
};

struct elf32_segment {
    uint32_t paddr;
    uint32_t vaddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t offset;
};

struct elf32_image {
    uint32_t entry;
    int seg_count;
    struct elf32_segment segs[16];
    uint64_t highest;
};

int elf64_load_native(struct fs_file *file, int kaslr, struct loaded_kernel *out);
int elf32_parse(const uint8_t *buf, uint64_t size, struct elf32_image *out);
int elf32_place(const struct elf32_image *img, const uint8_t *buf, uint64_t size);
int boot_is_reserved(uint64_t base, uint64_t length);

/* ---- native boot ---- */
struct boot_payload;
void boot_main(void) __attribute__((noreturn));

/* ---- utils ---- */
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
void *memmove(void *dst, const void *src, size_t n);
int memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
int strcasecmp(const char *a, const char *b);
int strncasecmp(const char *a, const char *b, size_t n);
char *strchr(const char *s, int c);
char *strcpy(char *dst, const char *src);
char *strncpy(char *dst, const char *src, size_t n);
char *strcat(char *dst, const char *src);
long strtol_simple(const char *s);

static inline void *phys_to_ptr(uint64_t pa) { return (void *)(uintptr_t)pa; }
static inline uint64_t ptr_to_phys(const void *p) { return (uint64_t)(uintptr_t)p; }

/* ---- platform hooks ---- */
void platform_init(void);
int platform_enumerate_blocks(struct blk_dev *devs, int max_devs);
uint64_t platform_alloc_pages(uint64_t size, uint64_t max_addr);
int platform_claim_range(uint64_t base, uint64_t len);
uint64_t platform_get_rsdp(void);
uint64_t platform_get_boot_time(void);
int platform_wait_key(uint32_t timeout_ms);
void platform_wait_ms(uint32_t ms);
void boot_pit_delay_us(uint32_t us);
void platform_prepare_ap(uint64_t pml4_phys);
void platform_boot_prepare(uint64_t pml4_phys);
void platform_boot_native(uint64_t entry, uint64_t info_hhdm);
void platform_boot_multiboot(uint32_t magic, uint32_t entry, uint32_t mbi_phys);
const char *platform_name(void);
int platform_paging_supported(void);

/* ---- CPU/AP ---- */
struct cpu_info {
    uint32_t processor_id;
    uint32_t lapic_id;
};
extern struct cpu_info g_cpus[MAX_CPUS];
extern int g_cpu_count;
extern uint32_t g_bsp_lapic_id;
extern uint32_t g_bsp_processor_id;

int acpi_discover_cpus(uint64_t rsdp_phys);
int ap_init_data(uint64_t pml4_phys);
int ap_start_all(void);
struct skyboot_mp_response *ap_get_response(void);

/* asm helpers implemented per platform */
uint64_t boot_rdmsr(uint32_t msr);
void boot_wrmsr(uint32_t msr, uint64_t val);
void boot_outb(uint16_t port, uint8_t val);
uint8_t boot_inb(uint16_t port);
uint32_t boot_get_apic_id(void);
uint32_t boot_cpu_has_nx(void);
uint32_t boot_cpu_has_long_mode(void);

/* ---- paging ---- */
uint64_t paging_init(uint64_t max_phys_top, uint64_t fb_phys, uint64_t fb_size);
int paging_map_kernel(uint64_t virt, uint64_t phys, uint64_t size, int flags);

/* ---- multiboot ---- */
struct mb_module_input {
    uint64_t phys;
    uint32_t size;
    const char *cmdline;
};
int multiboot_prepare(int proto, const char *cmdline, const char *loader_name,
                      struct mb_module_input *mods, int mod_count,
                      uint32_t *magic_out);
int multiboot_finish(uint32_t entry, uint32_t *mbi_out);

/* globals set by common for platform_boot_multiboot / native */
extern uint64_t g_kernel_entry_virt;
extern uint64_t g_boot_info_hhdm;
extern uint64_t g_boot_info_phys;
extern uint32_t g_mb_magic;
extern uint32_t g_mb_entry;
extern uint32_t g_mb_mbi_phys;

#endif
