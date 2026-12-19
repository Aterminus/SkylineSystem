; SPDX-FileCopyrightText: 2026 Yo-yo-ooo
; SPDX-License-Identifier: GPL-2.0-only
;
; SkylineBoot BIOS stage 2 low-memory head (8 KiB at physical 0x8000):
;   - real-mode init: save boot drive, collect E820 map, set VBE 32bpp mode
;   - switch to 32-bit flat protected mode and jump to the C loader at 0xA000
;   - fixed call gates used by the 32-bit loader:
;       0x8200  bios_thunk32   call with int number at 0x9D24, regs at 0x9E00
;       0x9D00  DAP buffer
;       0x9E00  struct bios_regs
;       0x9FF0  boot drive, 0x9FF4 e820_count, 0x9FF8 vbe_mode, 0x9FFA vbe_ok

bits 16
org 0x8000

entry16:
    cli
    cld
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    mov [0x9FF0], dl
    mov al, [0x7DF1]
    mov [0x9D3B], al

    in al, 0x92
    or al, 2
    out 0x92, al

    call rm_e820
    call rm_vbe

    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    o32 lgdt [0x8F00]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    jmp 0x08:0xA000

times 0x200 - ($ - $$) db 0

; ---------------------------------------------------------------------------
; 32-bit protected-mode entry used by C code: call as void fn(void)
; intno at [0x9D24], registers at [0x9E00], results written back to [0x9E00].
; ---------------------------------------------------------------------------
bits 32
bios_thunk32:
    cli
    pushad
    mov [0x9D20], esp
    mov ax, 0x20
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x9C00
    jmp 0x18:pm16_entry

times 0x300 - ($ - $$) db 0

bits 16
pm16_entry:
    o32 lgdt [0x8F00]
    mov eax, cr0
    and eax, 0xFFFFFFFE
    mov cr0, eax
    jmp 0x0000:rm16_entry

rm_e820:
    xor ax, ax
    mov es, ax
    xor ebx, ebx
    mov di, 0x1000
    mov word [0x9D2A], 0
    push di
    xor ax, ax
    mov cx, 768                 ; 64 entries * 24 bytes / 2
    rep stosw
    pop di
.e820_loop:
    mov eax, 0xE820
    mov edx, 0x534D4150
    mov ecx, 24
    int 0x15
    jc .e820_done
    cmp eax, 0x534D4150
    jne .e820_done
    inc word [0x9D2A]
    add di, 24
    test ebx, ebx
    jz .e820_done
    cmp word [0x9D2A], 64
    jb .e820_loop
.e820_done:
    xor ax, ax
    mov ds, ax
    mov es, ax
    movzx eax, word [0x9D2A]
    mov [0x9FF4], eax
    ret

rm_vbe:
    xor ax, ax
    mov es, ax
    mov di, 0x2000
    mov cx, 256
    rep stosw
    mov ax, 0x4F00
    mov di, 0x2000
    int 0x10
    cmp ax, 0x004F
    jne .vbe_fail
    xor ax, ax
    mov ds, ax
    mov es, ax
    cmp dword [0x2000], 0x41534556     ; "VESA"
    jne .vbe_fail
    mov ax, [0x2010]
    mov [0x9D2E], ax
    mov si, [0x200E]
    mov [0x9D2C], si
    mov word [0x9D30], 0xFFFF
.scan:
    mov fs, [0x9D2E]
    mov si, [0x9D2C]
    mov cx, [fs:si]
    cmp cx, 0xFFFF
    je .scan_done
    add si, 2
    mov [0x9D2C], si
    mov [0x9D32], cx
    xor ax, ax
    mov es, ax
    mov ax, 0x4F01
    mov di, 0x2200
    int 0x10
    push ax
    xor ax, ax
    mov ds, ax
    mov es, ax
    pop ax
    cmp ax, 0x004F
    jne .scan
    mov ax, [0x2200]
    test ax, 0x0081
    jz .scan
    cmp byte [0x2200 + 25], 32
    jne .scan
    cmp byte [0x2200 + 27], 6
    jne .scan
    cmp dword [0x2200 + 40], 0
    je .scan
    cmp dword [0x2200 + 40], 0xFFFFFFFF
    je .scan
    mov ax, [0x2200 + 18]
    mov bx, [0x2200 + 20]
    cmp ax, 1024
    jne .try800
    cmp bx, 768
    jne .try800
    mov cx, [0x9D32]
    mov [0x9D30], cx
    jmp .scan_done
.try800:
    cmp ax, 800
    jb .try640
    cmp bx, 600
    jb .try640
    cmp word [0x9D30], 0xFFFF
    jne .scan
    mov cx, [0x9D32]
    mov [0x9D30], cx
    jmp .scan
.try640:
    cmp ax, 640
    jb .scan
    cmp bx, 480
    jb .scan
    cmp word [0x9D30], 0xFFFF
    jne .scan
    mov cx, [0x9D32]
    mov [0x9D30], cx
    jmp .scan
.scan_done:
    mov cx, [0x9D30]
    cmp cx, 0xFFFF
    je .vbe_fail
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ax, 0x4F01
    mov di, 0x2200
    int 0x10
    cmp ax, 0x004F
    jne .vbe_fail
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov cx, [0x9D30]
    mov [0x9FF8], cx
    mov ax, 0x4F02
    mov bx, cx
    or bx, 0x4000
    int 0x10
    push ax
    xor ax, ax
    mov ds, ax
    mov es, ax
    pop ax
    cmp ax, 0x004F
    jne .vbe_fail
    mov byte [0x9FFA], 1
    ret
.vbe_fail:
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov word [0x9FF8], 0xFFFF
    mov byte [0x9FFA], 0
    ret

; ---------------------------------------------------------------------------
; 16-bit real-mode part of bios_thunk32
; ---------------------------------------------------------------------------
rm16_entry:
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x9C00
    mov eax, [0x9E00]
    mov ebx, [0x9E04]
    mov ecx, [0x9E08]
    mov edx, [0x9E0C]
    mov esi, [0x9E10]
    mov edi, [0x9E14]
    mov ebp, [0x9E18]
    push dword [0x9E1C]
    popfd
    sti
    mov al, [0x9D24]
    cmp al, 0x10
    je .do10
    cmp al, 0x13
    je .do13
    cmp al, 0x15
    je .do15
    cmp al, 0x16
    je .do16
    jmp .after
.do10:
    int 0x10
    jmp .after
.do13:
    int 0x13
    jmp .after
.do15:
    int 0x15
    jmp .after
.do16:
    int 0x16
.after:
    pushfd
    push eax
    xor ax, ax
    mov ds, ax
    mov es, ax
    pop eax
    cli
    mov [0x9E00], eax
    mov [0x9E04], ebx
    mov [0x9E08], ecx
    mov [0x9E0C], edx
    mov [0x9E10], esi
    mov [0x9E14], edi
    mov [0x9E18], ebp
    pop dword [0x9E1C]
    o32 lgdt [0x8F00]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    jmp 0x08:pm32_return

bits 32
pm32_return:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, [0x9D20]
    popad
    ret

times 0xF00 - ($ - $$) db 0
gdt_desc:
    dw 0x0037
    dd 0x00009000

times 0x1000 - ($ - $$) db 0
gdt:
    dq 0x0000000000000000
    dq 0x00CF9A000000FFFF        ; 0x08 code32 flat
    dq 0x00CF92000000FFFF        ; 0x10 data32 flat
    dq 0x00009A000000FFFF        ; 0x18 code16 64K
    dq 0x000092000000FFFF        ; 0x20 data16 64K
    dq 0x00AF9A000000FFFF        ; 0x28 code64 flat
    dq 0x00CF92000000FFFF        ; 0x30 data64 flat

times 0x2000 - ($ - $$) db 0
