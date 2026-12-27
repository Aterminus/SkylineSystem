# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: GPL-2.0-only
#
# SkylineBoot: BIOS (32-bit) + UEFI (64-bit PE/COFF) bootloaders.
# Replaces boot/Makefile.

set(BOOT_DIR "${SKY_ROOT_DIR}/boot")
set(BOOT_BUILD "${SKY_BOOT_BUILD}")
file(MAKE_DIRECTORY "${BOOT_BUILD}/b32" "${BOOT_BUILD}/b64")

execute_process(COMMAND "${SKY_CC}" -print-file-name=include
  OUTPUT_VARIABLE GCC_INC_DIR OUTPUT_STRIP_TRAILING_WHITESPACE)

set(BOOT_COMMON_INC -I "${BOOT_DIR}/include" -I "${SKY_KERNEL_INC}")
set(BOOT_COMMON_FLAGS
  -ffreestanding -O2 -fno-builtin -fno-stack-protector
  -fno-pic -fno-pie -fno-asynchronous-unwind-tables -fno-unwind-tables
  -fcf-protection=none -mno-mmx -mno-sse -mno-sse2 -mno-80387
  -Wall -Wextra -Wno-unused-parameter -nostdinc
  -isystem "${GCC_INC_DIR}")

set(COMMON_SRCS util.c font_data.c console.c memory.c fs.c config.c elf.c
  paging.c acpi.c ap.c multiboot.c handoff.c)

# Resolve GCC system include for freestanding compilation.
function(_boot_compile src arch out)
  add_custom_command(
    OUTPUT "${out}"
    COMMAND "${SKY_CC}" ${ARGN} ${BOOT_COMMON_INC} -c "${BOOT_DIR}/common/${src}" -o "${out}"
    DEPENDS "${BOOT_DIR}/common/${src}"
    COMMENT "boot ${arch} ${src}"
    VERBATIM)
endfunction()

set(B32_OBJS "")
set(B64_OBJS "")
foreach(_s IN LISTS COMMON_SRCS)
  set(_o32 "${BOOT_BUILD}/b32/${_s}.o")
  set(_o64 "${BOOT_BUILD}/b64/${_s}.o")
  _boot_compile("${_s}" b32 "${_o32}" ${BOOT_COMMON_FLAGS} -m32)
  _boot_compile("${_s}" b64 "${_o64}" ${BOOT_COMMON_FLAGS} -m64 -mabi=ms -mno-red-zone)
  list(APPEND B32_OBJS "${_o32}")
  list(APPEND B64_OBJS "${_o64}")
endforeach()

# BIOS platform object.
set(_pb32 "${BOOT_BUILD}/b32/platform_bios.o")
add_custom_command(OUTPUT "${_pb32}"
  COMMAND "${SKY_CC}" ${BOOT_COMMON_FLAGS} -m32 ${BOOT_COMMON_INC}
          -c "${BOOT_DIR}/bios/platform_bios.c" -o "${_pb32}"
  DEPENDS "${BOOT_DIR}/bios/platform_bios.c" VERBATIM)
list(APPEND B32_OBJS "${_pb32}")

set(_p64 "${BOOT_BUILD}/b64/platform_uefi.o")
add_custom_command(OUTPUT "${_p64}"
  COMMAND "${SKY_CC}" ${BOOT_COMMON_FLAGS} -m64 -mabi=ms -mno-red-zone ${BOOT_COMMON_INC}
          -c "${BOOT_DIR}/uefi/platform_uefi.c" -o "${_p64}"
  DEPENDS "${BOOT_DIR}/uefi/platform_uefi.c" VERBATIM)
list(APPEND B64_OBJS "${_p64}")

# Nasm flat binaries.
foreach(_bin ap_trampoline mb_stub)
  if(_bin STREQUAL ap_trampoline)
    set(_src "${BOOT_DIR}/common/ap_trampoline.asm")
  else()
    set(_src "${BOOT_DIR}/uefi/mb_stub.asm")
  endif()
  add_custom_command(OUTPUT "${BOOT_BUILD}/${_bin}.bin"
    COMMAND "${SKY_NASM}" -f bin "${_src}" -o "${BOOT_BUILD}/${_bin}.bin"
    DEPENDS "${_src}" VERBATIM)
endforeach()

# 32-bit BIOS objects (nasm elf32).
set(_start32 "${BOOT_BUILD}/b32/start32.o")
add_custom_command(OUTPUT "${_start32}"
  COMMAND "${SKY_NASM}" -f elf32 "${BOOT_DIR}/bios/start32.asm" -o "${_start32}"
  DEPENDS "${BOOT_DIR}/bios/start32.asm" VERBATIM)
set(_ap_bios "${BOOT_BUILD}/b32/ap_embed_bios.o")
add_custom_command(OUTPUT "${_ap_bios}"
  COMMAND "${SKY_NASM}" -f elf32 -I${BOOT_BUILD}/ "${BOOT_DIR}/bios/ap_embed.asm" -o "${_ap_bios}"
  DEPENDS "${BOOT_DIR}/bios/ap_embed.asm" "${BOOT_BUILD}/ap_trampoline.bin" VERBATIM)
list(APPEND B32_OBJS "${_start32}" "${_ap_bios}")

# 64-bit UEFI objects (nasm win64).
set(_helpers "${BOOT_BUILD}/b64/helpers.o")
add_custom_command(OUTPUT "${_helpers}"
  COMMAND "${SKY_NASM}" -f win64 -I${BOOT_BUILD}/ "${BOOT_DIR}/uefi/helpers.asm" -o "${_helpers}"
  DEPENDS "${BOOT_DIR}/uefi/helpers.asm" "${BOOT_BUILD}/mb_stub.bin" VERBATIM)
set(_ap_uefi "${BOOT_BUILD}/b64/ap_embed_uefi.o")
add_custom_command(OUTPUT "${_ap_uefi}"
  COMMAND "${SKY_NASM}" -f win64 -I${BOOT_BUILD}/ "${BOOT_DIR}/uefi/ap_embed.asm" -o "${_ap_uefi}"
  DEPENDS "${BOOT_DIR}/uefi/ap_embed.asm" "${BOOT_BUILD}/ap_trampoline.bin" VERBATIM)
list(APPEND B64_OBJS "${_helpers}" "${_ap_uefi}")

# stage1 / stage2 head flat binaries.
add_custom_command(OUTPUT "${BOOT_BUILD}/stage1.bin"
  COMMAND "${SKY_NASM}" -f bin "${BOOT_DIR}/bios/stage1.asm" -o "${BOOT_BUILD}/stage1.bin"
  DEPENDS "${BOOT_DIR}/bios/stage1.asm" VERBATIM)
add_custom_command(OUTPUT "${BOOT_BUILD}/stage2_head.bin"
  COMMAND "${SKY_NASM}" -f bin "${BOOT_DIR}/bios/stage2_head.asm" -o "${BOOT_BUILD}/stage2_head.bin"
  DEPENDS "${BOOT_DIR}/bios/stage2_head.asm" VERBATIM)

# BIOS loader ELF -> binary.
set(_bios_elf "${BOOT_BUILD}/bios_loader.elf")
add_custom_command(OUTPUT "${_bios_elf}"
  COMMAND "${SKY_LD}" -m elf_i386 -T "${BOOT_DIR}/bios/linker.ld" --gc-sections
          -nostdlib -o "${_bios_elf}" ${B32_OBJS}
  DEPENDS ${B32_OBJS} VERBATIM)
set(_bios_bin "${BOOT_BUILD}/bios_loader.bin")
add_custom_command(OUTPUT "${_bios_bin}"
  COMMAND "${SKY_OBJCOPY}" -O binary "${_bios_elf}" "${_bios_bin}"
  DEPENDS "${_bios_elf}" VERBATIM)

# stage2.bin = stage2_head + bios_loader.bin, padded to 2048.
set(_stage2 "${BOOT_BUILD}/stage2.bin")
add_custom_command(OUTPUT "${_stage2}"
  COMMAND cat "${BOOT_BUILD}/stage2_head.bin" "${_bios_bin}" > "${_stage2}"
  COMMAND sh -c "sz=\$(stat -c%s '${_stage2}'); pad=\$(( (2048 - (sz % 2048)) % 2048 )); \
          [ \$pad -ne 0 ] && dd if=/dev/zero bs=1 count=\$pad >> '${_stage2}' 2>/dev/null || true"
  DEPENDS "${BOOT_BUILD}/stage2_head.bin" "${_bios_bin}" VERBATIM)

# skyboot-bios.bin = stage1 (2048 sync) + stage2.
set(_skybios "${BOOT_BUILD}/skyboot-bios.bin")
add_custom_command(OUTPUT "${_skybios}"
  COMMAND dd if=${BOOT_BUILD}/stage1.bin of=${_skybios} bs=2048 conv=sync status=none
  COMMAND cat ${_stage2} >> ${_skybios}
  DEPENDS "${BOOT_BUILD}/stage1.bin" "${_stage2}" VERBATIM)

# UEFI PE/COFF BOOTX64.EFI (mingw-w64 ld).
set(_efi "${BOOT_BUILD}/BOOTX64.EFI")
add_custom_command(OUTPUT "${_efi}"
  COMMAND "${SKY_MINGW_LD}" -m i386pep --subsystem 10 --entry efi_main
          --image-base 0x10000000 -o "${_efi}" ${B64_OBJS}
  DEPENDS ${B64_OBJS} VERBATIM)

add_custom_target(boot DEPENDS "${_skybios}" "${_efi}")
