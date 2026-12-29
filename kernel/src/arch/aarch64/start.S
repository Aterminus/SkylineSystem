//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
//
// AArch64 early boot (QEMU virt, cortex-a72, ELF direct boot).
//
// Chain:
//   _start (low identity, .text.boot)
//     -> clear .boot_data / .bss (physical aliases)
//     -> early PL011 milestone (raw MMIO, no driver dependency)
//     -> drop EL2 -> EL1 (when entered from EL2)
//     -> aarch64_mmu_bootstrap(dtb_pa)   [weak; module C overrides]
//     -> absolute jump to aarch64_high_entry(dtb_pa) in the high half.

.arch armv8-a

.equ PL011_UART0_BASE, 0x09000000

// ---------------------------------------------------------------------------
// Low-address helpers (called before the MMU is on; keep this section tight).
// ---------------------------------------------------------------------------
.section .text.boot, "ax", %progbits

// Zero the physical range [x1, x2). Clobbers x11.
memzero_range:
    cmp     x1, x2
    b.ge    2f
1:  str     xzr, [x1], #8
    cmp     x1, x2
    b.lo    1b
2:  ret

// Raw PL011 putc: waits for TX FIFO space, writes w10. '\n' becomes "\r\n".
// Clobbers x9, x11.
pl011_putc_raw:
    mov     x9, #PL011_UART0_BASE
1:  ldr     w11, [x9, #0x18]          // FR
    tst     w11, #(1 << 5)            // TXFF
    b.ne    1b
    cmp     w10, #'\n'
    b.ne    2f
    mov     w11, #'\r'
    str     w11, [x9, #0x00]         // DR
1:  ldr     w11, [x9, #0x18]
    tst     w11, #(1 << 5)
    b.ne    1b
2:  str     w10, [x9, #0x00]
    ret

.global _start
.type _start, %function
_start:
    // ---- Early zeroing ----------------------------------------------------
    // Clear .boot_data first, then the BSS physical range. The boot stack
    // lives in .boot_data; the SP is set after this region is wiped.
    ldr     x1, =__boot_data_start
    ldr     x2, =__boot_data_end
    bl      memzero_range

    ldr     x1, =__bss_start_phys
    ldr     x2, =__bss_end_phys
    bl      memzero_range

    // Persist the DTB physical address handed in x0 by QEMU.
    ldr     x9, =dtb_phys_ptr
    str     x0, [x9]

    // Bootstrap stack: 64 KiB in .boot_data, 16-byte aligned.
    ldr     x9, =__boot_stack_top
    and     x9, x9, #0xfffffff0
    mov     sp, x9

    // ---- Minimal PL011 bring-up (24 MHz, 115200 8N1) ----------------------
    mov     x9, #PL011_UART0_BASE
    mov     w10, #0
    str     w10, [x9, #0x30]         // CR: UARTEN=0
    mov     w10, #0x7ff
    str     w10, [x9, #0x44]         // ICR: clear pending interrupts
    mov     w10, #13
    str     w10, [x9, #0x24]         // IBRD
    mov     w10, #1
    str     w10, [x9, #0x28]         // FBRD
    mov     w10, #0x70
    str     w10, [x9, #0x2c]         // LCR_H: 8N1 + FIFO enable
    mov     w10, #0x301              // UARTEN | TXE | RXE
    str     w10, [x9, #0x30]         // CR

    adr     x12, boot_msg
1:  ldrb    w10, [x12], #1
    cbz     w10, 2f
    bl      pl011_putc_raw
    b       1b
2:

    // Print the exception level we are running at.
    mrs     x10, CurrentEL
    lsr     x10, x10, #2
    add     x10, x10, #'0'
    mov     w0, w10
    bl      pl011_putc_raw
    mov     w10, #'\n'
    bl      pl011_putc_raw

    // ---- EL2 -> EL1 descent -----------------------------------------------
    mrs     x10, CurrentEL
    cmp     x10, #0x8
    b.ne    1f

    mrs     x11, HCR_EL2
    orr     x11, x11, #(1 << 31)     // RW=1: AArch64 state at lower EL
    msr     HCR_EL2, x11

    mov     x11, #0x3                // CNTHCTL_EL2: EL1 timer access allowed
    msr     CNTHCTL_EL2, x11
    msr     CNTVOFF_EL2, xzr

    mov     x11, #0x3c5              // SPSR_EL2: EL1h, DAIF clear, AArch64
    msr     SPSR_EL2, x11
    adr     x11, el1_entry
    msr     ELR_EL2, x11
    eret

1:
el1_entry:
    // ---- Enable FP / AdvSIMD at EL1 (compiler spills q registers) ----
    mrs     x11, CPACR_EL1
    orr     x11, x11, #(3 << 20)      // FPEN = 0b11, no trap
    msr     CPACR_EL1, x11

    // ---- MMU bootstrap (weak default; module C supplies the strong one) ----
    ldr     x0, =dtb_phys_ptr
    ldr     x0, [x0]
    bl      aarch64_mmu_bootstrap

    // Absolute jump into the high-half C entry. MMU is on by now.
    ldr     x0, =dtb_phys_ptr
    ldr     x0, [x0]
    ldr     x1, =aarch64_high_entry
    br      x1

    // Should never return.
2:  wfi
    b       2b

.size _start, . - _start

// ---------------------------------------------------------------------------
// Boot data: DTB slot + bootstrap stack.
// ---------------------------------------------------------------------------
.section .boot_data, "aw", %progbits
.align 8
.global dtb_phys_ptr
dtb_phys_ptr:
    .quad 0

.align 16
.global __boot_stack
__boot_stack:
    .skip 65536
.global __boot_stack_top
__boot_stack_top:

// ---------------------------------------------------------------------------
// Early message pool (inside .text.boot, addressable pre-MMU).
// ---------------------------------------------------------------------------
.section .text.boot, "ax", %progbits
boot_msg:
    .asciz "[boot] SkylineSystem aarch64 _start\nEL:"

// Weak linkage: if module C drops a strong definition, it wins automatically.
.weak aarch64_mmu_bootstrap
.weak aarch64_high_entry
