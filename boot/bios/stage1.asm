; SPDX-FileCopyrightText: 2026 Yo-yo-ooo
; SPDX-License-Identifier: GPL-2.0-only
;
; SkylineBoot BIOS stage 1 (MBR / El Torito boot image first 2 KiB).
; Loads the 16-bit/32-bit stage 2 to physical 0x8000 using INT 13h AH=42.
;
; Boot Info Table (offset 8, 56 bytes) is patched by:
;   - xorriso -boot-info-table for ISO images (bi_pvd=16, 2048-byte CD units)
;   - tools/mkbootdisk.c for raw HDD images (bi_pvd=0, 512-byte units)

bits 16
org 0x7C00

jmp short start
nop
times 8-($-$$) db 0
; --- Boot Info Table at offset 8 ---
bi_pvd:     dd 0
bi_file:    dd 0
bi_length:  dd 0
bi_csum:    dd 0
            times 40 db 0          ; reserved, total BIB = 56 bytes (offset 8..63)

start:
    cli
    cld
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    mov [0x7DF0], dl               ; remember boot drive outside stage 2 image
    ; Enable A20 via fast A20 gate
    in al, 0x92
    or al, 2
    and al, 0xFE
    out 0x92, al

    mov eax, [0x7C08]              ; bi_pvd
    test eax, eax
    jz .hdd

    mov byte [0x7DF1], 1
    ; El Torito CD: 2048-byte units, stage 2 follows stage 1 inside boot image
    mov esi, [0x7C0C]              ; bi_file (LBA of boot image)
    inc esi
    mov edi, [0x7C10]              ; bi_length (boot image size)
    sub edi, 2048
    jbe .fail
    add edi, 2047
    and edi, ~2047
    mov ecx, 11                    ; 2048-byte blocks per 32 KiB chunk
    jmp .read_start

.hdd:
    mov byte [0x7DF1], 0
    mov esi, [0x7C0C]              ; bi_file = LBA of stage 2
    mov edi, [0x7C10]              ; bi_length
    test edi, edi
    jz .fail
    add edi, 511
    and edi, ~511
    mov ecx, 9                     ; 512-byte sectors per 32 KiB chunk

.read_start:
    mov ebx, 0x8000                ; destination linear address
.read_loop:
    test edi, edi
    jz .jump_stage2
    mov ebp, 16384
    cmp edi, ebp
    jae .have_chunk
    mov ebp, edi
.have_chunk:
    mov eax, ebp
    shr eax, cl
    mov [dap + 2], ax              ; block count
    mov eax, ebx
    shr eax, 4
    mov [dap + 6], ax              ; segment = pos >> 4
    mov word [dap + 4], 0          ; offset = 0 (pos is unit-aligned)
    mov [dap + 8], esi             ; LBA low
    mov dword [dap + 12], 0        ; LBA high
    mov dl, [0x7DF0]
    mov [lba_tmp], esi
    mov si, dap
    mov ah, 0x42
    int 0x13
    jc .fail
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov esi, [lba_tmp]
    mov eax, ebp
    shr eax, cl
    add esi, eax                   ; advance LBA in device units
    add ebx, ebp
    sub edi, ebp
    jmp .read_loop

.jump_stage2:
    mov dl, [0x7DF0]
    jmp 0x0000:0x8000

.fail:
    cli
.hlt:
    hlt
    jmp .hlt

align 4
lba_tmp: dd 0
dap:
    db 0x10, 0
    dw 0
    dw 0
    dw 0
    dq 0

times 510 - ($ - $$) db 0
dw 0xAA55
