//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception

#include <drivers/fb/aarch64_fb.h>
#include <klib/kprintf.h>
#include <klib/str.h>

#include <stdint.h>
#include <stddef.h>

/*
 * QEMU virt machine MMIO regions used by the framebuffer probe:
 *   - fw_cfg MMIO: data 0x00, selector 0x08, DMA 0x10;
 *   - PCIe ECAM:   0x3f000000.
 */
#define FWCFG_MMIO_BASE     0x09020000u
#define FWCFG_DATA_OFF      0x00u
#define FWCFG_SELECTOR_OFF  0x08u
#define FWCFG_DIR_SELECTOR 0x0019u

#define PCI_ECAM_BASE       0x3f000000u
#define PCI_VIRTIO_GPU_VID  0x1af4u
#define PCI_VIRTIO_GPU_DID  0x1050u

aarch64_fb_info_t g_aarch64_fb = {0, 0, 0, 0, 0, 0};

/* -------------------------------------------------------------------------- */
/* fw_cfg (MMIO) accessors. The data register is byte-wide; the selector    */
/* register takes a 16-bit item index. Values in the config entries are       */
/* little-endian.                                                             */
/* -------------------------------------------------------------------------- */

static inline volatile uint8_t *fwcfg_ptr(uint32_t off)
{
    return (volatile uint8_t *)(uintptr_t)(FWCFG_MMIO_BASE + off);
}

static void fwcfg_select(uint16_t sel)
{
    volatile uint16_t *s =
        (volatile uint16_t *)(uintptr_t)(FWCFG_MMIO_BASE + FWCFG_SELECTOR_OFF);
    *s = sel;
}

static uint8_t fwcfg_read_byte(void)
{
    return *fwcfg_ptr(FWCFG_DATA_OFF);
}

static uint32_t fwcfg_read_u32(void)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        v |= (uint32_t)fwcfg_read_byte() << (8 * i);
    }
    return v;
}

static uint64_t fwcfg_read_u64(void)
{
    uint32_t lo = fwcfg_read_u32();
    uint32_t hi = fwcfg_read_u32();
    return (uint64_t)lo | ((uint64_t)hi << 32);
}

/*
 * Look up a named item in the fw_cfg directory (selector 0x19). Each
 * directory entry is 60 bytes: u16 selector, u16 length, char[56] name.
 * On success returns 1 and fills out_sel / out_len; otherwise 0.
 */
static int fwcfg_dir_find(const char *name, uint16_t *out_sel, uint16_t *out_len)
{
    fwcfg_select(FWCFG_DIR_SELECTOR);
    for (int e = 0; e < 256; e++) {
        uint8_t b[60];
        for (int i = 0; i < 60; i++) b[i] = fwcfg_read_byte();

        uint16_t sel = (uint16_t)b[0] | ((uint16_t)b[1] << 8);
        uint16_t len = (uint16_t)b[2] | ((uint16_t)b[3] << 8);
        if (sel == 0 && len == 0) return 0;

        if (strncmp((const char *)&b[4], name, 56) == 0) {
            *out_sel = sel;
            *out_len = len;
            return 1;
        }
    }
    return 0;
}

/* -------------------------------------------------------------------------- */
/* PCIe ECAM accessors. Bus 0 only; function 0.                               */
/* -------------------------------------------------------------------------- */

static inline volatile uint32_t *pci_cfg_ptr(uint32_t dev, uint32_t func, uint32_t reg)
{
    uintptr_t addr = PCI_ECAM_BASE
                   | ((uintptr_t)dev << 15)
                   | ((uintptr_t)func << 12)
                   | reg;
    return (volatile uint32_t *)addr;
}

static uint32_t pci_read32(uint32_t dev, uint32_t func, uint32_t reg)
{
    return *pci_cfg_ptr(dev, func, reg);
}

/* -------------------------------------------------------------------------- */
/* Probes.                                                                    */
/* -------------------------------------------------------------------------- */

/*
 * QEMU ramfb exposes a "etc/ramfb" fw_cfg item. Its payload is:
 *   u64 address, u32 width, u32 height, u32 stride, u32 fourcc.
 */
static int probe_fwcfg_ramfb(void)
{
    uint16_t sel = 0, len = 0;
    if (!fwcfg_dir_find("etc/ramfb", &sel, &len)) return 0;
    if (len < 24) return 0;

    fwcfg_select(sel);
    g_aarch64_fb.base   = fwcfg_read_u64();
    g_aarch64_fb.width  = fwcfg_read_u32();
    g_aarch64_fb.height = fwcfg_read_u32();
    g_aarch64_fb.pitch  = fwcfg_read_u32();
    uint32_t fourcc     = fwcfg_read_u32();
    (void)fourcc; /* ramfb fourcc is XRGB8888; fixed 32 bpp below */
    g_aarch64_fb.bpp   = 32;
    g_aarch64_fb.found = 1;

    kpokln("[fb] simplefb %ux%ux%u @0x%p",
           g_aarch64_fb.width, g_aarch64_fb.height,
           g_aarch64_fb.bpp, (void *)g_aarch64_fb.base);
    return 1;
}

/*
 * Look for a virtio-gpu PCI device (1af4:1050) on bus 0. The mode is not
 * negotiated through the virtio protocol here, so only the BAR0 window is
 * recorded; width/height stay zero until a display driver negotiates a
 * mode.
 */
static int probe_pci_virtio_gpu(void)
{
    for (uint32_t dev = 0; dev < 32; dev++) {
        uint32_t v = pci_read32(dev, 0, 0x00);
        uint16_t vid = (uint16_t)(v & 0xffffu);
        uint16_t did = (uint16_t)(v >> 16);
        if (vid == 0xffffu) continue;

        if (vid == PCI_VIRTIO_GPU_VID && did == PCI_VIRTIO_GPU_DID) {
            uint32_t bar0 = pci_read32(dev, 0, 0x10);
            g_aarch64_fb.base  = (uint64_t)(bar0 & 0xfffffff0u);
            g_aarch64_fb.bpp   = 32;
            g_aarch64_fb.found = 1;
            kpokln("[fb] virtio-gpu detected @0x%p (mode not negotiated yet)",
                   (void *)g_aarch64_fb.base);
            return 1;
        }
    }
    return 0;
}

int aarch64_fb_probe(void)
{
    if (probe_fwcfg_ramfb()) return 1;
    if (probe_pci_virtio_gpu()) return 1;

    kinfoln("[fb] no framebuffer on this board");
    return 0;
}
