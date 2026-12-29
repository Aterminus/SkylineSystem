# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
# tests/uidgid —— 凭据/权限/用户库/登录宿主测试，直接编译内核真实源码。
# 纯 C++17，无第三方依赖；由主仓 CMake 测试目标集成，也可单独 add_subdirectory。

enable_testing()

set(UIDGID_SECURITY_SRC
  "${SKY_ROOT_DIR}/kernel/src/arch/x86_64/security/cred.cpp"
  "${SKY_ROOT_DIR}/kernel/src/arch/x86_64/security/perm.cpp"
  "${SKY_ROOT_DIR}/kernel/src/arch/x86_64/security/userdb.cpp"
  "${SKY_ROOT_DIR}/kernel/src/arch/x86_64/security/login.cpp")

add_executable(uidgid_cred_test cred_test.cpp ${UIDGID_SECURITY_SRC})
target_compile_features(uidgid_cred_test PRIVATE cxx_std_17)
target_include_directories(uidgid_cred_test PRIVATE
  "${SKY_ROOT_DIR}/tests/common" "${SKY_KERNEL_INC}")
target_compile_options(uidgid_cred_test PRIVATE
  -D__KERNEL_TEST_HOST__
  -Wall -Wextra -Wno-unused-parameter -Wno-unused-function)

add_test(NAME uidgid_cred_test COMMAND uidgid_cred_test)
