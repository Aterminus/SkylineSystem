# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
#
# SkyTools.cmake — toolchain detection and host CPU extension probes.
# Mirrors gdef.mk behaviour: host CPU features are detected from /proc/cpuinfo,
# then each feature is cross-checked against what the compiler can compile.

# Toolchain selection follows the active architecture. The toolchain file
# (cmake/toolchain-aarch64.cmake) already sets CMAKE_*_COMPILER; when it is
# absent we fall back to the cross-prefixed aarch64 binutils explicitly.
if(SKY_ARCH_CONFIG STREQUAL "aarch64")
  find_program(SKY_CC      NAMES aarch64-linux-gnu-gcc   ${CMAKE_C_COMPILER})
  find_program(SKY_CXX     NAMES aarch64-linux-gnu-g++  ${CMAKE_CXX_COMPILER})
  find_program(SKY_LD      NAMES aarch64-linux-gnu-ld ld.lld ld)
  find_program(SKY_NASM    NAMES nasm)
  find_program(SKY_OBJCOPY NAMES aarch64-linux-gnu-objcopy objcopy)
  find_program(SKY_QEMU    qemu-system-aarch64)
else()
  find_program(SKY_CC      gcc)
  find_program(SKY_CXX     g++)
  find_program(SKY_LD      ld)
  find_program(SKY_NASM    nasm)
  find_program(SKY_OBJCOPY objcopy)
  find_program(SKY_MINGW_LD NAMES x86_64-w64-mingw32-ld)
  find_program(SKY_XORRISO xorriso)
  find_program(SKY_E2CP    e2cp)
  find_program(SKY_E2RM   e2rm)
  find_program(SKY_E2LS    e2ls)
  find_program(SKY_QEMU    qemu-system-x86_64)
endif()

# ---------------------------------------------------------------------------
# Host CPU feature probe (gdef.mk equivalent).
# ---------------------------------------------------------------------------
set(SKY_HAS_SSE4_2 0)
set(SKY_HAS_AVX 0)
set(SKY_HAS_AVX2 0)
set(SKY_HAS_AVX512 0)
if(EXISTS "/proc/cpuinfo")
  file(READ "/proc/cpuinfo" _cpuinfo)
  if(_cpuinfo MATCHES "sse4_2")
    set(SKY_HAS_SSE4_2 1)
  endif()
  if(_cpuinfo MATCHES "avx512f")
    set(SKY_HAS_AVX 1)
    set(SKY_HAS_AVX2 1)
    set(SKY_HAS_AVX512 1)
  elseif(_cpuinfo MATCHES "avx2")
    set(SKY_HAS_AVX 1)
    set(SKY_HAS_AVX2 1)
  elseif(_cpuinfo MATCHES "avx")
    set(SKY_HAS_AVX 1)
  endif()
endif()

function(_sky_compiler_probe FLAG PROBE VAR)
  set(_probe "${CMAKE_CURRENT_SOURCE_DIR}/res/scripts/cputest/x86_64/${PROBE}.c")
  set(_out "${CMAKE_BINARY_DIR}/_probe_${PROBE}.out")
  if(NOT EXISTS "${_probe}")
    set(${VAR} 0 PARENT_SCOPE)
    return()
  endif()
  execute_process(
    COMMAND "${SKY_CC}" ${FLAG} -o "${_out}" "${_probe}"
    RESULT_VARIABLE _rc OUTPUT_QUIET ERROR_QUIET)
  if(_rc EQUAL 0)
    set(${VAR} 1 PARENT_SCOPE)
  else()
    set(${VAR} 0 PARENT_SCOPE)
  endif()
endfunction()

if(SKY_CONFIG_HOST_CPU_EXTENSIONS AND SKY_ARCH_CONFIG STREQUAL "x86_64")
  _sky_compiler_probe("-msse4.2" "sse4_2" COMPILER_SUPPORT_SSE_4_2)
  _sky_compiler_probe("-mavx"     "avx"    COMPILER_SUPPORT_AVX)
  _sky_compiler_probe("-mavx2"    "avx2"   COMPILER_SUPPORT_AVX2)
  _sky_compiler_probe("-mavx512f" "avx512f" COMPILER_SUPPORT_AVX512)
else()
  set(COMPILER_SUPPORT_SSE_4_2 1)
  set(COMPILER_SUPPORT_AVX 1)
  set(COMPILER_SUPPORT_AVX2 1)
  set(COMPILER_SUPPORT_AVX512 1)
endif()

# NOT_COMPILE_X86MEM=1 means the x86mem tier objects are NOT linked into the
# kernel (gdef.mk: only 0 when sse4.2 host + compiler support).
set(SKY_NOT_COMPILE_X86MEM 1)
if(SKY_ARCH_CONFIG STREQUAL "x86_64" AND SKY_HAS_SSE4_2 AND COMPILER_SUPPORT_SSE_4_2)
  set(SKY_NOT_COMPILE_X86MEM 0)
endif()

# Shared include roots (used by kernel / kmod / programs / lib).
set(SKY_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set(SKY_KERNEL_INC   "${SKY_ROOT_DIR}/kernel/include")
set(SKY_ABLIB_INC    "${SKY_ROOT_DIR}/ablib")
set(SKY_FREESTND_INC "${SKY_ROOT_DIR}/ablib/freestndchdrs/${SKY_ARCH_CONFIG}/include")
set(SKY_LIB_INC      "${SKY_ROOT_DIR}/lib/include")
set(SKY_X86MEM_DIR   "${SKY_ROOT_DIR}/ablib/arch/${SKY_ARCH_CONFIG}/x86mem")
set(SKY_X86MEM_STATIC "${SKY_X86MEM_DIR}/memops.o")
set(SKY_X86MEM_PIC    "${SKY_X86MEM_DIR}/memops.pic.o")

# Legacy in-tree artifact locations (kept for scripts/CI/QEMU).
set(SKY_KERNEL_BIN  "${SKY_ROOT_DIR}/kernel/bin-${SKY_ARCH_CONFIG}")
set(SKY_PROGRAMS_BIN "${SKY_ROOT_DIR}/programs/bin")
set(SKY_LIB_BIN     "${SKY_ROOT_DIR}/lib/bin")
set(SKY_BOOT_BUILD  "${SKY_ROOT_DIR}/boot/build")

# SSFL is an independent repository (ignored in .gitignore). It is only wired
# up as an external make target when the directory is present (clean CI checkout
# has no SSFL/).
set(SKY_SSFL_DIR "${SKY_ROOT_DIR}/SSFL")
if(EXISTS "${SKY_SSFL_DIR}/Makefile")
  set(SKY_HAVE_SSFL ON)
else()
  set(SKY_HAVE_SSFL OFF)
endif()
