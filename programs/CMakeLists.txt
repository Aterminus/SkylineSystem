# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
#
# Userspace programs (PIE ELFs against libsky.so). Replaces programs/Makefile
# and per-program Makefiles + dynprog.mk.

set(PROG_INCLUDES
  "${SKY_FREESTND_INC}"
  "${SKY_LIB_INC}/stdc"
  "${SKY_LIB_INC}"
  "${SKY_LIB_INC}/base/arch/${SKY_ARCH_CONFIG}")

set(PROG_BASE_FLAGS
  -nostdlib -nostdinc -ffreestanding -fshort-wchar -mno-red-zone
  -fno-omit-frame-pointer -fno-exceptions
  -ffunction-sections -fdata-sections -O2 -m64 -g3 -fPIE)

set(PROG_INIT_S "${SKY_ROOT_DIR}/lib/base/arch/${SKY_ARCH_CONFIG}/init.S")

file(MAKE_DIRECTORY "${SKY_PROGRAMS_BIN}")

find_program(SKY_STAGE_BASH bash)

function(sky_program PROJ ELF_NAME)
  cmake_parse_arguments(ARG "" "" "SOURCES;EXTRA_LIBS;EXTRA_FLAGS;EXTRA_INCLUDES;LANG" ${ARGN})
  separate_arguments(ARG_EXTRA_FLAGS UNIX_COMMAND "${ARG_EXTRA_FLAGS}")
  separate_arguments(ARG_EXTRA_INCLUDES UNIX_COMMAND "${ARG_EXTRA_INCLUDES}")
  set(_inc_args -I "${SKY_ROOT_DIR}/programs/${PROJ}" -I "${SKY_ROOT_DIR}/programs/${PROJ}/include")
  foreach(_inc IN LISTS PROG_INCLUDES)
    list(APPEND _inc_args -I "${_inc}")
  endforeach()
  list(APPEND _inc_args ${ARG_EXTRA_INCLUDES})
  set(_objs "")
  set(_objdir "${CMAKE_BINARY_DIR}/programs/${PROJ}")
  file(MAKE_DIRECTORY "${_objdir}")

  foreach(_src IN LISTS ARG_SOURCES)
    if(NOT EXISTS "${_src}")
      continue()
    endif()
    get_filename_component(_stem "${_src}" NAME)
    set(_obj "${_objdir}/${_stem}.o")
    get_filename_component(_ext "${_src}" EXT)
    if(_ext STREQUAL ".cpp")
      set(_flags ${PROG_BASE_FLAGS} ${ARG_EXTRA_FLAGS} -std=gnu++20 -fno-threadsafe-statics)
      set(_cc "${SKY_CXX}")
    else()
      set(_flags ${PROG_BASE_FLAGS} ${ARG_EXTRA_FLAGS} -std=gnu17)
      set(_cc "${SKY_CC}")
    endif()
    add_custom_command(
      OUTPUT "${_obj}"
      COMMAND "${_cc}" ${_flags} ${_inc_args} -c "${_src}" -o "${_obj}"
      DEPENDS "${_src}"
      COMMENT "PROG ${PROJ} ${_stem}"
      VERBATIM)
    list(APPEND _objs "${_obj}")
  endforeach()

  # Entry point (init.S) belongs to the executable, not libsky.so.
  set(_init_obj "${_objdir}/_init.S.o")
  add_custom_command(
    OUTPUT "${_init_obj}"
    COMMAND "${SKY_CC}" ${PROG_BASE_FLAGS} -std=gnu17 ${_inc_args}
            -c "${PROG_INIT_S}" -o "${_init_obj}"
    DEPENDS "${PROG_INIT_S}"
    VERBATIM)
  list(APPEND _objs "${_init_obj}")

  set(_elf "${SKY_PROGRAMS_BIN}/${ELF_NAME}.elf")
  add_custom_command(
    OUTPUT "${_elf}"
    COMMAND "${SKY_LD}" -entry=_start -pie -m elf_x86_64 -z noexecstack
            --no-dynamic-linker
            ${_objs} --no-as-needed -L "${SKY_LIB_BIN}" -l:libsky.so ${ARG_EXTRA_LIBS}
            -o "${_elf}"
    DEPENDS ${_objs} lib_so "${SKY_LIB_BIN}/libsky.so"
    COMMENT "LD(dyn) ${ELF_NAME}.elf"
    VERBATIM)
  add_custom_target("prog_${PROJ}" DEPENDS "${_elf}")
  if(ARG_EXTRA_LIBS MATCHES "luajit")
    add_dependencies("prog_${PROJ}" luajit_so)
  endif()
endfunction()

# ---------------------------------------------------------------------------
# Program table.
# ---------------------------------------------------------------------------

# desktop: full source tree, links luajit.so for theme scripting.
file(GLOB_RECURSE DESKTOP_C   CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/programs/desktop/*.c")
file(GLOB_RECURSE DESKTOP_CPP CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/programs/desktop/*.cpp")
file(GLOB_RECURSE DESKTOP_S   CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/programs/desktop/*.S")
list(FILTER DESKTOP_C   EXCLUDE REGEX "/object/|/link/|/hosttest/|/tools/")
list(FILTER DESKTOP_CPP EXCLUDE REGEX "/object/|/link/|/hosttest/|/tools/")
list(FILTER DESKTOP_S   EXCLUDE REGEX "/object/|/link/|/hosttest/|/tools/")
sky_program(desktop desktop
  SOURCES ${DESKTOP_C} ${DESKTOP_CPP} ${DESKTOP_S}
  EXTRA_LIBS "-l:luajit.so"
  EXTRA_INCLUDES "-I ${SKY_ROOT_DIR}/lib/luajit/src")

# Simple single-TU clients.
sky_program(helloworld hw
  SOURCES "${SKY_ROOT_DIR}/programs/helloworld/main.cpp")
sky_program(helloworld2 hw2
  SOURCES "${SKY_ROOT_DIR}/programs/helloworld2/main.cpp")
sky_program(notepad notepad
  SOURCES "${SKY_ROOT_DIR}/programs/notepad/main.cpp")
sky_program(installer installer
  SOURCES "${SKY_ROOT_DIR}/programs/installer/main.cpp")
sky_program(settings settings
  SOURCES "${SKY_ROOT_DIR}/programs/settings/main.cpp")
sky_program(explorer explorer
  SOURCES "${SKY_ROOT_DIR}/programs/explorer/main.cpp")

# DOS console client.
file(GLOB DOS_CPP CONFIGURE_DEPENDS "${SKY_ROOT_DIR}/programs/dos/*.cpp")
sky_program(dos dos SOURCES ${DOS_CPP})

# 16-bit DOS payloads (.com) via nasm flat binary.
set(DOS_COMS "")
foreach(_asm hello filedemo)
  set(_com "${SKY_PROGRAMS_BIN}/${_asm}.com")
  add_custom_command(
    OUTPUT "${_com}"
    COMMAND "${SKY_NASM}" -f bin -Wall -Werror
            "${SKY_ROOT_DIR}/programs/dos/${_asm}.asm" -o "${_com}"
    DEPENDS "${SKY_ROOT_DIR}/programs/dos/${_asm}.asm"
    VERBATIM)
  list(APPEND DOS_COMS "${_com}")
endforeach()

# PureDOOM: single C TU, gnu17, compact build.
sky_program(PureDOOM doom
  SOURCES "${SKY_ROOT_DIR}/programs/PureDOOM/skyline/doom_main.c"
  EXTRA_FLAGS "-std=gnu17 -fno-strict-aliasing -DDOOM_TINY=1
    -Wno-unused-variable -Wno-unused-but-set-variable -Wno-parentheses
    -Wno-enum-compare -Wno-unknown-pragmas -Wno-sign-compare
    -Wno-implicit-fallthrough -Wno-maybe-uninitialized")

# programs.saf: pack all ELFs into one archive (res/saf/saf-make).
set(PROGRAMS_SAF "${SKY_ROOT_DIR}/programs/programs.saf")
add_custom_command(
  OUTPUT "${PROGRAMS_SAF}"
  COMMAND "${SKY_ROOT_DIR}/res/saf/saf-make" "${SKY_PROGRAMS_BIN}"
          "${PROGRAMS_SAF}" -q
  DEPENDS saf-make
          "${SKY_PROGRAMS_BIN}/desktop.elf" "${SKY_PROGRAMS_BIN}/hw.elf"
          "${SKY_PROGRAMS_BIN}/hw2.elf" "${SKY_PROGRAMS_BIN}/notepad.elf"
          "${SKY_PROGRAMS_BIN}/installer.elf" "${SKY_PROGRAMS_BIN}/settings.elf"
          "${SKY_PROGRAMS_BIN}/explorer.elf" "${SKY_PROGRAMS_BIN}/dos.elf"
          "${SKY_PROGRAMS_BIN}/doom.elf" ${DOS_COMS}
  COMMENT "Packing programs.saf"
  VERBATIM)

add_custom_target(programs
  DEPENDS prog_desktop prog_helloworld prog_helloworld2 prog_notepad
          prog_installer prog_settings prog_explorer prog_dos prog_PureDOOM
          "${PROGRAMS_SAF}" lib_so luajit_so
  COMMAND "${CMAKE_COMMAND}"
          "-DSKY_STAGE_IMG=${SKY_ROOT_DIR}/disk.img"
          "-DSKY_STAGE_BIN=${SKY_PROGRAMS_BIN}"
          "-DSKY_STAGE_LIB=${SKY_LIB_BIN}"
          "-DSKY_STAGE_ROOT=${SKY_ROOT_DIR}"
          "-DSKY_E2CP=${SKY_E2CP}"
          "-DSKY_E2RM=${SKY_E2RM}"
          "-DSKY_STAGE_BASH=${SKY_STAGE_BASH}"
          -P "${SKY_ROOT_DIR}/cmake/StageProgramsImage.cmake"
  COMMENT "Staging programs into disk.img"
  VERBATIM)
