# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: GPL-2.0-only
#
# tools/Makefile —— 仓库工具集（全部 C，只依赖 libc + POSIX + libm）
#
# 这里是原来 res/scripts/*.py、res/scripts/test/*.py、tests/*/nn/gen_*.py、
# programs/PureDOOM/{hosttest,tools}/*.py 的 C 移植版。公共设施在 sky*.h 里，
# 头文件即实现（static），所以每个工具只是单个 .c + 几个头。
#
#   make            构建全部工具到 tools/bin/
#   make check      构建 + 跑 selftest（哈希/正则/PNG 自检）
#   make clean

CC      ?= cc
BIN     := bin

CFLAGS  := -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter \
           -Wno-unused-function -D_GNU_SOURCE
LDFLAGS :=
LDLIBS  := -lm

HDRS := skytool.h skyregex.h skyproc.h skyhash.h skyrng.h skyimg.h skyprobe.h \
        skymlp.h fatwrite.h

TOOLS := \
	build_os_pkg \
	mkfat \
	mkbootdisk \
	check_spdx \
	gen_component_exports \
	gen_dosvm_trampoline \
	make_modules_saf \
	qemu_monitor \
	pcap_dump \
	boot_stability_5x \
	client_churn_gate \
	comp_perf_probe \
	display_latency_probe \
	dosvm_trip_gate \
	input_latency_probe \
	mouse_cursor_probe \
	start_explorer_smoke \
	raw2png \
	wadtrim \
	gen_fc_nn \
	gen_nn

ALL := $(addprefix $(BIN)/,$(TOOLS))

.PHONY: all check clean

all: $(ALL)

$(BIN):
	mkdir -p $(BIN)

$(BIN)/%: %.c $(HDRS) | $(BIN)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS) $(LDLIBS)

# gen_nn 要 #include 内核的 sched_nn.h，而它又 #include <kmod/kmod_abi.h> ——
# 后者只能靠搜索路径找到。但 kernel/include 下有内核自己的 errno.h / stdarg.h，
# 用 -I 会盖掉宿主系统头；-idirafter 把该目录排到系统头之后，两边都满足。
$(BIN)/gen_nn: gen_nn.c $(HDRS) | $(BIN)
	$(CC) $(CFLAGS) -idirafter ../kernel/include $< -o $@ $(LDFLAGS) $(LDLIBS)

# gen_fc_nn 直接 include 内核契约头 fc_nn.h（归一化/推理共用同一份实现）。
# 这条依赖以前漏了：改了 fc_nn.h 之后 make tools 不重编，跑的还是旧二进制，
# 训练出来的权重/自检向量和内核当前实现根本不是同一套。
$(BIN)/gen_fc_nn: gen_fc_nn.c $(HDRS) ../kernel/include/kmod/contracts/fc_nn.h | $(BIN)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS) $(LDLIBS)

# selftest：核对自带实现的正确性（哈希已知向量、正则语义、PNG/PPM 往返）。
$(BIN)/selftest: selftest.c $(HDRS) | $(BIN)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS) $(LDLIBS)

check: $(BIN)/selftest $(ALL)
	./$(BIN)/selftest
	./$(BIN)/wadtrim --self-test

clean:
	rm -rf $(BIN)
