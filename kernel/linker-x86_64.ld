/* SPDX-FileCopyrightText: 2026 Yo-yo-ooo */
/* SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception */

/* Tell the linker that we want an x86_64 ELF64 output file */
OUTPUT_FORMAT(elf64-x86-64)

/* We want the symbol kmain to be our entry point */
ENTRY(_start)

/* Define the program headers we want so the bootloader gives us the right */
/* MMU permissions; this also allows us to exert more control over the linking */
/* process. */
PHDRS
{
    bootinfo        PT_LOAD;
    text            PT_LOAD;
    rodata          PT_LOAD;
    data            PT_LOAD;
    dynamic         PT_DYNAMIC FLAGS(6);
}

SECTIONS
{
    /* Place the kernel in the topmost 2GiB of the address space (kernel half). */
    . = 0xffffffff80000000;

    ld_boot_start = .;

    /* SkylineBoot protocol metadata page (kept mapped read-only by VMM::Init). */
    .skyboot_meta : {
        KEEP(*(.skyboot_meta))
    } :bootinfo

    ld_boot_end = .;

    /* Move to the next memory page for .text */
    . = ALIGN(CONSTANT(MAXPAGESIZE));

    ld_text_start = .;

    .text : {
        *(.text.hot)
        *(.text .text.*)
    } :text

    ld_text_end = .;

    /* Move to the next memory page for .rodata */
    . = ALIGN(CONSTANT(MAXPAGESIZE));

    ld_rodata_start = .;

    .rodata : {
        *(.rodata .rodata.*)
        /* GCC -mcmodel=large 会把大只读对象放进 .lrodata */
        *(.lrodata .lrodata.*)
    } :rodata

    /* Add a .note.gnu.build-id output section in case a build ID flag is added to the */
    /* linker command. */
    .note.gnu.build-id : {
        *(.note.gnu.build-id)
    } :rodata

    /* C++ is a language that allows for global constructors. In order to obtain the */
    /* address of the ".init_array" section we need to define a symbol for it. */
    .init_array : {
        __init_array = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*) SORT_BY_INIT_PRIORITY(.ctors.*)))
        KEEP(*(.init_array .ctors))
        __init_array_end = .;
    } :rodata

    ld_rodata_end = .;

    /* Move to the next memory page for .data */
    . = ALIGN(CONSTANT(MAXPAGESIZE));

    ld_data_start = .;

    .dynamic : {
        *(.dynamic)
    } :data :dynamic

    .data : {
        *(.data .data.*)
        /* GCC -mcmodel=large 的大对象数据节 */
        *(.ldata .ldata.*)
        /* 内建组件 (kmod builtin component)：每个组件的 .in/.out 条目落在
           .kbuiltin.in.<ID>/.kbuiltin.out.<ID>；描述符表由 BEGIN/END 宏登记，
           段内 BEGIN/END 哨兵界定条目范围（见 include/kmod/kmod_component.h）。 */
        . = ALIGN(8);
        KEEP(*(.kbuiltin.in.*))
        KEEP(*(.kbuiltin.out.*))
        . = ALIGN(8);
        __kbuiltin_desc_start = .;
        KEEP(*(.kbuiltin.desc))
        __kbuiltin_desc_end = .;
        /* kmod Tier0 内核导出表 (.kout)：模块 .in 里 provider="kernel" 的导入
           在加载期按名解析到这张表。必须可写段（PIE 下函数指针初始化会产生
           RELATIVE 重定位，由 SkylineBoot 在启动时应用）。 */
        . = ALIGN(8);
        __kout_start = .;
        KEEP(*(.kout))
        __kout_end = .;
    } :data

    /* NOTE: .bss needs to be the last thing mapped to :data, otherwise lots of */
    /* unnecessary zeros will be written to the binary. */
    /* If you need, for example, .init_array and .fini_array, those should be placed */
    /* above this. */
    .bss : {
        *(.bss .bss.*)
        /* GCC -mcmodel=large 的大 BSS 节；必须落在 ld_data_end 之内，
           否则 VMM::Init 切换页表后不会映射这些页。 */
        *(.lbss .lbss.*)
        *(COMMON)
    } :data

    ld_data_end = .;

    /* Discard .note.* and .eh_frame* since they may cause issues on some hosts. */
    /DISCARD/ : {
        *(.eh_frame*)
        *(.note .note.*)
        *(.comment)
        *(.interp)
    }
}
