; SPDX-FileCopyrightText: 2026 Yo-yo-ooo
; SPDX-License-Identifier: GPL-2.0-only
;
; 32-bit compatibility-mode stub copied to physical 0x8000 by the UEFI loader.
; Layout in the 4 KiB page:
;   0x8000  code32 entry (selectors loaded from stub GDT)
;   0x8100  u32 magic, u32 entry, u32 mbi_phys
;   0x8C00  GDT: null, code32 (0x08), data32 (0x10)
;   0x8CF0  64-bit GDTR descriptor pointing at 0x8C00

bits 32
org 0x8000

stub_entry:
    cli
    cld
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov eax, cr0
    and eax, 0x7FFFFFFF
    mov cr0, eax
    mov ecx, 0xC0000080
    rdmsr
    and eax, ~(1 << 8)
    wrmsr
    mov eax, cr4
    and eax, ~(1 << 5)
    mov cr4, eax
    mov eax, [0x8100]
    mov ebx, [0x8108]
    mov ecx, [0x8104]
    jmp ecx

times 0x100 - ($ - $$) db 0
param_magic: dd 0
param_entry: dd 0
param_mbi:   dd 0
times 0xC00 - ($ - $$) db 0
stub_gdt:
    dq 0
    dq 0x00CF9A000000FFFF
    dq 0x00CF92000000FFFF
times 0xCF0 - ($ - $$) db 0
stub_gdtr:
    dw 0x0017
    dq 0x0000000000008C00
times 0x1000 - ($ - $$) db 0
