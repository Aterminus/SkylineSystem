; SPDX-FileCopyrightText: 2026 Yo-yo-ooo
; SPDX-License-Identifier: GPL-2.0-only
section .rodata align=16
global ap_trampoline_blob
global ap_trampoline_blob_end
ap_trampoline_blob:
    incbin "ap_trampoline.bin"
ap_trampoline_blob_end:
