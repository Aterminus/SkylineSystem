# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
#
# SkyConfig.cmake — parse the menuconfig .config and emit generated/skylin_config.h.
#
# Priority:
#   1. -DSKY_CONFIG_FILE=<path> (explicit override)
#   2. <source>/.config
#   3. <source>/config/default.config (Agent 2 deliverable; absent in a clean
#      checkout before menuconfig lands)
#   4. Built-in defaults matching the contract (x86_64, KASLR=y, ...).
#
# The generated header is included by kernel / component / SSFL / menuconfig
# targets via `-include <generated>/skylin_config.h`. Changing the .config file
# re-triggers CMake re-configuration (CMAKE_CONFIGURE_DEPENDS).

# ---------------------------------------------------------------------------
# Default values (contract §2). Booleans: y/n; numeric/string: raw.
# ---------------------------------------------------------------------------
set(_SKY_CFG_DEFAULTS
  CONFIG_ARCH_X86_64      y
  CONFIG_ARCH_AARCH64     n
  CONFIG_ARCH_RISCV64     n
  CONFIG_ARCH_LOONGARCH64 n
  CONFIG_BUILD_DEBUG      n
  CONFIG_KASLR            y
  CONFIG_HOST_CPU_EXTENSIONS y
  CONFIG_KERNEL_X86MEM    n
  CONFIG_UID_GID          y
  CONFIG_VPERM            y
  CONFIG_LINUX_COMPAT     y
  CONFIG_GUI_PROTOCOLS    y
  CONFIG_PACKAGE_ISO      y
  CONFIG_PACKAGE_HDD      y
  CONFIG_MAX_CPUS         16
)

set(_idx 0)
set(_len 0)
list(LENGTH _SKY_CFG_DEFAULTS _len)
while(_idx LESS _len)
  list(GET _SKY_CFG_DEFAULTS ${_idx} _key)
  math(EXPR _idx2 "${_idx} + 1")
  list(GET _SKY_CFG_DEFAULTS ${_idx2} _val)
  set(_SKY_CFG_${_key} "${_val}")
  set(_idx ${_idx2})
  math(EXPR _idx "${_idx} + 1")
endwhile()

# ---------------------------------------------------------------------------
# Explicit -DSKY_ARCH=<arch> channel: pin the selected architecture and pick
# the matching config/<arch>.config when it exists. The config file still
# wins for every other KEY=VALUE; only the arch mutex is forced here.
# ---------------------------------------------------------------------------
set(_SKY_KNOWN_ARCHS x86_64 aarch64 riscv64 loongarch64)
set(_sky_force_arch "")
if(SKY_ARCH)
  if(SKY_ARCH IN_LIST _SKY_KNOWN_ARCHS)
    set(_sky_force_arch "${SKY_ARCH}")
  else()
    message(WARNING "SKY_ARCH=${SKY_ARCH}: unknown architecture, ignored")
  endif()
endif()

# ---------------------------------------------------------------------------
# Locate the active config file.
# ---------------------------------------------------------------------------
set(SKY_CONFIG_FILE "" CACHE FILEPATH "Path to SkylineSystem .config (optional)")
if(NOT SKY_CONFIG_FILE)
  if(_sky_force_arch AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/config/${_sky_force_arch}.config")
    set(SKY_CONFIG_FILE "${CMAKE_CURRENT_SOURCE_DIR}/config/${_sky_force_arch}.config")
  else()
    foreach(_cand
        "${CMAKE_CURRENT_SOURCE_DIR}/.config"
        "${CMAKE_CURRENT_SOURCE_DIR}/config/default.config")
      if(EXISTS "${_cand}")
        set(SKY_CONFIG_FILE "${_cand}")
        break()
      endif()
    endforeach()
  endif()
endif()

if(SKY_CONFIG_FILE AND EXISTS "${SKY_CONFIG_FILE}")
  file(READ "${SKY_CONFIG_FILE}" _cfg_text)
  string(REGEX REPLACE "\r" "" _cfg_text "${_cfg_text}")
  string(REGEX MATCHALL "[^\n]+" _cfg_lines "${_cfg_text}")
  foreach(_line IN LISTS _cfg_lines)
    string(STRIP "${_line}" _line)
    if(_line STREQUAL "")
      continue()
    endif()
    if(_line MATCHES "^#[ \t]*(CONFIG_[A-Za-z0-9_]+)[ \t]+is not set")
      # Disabled boolean (Kconfig style): "# CONFIG_X is not set".
      set(_SKY_CFG_${CMAKE_MATCH_1} "n")
    elseif(_line MATCHES "^#" OR _line STREQUAL "")
      continue()
    elseif(_line MATCHES "^([A-Za-z0-9_]+)=(.*)$")
      set(_key "${CMAKE_MATCH_1}")
      set(_val "${CMAKE_MATCH_2}")
      string(STRIP "${_val}" _val)
      set(_SKY_CFG_${_key} "${_val}")
    endif()
  endforeach()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SKY_CONFIG_FILE}")
endif()

# ---------------------------------------------------------------------------
# Promote to CMake variables. Header macro keeps the CONFIG_ prefix; the
# CMake variable is SKY_CONFIG_<NAME> (prefix stripped for readability).
# ---------------------------------------------------------------------------
set(_SKY_CFG_KEYLIST
  CONFIG_ARCH_X86_64 CONFIG_ARCH_AARCH64 CONFIG_ARCH_RISCV64 CONFIG_ARCH_LOONGARCH64
  CONFIG_BUILD_DEBUG CONFIG_KASLR CONFIG_HOST_CPU_EXTENSIONS CONFIG_KERNEL_X86MEM
  CONFIG_UID_GID CONFIG_VPERM CONFIG_LINUX_COMPAT CONFIG_GUI_PROTOCOLS
  CONFIG_PACKAGE_ISO CONFIG_PACKAGE_HDD CONFIG_MAX_CPUS)

foreach(_k IN LISTS _SKY_CFG_KEYLIST)
  if(NOT DEFINED _SKY_CFG_${_k})
    set(_SKY_CFG_${_k} "n")
  endif()
  string(REGEX REPLACE "^CONFIG_" "" _name "${_k}")
  set(SKY_CONFIG_${_name} "${_SKY_CFG_${_k}}" CACHE INTERNAL "menuconfig value ${_k}")
  if(_k STREQUAL "CONFIG_MAX_CPUS")
    set(_SKY_CFG_TYPE_${_k} "RAW")
  else()
    set(_SKY_CFG_TYPE_${_k} "BOOL")
  endif()
endforeach()

# Resolve the selected architecture. A -DSKY_ARCH=... override pins the arch
# and rewrites the matching CONFIG_ARCH_* header macros so the compiler sees
# the right target even if the config file still defaults to x86_64.
if(_sky_force_arch)
  set(SKY_ARCH_CONFIG "${_sky_force_arch}")
  foreach(_k IN LISTS _SKY_CFG_KEYLIST)
    if(_k MATCHES "^CONFIG_ARCH_")
      if(_k STREQUAL "CONFIG_ARCH_${SKY_ARCH_CONFIG}")
        set(_SKY_CFG_${_k} "y")
      else()
        set(_SKY_CFG_${_k} "n")
      endif()
      string(REGEX REPLACE "^CONFIG_" "" _name "${_k}")
      set(SKY_CONFIG_${_name} "${_SKY_CFG_${_k}}" CACHE INTERNAL "menuconfig value ${_k}")
    endif()
  endforeach()
elseif(SKY_CONFIG_ARCH_X86_64)
  set(SKY_ARCH_CONFIG "x86_64")
elseif(SKY_CONFIG_ARCH_AARCH64)
  set(SKY_ARCH_CONFIG "aarch64")
elseif(SKY_CONFIG_ARCH_RISCV64)
  set(SKY_ARCH_CONFIG "riscv64")
elseif(SKY_CONFIG_ARCH_LOONGARCH64)
  set(SKY_ARCH_CONFIG "loongarch64")
else()
  set(SKY_ARCH_CONFIG "x86_64")
endif()

# ---------------------------------------------------------------------------
# Emit generated/skylin_config.h.
# ---------------------------------------------------------------------------
set(SKY_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
set(SKY_CONFIG_HEADER "${SKY_GENERATED_DIR}/skylin_config.h")
file(MAKE_DIRECTORY "${SKY_GENERATED_DIR}")

set(_hdr "/* Auto-generated by CMake from the active .config. Do not edit. */\n")
set(_hdr "${_hdr}#ifndef SKYLIN_CONFIG_H\n#define SKYLIN_CONFIG_H\n\n")
foreach(_k IN LISTS _SKY_CFG_KEYLIST)
  string(REGEX REPLACE "^CONFIG_" "" _name "${_k}")
  set(_v "${SKY_CONFIG_${_name}}")
  if(_SKY_CFG_TYPE_${_k} STREQUAL "BOOL")
    if(_v MATCHES "^[yY]|^[1-9]|^[Yy][Ee][Ss]|^[Oo][Nn]$")
      set(_hdr "${_hdr}#define ${_k} 1\n")
    else()
      set(_hdr "${_hdr}/* #undef ${_k} */\n")
    endif()
  else()
    set(_hdr "${_hdr}#define ${_k} ${_v}\n")
  endif()
endforeach()
set(_hdr "${_hdr}\n#endif /* SKYLIN_CONFIG_H */\n")
file(WRITE "${SKY_CONFIG_HEADER}" "${_hdr}")

message(STATUS "[SkyConfig] config file: ${SKY_CONFIG_FILE}")
message(STATUS "[SkyConfig] arch=${SKY_ARCH_CONFIG} UID_GID=${SKY_CONFIG_UID_GID} "
  "VPERM=${SKY_CONFIG_VPERM} KASLR=${SKY_CONFIG_KASLR}")
