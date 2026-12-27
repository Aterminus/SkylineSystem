# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
#
# Userspace C library: static lib.a + shared libsky.so (+ external luajit.so).
# Replaces lib/Makefile.

file(GLOB_RECURSE LIB_C   CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/lib/stdc/*.c"
  "${SKY_ROOT_DIR}/lib/base/*.c" "${SKY_ROOT_DIR}/lib/graphic/*.c")
file(GLOB_RECURSE LIB_CPP CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/lib/stdc/*.cpp"
  "${SKY_ROOT_DIR}/lib/base/*.cpp" "${SKY_ROOT_DIR}/lib/graphic/*.cpp")
file(GLOB_RECURSE LIB_S   CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/lib/stdc/*.S"
  "${SKY_ROOT_DIR}/lib/base/*.S" "${SKY_ROOT_DIR}/lib/graphic/*.S")

set(LIB_INCLUDES
  "${SKY_ROOT_DIR}/lib/include/stdc"
  "${SKY_FREESTND_INC}"
  "${SKY_LIB_INC}"
  "${SKY_ABLIB_INC}"
  "${SKY_ABLIB_INC}/arch/${SKY_ARCH_CONFIG}/x86mem")

set(LIB_CFLAGS
  -m64 -ffreestanding -fno-stack-protector -fno-pic -fno-pie -nostdlib -nostdinc
  -Wall -Wextra -Werror -O2 -g -DNOT_COMPILE_X86MEM=0)
# C++-only ABI switches; must not reach the C compiler (-Werror rejects them).
set(LIB_CXX_ONLY -fno-exceptions -fno-rtti)

# Static archive objects.
add_library(lib_static_objs OBJECT ${LIB_C} ${LIB_CPP} ${LIB_S})
target_compile_options(lib_static_objs PRIVATE
  $<$<COMPILE_LANGUAGE:C>:${LIB_CFLAGS} -std=gnu17>
  $<$<COMPILE_LANGUAGE:CXX>:${LIB_CFLAGS} ${LIB_CXX_ONLY} -std=gnu++17>)
target_include_directories(lib_static_objs PRIVATE ${LIB_INCLUDES})

set(LIB_CFLAGS_SO ${LIB_CFLAGS})
list(REMOVE_ITEM LIB_CFLAGS_SO -fno-pic -fno-pie)

# Shared library objects (PIC; init.S excluded: it defines _start and belongs
# to the executable).
set(LIB_SO_SRCS ${LIB_C} ${LIB_CPP})
list(FILTER LIB_SO_SRCS EXCLUDE REGEX "/init\\.S$")
add_library(lib_so_objs OBJECT ${LIB_SO_SRCS})
target_compile_options(lib_so_objs PRIVATE
  -fPIC -ftls-model=initial-exec
  $<$<COMPILE_LANGUAGE:C>:${LIB_CFLAGS_SO} -std=gnu17>
  $<$<COMPILE_LANGUAGE:CXX>:${LIB_CFLAGS_SO} ${LIB_CXX_ONLY} -std=gnu++17>)
target_include_directories(lib_so_objs PRIVATE ${LIB_INCLUDES})

file(MAKE_DIRECTORY "${SKY_LIB_BIN}")

# Explicit object lists: $<TARGET_OBJECTS:...> stays a semicolon blob inside
# add_custom_command, so reconstruct the per-source .o paths the OBJECT target emits.
set(LIB_STATIC_OBJDIR "${CMAKE_BINARY_DIR}/lib/CMakeFiles/lib_static_objs.dir")
set(LIB_STATIC_OBJS "")
foreach(_src IN LISTS LIB_C LIB_CPP LIB_S)
  file(RELATIVE_PATH _rel "${SKY_ROOT_DIR}/lib" "${_src}")
  list(APPEND LIB_STATIC_OBJS "${LIB_STATIC_OBJDIR}/${_rel}.o")
endforeach()

set(LIB_SO_OBJDIR "${CMAKE_BINARY_DIR}/lib/CMakeFiles/lib_so_objs.dir")
set(LIB_SO_OBJS "")
foreach(_src IN LISTS LIB_SO_SRCS)
  file(RELATIVE_PATH _rel "${SKY_ROOT_DIR}/lib" "${_src}")
  list(APPEND LIB_SO_OBJS "${LIB_SO_OBJDIR}/${_rel}.o")
endforeach()

# lib.a (static) + memops.o.
set(LIB_A "${SKY_LIB_BIN}/lib.a")
add_custom_command(
  OUTPUT "${LIB_A}"
  COMMAND ar rcs "${LIB_A}" ${LIB_STATIC_OBJS} "${SKY_X86MEM_STATIC}"
  COMMAND ranlib "${LIB_A}"
  DEPENDS lib_static_objs x86mem-static ${LIB_STATIC_OBJS} "${SKY_X86MEM_STATIC}"
  COMMENT "AR lib.a"
  VERBATIM)
add_custom_target(lib_a DEPENDS "${LIB_A}")

# libsky.so (shared) + memops.pic.o.
set(LIB_SO "${SKY_LIB_BIN}/libsky.so")
add_custom_command(
  OUTPUT "${LIB_SO}"
  COMMAND "${SKY_LD}" -shared -m elf_x86_64 -z noexecstack --hash-style=gnu
          -soname libsky.so
          ${LIB_SO_OBJS} "${SKY_X86MEM_PIC}" -o "${LIB_SO}"
  DEPENDS lib_so_objs x86mem-pic ${LIB_SO_OBJS} "${SKY_X86MEM_PIC}"
  COMMENT "LD libsky.so"
  VERBATIM)
add_custom_target(lib_so DEPENDS "${LIB_SO}")

# luajit.so: vendored upstream build, kept as an external make target (the
# LuaJIT source tree carries its own Makefile; it is third-party code).
set(LUAJIT_SO "${SKY_LIB_BIN}/luajit.so")
if(EXISTS "${SKY_ROOT_DIR}/lib/luajit/Makefile")
  add_custom_target(luajit_so
    COMMAND make --no-print-directory -C "${SKY_ROOT_DIR}/lib/luajit"
    COMMENT "External build: luajit.so"
    VERBATIM)
  add_dependencies(luajit_so lib_so)
else()
  add_custom_target(luajit_so)
endif()

add_custom_target(lib DEPENDS lib_a lib_so luajit_so)
