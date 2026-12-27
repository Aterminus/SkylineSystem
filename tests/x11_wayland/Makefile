#SPDX-FileCopyrightText: 2026 Yo-yo-ooo
#SPDX-License-Identifier: MIT
# ============================================================================
# tests/x11_wayland —— X11 / Wayland wire 协议字节级 golden 宿主测试。
# 宿主 WSL Ubuntu-24.04 gcc，可用 libc；不 include 任何服务端源码。
#
#   make        编译 bin/proto_golden
#   make test   编译并运行
# ============================================================================

CC ?= gcc
CFLAGS := -std=c11 -O2 -g -Wall -Wextra
BIN := bin/proto_golden

SRCS := proto_golden_main.c x11_check.c wayland_check.c

.PHONY: all clean test

all: $(BIN)

$(BIN): $(SRCS) proto_golden.h
	@mkdir -p bin
	$(CC) $(CFLAGS) $(SRCS) -o $(BIN)

test: $(BIN)
	./$(BIN)

clean:
	rm -rf bin
