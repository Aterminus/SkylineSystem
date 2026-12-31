# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#
# StageModulesSaf.cmake — explicit per-module SAF staging for modules.saf.
# Invoked through `cmake -P` from the modules-saf custom target in
# kernel/CMakeLists.txt. The SAF tool itself keeps its CLI
# (`make_modules_saf <stage_dir> <out>`); this script only decides which
# KOs land in the staging directory and (in Release) strips their debug
# sections before packing.
#
# Variables passed on the command line:
#   SKY_STAGE_DIR       scratch staging directory (wiped and recreated)
#   SKY_STAGE_MANIFEST  one "<absolute source>|<stage-relative dest>" per line;
#                       lines starting with '#' and empty lines are ignored
#   SKY_MODULES_SAF     output SAF archive path
#   SKY_MAKE_SAF        path to the make_modules_saf tool
#   SKY_STRIP           ON  = objcopy --strip-debug each staged .ko
#                       OFF = copy raw .ko (Debug: keep full DWARF/addr2line)
#   SKY_OBJCOPY         objcopy executable (required when SKY_STRIP=ON)

foreach(_v SKY_STAGE_DIR SKY_STAGE_MANIFEST SKY_MODULES_SAF SKY_MAKE_SAF)
  if(NOT DEFINED ${_v})
    message(FATAL_ERROR "StageModulesSaf: ${_v} is a required variable")
  elseif("${${_v}}" STREQUAL "")
    message(FATAL_ERROR "StageModulesSaf: ${_v} is a required variable")
  endif()
endforeach()

if(NOT EXISTS "${SKY_MAKE_SAF}")
  message(FATAL_ERROR "StageModulesSaf: make_modules_saf not found: ${SKY_MAKE_SAF}")
endif()
if(NOT EXISTS "${SKY_STAGE_MANIFEST}")
  message(FATAL_ERROR "StageModulesSaf: manifest not found: ${SKY_STAGE_MANIFEST}")
endif()

if(SKY_STRIP STREQUAL "ON")
  if(NOT SKY_OBJCOPY OR SKY_OBJCOPY MATCHES "NOTFOUND")
    message(FATAL_ERROR "StageModulesSaf: SKY_STRIP=ON requires SKY_OBJCOPY (binutils)")
  endif()
else()
  set(SKY_STRIP "OFF")
endif()

# Wipe the scratch stage so leftovers from a previous build (e.g. debug
# demos left behind in the tool KO directories) can never leak into the SAF.
file(REMOVE_RECURSE "${SKY_STAGE_DIR}")
file(MAKE_DIRECTORY "${SKY_STAGE_DIR}")

file(STRINGS "${SKY_STAGE_MANIFEST}" _lines)
set(_staged 0)
foreach(_line IN LISTS _lines)
  string(STRIP "${_line}" _line)
  if(_line STREQUAL "")
    continue()
  endif()
  string(SUBSTRING "${_line}" 0 1 _first)
  if(_first STREQUAL "#")
    continue()
  endif()

  string(FIND "${_line}" "|" _sep)
  if(_sep LESS 0)
    message(FATAL_ERROR "StageModulesSaf: malformed manifest line: ${_line}")
  endif()
  string(SUBSTRING "${_line}" 0 ${_sep} _src)
  math(EXPR _rel_off "${_sep} + 1")
  string(SUBSTRING "${_line}" ${_rel_off} -1 _rel)
  string(STRIP "${_src}" _src)
  string(STRIP "${_rel}" _rel)

  if(NOT EXISTS "${_src}")
    message(FATAL_ERROR "StageModulesSaf: required .ko missing: ${_src}")
  endif()

  set(_dest "${SKY_STAGE_DIR}/${_rel}")
  get_filename_component(_dest_dir "${_dest}" DIRECTORY)
  file(MAKE_DIRECTORY "${_dest_dir}")

  if(SKY_STRIP STREQUAL "ON")
    execute_process(
      COMMAND "${SKY_OBJCOPY}" --strip-debug "${_src}" "${_dest}"
      RESULT_VARIABLE _rc)
    if(NOT _rc EQUAL 0)
      message(FATAL_ERROR
        "StageModulesSaf: objcopy --strip-debug failed (rc=${_rc}): ${_src}")
    endif()
  else()
    execute_process(
      COMMAND "${CMAKE_COMMAND}" -E copy "${_src}" "${_dest}"
      RESULT_VARIABLE _rc)
    if(NOT _rc EQUAL 0)
      message(FATAL_ERROR
        "StageModulesSaf: copy failed (rc=${_rc}): ${_src} -> ${_dest}")
    endif()
  endif()
  math(EXPR _staged "${_staged} + 1")
endforeach()

if(_staged EQUAL 0)
  message(FATAL_ERROR "StageModulesSaf: manifest lists no .ko modules")
endif()

# Pack the staged KOs with the unchanged SAF CLI.
execute_process(
  COMMAND "${SKY_MAKE_SAF}" "${SKY_STAGE_DIR}" "${SKY_MODULES_SAF}"
  RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "StageModulesSaf: make_modules_saf failed (rc=${_rc})")
endif()

message(STATUS "StageModulesSaf: staged ${_staged} .ko (strip=${SKY_STRIP}) -> ${SKY_MODULES_SAF}")
