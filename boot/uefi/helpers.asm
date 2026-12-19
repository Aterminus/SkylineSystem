; SPDX-FileCopyrightText: 2026 Yo-yo-ooo
; SPDX-License-Identifier: GPL-2.0-only
; x86_64 Microsoft-ABI helpers for the UEFI loader.

bits 64

section .text
global boot_outb
global boot_inb
global boot_rdmsr
global boot_wrmsr
global boot_get_apic_id
global boot_cpu_has_nx
global boot_cpu_has_long_mode
global uefi_switch_gdt_cr3
global uefi_boot_native
global uefi_enter_mb_stub

boot_outb:
    mov al, dl
    mov dx, cx
    out dx, al
    ret

boot_inb:
    mov dx, cx
    xor eax, eax
    in al, dx
    ret

boot_rdmsr:
    rdmsr
    shl rdx, 32
    or rax, rdx
    ret

boot_wrmsr:
    mov rax, rdx
    shr rdx, 32
    wrmsr
    ret

boot_get_apic_id:
    push rbx
    mov eax, 1
    cpuid
    mov eax, ebx
    shr eax, 24
    pop rbx
    ret

boot_cpu_has_nx:
    push rbx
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
    pop rbx
    ret
.yes:
    mov eax, 1
    pop rbx
    ret

boot_cpu_has_long_mode:
    push rbx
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
    pop rbx
    ret
.yes:
    mov eax, 1
    pop rbx
    ret

; void uefi_switch_gdt_cr3(void *gdt_desc, uint64_t pml4_phys)
uefi_switch_gdt_cr3:
    cli
    lgdt [rcx]
    mov cr3, rdx
    push qword 0x08
    lea rax, [rel .flush]
    push rax
    retfq
.flush:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    ret

; void uefi_boot_native(uint64_t entry, uint64_t info_hhdm)
uefi_boot_native:
    mov rdi, rdx
    jmp rcx

; void uefi_enter_mb_stub(void): load stub GDT and far-return to compat32 0x8000
uefi_enter_mb_stub:
    cli
    mov rax, 0x8CF0
    lgdt [rax]
    push qword 0x08
    push qword 0x8000
    retfq

section .rdata align=16
global mb_stub_blob
global mb_stub_blob_end
mb_stub_blob:
    incbin "mb_stub.bin"
mb_stub_blob_end:
