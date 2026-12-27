# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
#
# ablib — freestanding architecture support objects (x86mem fat object, bitop).
# Replaces ablib/arch/x86_64/*/Makefile; gcc/ld compile/link the sources here.

set(X86MEM_DIR "${SKY_ROOT_DIR}/ablib/arch/x86_64/x86mem")
set(BITOP_DIR  "${SKY_ROOT_DIR}/ablib/arch/x86_64/bitop")
set(SKYMEM_SH  "${SKY_ROOT_DIR}/cmake/skymem.sh")

# Tier selection mirrors gdef.mk / x86mem Makefile: base always; AVX tiers
# only when host CPU and the compiler both support the feature.
set(X86MEM_TIERS base)
if(SKY_HAS_AVX AND COMPILER_SUPPORT_AVX)
  list(APPEND X86MEM_TIERS avx)
endif()
if(SKY_HAS_AVX2 AND COMPILER_SUPPORT_AVX2)
  list(APPEND X86MEM_TIERS avx2)
endif()
if(SKY_HAS_AVX512 AND COMPILER_SUPPORT_AVX512)
  list(APPEND X86MEM_TIERS avx512)
endif()

set(X86MEM_STATIC "${SKY_X86MEM_STATIC}")
set(X86MEM_PIC    "${SKY_X86MEM_PIC}")

add_custom_command(
  OUTPUT "${X86MEM_STATIC}"
  COMMAND sh "${SKYMEM_SH}" "${X86MEM_DIR}" static "${X86MEM_STATIC}" ${X86MEM_TIERS}
  COMMENT "Building x86mem fat object (static): ${X86MEM_TIERS}"
  VERBATIM)
add_custom_command(
  OUTPUT "${X86MEM_PIC}"
  COMMAND sh "${SKYMEM_SH}" "${X86MEM_DIR}" pic "${X86MEM_PIC}" ${X86MEM_TIERS}
  COMMENT "Building x86mem fat object (PIC): ${X86MEM_TIERS}"
  VERBATIM)

add_custom_target(x86mem-static DEPENDS "${X86MEM_STATIC}")
add_custom_target(x86mem-pic    DEPENDS "${X86MEM_PIC}")

# bitop: two-tier fat object (base no-BMI + BMI tzcnt/lzcnt).
set(BITOPS_OBJ "${BITOP_DIR}/bitops.o")
add_custom_command(
  OUTPUT "${BITOPS_OBJ}"
  COMMAND "${SKY_CC}" -ffreestanding -O3 -isystem "${SKY_FREESTND_INC}"
          -nostdlib -nostdinc -falign-functions=32 -falign-loops=32 -falign-jumps=32
          -fpie -fomit-frame-pointer -fno-common -fno-zero-initialized-in-bss
          -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables
          -fno-stack-protector -fno-stack-check -fno-strict-aliasing
          -fno-merge-all-constants -fno-merge-constants -mno-stack-arg-probe
          -m64 -mno-red-zone -maccumulate-outgoing-args --std=gnu17 -g3
          -c "${BITOP_DIR}/bitop.c" -o "${BITOP_DIR}/_bitop_base.o"
  COMMAND "${SKY_CC}" -ffreestanding -O3 -isystem "${SKY_FREESTND_INC}"
          -nostdlib -nostdinc -falign-functions=32 -falign-loops=32 -falign-jumps=32
          -fpie -fomit-frame-pointer -fno-common -fno-zero-initialized-in-bss
          -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables
          -fno-stack-protector -fno-stack-check -fno-strict-aliasing
          -fno-merge-all-constants -fno-merge-constants -mno-stack-arg-probe
          -m64 -mno-red-zone -maccumulate-outgoing-args --std=gnu17 -g3 -mbmi
          -c "${BITOP_DIR}/bitop.c" -o "${BITOP_DIR}/_bitop_bmi.o"
  COMMAND ld -r "${BITOP_DIR}/_bitop_base.o" "${BITOP_DIR}/_bitop_bmi.o"
          -o "${BITOPS_OBJ}"
  COMMAND ${CMAKE_COMMAND} -E rm -f "${BITOP_DIR}/_bitop_base.o" "${BITOP_DIR}/_bitop_bmi.o"
  COMMENT "Building bitop fat object"
  VERBATIM)
add_custom_target(bitop DEPENDS "${BITOPS_OBJ}")
