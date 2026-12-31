# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
#
# Host test suites (CTest). Replaces tests/Makefile and per-suite Makefiles.

set(TEST_BIN "${SKY_ROOT_DIR}/tests/bin")
file(MAKE_DIRECTORY "${TEST_BIN}")

set(TEST_CXXFLAGS
  -std=gnu++17 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-function
  -pthread -D__KERNEL_TEST_HOST__)
set(TEST_CFLAGS
  -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-function
  -D__KERNEL_TEST_HOST__)

set(HEAP_SRC
  "${SKY_ROOT_DIR}/kernel/src/mem/heap.cpp"
  "${SKY_ROOT_DIR}/kernel/src/mem/slab.cpp"
  "${SKY_ROOT_DIR}/kernel/src/mem/slub.cpp")
set(ART_SRC "${SKY_ROOT_DIR}/kernel/src/klib/algorithm/art.c")
set(FC_SRC
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/fc.cpp"
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/fc_idle.cpp")

function(sky_test_executable NAME)
  cmake_parse_arguments(ARG "" "" "SOURCES;DEFS;LIBS;INCLUDES" ${ARGN})
  add_executable(${NAME} ${ARG_SOURCES})
  set_target_properties(${NAME} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${TEST_BIN}")
  target_include_directories(${NAME} PRIVATE
    "${SKY_ROOT_DIR}/tests/common" "${SKY_KERNEL_INC}" ${ARG_INCLUDES})
  # Pure-C targets get the C flag set; C++/mixed targets keep the C++ flags,
  # otherwise cc1 warns that -std=gnu++17 is invalid for the C compiler.
  set(_all_c TRUE)
  foreach(_s IN LISTS ARG_SOURCES)
    if(NOT _s MATCHES "\\.c$")
      set(_all_c FALSE)
    endif()
  endforeach()
  if(_all_c)
    target_compile_options(${NAME} PRIVATE ${TEST_CFLAGS} ${ARG_DEFS})
  else()
    target_compile_options(${NAME} PRIVATE ${TEST_CXXFLAGS} ${ARG_DEFS})
  endif()
  target_link_libraries(${NAME} PRIVATE pthread ${ARG_LIBS})
endfunction()

# ---------------------------------------------------------------------------
# SLUB / heap.
# ---------------------------------------------------------------------------
sky_test_executable(slub_test
  SOURCES "${SKY_ROOT_DIR}/tests/common/kernel_shim.cpp"
          "${SKY_ROOT_DIR}/tests/slub/main.cpp" ${HEAP_SRC})
sky_test_executable(slub_poison
  SOURCES "${SKY_ROOT_DIR}/tests/common/kernel_shim.cpp"
          "${SKY_ROOT_DIR}/tests/slub/poison_main.cpp" ${HEAP_SRC}
  DEFS -DSLAB_DEBUG_POISON)
sky_test_executable(slub_mt
  SOURCES "${SKY_ROOT_DIR}/tests/common/kernel_shim.cpp"
          "${SKY_ROOT_DIR}/tests/slub/mt_main.cpp" ${HEAP_SRC})

# File cache.
sky_test_executable(fc_test
  SOURCES "${SKY_ROOT_DIR}/tests/common/kernel_shim.cpp"
          "${SKY_ROOT_DIR}/tests/fc/main.cpp" ${HEAP_SRC} ${FC_SRC} ${ART_SRC}
  DEFS -no-pie)
sky_test_executable(fc_reg
  SOURCES "${SKY_ROOT_DIR}/tests/common/kernel_shim.cpp"
          "${SKY_ROOT_DIR}/tests/fc/regression.cpp" ${HEAP_SRC} ${FC_SRC} ${ART_SRC}
  DEFS -no-pie)
sky_test_executable(fc_mt
  SOURCES "${SKY_ROOT_DIR}/tests/common/kernel_shim.cpp"
          "${SKY_ROOT_DIR}/tests/fc/mt_main.cpp" ${HEAP_SRC} ${FC_SRC} ${ART_SRC}
  DEFS -no-pie)

# Scheduler ledger model.
sky_test_executable(sched_test
  SOURCES "${SKY_ROOT_DIR}/tests/sched/main.cpp")

# PMU CPUID.0AH decode.
sky_test_executable(pmu_test
  SOURCES "${SKY_ROOT_DIR}/tests/pmu/main.cpp")

# kprintf fuzz (ASAN+UBSAN).
sky_test_executable(kprintf_fuzz
  SOURCES "${SKY_ROOT_DIR}/tests/fuzz/kprintf_fuzz.cpp"
          "${SKY_ROOT_DIR}/tests/fuzz/fuzz_shim.cpp"
          "${SKY_ROOT_DIR}/kernel/src/klib/kprintf.cpp"
  DEFS -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
  LIBS -fsanitize=address,undefined)

# Allocator chaos.
sky_test_executable(alloc_test
  SOURCES "${SKY_ROOT_DIR}/tests/alloc/alloc_main.cpp"
          "${SKY_ROOT_DIR}/lib/stdc/allocator/allocator.c"
          "${SKY_ROOT_DIR}/lib/stdc/allocator/sct.c"
  INCLUDES "${SKY_LIB_INC}" "${SKY_ABLIB_INC}")

# Original filesystem host suites.
set(SKYEXT4_SRCS
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/skyext4/skyext4_io.cpp"
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/skyext4/skyext4_inode.cpp"
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/skyext4/skyext4_extent.cpp"
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/skyext4/skyext4_path.cpp"
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/skyext4/skyext4_dir.cpp"
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/skyext4/skyext4_file.cpp"
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/skyext4/skyext4_meta.cpp"
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/skyext4/skyext4_mount.cpp"
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/skyext4/skyext4_journal.cpp")
sky_test_executable(skyext4_test
  SOURCES "${SKY_ROOT_DIR}/tests/fs/ext4_test.cpp" ${SKYEXT4_SRCS}
  DEFS -DSKYFS_HOST_TEST)
set(SKYFAT_SRCS
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/skyfat/skyfat_io.cpp"
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/skyfat/skyfat_alloc.cpp"
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/skyfat/skyfat_name.cpp"
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/skyfat/skyfat_path.cpp"
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/skyfat/skyfat_dir.cpp"
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/skyfat/skyfat_file.cpp"
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/skyfat/skyfat_check.cpp"
  "${SKY_ROOT_DIR}/kernel/modules/common/fs/skyfat/skyfat_mount.cpp")
sky_test_executable(skyfat_test
  SOURCES "${SKY_ROOT_DIR}/tests/fs/fat_test.cpp" ${SKYFAT_SRCS}
  DEFS -DSKYFS_HOST_TEST)

# skygui ABI layout check (pure C).
sky_test_executable(skygui_abi_check
  SOURCES "${SKY_ROOT_DIR}/tests/skygui/abi_check.c"
  INCLUDES "${SKY_LIB_INC}")

# Desktop app-label host suite (pure string helpers, no kernel shim).
sky_test_executable(sky_app_label_test
  SOURCES "${SKY_ROOT_DIR}/tests/desktop/sky_app_label_test.cpp"
          "${SKY_ROOT_DIR}/programs/desktop/sky_app_label.cpp"
  INCLUDES "${SKY_ROOT_DIR}/programs/desktop")
# Desktop shell drag + persistence host suite (pure state machine + cfg layer).
sky_test_executable(test_shell_drag
  SOURCES "${SKY_ROOT_DIR}/tests/desktop/test_shell_drag.cpp"
          "${SKY_ROOT_DIR}/programs/desktop/sky_shell_drag.cpp"
          "${SKY_ROOT_DIR}/programs/desktop/sky_policy.cpp"
  INCLUDES "${SKY_ROOT_DIR}/programs/desktop" "${SKY_ROOT_DIR}/lib/include")

# X11 / Wayland wire byte-level golden test (pure C, host libc + sockets).
sky_test_executable(proto_golden
  SOURCES "${SKY_ROOT_DIR}/tests/x11_wayland/proto_golden_main.c"
          "${SKY_ROOT_DIR}/tests/x11_wayland/x11_check.c"
          "${SKY_ROOT_DIR}/tests/x11_wayland/wayland_check.c"
  INCLUDES "${SKY_ROOT_DIR}/tests/x11_wayland")

# memmove regression.
sky_test_executable(meme_test
  SOURCES "${SKY_ROOT_DIR}/tests/meme/main.cpp"
          "${SKY_ROOT_DIR}/kernel/src/klib/meme.cpp")

# ART prefix-isolation / replay tools.
sky_test_executable(art_mini
  SOURCES "${SKY_ROOT_DIR}/tests/art_mini.cpp"
          "${SKY_ROOT_DIR}/tests/common/kernel_shim.cpp" ${HEAP_SRC} ${ART_SRC})
sky_test_executable(art_replay
  SOURCES "${SKY_ROOT_DIR}/tests/art_replay.cpp"
          "${SKY_ROOT_DIR}/tests/common/kernel_shim.cpp" ${HEAP_SRC} ${ART_SRC})

# SAF flat archive host suite (round-trip, corruption rejection, hash lookup).
sky_test_executable(saf_test
  SOURCES "${SKY_ROOT_DIR}/tests/saf/saf_test.c"
          "${SKY_ROOT_DIR}/res/saf/saf2_core.c"
  INCLUDES "${SKY_ROOT_DIR}/res/saf")

# ---------------------------------------------------------------------------
# Sub-suite CMake files (kmod host gate, userspace libc suite).
# ---------------------------------------------------------------------------
add_subdirectory(kmod)
add_subdirectory(stdc)

# Agent 6 uidgid/cred host tests (reserved; wired up when the directory lands).
if(EXISTS "${SKY_ROOT_DIR}/tests/uidgid/CMakeLists.txt")
  add_subdirectory(uidgid)
endif()

# ---------------------------------------------------------------------------
# CTest registration.
# ---------------------------------------------------------------------------
add_test(NAME slub_test        COMMAND slub_test)
add_test(NAME slub_poison      COMMAND slub_poison)
add_test(NAME fc_test          COMMAND fc_test)
add_test(NAME fc_reg           COMMAND fc_reg)
add_test(NAME sched_test       COMMAND sched_test)
add_test(NAME slub_mt          COMMAND slub_mt)
add_test(NAME fc_mt            COMMAND fc_mt)
add_test(NAME pmu_test         COMMAND pmu_test)
add_test(NAME skyext4_test     COMMAND skyext4_test)
add_test(NAME skyfat_test      COMMAND skyfat_test)
add_test(NAME skygui_abi_check COMMAND skygui_abi_check)
add_test(NAME sky_app_label_test COMMAND sky_app_label_test)
add_test(NAME test_shell_drag    COMMAND test_shell_drag)
add_test(NAME proto_golden      COMMAND proto_golden)
add_test(NAME kprintf_fuzz    COMMAND kprintf_fuzz)
add_test(NAME alloc_test      COMMAND alloc_test)
add_test(NAME meme_test       COMMAND meme_test)
add_test(NAME art_mini        COMMAND art_mini)
add_test(NAME saf_test        COMMAND saf_test)
# art_replay 是需要显式 ops 文件参数的重放工具，不注册为无参 CTest。
set(_sky_all_tests slub_test slub_poison fc_test fc_reg sched_test slub_mt fc_mt
    pmu_test skyext4_test skyfat_test skygui_abi_check proto_golden kprintf_fuzz alloc_test
    meme_test art_mini sky_app_label_test test_shell_drag saf_test)
set_tests_properties(${_sky_all_tests} PROPERTIES
  WORKING_DIRECTORY "${SKY_ROOT_DIR}/tests" TIMEOUT 180)

# Aggregate legacy target: builds every host suite.
set(_sky_test_targets
  slub_test slub_poison slub_mt fc_test fc_reg fc_mt sched_test pmu_test
  kprintf_fuzz alloc_test skyext4_test skyfat_test skygui_abi_check proto_golden
  meme_test art_mini art_replay kmod_test kmod_test_asan stdc_test sky_app_label_test
    test_shell_drag saf_test)
if(TARGET uidgid_cred_test)
  list(APPEND _sky_test_targets uidgid_cred_test)
endif()
add_custom_target(tests DEPENDS ${_sky_test_targets})
