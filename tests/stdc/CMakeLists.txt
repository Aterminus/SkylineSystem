# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
#
# Userspace libc host suite. Mirrors tests/stdc/Makefile.

set(STDC_BIN "${SKY_ROOT_DIR}/tests/bin/stdc_test")
set(STDC_OBJDIR "${CMAKE_BINARY_DIR}/tests/stdc_obj")
file(MAKE_DIRECTORY "${STDC_OBJDIR}")

# -I and directory are separate list elements; the grouped "-I <dir>" form
# gets mangled by add_custom_command VERBATIM tokenization.
set(STDC_CFLAGS
  -O2 -g -ffreestanding -fno-builtin -Wall -Wextra -Werror
  -I "${SKY_LIB_INC}/stdc"
  -I "${SKY_FREESTND_INC}"
  -I "${SKY_LIB_INC}"
  -I "${SKY_ABLIB_INC}")
set(SYS_CFLAGS  -O2 -g -Wall -Wextra -Werror -ffreestanding)
set(STDC_LIB "${SKY_ROOT_DIR}/lib/stdc")

set(STDC_OBJS "")

function(_stdc_obj OUT_NAME SRC FLAGS)
  set(_obj "${STDC_OBJDIR}/${OUT_NAME}.o")
  add_custom_command(
    OUTPUT "${_obj}"
    COMMAND "${SKY_CC}" ${STDC_CFLAGS} ${FLAGS} -c "${SRC}" -o "${_obj}"
    DEPENDS "${SRC}"
    VERBATIM)
  set(STDC_OBJS "${STDC_OBJS}" "${_obj}" PARENT_SCOPE)
endfunction()

_stdc_obj(memory   "${STDC_LIB}/memory.c" "-DNOT_COMPILE_X86MEM=1")
_stdc_obj(str      "${STDC_LIB}/str.c" "")
_stdc_obj(ctype   "${STDC_LIB}/ctype.c" "")
_stdc_obj(errno   "${STDC_LIB}/errno.c" "")
_stdc_obj(math    "${STDC_LIB}/math.c" "")
_stdc_obj(math_extra "${STDC_LIB}/math_extra.c" "")
_stdc_obj(string_extra "${STDC_LIB}/string_extra.c" "")
_stdc_obj(locale  "${STDC_LIB}/locale.c" "")
_stdc_obj(time    "${STDC_LIB}/time.c" "-DSKY_TIME_SOURCE=host_rtc_seconds;-DSKY_CLOCK_SOURCE=host_monotonic_ms")
_stdc_obj(stdio   "${STDC_LIB}/stdio.c" "")

# setjmp.S (arch assembly).
set(_setjmp "${STDC_OBJDIR}/setjmp.o")
add_custom_command(
  OUTPUT "${_setjmp}"
  COMMAND "${SKY_CC}" ${STDC_CFLAGS} -c
          "${SKY_ROOT_DIR}/lib/base/arch/${SKY_ARCH_CONFIG}/setjmp.S" -o "${_setjmp}"
  VERBATIM)
list(APPEND STDC_OBJS "${_setjmp}")

# Test TU + host shims.
set(_test_obj "${STDC_OBJDIR}/test_stdc.o")
add_custom_command(OUTPUT "${_test_obj}"
  COMMAND "${SKY_CC}" ${STDC_CFLAGS} -c "${SKY_ROOT_DIR}/tests/stdc/test_stdc.c" -o "${_test_obj}"
  VERBATIM)
set(_fs_obj "${STDC_OBJDIR}/host_fs_shim.o")
add_custom_command(OUTPUT "${_fs_obj}"
  COMMAND "${SKY_CC}" ${STDC_CFLAGS} -c "${SKY_ROOT_DIR}/tests/stdc/host_fs_shim.c" -o "${_fs_obj}"
  VERBATIM)
set(_printf_obj "${STDC_OBJDIR}/host_printf_shim.o")
add_custom_command(OUTPUT "${_printf_obj}"
  COMMAND "${SKY_CC}" ${SYS_CFLAGS} -c "${SKY_ROOT_DIR}/tests/stdc/host_printf_shim.c" -o "${_printf_obj}"
  VERBATIM)
list(APPEND STDC_OBJS "${_test_obj}" "${_fs_obj}" "${_printf_obj}")

add_custom_command(
  OUTPUT "${STDC_BIN}"
  COMMAND "${SKY_CC}" ${STDC_CFLAGS} -no-pie ${STDC_OBJS} -o "${STDC_BIN}" -lm
  DEPENDS ${STDC_OBJS}
  COMMENT "LD stdc_test"
  VERBATIM)
add_custom_target(stdc_test DEPENDS "${STDC_BIN}")
add_test(NAME stdc_test COMMAND "${STDC_BIN}")
