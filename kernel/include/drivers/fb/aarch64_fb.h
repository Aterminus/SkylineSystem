//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#pragma once
#ifndef _AARCH64_FB_PROBE_H_
#define _AARCH64_FB_PROBE_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Framebuffer description filled by aarch64_fb_probe(). */
typedef struct {
    uint64_t base;   /* physical base address of the framebuffer */
    uint32_t width;  /* visible width in pixels */
    uint32_t height;  /* visible height in pixels */
    uint32_t bpp;    /* bits per pixel (32 for the QEMU virt defaults) */
    uint32_t pitch;   /* bytes per line */
    int      found;   /* 1 when a framebuffer was probed successfully */
} aarch64_fb_info_t;

extern aarch64_fb_info_t g_aarch64_fb;

/*
 * Probe the QEMU virt machine for a framebuffer, in this order:
 *   1. fw_cfg MMIO (0x09020000) "etc/ramfb" entry;
 *   2. PCIe ECAM (0x3f000000) bus 0 scan for a virtio-gpu device
 *      (PCI ID 1af4:1050), read from its BAR0.
 *
 * Returns 1 when a usable framebuffer is described (g_aarch64_fb filled),
 * 0 otherwise. On boards without a display device the probe prints a
 * single "[fb] no framebuffer on this board" line and returns 0; it must
 * never fault. This module only detects the framebuffer — wiring a
 * rendering backend (flanterm/compositor) is out of scope here.
 */
int aarch64_fb_probe(void);

#ifdef __cplusplus
}
#endif

#endif
