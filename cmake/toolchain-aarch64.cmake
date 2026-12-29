# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-Skyline-Kernel-Linking-Exception
#
# AArch64 cross-compile toolchain for SkylineSystem.
#
# Usage:
#   cmake -S . -B build-aarch64 -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-aarch64.cmake \
#         -DSKY_ARCH=aarch64
#
# The kernel image is linked with the bare-metal aarch64 ELF linker; host
# probes / userspace libraries are gated out in the top-level CMake when
# SKY_ARCH_CONFIG is aarch64.

# CMAKE_SYSTEM_NAME stays Linux so the UNIX flag is on and object files use
# the classic .o suffix; the kernel still links bare-metal with -nostdlib.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(CMAKE_C_COMPILER   aarch64-linux-gnu-gcc)
set(CMAKE_CXX_COMPILER aarch64-linux-gnu-g++)
set(CMAKE_ASM_COMPILER aarch64-linux-gnu-gcc)
set(CMAKE_LINKER       aarch64-linux-gnu-ld)

# Freestanding kernel: no host sysroot, no standard library link.
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_C_COMPILER_WORKS   1)
set(CMAKE_CXX_COMPILER_WORKS 1)

# Toolchain lives in the WSL system root; do not pull host libs/includes in.
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE NEVER)
