#!/bin/sh
# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
# 独立编译并运行 uidgid 凭据策略宿主测试。
# 用法: bash tests/uidgid/run.sh
set -e
cd "$(dirname "$0")"

CXX=${CXX:-g++}
BIN=../../tests/bin/uidgid_cred_test
mkdir -p ../../tests/bin

echo "[uidgid] $CXX -std=c++17 cred_test.cpp -o $BIN"
$CXX -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter cred_test.cpp -o "$BIN"

echo "[uidgid] run $BIN"
"$BIN"
