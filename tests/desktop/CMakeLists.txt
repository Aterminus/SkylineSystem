# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
#
# tests/desktop/CMakeLists.txt —— 桌面外壳拖拽/策略持久化宿主单测（standalone）。
#
# 说明：本文件不被 tests/CMakeLists.txt add_subdirectory（该清单由其它子任务
# 维护，本任务不允许修改）。可直接用最简 g++ 命令构建运行（见下），也可单独
# 用 CMake configure 本目录。
#
# 最简 g++（仓库根目录执行）：
#   g++ -std=gnu++17 -O2 -g -Wall -Wextra -Wno-unused-parameter \
#       -I programs/desktop -I lib/include \
#       tests/desktop/test_shell_drag.cpp \
#       programs/desktop/sky_shell_drag.cpp \
#       programs/desktop/sky_policy.cpp \
#       -o tests/bin/test_shell_drag.exe
#   tests/bin/test_shell_drag.exe

set(DESKTOP_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../../programs/desktop")
set(LIB_INC "${CMAKE_CURRENT_SOURCE_DIR}/../../lib/include")

add_executable(test_shell_drag
  "${CMAKE_CURRENT_SOURCE_DIR}/test_shell_drag.cpp"
  "${DESKTOP_SRC}/sky_shell_drag.cpp"
  "${DESKTOP_SRC}/sky_policy.cpp")

target_include_directories(test_shell_drag PRIVATE
  "${DESKTOP_SRC}"
  "${LIB_INC}")

target_compile_options(test_shell_drag PRIVATE
  -std=gnu++17 -O2 -g -Wall -Wextra -Wno-unused-parameter)

add_test(NAME test_shell_drag COMMAND test_shell_drag)
