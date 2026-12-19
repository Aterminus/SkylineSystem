; SPDX-FileCopyrightText: 2026 Yo-yo-ooo
; SPDX-License-Identifier: GPL-2.0-only
;
; AP startup trampoline copied to physical page 0x7000 (SIPI vector 0x07).
; The same 4 KiB blob is shared by the BIOS and UEFI loaders.
;
; Layout (fixed offsets within the page):
;   0x000  entry16      real-mode SIPI entry
;   0x800  patch_cr3    u32 physical address of PML4
;   0x804  patch_table  u32 physical address of AP boot table
;   0x8F0  gdtr         limit=0x27, base=0x7900
;   0x900  gdt          null, code32(0x08), data32(0x10), code64(0x18), data64(0x20)
;
; AP table entry (24 bytes, indexed by xAPIC id):
;   +0  u64 mp_info HHDM pointer (0 => not an AP)
;   +8  u64 AP stack top (HHDM pointer)
;   +16 u32 alive flag (written by the AP once it reaches long mode)

bits 16
org 0x7000

entry16:
    cli
    cld
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    o32 lgdt [0x78F0]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    jmp 0x08:pm32_entry

bits 32
pm32_entry:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov eax, [0xFEE00020]
    shr eax, 24
    imul eax, eax, 24
    add eax, [0x7804]
    mov esi, eax
    mov ecx, [esi]
    or ecx, [esi + 4]
    jz .halt
    mov eax, cr4
    or eax, (1 << 5)
    mov cr4, eax
    mov eax, [0x7800]
    mov cr3, eax
    mov ecx, 0xC0000080
    rdmsr
    or eax, (1 << 8) | (1 << 11)
    wrmsr
    mov eax, cr0
    or eax, (1 << 31)
    mov cr0, eax
    jmp 0x18:long_entry
.halt:
    cli
    hlt
    jmp .halt

bits 64
long_entry:
    mov ax, 0x20
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov rsp, [rsi + 8]
    and rsp, -16
    sub rsp, 8
    mov rbx, [rsi]
    mov dword [rsi + 16], 1
.wait:
    mov rax, [rbx + 16]
    test rax, rax
    jz .pause
    mov rdi, [rbx + 24]
    jmp rax
.pause:
    pause
    jmp .wait

times 0x800 - ($ - $$) db 0
patch_cr3:
    dd 0
patch_table:
    dd 0
times 0x8F0 - ($ - $$) db 0
gdtr:
    dw 0x0027
    dd 0x00007900
times 0x900 - ($ - $$) db 0
gdt:
    dq 0
    dq 0x00CF9A000000FFFF
    dq 0x00CF92000000FFFF
    dq 0x00AF9A000000FFFF
    dq 0x00CF92000000FFFF
times 0x1000 - ($ - $$) db 0
