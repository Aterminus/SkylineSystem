# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
# tests/uidgid —— 凭据与 UNIX 权限策略宿主测试。
# 纯 C++17，无第三方依赖；由主仓 CMake 测试目标集成，也可单独 add_subdirectory。

enable_testing()

add_executable(uidgid_cred_test cred_test.cpp)
target_compile_features(uidgid_cred_test PRIVATE cxx_std_17)
target_compile_options(uidgid_cred_test PRIVATE
    -Wall -Wextra -Wno-unused-parameter)

add_test(NAME uidgid_cred_test COMMAND uidgid_cred_test)
