# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#
# Kernel build: Tier0 + shared implementation objects -> freestanding kernel
# ELF; component / loadable .ko; modules.saf archive. Replaces kernel/Makefile.

# ===========================================================================
# AArch64 bring-up kernel image.
#
# Bare-metal freestanding ELF: LMA=VMA=0x40100000 for the boot section,
# high-half VMA=0xffffffff80000000 with LMA following at 0x40100000; QEMU
# -kernel loads the ELF directly. The x86_64 kmod / module archive / reloc
# whitelist pipeline is skipped here. Landed aarch64 sources are pulled in by
# the globs below; files that other modules have not yet dropped are skipped
# automatically and compile in once they appear.
# ===========================================================================
if(SKY_ARCH_CONFIG STREQUAL "aarch64")
  file(GLOB_RECURSE KIMG_C   CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/kernel/src/*.c"
                                               "${SKY_ROOT_DIR}/kernel/src/**/*.c")
  file(GLOB_RECURSE KIMG_CPP CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/kernel/src/*.cpp"
                                               "${SKY_ROOT_DIR}/kernel/src/**/*.cpp")
  file(GLOB_RECURSE KIMG_S   CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/kernel/src/*.S"
                                               "${SKY_ROOT_DIR}/kernel/src/**/*.S")

  foreach(_list KIMG_C KIMG_CPP KIMG_S)
    list(FILTER ${_list} EXCLUDE REGEX "/arch/x86_64/")
    list(FILTER ${_list} EXCLUDE REGEX "/components/")
    list(FILTER ${_list} EXCLUDE REGEX "/dosvm/")
    list(FILTER ${_list} EXCLUDE REGEX "/flanterm/")
    list(FILTER ${_list} EXCLUDE REGEX "/fs/")
    list(FILTER ${_list} EXCLUDE REGEX "/acpi/")
    list(FILTER ${_list} EXCLUDE REGEX "/elf/")
    # Pending other-module files: kept out of the image until they compile.
    list(FILTER ${_list} EXCLUDE REGEX "/klib/stallwatch\\.cpp$")
    list(FILTER ${_list} EXCLUDE REGEX "/mem/slab\\.cpp$")
    # Minimal aarch64 bring-up set: ART/hashmap are consumed only by x86_64
    # schedule/kmod paths; queue.cpp stays (mutex.cpp depends on it).
    list(FILTER ${_list} EXCLUDE REGEX "/algorithm/art\\.c$")
    list(FILTER ${_list} EXCLUDE REGEX "/algorithm/hashmap\\.c$")
    # flanterm console backend is x86_64-only; e9print pulls ft_ctx/flanterm_write.
    list(FILTER ${_list} EXCLUDE REGEX "/print/e9print\\.cpp$")
  endforeach()

  set(KERNEL_INCLUDES
    "${SKY_KERNEL_INC}"
    "${SKY_ABLIB_INC}"
    "${SKY_ROOT_DIR}/kernel/src"
    "${SKY_LIB_INC}"
    "${SKY_ROOT_DIR}/kernel/fakestdlib"
    "${SKY_GENERATED_DIR}")

  set(AARCH64_KERNEL_FLAGS
    -g -pipe -ffreestanding -nostdinc -fno-lto
    -fno-pic -fno-pie -fno-plt -mcmodel=large
    -mno-outline-atomics
    -ffunction-sections -fdata-sections
    -fno-asynchronous-unwind-tables -fno-unwind-tables
    -fno-exceptions -fno-rtti -fpermissive
    -Wall -Wextra -Wno-unused-parameter -Wno-unused-function
    -Wno-missing-field-initializers -Wno-unknown-pragmas
    -Wno-address-of-packed-member -Wno-unused-value
    -O2
    -DSKY_CONFIGURED_MAX_CPUS=${SKY_CONFIG_MAX_CPUS})

  add_library(kernel_img_objs OBJECT ${KIMG_C} ${KIMG_CPP} ${KIMG_S})
  target_compile_options(kernel_img_objs PRIVATE
    $<$<COMPILE_LANGUAGE:C>:${AARCH64_KERNEL_FLAGS} -std=gnu17>
    $<$<COMPILE_LANGUAGE:CXX>:${AARCH64_KERNEL_FLAGS} -std=gnu++17>
    $<$<COMPILE_LANGUAGE:ASM>:${AARCH64_KERNEL_FLAGS}>)
  target_include_directories(kernel_img_objs PRIVATE ${KERNEL_INCLUDES})
  target_include_directories(kernel_img_objs SYSTEM PRIVATE "${SKY_FREESTND_INC}")
  target_compile_options(kernel_img_objs PRIVATE -include "${SKY_CONFIG_HEADER}")

  # Reconstruct the per-source object paths the OBJECT target emits so the ld
  # command gets separate argv entries (TARGET_OBJECTS collapses to one
  # semicolon-joined blob in add_custom_command).
  set(KIMG_OBJDIR "${CMAKE_BINARY_DIR}/kernel/CMakeFiles/kernel_img_objs.dir")
  set(KIMG_OBJS "")
  foreach(_src IN LISTS KIMG_C KIMG_CPP)
    file(RELATIVE_PATH _rel "${SKY_ROOT_DIR}/kernel" "${_src}")
    list(APPEND KIMG_OBJS "${KIMG_OBJDIR}/${_rel}.o")
  endforeach()
  foreach(_src IN LISTS KIMG_S)
    file(RELATIVE_PATH _rel "${SKY_ROOT_DIR}/kernel" "${_src}")
    string(REGEX REPLACE "\\.S$" "" _rel_s "${_rel}")
    list(APPEND KIMG_OBJS "${KIMG_OBJDIR}/${_rel_s}.S.o")
  endforeach()

  set(KERNEL_ELF "${SKY_KERNEL_BIN}/kernel")
  file(MAKE_DIRECTORY "${SKY_KERNEL_BIN}")

  add_custom_command(
    OUTPUT "${KERNEL_ELF}"
    COMMAND "${SKY_LD}" -nostdlib -static -z max-page-size=0x1000 -gc-sections
            -Bsymbolic -T "${SKY_ROOT_DIR}/kernel/linker-aarch64.ld"
            -m aarch64elf
            ${KIMG_OBJS}
            -o "${KERNEL_ELF}"
    DEPENDS kernel_img_objs ${KIMG_OBJS}
    COMMENT "LD kernel (aarch64)"
    VERBATIM)

  add_custom_target(kernel_image DEPENDS "${KERNEL_ELF}")
  add_custom_target(kernel DEPENDS kernel_image)
  return()
endif()

# ---------------------------------------------------------------------------
# Resolve moved sources declared by modules/mcr/*.sources (implemented inside
# component .ko, excluded from the kernel image).
# ---------------------------------------------------------------------------
set(SKY_MOVED_SRCS "")
file(GLOB MCR_FILES CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/kernel/modules/mcr/*.sources")
foreach(_mcr IN LISTS MCR_FILES)
  file(READ "${_mcr}" _mcr_text)
  string(REGEX REPLACE "\r" "" _mcr_text "${_mcr_text}")
  string(REPLACE "\n" ";" _mcr_lines "${_mcr_text}")
  foreach(_line IN LISTS _mcr_lines)
    string(STRIP "${_line}" _line)
    if(_line MATCHES "^#" OR _line STREQUAL "")
      continue()
    endif()
    list(APPEND SKY_MOVED_SRCS "${SKY_ROOT_DIR}/kernel/modules/${_line}")
  endforeach()
endforeach()

# ---------------------------------------------------------------------------
# Glob kernel image sources (mirrors kernel/Makefile find_sources /
# find_module_sources).
# ---------------------------------------------------------------------------
file(GLOB_RECURSE KIMG_C   CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/kernel/src/*.c")
file(GLOB_RECURSE KIMG_CPP CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/kernel/src/*.cpp")
file(GLOB_RECURSE KIMG_S   CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/kernel/src/*.S")
file(GLOB_RECURSE KIMG_ASM CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/kernel/src/*.asm")

file(GLOB_RECURSE KMOD_C   CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/kernel/modules/common/*.c")
file(GLOB_RECURSE KMOD_CPP CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/kernel/modules/common/*.cpp")
file(GLOB_RECURSE KMOD_S   CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/kernel/modules/common/*.S")
file(GLOB_RECURSE KMOD_C2   CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/kernel/modules/x86_64/*.c")
file(GLOB_RECURSE KMOD_CPP2 CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/kernel/modules/x86_64/*.cpp")
file(GLOB_RECURSE KMOD_S2   CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/kernel/modules/x86_64/*.S")

list(APPEND KIMG_C   ${KMOD_C} ${KMOD_C2})
list(APPEND KIMG_CPP ${KMOD_CPP} ${KMOD_CPP2})
list(APPEND KIMG_S   ${KMOD_S} ${KMOD_S2})

# Keep only x86_64 arch sources; drop components/, dosvm/, moved sources.
foreach(_list KIMG_C KIMG_CPP KIMG_S KIMG_ASM)
  list(FILTER ${_list} EXCLUDE REGEX "/arch/(aarch64|riscv64|loongarch64)/")
  list(FILTER ${_list} EXCLUDE REGEX "/components/")
  list(FILTER ${_list} EXCLUDE REGEX "/dosvm/")
  foreach(_m IN LISTS SKY_MOVED_SRCS)
    list(FILTER ${_list} EXCLUDE REGEX "${_m}")
  endforeach()
endforeach()

# ---------------------------------------------------------------------------
# Shared kernel compile flags.
# ---------------------------------------------------------------------------
set(KERNEL_INCLUDES
  "${SKY_KERNEL_INC}"
  "${SKY_ABLIB_INC}"
  "${SKY_ROOT_DIR}/kernel/src"
  "${SKY_LIB_INC}"
  "${SKY_ROOT_DIR}/kernel/fakestdlib"
  "${SKY_GENERATED_DIR}")

# KASLR / DEBUG 构建模式由 menuconfig 的 CONFIG_KASLR / CONFIG_BUILD_DEBUG 决定。
if(SKY_CONFIG_BUILD_DEBUG MATCHES "^[yY]|^1|^[Yy][Ee][Ss]|^[Oo][Nn]")
  set(SKY_DEBUG_BUILD ON)
else()
  set(SKY_DEBUG_BUILD OFF)
endif()
if(SKY_DEBUG_BUILD OR NOT SKY_CONFIG_KASLR MATCHES "^[yY]|^1|^[Oo][Nn]")
  set(KERNEL_PIC_FLAGS -fno-PIC -fno-pie -mcmodel=kernel)
  set(KERNEL_LD_PIE_FLAGS "")
else()
  set(KERNEL_PIC_FLAGS -fPIE -fno-plt -mcmodel=large)
  set(KERNEL_LD_PIE_FLAGS -pie)
endif()

# Release 打包 .ko 时剥离调试段；Debug 保留完整 DWARF/addr2line 能力。
# Release 下 objcopy 不可用属于配置错误：直接在 configure 阶段失败，
# 避免打包出未剥离或半残缺的 .ko。
if(NOT SKY_DEBUG_BUILD)
  if(NOT SKY_OBJCOPY OR SKY_OBJCOPY MATCHES "NOTFOUND")
    message(FATAL_ERROR
      "Release build requires objcopy (binutils) to strip debug sections "
      "from packaged .ko. Install binutils, or reconfigure with "
      "-DSKY_CONFIG_FILE=config/debug.config (CONFIG_BUILD_DEBUG=y).")
  endif()
  set(_SKY_MODULE_STRIP ON)
else()
  set(_SKY_MODULE_STRIP OFF)
endif()

set(KERNEL_CFLAGS
  -g -pipe -fstack-protector-strong -mstack-protector-guard=global
  ${KERNEL_PIC_FLAGS}
  -Wno-narrowing -Wno-deprecated-declarations -fno-stack-check
  -Wall -Wextra -Wno-implicit-function-declaration -Wno-macro-redefined
  -Wno-missing-field-initializers -Wno-unknown-pragmas
  -Wno-address-of-packed-member -Wno-unused-parameter -Wno-unused-value
  -Wno-unused-function
  -nostdinc -ffreestanding -fno-lto -ffunction-sections -fdata-sections
  -fno-asynchronous-unwind-tables -fno-unwind-tables
  -O2 -g3 -fpermissive -Wno-error=deprecated
  -m64 -march=x86-64 -mno-80387 -mno-mmx -mno-red-zone -mno-sse -mno-sse2
  -DNOT_COMPILE_X86MEM=${SKY_NOT_COMPILE_X86MEM}
  -DCOMPILER_SUPPORT_AVX512=${COMPILER_SUPPORT_AVX512}
  -DCOMPILER_SUPPORT_AVX=${COMPILER_SUPPORT_AVX}
  -DCOMPILER_SUPPORT_AVX2=${COMPILER_SUPPORT_AVX2}
  -DCOMPILER_SUPPORT_SSE_4_2=${COMPILER_SUPPORT_SSE_4_2}
  -DSKY_CONFIGURED_MAX_CPUS=${SKY_CONFIG_MAX_CPUS}
  -DUSE_HOST_CPU_EXTENSIONS=1)

# ---------------------------------------------------------------------------
# Kernel image object library.
# ---------------------------------------------------------------------------
add_library(kernel_img_objs OBJECT ${KIMG_C} ${KIMG_CPP} ${KIMG_S})
target_compile_options(kernel_img_objs PRIVATE
  $<$<COMPILE_LANGUAGE:C>:${KERNEL_CFLAGS} -std=gnu17>
  $<$<COMPILE_LANGUAGE:CXX>:${KERNEL_CFLAGS} -std=gnu++17 -fno-rtti -fno-exceptions>)
target_include_directories(kernel_img_objs PRIVATE ${KERNEL_INCLUDES})
target_include_directories(kernel_img_objs SYSTEM PRIVATE "${SKY_FREESTND_INC}")
# Force the config header into every TU (freestanding, no header picked up by
# default).
target_compile_options(kernel_img_objs PRIVATE
  -include "${SKY_CONFIG_HEADER}")

# Nasm assembly objects.
set(KIMG_NASM_OBJS "")
foreach(_asm IN LISTS KIMG_ASM)
  file(RELATIVE_PATH _rel "${SKY_ROOT_DIR}/kernel/src" "${_asm}")
  string(REPLACE "/" "_" _obj "${_rel}")
  set(_obj_out "${CMAKE_BINARY_DIR}/kernel/asm/${_obj}.o")
  add_custom_command(
    OUTPUT "${_obj_out}"
    COMMAND "${SKY_NASM}" -f elf64 -F dwarf -g -Wall "${_asm}" -o "${_obj_out}"
    DEPENDS "${_asm}"
    COMMENT "NASM ${_rel}"
    VERBATIM)
  list(APPEND KIMG_NASM_OBJS "${_obj_out}")
endforeach()

# ---------------------------------------------------------------------------
# kout export table: generated from component .ko undefined symbols at link
# time (tools/bin/gen_component_exports). Built after components exist.
# ---------------------------------------------------------------------------
set(KOUT_SRC "${CMAKE_BINARY_DIR}/kernel/generated/component_exports.S")
set(KOUT_OBJ "${KOUT_SRC}.o")

# ---------------------------------------------------------------------------
# Component .ko + loadable .ko targets.
# ---------------------------------------------------------------------------
# -I/-isystem and their directories are separate list elements; the grouped
# "-I <dir>" form gets mangled by add_custom_command VERBATIM tokenization.
# Flags only; -I dirs are emitted as separate "-I" "<dir>" argv pairs inline.
set(KMOD_FLAGS
  -std=gnu++17 -O2 -g -fno-pic -fno-pie -mcmodel=large
  -mno-red-zone -mno-sse -mno-sse2 -mno-80387 -mno-mmx
  -fno-stack-protector -fno-stack-check -fno-lto
  -fno-exceptions -fno-rtti -ffreestanding -nostdinc
  -fno-asynchronous-unwind-tables -fno-unwind-tables)
set(KMOD_INC
  -I "${SKY_KERNEL_INC}"
  -I "${SKY_ROOT_DIR}/kernel/src"
  -I "${SKY_LIB_INC}"
  -I "${SKY_ABLIB_INC}"
  -isystem "${SKY_FREESTND_INC}")
set(KMOD_CFLAGS ${KMOD_FLAGS} -std=gnu17
  -I "${SKY_ROOT_DIR}/kernel/fakestdlib"
  -Wno-error=implicit-function-declaration -Wno-implicit-function-declaration)

file(GLOB_RECURSE COMP_CPP CONFIGURE_DEPENDS
  "${SKY_ROOT_DIR}/kernel/modules/x86_64/components/*.cpp"
  "${SKY_ROOT_DIR}/kernel/modules/x86_64/dosvm/*.cpp")
file(GLOB KMOD_LOADABLE CONFIGURE_DEPENDS
  "${SKY_ROOT_DIR}/kernel/modules/loadable/*.cpp")

set(COMP_KOS "")
set(COMP_TARGETS "")

# Map mcr stem -> implementation sources (absolute).
set(MCR_BY_STEM "")
foreach(_mcr IN LISTS MCR_FILES)
  get_filename_component(_stem "${_mcr}" NAME_WE)
  file(READ "${_mcr}" _mcr_text)
  string(REGEX REPLACE "\r" "" _mcr_text "${_mcr_text}")
  string(REPLACE "\n" ";" _mcr_lines "${_mcr_text}")
  set(_extras "")
  foreach(_line IN LISTS _mcr_lines)
    string(STRIP "${_line}" _line)
    if(_line MATCHES "^#" OR _line STREQUAL "")
      continue()
    endif()
    list(APPEND _extras "${SKY_ROOT_DIR}/kernel/modules/${_line}")
  endforeach()
  string(REPLACE ";" "|" _extra_enc "${_extras}")
  set(MCR_BY_STEM "${MCR_BY_STEM}" "${_stem}=${_extra_enc}")
endforeach()

function(_sky_mcr_extras stem out_var)
  set(_res "")
  foreach(_entry IN LISTS MCR_BY_STEM)
    if(_entry MATCHES "^${stem}=(.*)$")
      string(REPLACE "|" ";" _res "${CMAKE_MATCH_1}")
      break()
    endif()
  endforeach()
  set(${out_var} "${_res}" PARENT_SCOPE)
endfunction()

foreach(_cpp IN LISTS COMP_CPP)
  get_filename_component(_name "${_cpp}" NAME_WE)
  get_filename_component(_dir "${_cpp}" DIRECTORY)
  file(RELATIVE_PATH _rel "${SKY_ROOT_DIR}/kernel/modules/x86_64/components" "${_dir}")
  if(_rel MATCHES "^\\.\\.")
    # modules/x86_64/dosvm/*.cpp: legacy path is components/dosvm/<name>.ko
    set(_rel "dosvm")
  endif()
  if(NOT _rel)
    set(_rel ".")
  endif()
  set(_ko "${SKY_KERNEL_BIN}/components/${_rel}/${_name}.ko")
  set(_obj "${CMAKE_BINARY_DIR}/kernel/komod/${_rel}/${_name}.cxx.o")
  get_filename_component(_extra_dir "${_ko}" DIRECTORY)
  file(MAKE_DIRECTORY "${_extra_dir}")

  _sky_mcr_extras("${_name}" _extras)
  set(_extra_objs "")
  foreach(_ex IN LISTS _extras)
    get_filename_component(_ex_name "${_ex}" NAME)
    get_filename_component(_ext "${_ex}" EXT)
    set(_ex_obj "${CMAKE_BINARY_DIR}/kernel/komod/extra/${_name}_${_ex_name}.o")
    if(_ext STREQUAL ".c")
      add_custom_command(
        OUTPUT "${_ex_obj}"
        COMMAND "${SKY_CC}" ${KMOD_CFLAGS} ${KMOD_INC} -DKMOD_COMPONENT_AS_KO=1
                -c "${_ex}" -o "${_ex_obj}"
        DEPENDS "${_ex}"
        COMMENT "KMOD-COMP-EXTRA-C ${_ex_name}"
        VERBATIM)
    else()
      add_custom_command(
        OUTPUT "${_ex_obj}"
        COMMAND "${SKY_CXX}" ${KMOD_FLAGS} ${KMOD_INC} -DKMOD_COMPONENT_AS_KO=1
                -c "${_ex}" -o "${_ex_obj}"
        DEPENDS "${_ex}"
        COMMENT "KMOD-COMP-EXTRA-CXX ${_ex_name}"
        VERBATIM)
    endif()
    list(APPEND _extra_objs "${_ex_obj}")
  endforeach()

  add_custom_command(
    OUTPUT "${_obj}"
    COMMAND "${SKY_CXX}" ${KMOD_FLAGS} ${KMOD_INC} -DKMOD_COMPONENT_AS_KO=1
            -c "${_cpp}" -o "${_obj}"
    DEPENDS "${_cpp}"
    COMMENT "KMOD-COMP-CXX ${_name}"
    VERBATIM)

  add_custom_command(
    OUTPUT "${_ko}"
    COMMAND "${SKY_LD}" -m elf_x86_64 -r -o "${_ko}" "${_obj}" ${_extra_objs}
    DEPENDS "${_obj}" ${_extra_objs}
    COMMENT "KMOD-COMP-LD ${_name}.ko"
    VERBATIM)
  list(APPEND COMP_KOS "${_ko}")
  add_custom_target("komod_${_name}" DEPENDS "${_ko}")
  list(APPEND COMP_TARGETS "komod_${_name}")
endforeach()

# Loadable demo / inject / regression modules (kernel/modules/loadable/*.cpp).
# Release（CONFIG_BUILD_DEBUG=n）不编译、不打包这些模块：它们只服务于
# kmod 引导期自检与开发期演示，Release 启动事务与 modules.saf 都不包含。
# Debug 构建保留全部 demo/注入/回归模块与对应构建目标。
set(LOADABLE_KOS "")
if(SKY_DEBUG_BUILD)
  foreach(_cpp IN LISTS KMOD_LOADABLE)
    get_filename_component(_name "${_cpp}" NAME_WE)
    set(_ko "${SKY_KERNEL_BIN}/modules/${_name}.ko")
    set(_obj "${CMAKE_BINARY_DIR}/kernel/komod/loadable/${_name}.cxx.o")
    file(MAKE_DIRECTORY "${SKY_KERNEL_BIN}/modules")
    add_custom_command(
      OUTPUT "${_obj}"
      COMMAND "${SKY_CXX}" ${KMOD_FLAGS} ${KMOD_INC} -c "${_cpp}" -o "${_obj}"
      DEPENDS "${_cpp}"
      COMMENT "KMOD-CXX ${_name}"
      VERBATIM)
    add_custom_command(
      OUTPUT "${_ko}"
      COMMAND "${SKY_LD}" -m elf_x86_64 -r -o "${_ko}" "${_obj}"
      DEPENDS "${_obj}"
      COMMENT "KMOD-LD ${_name}.ko"
      VERBATIM)
    list(APPEND LOADABLE_KOS "${_ko}")
    add_custom_target("kmod_${_name}" DEPENDS "${_ko}")
    list(APPEND COMP_TARGETS "kmod_${_name}")
  endforeach()
else()
  list(LENGTH KMOD_LOADABLE _loadable_n)
  message(STATUS "[kernel] Release build: skipping ${_loadable_n} loadable demo/inject/regression modules")
endif()

# ---------------------------------------------------------------------------
# kout table generation (runs after component .ko exist).
# ---------------------------------------------------------------------------
set(GEN_EXPORTS "${SKY_ROOT_DIR}/tools/bin/gen_component_exports")
set(_KOUT_EXTRA_ARGS "")
set(_KOUT_DEPS gen_component_exports ${COMP_KOS})
if(SKY_ARCH_CONFIG STREQUAL "x86_64" AND SKY_HAVE_SSFL)
  list(APPEND _KOUT_EXTRA_ARGS --extra-ko "${SKY_KERNEL_BIN}/modules/ssfl_linux.ko")
  list(APPEND _KOUT_DEPS ssfl)
endif()
add_custom_command(
  OUTPUT "${KOUT_SRC}"
  COMMAND "${GEN_EXPORTS}" --ko-root "${SKY_KERNEL_BIN}/components"
          ${_KOUT_EXTRA_ARGS} --out "${KOUT_SRC}"
  DEPENDS ${_KOUT_DEPS}
  COMMENT "Generating kernel component export table"
  VERBATIM)
add_custom_command(
  OUTPUT "${KOUT_OBJ}"
  COMMAND "${SKY_CC}" ${KERNEL_CFLAGS} -std=gnu17 -c "${KOUT_SRC}" -o "${KOUT_OBJ}"
  DEPENDS "${KOUT_SRC}"
  VERBATIM)

# Optional x86mem fat object (linked only when the probe selected it).
set(X86MEM_LINK "")
if(NOT SKY_NOT_COMPILE_X86MEM)
  set(X86MEM_LINK "${SKY_X86MEM_STATIC}")
endif()

# Explicit OBJECT file list: $<TARGET_OBJECTS:...> stays a single semicolon
# blob inside add_custom_command (generator expressions are not split into
# argv), so reconstruct the per-source .o paths that the OBJECT target emits.
set(KIMG_OBJDIR "${CMAKE_BINARY_DIR}/kernel/CMakeFiles/kernel_img_objs.dir")
set(KIMG_OBJS "")
foreach(_src IN LISTS KIMG_C KIMG_CPP)
  file(RELATIVE_PATH _rel "${SKY_ROOT_DIR}/kernel" "${_src}")
  list(APPEND KIMG_OBJS "${KIMG_OBJDIR}/${_rel}.o")
endforeach()
foreach(_src IN LISTS KIMG_S)
  file(RELATIVE_PATH _rel "${SKY_ROOT_DIR}/kernel" "${_src}")
  string(REGEX REPLACE "\.S$" "" _rel_s "${_rel}")
  list(APPEND KIMG_OBJS "${KIMG_OBJDIR}/${_rel_s}.S.o")
endforeach()

# ---------------------------------------------------------------------------
# Kernel image link.
# ---------------------------------------------------------------------------
set(KERNEL_ELF "${SKY_KERNEL_BIN}/kernel")
file(MAKE_DIRECTORY "${SKY_KERNEL_BIN}")

add_custom_command(
  OUTPUT "${KERNEL_ELF}"
  COMMAND "${SKY_LD}" -nostdlib -static -z max-page-size=0x1000 -gc-sections
          -Bsymbolic -T "${SKY_ROOT_DIR}/kernel/linker-x86_64.ld"
          -m elf_x86_64 ${KERNEL_LD_PIE_FLAGS}
          ${KIMG_OBJS}
          ${KIMG_NASM_OBJS} "${KOUT_OBJ}" ${X86MEM_LINK}
          -o "${KERNEL_ELF}"
  DEPENDS kernel_img_objs ${KIMG_OBJS} ${KIMG_NASM_OBJS} "${KOUT_OBJ}" ${X86MEM_LINK}
  COMMENT "LD kernel"
  VERBATIM)

add_custom_target(kernel_image DEPENDS "${KERNEL_ELF}")
add_dependencies(kernel_image x86mem-static)

# modules.saf: pack the selected component + (Debug-only) loadable .ko into
# one archive. Staging is explicit per selected KO: the old copy_directory of
# the whole modules/ and components/ directories carried stale .ko leftovers
# from earlier debug builds into a Release SAF. The manifest below lists only
# the KOs this build actually produced; the -P staging script copies/strips
# them and then calls make_modules_saf <stage> <out> (SAF CLI unchanged).
set(MODULES_SAF "${SKY_KERNEL_BIN}/modules.saf")
set(MAKE_SAF "${SKY_ROOT_DIR}/tools/bin/make_modules_saf")
set(_STAGE_DIR "${CMAKE_BINARY_DIR}/kernel/saf-stage")
set(_STAGE_MANIFEST "${CMAKE_BINARY_DIR}/kernel/stage_modules.list")
# SSFL 独立仓由外部 Makefile 增量产出；把它列入文件级 DEPENDS，否则仅
# ssfl_linux.ko 更新时 Ninja 认为 modules.saf 仍是最新，ISO 里会带旧模块。
set(_MODULES_SAF_EXTRA_DEPS "")
if(SKY_HAVE_SSFL)
  list(APPEND _MODULES_SAF_EXTRA_DEPS "${SKY_KERNEL_BIN}/modules/ssfl_linux.ko")
endif()

# Build the staging manifest: one "<source>|<stage-relative>" entry per KO.
#   components/*.ko -> stage/components/<rel>
#   ssfl_linux.ko  -> stage/ssfl_linux.ko
#   Debug demos    -> stage/<name>.ko
file(WRITE "${_STAGE_MANIFEST}"
     "# generated by kernel/CMakeLists.txt; do not edit. Format: source|stage-relative\n")
foreach(_ko IN LISTS COMP_KOS)
  file(RELATIVE_PATH _rel "${SKY_KERNEL_BIN}/components" "${_ko}")
  file(APPEND "${_STAGE_MANIFEST}" "${_ko}|components/${_rel}\n")
endforeach()
if(SKY_HAVE_SSFL)
  file(APPEND "${_STAGE_MANIFEST}"
       "${SKY_KERNEL_BIN}/modules/ssfl_linux.ko|ssfl_linux.ko\n")
endif()
foreach(_ko IN LISTS LOADABLE_KOS)
  get_filename_component(_base "${_ko}" NAME)
  file(APPEND "${_STAGE_MANIFEST}" "${_ko}|${_base}\n")
endforeach()

add_custom_command(
  OUTPUT "${MODULES_SAF}"
  COMMAND "${CMAKE_COMMAND}"
    -D "SKY_STAGE_DIR=${_STAGE_DIR}"
    -D "SKY_STAGE_MANIFEST=${_STAGE_MANIFEST}"
    -D "SKY_MODULES_SAF=${MODULES_SAF}"
    -D "SKY_MAKE_SAF=${MAKE_SAF}"
    -D "SKY_STRIP=${_SKY_MODULE_STRIP}"
    -D "SKY_OBJCOPY=${SKY_OBJCOPY}"
    -P "${SKY_ROOT_DIR}/cmake/StageModulesSaf.cmake"
  DEPENDS make_modules_saf ${COMP_KOS} ${LOADABLE_KOS}
          ${_MODULES_SAF_EXTRA_DEPS} "${_STAGE_MANIFEST}"
  COMMENT "Packing modules.saf (strip=${_SKY_MODULE_STRIP}, debug=${SKY_DEBUG_BUILD})"
  VERBATIM)

add_custom_target(modules-saf DEPENDS "${MODULES_SAF}")
add_dependencies(modules-saf kernel_image)
# SSFL 独立仓构建的 ssfl_linux.ko 必须在打包 modules.saf 之前落盘，
# 否则干净 CI 镜像里缺少该模块，eco=1 探针无法激活。
if(SKY_HAVE_SSFL)
  add_dependencies(modules-saf ssfl)
endif()

# Aggregate legacy targets.
add_custom_target(components)
foreach(_t IN LISTS COMP_TARGETS)
  if(_t MATCHES "^komod_")
    add_dependencies(components ${_t})
  endif()
endforeach()

add_custom_target(modules)
foreach(_t IN LISTS COMP_TARGETS)
  add_dependencies(modules ${_t})
endforeach()

add_custom_target(kernel DEPENDS kernel_image modules-saf)
add_dependencies(kernel components)

# modules-check: reloc whitelist gate over every .ko.
string(REPLACE ";" " " MODULES_CHECK_KOS "${COMP_KOS} ${LOADABLE_KOS}")
add_custom_target(modules-check
  COMMAND bash -c "fail=0; for ko in ${MODULES_CHECK_KOS}; do \
            bad=\$(readelf -rW \"\$ko\" | grep -oE 'R_X86_64_[A-Z0-9_]+' | \
            grep -vE '^R_X86_64_(64|PC32|PLT32|32|32S)\$' | sort -u); \
            if [ -n \"\$bad\" ]; then echo \"[FAIL] \$ko: \$bad\"; fail=1; \
            else echo \"[OK]   \$ko\"; fi; done; \
            [ \"\${fail}\" -eq 0 ]"
  COMMENT "kmod reloc whitelist check"
  VERBATIM)
