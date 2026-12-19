//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <boot/skyboot.h>

#include <print/e9print.h>
#include <flanterm/flanterm.h>
#include <flanterm/backends/fb.h>
#include <klib/klib.h>
#include <mem/pmm.h>
#include <klib/renderer/fb.h>
#include <klib/renderer/rnd.h>

#if defined (__x86_64__)
extern void __init x86_64_init(void);
#elif defined(__aarch64__)
extern void aarch64_init(void);
#endif

/* First page of the kernel image, mapped read-only by VMM::Init(). */
__attribute__((used, section(".skyboot_meta")))
extern "C" volatile uint64_t skyboot_protocol_magic = SKYBOOT_MAGIC;

bool checkStringEndsWith(const char* str, const char* end)
{
    const char* _str = str;
    const char* _end = end;

    while(*str != 0)
        str++;
    str--;

    while(*end != 0)
        end++;
    end--;

    while (true)
    {
        if (*str != *end)
            return false;

        str--;
        end--;

        if (end == _end || (str == _str && end == _end))
            return true;

        if (str == _str)
            return false;
    }

    return true;
}

struct skyboot_module* getFile(const char* name)
{
    struct skyboot_info *bi = skyboot_boot_info_ptr;
    if (!bi || !bi->modules)
        return NULL;
    struct skyboot_module *mods = (struct skyboot_module *)(uintptr_t)bi->modules;
    for (uint64_t i = 0; i < bi->module_count; i++) {
        if (checkStringEndsWith(mods[i].path, name))
            return &mods[i];
    }
    return NULL;
}

/* kmod 引导镜像访问接口：把 SkylineBoot module 表暴露给 kmod 层，
   避免把 boot/skyboot.h 拖进 Tier0 模块子系统（kernel/src/arch/x86_64/kmod/）。 */
extern "C" size_t GetBootModuleCount(void)
{
    struct skyboot_info *bi = skyboot_boot_info_ptr;
    return (bi == NULL) ? 0 : (size_t)bi->module_count;
}

extern "C" bool GetBootModuleInfo(size_t index, const uint8_t **data,
                                  uint64_t *size, const char **path)
{
    struct skyboot_info *bi = skyboot_boot_info_ptr;
    if (bi == NULL || index >= bi->module_count || bi->modules == 0)
        return false;
    struct skyboot_module *mods = (struct skyboot_module *)(uintptr_t)bi->modules;
    struct skyboot_module *f = &mods[index];
    if (f->address == 0 || f->size == 0)
        return false;
    if (data)
        *data = (const uint8_t *)(uintptr_t)f->address;
    if (size)
        *size = f->size;
    if (path)
        *path = f->path;
    return true;
}

struct flanterm_context* ft_ctx = NULL;

void FT_Clear(){
    flanterm_clear(ft_ctx);
}

volatile uint64_t hhdm_offset = 0;
volatile uint64_t paging_mode = 0;
volatile uint64_t RSDP_ADDR = 0;
volatile uint32_t bsp_lapic_id = 0;
volatile uint64_t smp_cpu_count = 0;

volatile struct skyboot_framebuffer *fb = NULL;

volatile struct skyboot_mp_response *mp_response = NULL;

Framebuffer FB;
Framebuffer *Fb;

// Extern declarations for global constructors array.
extern void (*__init_array[])();
extern void (*__init_array_end[])();
#ifdef __x86_64__
uint32_t smp_bsp_cpu;
#endif

// The following will be our kernel's entry point.
// If renaming kmain() to something else, make sure to change the
// linker script accordingly.
extern "C" void kmain(void) {
    struct skyboot_info *bi = skyboot_boot_info_ptr;
    if (!bi || bi->magic != SKYBOOT_MAGIC ||
        bi->version != SKYBOOT_VERSION ||
        bi->size < sizeof(struct skyboot_info)) {
        hcf();
    }

    hhdm_offset = bi->hhdm_offset;
    paging_mode = bi->paging_mode;

    // Call global constructors.
    for (size_t i = 0; &__init_array[i] != __init_array_end; i++) {
        __init_array[i]();
    }

    // Ensure we got a framebuffer.
    fb = (volatile struct skyboot_framebuffer *)(uintptr_t)&bi->fb;
    if (bi->fb.address == 0 || bi->fb.width == 0 || bi->fb.height == 0) {
        hcf();
    }
    FB.BaseAddress = (void *)(uintptr_t)fb->address;
    FB.Width = fb->width;
    FB.Height = fb->height;
    FB.PixelsPerScanLine = fb->pitch / 4;
    FB.BufferSize = fb->pitch * fb->height;

    Fb = &FB;

    uint32_t default_bg = 0xFF000000;
    uint32_t default_fg = 0xFFFFFFFF;

    ft_ctx = flanterm_fb_init(
        NULL,
        NULL,
        (uint32_t *)(uintptr_t)fb->address, fb->width, fb->height, fb->pitch,
        fb->red_mask_size, fb->red_mask_shift,
        fb->green_mask_size, fb->green_mask_shift,
        fb->blue_mask_size, fb->blue_mask_shift,
        NULL,
        NULL, NULL,
        &default_bg, &default_fg,
        NULL, NULL,
        NULL, 0, 0, 1,
        0, 0,
        0
    );

    if (bi->rsdp == 0) {
        kerror("ACPI::Init(): RSDP is NULL.\n");
    }
    RSDP_ADDR = bi->rsdp;

    mp_response = (volatile struct skyboot_mp_response *)(uintptr_t)bi->mp;
    if (mp_response == NULL) {
        kerror("SkylineBoot mp response is NULL.\n");
        hcf();
    }
    smp_cpu_count = mp_response->cpu_count;
    if (mp_response->cpu_count > MAX_CPU) {
        kerror("The system has more CPUs (%d) than allowed. Change MAX_CPU on smp.h\n", mp_response->cpu_count);
        hcf();
    }

    kinfo("Starting kernel...\n");
    kinfo("Boot SkylineSystem kernel time: %llu\n", (unsigned long long)bi->boot_time);

#ifdef __x86_64__
    smp_bsp_cpu = mp_response->bsp_lapic_id;
    x86_64_init();
#elif defined(__aarch64__)
    aarch64_init();
#endif

    hcf();
}


extern "C" {

void *memcpy(void *dest, const void *src, size_t n) {
    uint8_t *pdest = static_cast<uint8_t *>(dest);
    const uint8_t *psrc = static_cast<const uint8_t *>(src);

    for (size_t i = 0; i < n; i++) {
        pdest[i] = psrc[i];
    }

    return dest;
}

void *memset(void *s, int32_t c, size_t n) {
    uint8_t* p = static_cast<uint8_t*>(s);
    int32_t c_ = static_cast<int32_t>(c);
    uint8_t x = c_ & 0xff;
    size_t sz = static_cast<size_t>(n);
    size_t leftover = sz & 0x7;

    /* Catch the pathological case of 0. */
    if (!sz)
        return s;

    /* To understand what's going on here, take a look at the original
     * bytewise_memset and consider unrolling the loop. For this situation
     * we'll unroll the loop 8 times (assuming a 32-bit architecture). Choosing
     * the level to which to unroll the loop can be a fine art...
     */
    sz = (sz + 7) >> 3;
    switch (leftover) {
        case 0: do { *p++ = x;
        case 7:      *p++ = x;
        case 6:      *p++ = x;
        case 5:      *p++ = x;
        case 4:      *p++ = x;
        case 3:      *p++ = x;
        case 2:      *p++ = x;
        case 1:      *p++ = x;
                } while (--sz > 0);
    }
    return s;
}

void *memmove(void *dest, const void *src, size_t n) {
    uint8_t *pdest = static_cast<uint8_t *>(dest);
    const uint8_t *psrc = static_cast<const uint8_t *>(src);

    if (src > dest) {
        for (size_t i = 0; i < n; i++) {
            pdest[i] = psrc[i];
        }
    } else if (src < dest) {
        for (size_t i = n; i > 0; i--) {
            pdest[i-1] = psrc[i-1];
        }
    }

    return dest;
}

int32_t memcmp(const void *s1, const void *s2, size_t n) {
    const uint8_t *p1 = static_cast<const uint8_t *>(s1);
    const uint8_t *p2 = static_cast<const uint8_t *>(s2);

    for (size_t i = 0; i < n; i++) {
        if (p1[i] != p2[i]) {
            return p1[i] < p2[i] ? -1 : 1;
        }
    }

    return 0;
}

}