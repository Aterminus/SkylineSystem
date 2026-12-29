#!/bin/sh
# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
# 独立编译并运行 uidgid 宿主测试（直接编译内核真实源码 cred/perm/userdb/login）。
# 用法: bash tests/uidgid/run.sh
set -e
cd "$(dirname "$0")"

CXX=${CXX:-g++}
BIN=../../tests/bin/uidgid_cred_test
mkdir -p ../../tests/bin

SEC=../../kernel/src/arch/x86_64/security
SRC="cred_test.cpp $SEC/cred.cpp $SEC/perm.cpp $SEC/userdb.cpp $SEC/login.cpp"

echo "[uidgid] $CXX -std=gnu++17 -D__KERNEL_TEST_HOST__ $SRC -o $BIN"
$CXX -std=gnu++17 -O2 -g -Wall -Wextra -Wno-unused-parameter \
  -Wno-unused-function -D__KERNEL_TEST_HOST__ \
  -I ../../kernel/include -I ../../tests/common \
  $SRC -o "$BIN"

echo "[uidgid] run $BIN"
"$BIN"
