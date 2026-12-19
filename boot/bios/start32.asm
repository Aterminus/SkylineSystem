; SPDX-FileCopyrightText: 2026 Yo-yo-ooo
; SPDX-License-Identifier: GPL-2.0-only
;
; 32-bit entry + CPU/port helpers + long-mode handoff for the BIOS loader.

bits 32
section .text.boot
global _start
global boot_outb, boot_inb, boot_rdmsr, boot_wrmsr
global boot_get_apic_id, boot_cpu_has_nx, boot_cpu_has_long_mode
global bios_enter_long_native, bios_jump_multiboot
extern boot_main
extern __bss_start
extern __bss_end

_start:
    cli
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x7F000
    cld
    mov edi, __bss_start
    mov ecx, __bss_end
    sub ecx, edi
    xor eax, eax
    rep stosb
    cld
    call boot_main
.hang:
    cli
    hlt
    jmp .hang

section .text
boot_outb:
    mov dx, [esp + 4]
    mov al, [esp + 8]
    out dx, al
    ret

boot_inb:
    mov dx, [esp + 4]
    xor eax, eax
    in al, dx
    ret

boot_rdmsr:
    mov ecx, [esp + 4]
    rdmsr
    ret

boot_wrmsr:
    mov ecx, [esp + 4]
    mov eax, [esp + 8]
    mov edx, [esp + 12]
    wrmsr
    ret

boot_get_apic_id:
    push ebx
    mov eax, 1
    cpuid
    mov eax, ebx
    shr eax, 24
    pop ebx
    ret

boot_cpu_has_nx:
    push ebx
    mov eax, 0x80000000
    cpuid
    cmp eax, 0x80000000
    jb .no
    mov eax, 0x80000001
    cpuid
    bt edx, 20
    jc .yes
.no:
    xor eax, eax
    pop ebx
    ret
.yes:
    mov eax, 1
    pop ebx
    ret

boot_cpu_has_long_mode:
    push ebx
    mov eax, 0x80000000
    cpuid
    cmp eax, 0x80000000
    jb .no
    mov eax, 0x80000001
    cpuid
    bt edx, 29
    jc .yes
.no:
    xor eax, eax
    pop ebx
    ret
.yes:
    mov eax, 1
    pop ebx
    ret

bios_enter_long_native:
    cli
    mov eax, [esp + 4]        ; PML4 physical address
    mov ecx, cr4
    or ecx, (1 << 5)          ; PAE
    mov cr4, ecx
    mov cr3, eax
    mov ecx, 0xC0000080
    rdmsr
    or eax, (1 << 8)          ; EFER.LME
    wrmsr
    ; Enable NX in EFER when CPUID reports support (the kernel maps .data/.rodata NX)
    push ebx
    mov eax, 0x80000001
    cpuid
    bt edx, 20
    pop ebx
    jnc .no_nx
    mov ecx, 0xC0000080
    rdmsr
    or eax, (1 << 11)         ; EFER.NXE
    wrmsr
.no_nx:
    mov eax, cr0
    or eax, (1 << 31)         ; CR0.PG -> compatibility mode
    mov cr0, eax
    jmp 0x28:long64_entry

bits 64
long64_entry:
    mov ax, 0x30
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    xor ebp, ebp
    mov rdi, [0x9D48]         ; info_hhdm
    mov rax, [0x9D40]         ; entry
    jmp rax

bits 32
bios_jump_multiboot:
    cli
    mov eax, [esp + 4]        ; magic
    mov ecx, [esp + 8]        ; entry
    mov ebx, [esp + 12]       ; mbi physical
    jmp ecx
