/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception */

/* AArch64 freestanding kernel ELF for the QEMU virt machine.
 *
 * Address layout (bring-up v1):
 *   .text.boot / .boot_data  LMA = VMA = 0x40100000  (identity, early boot)
 *   .text / .rodata / .data / .bss  VMA = 0xffffffff80000000,
 *   LMA follows the boot section at the 2 MiB-aligned __kernel_phys_start.
 *
 * The high half lives in a single PT_LOAD so the linker packs the VMA
 * contiguously exactly as the AT()-packed LMA does. The early MMU maps the
 * whole image with 2 MiB block descriptors using VA offset == LMA offset;
 * splitting the image into several PT_LOAD segments would force a VMA page
 * gap that the packed LMA does not share, relocating rodata/data/BSS away
 * from their physical load address.
 *
 * QEMU -kernel loads each PT_LOAD segment at its physical LMA and jumps to
 * _start; the MMU bootstrap mirrors this range into the high half.
 */

OUTPUT_FORMAT(elf64-littleaarch64)

ENTRY(_start)

PHDRS
{
    boot    PT_LOAD;
    kernel  PT_LOAD;
}

SECTIONS
{
    /* ------------------------------------------------------------------
     * Low identity-mapped boot region.
     * ------------------------------------------------------------------ */
    . = 0x40100000;

    .boot : {
        __boot_phys_base = .;
        *(.text.boot)
        . = ALIGN(8);
        __boot_data_start = .;
        *(.boot_data)
        __boot_data_end = .;
    } :boot

    /* Physical base of the high-half kernel image on the RAM map. Aligned to
     * 2 MiB so the TTBR1 early map can cover the image with 2 MiB block
     * descriptors; the 0x40000000..0x40100000 low window stays reserved for
     * the bootloader (DTB/initrd). */
    . = ALIGN(., 0x200000);
    __kernel_phys_start = .;

    /* ------------------------------------------------------------------
     * High-half kernel. VMA = 0xffffffff80000000; LMA starts at the aligned
     * physical base recorded above. Sections pack contiguously in both views.
     * ------------------------------------------------------------------ */
    . = 0xffffffff80000000;
    __kernel_virt_base = .;

    /* LMA mirrors the VMA offset one-for-one: LMA = phys_start +
     * (VMA - virt_base). The linker may page-align a section's VMA when it
     * starts a new PT_LOAD; packing the LMA behind the previous section would
     * then shift rodata/data/BSS away from the physical address the early
     * identity-offset block maps to. Keeping LMA and VMA offset in step
     * makes every high-half VA resolve to its real load address. */
    .text : AT(__kernel_phys_start + (ADDR(.text) - __kernel_virt_base)) {
        *(.text.hot)
        *(.text .text.*)
    } :kernel

    .rodata : AT(__kernel_phys_start + (ADDR(.rodata) - __kernel_virt_base)) {
        *(.rodata .rodata.*)
        *(.lrodata .lrodata.*)
    } :kernel

    .note.gnu.build-id : {
        *(.note.gnu.build-id)
    } :kernel

    /* Global constructors: __init_array / __init_array_end are referenced by
     * the C++ runtime and main.cpp. */
    .init_array : AT(__kernel_phys_start + (ADDR(.init_array) - __kernel_virt_base)) {
        __init_array = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*) SORT_BY_INIT_PRIORITY(.ctors.*)))
        KEEP(*(.init_array .ctors))
        __init_array_end = .;
    } :kernel

    .data : AT(__kernel_phys_start + (ADDR(.data) - __kernel_virt_base)) {
        *(.data .data.*)
        *(.ldata .ldata.*)
    } :kernel

    /* .bss stays last in the data segment so no zeroes are written into the
     * image; the boot code clears the physical range below. */
    .bss : AT(__kernel_phys_start + (ADDR(.bss) - __kernel_virt_base)) {
        __bss_start = .;
        *(.bss .bss.*)
        *(.lbss .lbss.*)
        *(COMMON)
        __bss_end = .;
    } :kernel

    /* Physical aliases used by _start before the MMU is on. */
    __bss_start_phys = LOADADDR(.bss);
    __bss_end_phys   = LOADADDR(.bss) + SIZEOF(.bss);
    __kernel_phys_end = LOADADDR(.bss) + SIZEOF(.bss);

    /DISCARD/ : {
        *(.eh_frame*)
        *(.note .note.*)
        *(.comment)
        *(.interp)
    }
}
