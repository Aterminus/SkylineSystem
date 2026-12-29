# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
#
# StageProgramsImage.cmake — push built userspace ELFs, shared libraries and
# desktop resources into the ext4 disk.img (executed through `cmake -P`).
#
# Replaces the e2cp staging block retired from the legacy programs/Makefile.
# When the image or e2tools is absent the staging is skipped non-fatally: a
# clean host checkout without a disk.img must not break the program build.
#
# Variables (passed on the command line):
#   SKY_STAGE_IMG   target ext4 image (repo-root disk.img)
#   SKY_STAGE_BIN   built userspace ELF directory (programs/bin)
#   SKY_STAGE_LIB   shared library directory (lib/bin)
#   SKY_STAGE_ROOT  source tree root
#   SKY_E2CP        e2cp executable
#   SKY_E2RM        e2rm executable
#   SKY_STAGE_BASH  bash executable (optional; runs post-pack scripts)

if(NOT DEFINED SKY_STAGE_IMG OR NOT SKY_STAGE_IMG OR NOT EXISTS "${SKY_STAGE_IMG}")
  message(STATUS "StagePrograms: disk.img not found (${SKY_STAGE_IMG}); skipping stage")
  return()
endif()

if(NOT DEFINED SKY_E2CP OR SKY_E2CP MATCHES "NOTFOUND" OR NOT EXISTS "${SKY_E2CP}")
  message(WARNING "StagePrograms: e2cp unavailable; skipping disk.img stage")
  return()
endif()
if(NOT DEFINED SKY_E2RM OR SKY_E2RM MATCHES "NOTFOUND" OR NOT EXISTS "${SKY_E2RM}")
  message(WARNING "StagePrograms: e2rm unavailable; skipping disk.img stage")
  return()
endif()

set(_stage_img "${SKY_STAGE_IMG}")

# Stage one file into the image root. e2rm first avoids the known e2tools
# zero-byte inode truncation when overwriting a freshly created file, and the
# readback size check mirrors res/scripts/pack_linuxgui_demo.sh.
function(_sky_stage_file SRC IMG_NAME REQUIRED)
  if(NOT EXISTS "${SRC}")
    if(REQUIRED)
      message(FATAL_ERROR "StagePrograms: required file missing: ${SRC}")
    endif()
    message(STATUS "StagePrograms: optional file absent, skip: ${IMG_NAME}")
    return()
  endif()

  set(_target "${_stage_img}:/${IMG_NAME}")
  execute_process(COMMAND "${SKY_E2RM}" "${_target}"
    OUTPUT_QUIET ERROR_QUIET RESULT_VARIABLE _rm_rc)
  execute_process(COMMAND "${SKY_E2CP}" "${SRC}" "${_target}"
    RESULT_VARIABLE _cp_rc)
  if(NOT _cp_rc EQUAL 0)
    message(FATAL_ERROR "StagePrograms: e2cp failed: ${SRC} -> ${_target}")
  endif()

  file(SIZE "${SRC}" _src_size)
  set(_back "/tmp/_sky_stage_check_${IMG_NAME}")
  execute_process(COMMAND "${SKY_E2CP}" "${_target}" "${_back}"
    OUTPUT_QUIET ERROR_QUIET RESULT_VARIABLE _rb_rc)
  if(_rb_rc EQUAL 0 AND EXISTS "${_back}")
    file(SIZE "${_back}" _img_size)
    file(REMOVE "${_back}")
    if(NOT _img_size EQUAL _src_size)
      message(FATAL_ERROR "StagePrograms: size mismatch ${IMG_NAME}: "
        "src=${_src_size}B img=${_img_size}B")
    endif()
  endif()

  message(STATUS "StagePrograms: ${IMG_NAME} staged (${_src_size}B)")
endfunction()

# ---- Required userspace ELFs (programs/bin) -------------------------------
set(_required_elfs
  desktop.elf hw.elf hw2.elf notepad.elf installer.elf
  settings.elf explorer.elf dos.elf doom.elf)
foreach(_elf IN LISTS _required_elfs)
  _sky_stage_file("${SKY_STAGE_BIN}/${_elf}" "${_elf}" TRUE)
endforeach()

# ---- Required desktop resources / shared libraries / docs ------------------
_sky_stage_file("${SKY_STAGE_ROOT}/programs/desktop/desktop.lua" "desktop.lua" TRUE)
_sky_stage_file("${SKY_STAGE_LIB}/libsky.so" "libsky.so" TRUE)
_sky_stage_file("${SKY_STAGE_LIB}/luajit.so" "luajit.so" TRUE)
_sky_stage_file("${SKY_STAGE_ROOT}/README.md" "README.md" TRUE)

# ---- Optional resources (present only if the source file exists) -----------
_sky_stage_file("${SKY_STAGE_ROOT}/programs/PureDOOM/doom.wad"  "doom.wad"  FALSE)
_sky_stage_file("${SKY_STAGE_ROOT}/programs/PureDOOM/doom1.wad" "doom1.wad" FALSE)
_sky_stage_file("${SKY_STAGE_ROOT}/res/font/SourceHanSerifTC_Medium.ttf"
  "SourceHanSerifTC_Medium.ttf" FALSE)

# ---- Post-pack: Linux GUI demo / protocol ELFs into the image ---------------
# Non-zero exit is non-fatal, matching the legacy Makefile's `|| echo WARN`.
if(DEFINED SKY_STAGE_BASH AND NOT SKY_STAGE_BASH MATCHES "NOTFOUND"
    AND EXISTS "${SKY_STAGE_BASH}")
  set(_pack_scripts
    "${SKY_STAGE_ROOT}/res/scripts/pack_linuxgui_demo.sh"
    "${SKY_STAGE_ROOT}/res/scripts/pack_linux_protocols.sh")
  foreach(_pack IN LISTS _pack_scripts)
    if(NOT EXISTS "${_pack}")
      continue()
    endif()
    execute_process(COMMAND "${SKY_STAGE_BASH}" "${_pack}" --img "${_stage_img}"
      RESULT_VARIABLE _pack_rc)
    if(NOT _pack_rc EQUAL 0)
      message(WARNING "StagePrograms: ${_pack} exited ${_pack_rc} (non-fatal)")
    endif()
  endforeach()
endif()

message(STATUS "StagePrograms: disk.img stage complete")
