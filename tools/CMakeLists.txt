# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
#
# Host tools (pure C, libc + POSIX + libm). Mirrors tools/Makefile.

set(TOOLS_COMMON_FLAGS
  -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter
  -Wno-unused-function -D_GNU_SOURCE)

set(TOOLS_LIST
  build_os_pkg
  mkfat
  mkbootdisk
  check_spdx
  gen_component_exports
  gen_dosvm_trampoline
  make_modules_saf
  qemu_monitor
  pcap_dump
  boot_stability_5x
  client_churn_gate
  comp_perf_probe
  display_latency_probe
  dosvm_trip_gate
  input_latency_probe
  mouse_cursor_probe
  start_explorer_smoke
  gen_fc_nn
  gen_nn)

set(TOOLS_BIN_DIR "${SKY_ROOT_DIR}/tools/bin")
file(MAKE_DIRECTORY "${TOOLS_BIN_DIR}")

foreach(_t IN LISTS TOOLS_LIST)
  set(_src "${SKY_ROOT_DIR}/tools/${_t}.c")
  if(NOT EXISTS "${_src}")
    continue()
  endif()
  set(_extra_sources "")
  set(_extra_includes "")
  if(_t STREQUAL "make_modules_saf")
    # SAF v2 shared host core (res/saf/saf2_core.c)。
    set(_extra_sources "${SKY_ROOT_DIR}/res/saf/saf2_core.c")
    set(_extra_includes "${SKY_ROOT_DIR}/res/saf")
  endif()
  add_executable(${_t} "${_src}" ${_extra_sources})
  set_target_properties(${_t} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${TOOLS_BIN_DIR}")
  target_compile_options(${_t} PRIVATE ${TOOLS_COMMON_FLAGS})
  if(_extra_includes)
    target_include_directories(${_t} PRIVATE ${_extra_includes})
  endif()
  target_link_libraries(${_t} PRIVATE m)
  if(_t STREQUAL "gen_nn")
    # gen_nn includes kernel sched_nn.h; keep system headers first with
    # -idirafter so kernel's own errno/stdarg do not shadow libc headers.
    target_compile_options(${_t} PRIVATE
      -idirafter "${SKY_KERNEL_INC}")
  endif()
endforeach()

# selftest: separate host check binary (tools/bin/selftest), driven by the
# tools-check target / CTest.
add_executable(tools_selftest "${SKY_ROOT_DIR}/tools/selftest.c")
set_target_properties(tools_selftest PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${TOOLS_BIN_DIR}"
  OUTPUT_NAME "selftest")
target_compile_options(tools_selftest PRIVATE ${TOOLS_COMMON_FLAGS})
target_link_libraries(tools_selftest PRIVATE m)

# Legacy aggregate target: `tools` builds every host tool.
add_custom_target(tools)
foreach(_t IN LISTS TOOLS_LIST)
  if(TARGET ${_t})
    add_dependencies(tools ${_t})
  endif()
endforeach()
add_dependencies(tools tools_selftest)

# menuconfig (Agent 2 deliverable). Reserved interface: if the source exists,
# build it as `menuconfig_bin`; root aggregate target `menuconfig` wires to it.
# Before the source lands the root target stays a no-op placeholder.
if(EXISTS "${SKY_ROOT_DIR}/tools/menuconfig/menuconfig.cpp")
  add_executable(menuconfig_bin "${SKY_ROOT_DIR}/tools/menuconfig/menuconfig.cpp")
  set_target_properties(menuconfig_bin PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${SKY_ROOT_DIR}/tools/bin"
    OUTPUT_NAME "menuconfig")
  target_compile_options(menuconfig_bin PRIVATE -std=c++17 -O2 -Wall -Wextra)
  add_dependencies(menuconfig menuconfig_bin)
endif()
