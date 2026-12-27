# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT


# Nuke built-in rules and variables.
MAKEFLAGS += -rR
.SUFFIXES:



# Convenience macro to reliably declare user overridable variables.
override USER_VARIABLE = $(if $(filter $(origin $(1)),default undefined),$(eval override $(1) := $(2)))

# Get Path of build directory.
# 必须用立即展开 (:=) + $(CURDIR), 不能用 $(shell pwd):
# SS_BUILD_DIR 被 export 给子 make (kernel/), 而递归变量会在子 make 里重新
# 展开 shell pwd -> kernel/kernel, 于是 -I$(SS_BUILD_DIR)/kernel/include 指错,
# 内核任何改动都编译不过 ("klib/kprintf.h file not found")。$(CURDIR) 是
# make 自带的绝对路径, 立即展开后与子目录无关; 外部显式传入的值优先。
override SS_BUILD_DIR := $(if $(SS_BUILD_DIR),$(SS_BUILD_DIR),$(CURDIR))
export SS_BUILD_DIR
include ./gdef.mk
# Target architecture to build for. Default to x86_64.
# $(call USER_VARIABLE,KARCH,x86_64)
KARCH := $(BUILD_ARCH)
# Default user QEMU flags. These are appended to the QEMU command calls.
# -smp 4: 桌面主循环 + 光标线程 + 客户端 + 内核 idle 各占一核。原来只有 1 个
#   vCPU, 光标线程和合成线程只能互相抢时间片, 手感就是"指针跟不上手"。
$(call USER_VARIABLE,QEMUFLAGS,-m 2G -smp 4)
# Default to TCG so the image boots in VMs without nested KVM; set QEMU_ACCEL=kvm on bare metal.
QEMU_ACCEL ?= tcg

override IMAGE_NAME := SkylineSystem-$(KARCH)

.PHONY: all
all: $(IMAGE_NAME).iso

.PHONY: all-hdd
all-hdd: $(IMAGE_NAME).hdd

.PHONY: run
run: run-x86_64

.PHONY: run-hdd
run-hdd: run-hdd-x86_64

# OVMF firmware paths (override on the command line or via the environment if
# your distribution stores them somewhere else).
OVMF_CODE ?= $(firstword $(wildcard /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd /usr/share/edk2/x64/OVMF_CODE.4m.fd /usr/share/edk2-ovmf/x64/OVMF_CODE.4m.fd))
OVMF_VARS ?= $(firstword $(wildcard /usr/share/OVMF/OVMF_VARS_4M.fd /usr/share/OVMF/OVMF_VARS.fd /usr/share/edk2/x64/OVMF_VARS.4m.fd /usr/share/edk2-ovmf/x64/OVMF_VARS.4m.fd))

.PHONY: ovmf-vars.fd
ovmf-vars.fd:
	@if [ ! -f "$@" ]; then \
		if [ -f "$(OVMF_VARS)" ]; then \
			cp -v "$(OVMF_VARS)" "$@"; \
		else \
			echo "error: OVMF vars image not found; install OVMF or set OVMF_VARS=<path>" >&2; exit 1; \
		fi; \
	fi

.PHONY: check-ovmf
check-ovmf:
	@if [ -z "$(OVMF_CODE)" ] || [ ! -f "$(OVMF_CODE)" ]; then \
		echo "error: OVMF code image not found; install OVMF or set OVMF_CODE=<path>" >&2; exit 1; \
	fi

.PHONY: run-x86_64
run-x86_64: check-ovmf ovmf-vars.fd $(IMAGE_NAME).iso
	qemu-system-$(KARCH) \
		-M q35,accel=$(QEMU_ACCEL) \
		-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=ovmf-vars.fd \
		-cdrom $(IMAGE_NAME).iso \
		$(QEMUFLAGS)

.PHONY: run-hdd-x86_64
run-hdd-x86_64: check-ovmf ovmf-vars.fd $(IMAGE_NAME).hdd
	qemu-system-$(KARCH) \
		-M q35,accel=$(QEMU_ACCEL) \
		-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=ovmf-vars.fd \
		-drive format=raw,file=$(IMAGE_NAME).hdd,if=ide,file.locking=off \
		$(QEMUFLAGS)

.PHONY: run-bios
run-bios: $(IMAGE_NAME).iso
	qemu-system-$(KARCH) \
		-M q35,accel=$(QEMU_ACCEL) \
		-cdrom $(IMAGE_NAME).iso \
		-boot d \
		$(QEMUFLAGS)

.PHONY: run-hdd-bios
run-hdd-bios: $(IMAGE_NAME).hdd
	qemu-system-$(KARCH) \
		-M q35,accel=$(QEMU_ACCEL) \
		-drive format=raw,file=$(IMAGE_NAME).hdd,if=ide,file.locking=off \
		$(QEMUFLAGS)

.PHONY: boot
boot:
	$(MAKE) -C boot

kernel-deps:
	@command -v dos2unix >/dev/null 2>&1 && dos2unix ./kernel/get-deps || true
	chmod +x ./kernel/get-deps
	./kernel/get-deps
	touch kernel-deps

# ---------------------------------------------------------------------------
# 宿主构建工具（纯 C，只依赖 libc / POSIX / libm）。
# kernel 的组件导出表生成（gen_component_exports）、modules.saf 打包
# （make_modules_saf）、os.pkg 打包（build_os_pkg）都跑这里的 tools/bin/*，
# 所以必须先于 kernel / os-pkg 构建。
# ---------------------------------------------------------------------------
.PHONY: tools
tools:
	$(MAKE) -C tools

.PHONY: kernel
kernel: kernel-deps tools
	@echo "Start Building Kernel!"
ifeq ($(KARCH),x86_64)
ifeq ($(NOT_COMPILE_X86MEM),0)
	@# 0) 内核链接输入 ablib/.../x86mem/memops.o 是构建产物（.gitignore），
	@#    干净 checkout 里先在这里生成，否则 kernel/Makefile 链接会报
	@#    "cannot open .../memops.o"。
	$(MAKE) -C ablib/arch/x86_64/x86mem
endif
endif
	@# 1) 先构建组件 .ko（实现代码按 modules/mcr 迁入 .ko）。
	cd kernel && $(MAKE) SS_BUILD_DIR="$(SS_BUILD_DIR)" components
	@# 2) kernel 镜像（Tier0 + 共享实现库）。kernel/Makefile 在链接前用
	@#    nm 扫描组件 .ko，生成 obj-<arch>/generated/component_exports.S，
	@#    把组件需要的符号作为 .kout 表链接进内核 —— 不再有写死的导出清单。
	cd kernel && $(MAKE) SS_BUILD_DIR="$(SS_BUILD_DIR)"
	@# 3) demo .ko + 单一 modules.saf。
	@echo "Building Kernel Modules (.ko)!"
	cd kernel && $(MAKE) SS_BUILD_DIR="$(SS_BUILD_DIR)" modules
	@# 3.5) SSFL 是独立仓库（主仓库 .gitignore 忽略 SSFL/），存在时顺带编译
	@#      纯模块外部兼容层；CI 干净检出没有该目录则跳过。
	@if [ -f SSFL/Makefile ]; then $(MAKE) -C SSFL; fi
	@# SkylineBoot 只加载一个内核模块归档：modules.saf 内含全部 .ko。
	cd kernel && $(MAKE) SS_BUILD_DIR="$(SS_BUILD_DIR)" modules-saf

# ---------------------------------------------------------------------------
# OS 安装包（Setup 用）：programs/bin/os.pkg = SKYOS1 容器 + 64 KiB 块 LZ4。
# 内容见 tools/build_os_pkg.c（存在才收、缺失跳过；默认不含 doom.wad，
# 需要时 tools/bin/build_os_pkg --with-doom-wad）。
# 本目标只打包/拷盘, 不触发任何重构建, 也不会被 all 递归调用；cm/ma 在产出
# kernel 与 programs 之后显式调用它。disk.img 存在则覆盖写入 /os.pkg。
# ---------------------------------------------------------------------------
.PHONY: os-pkg
os-pkg: boot tools
	@tools/bin/build_os_pkg
ifeq ($(KARCH),x86_64)
	@if [ -f "$(PROGRAM_IMAGE_NAME).img" ]; then \
		e2rm "$(PROGRAM_IMAGE_NAME).img:/os.pkg" >/dev/null 2>&1 || true; \
		if e2cp programs/bin/os.pkg "$(PROGRAM_IMAGE_NAME).img:/os.pkg"; then \
			echo "os.pkg -> $(PROGRAM_IMAGE_NAME).img:/os.pkg"; \
		else \
			echo "WARN: os.pkg e2cp 失败（disk.img 可能损坏/只读）"; \
		fi; \
	else \
		echo "WARN: $(PROGRAM_IMAGE_NAME).img 不存在，跳过 os.pkg e2cp（先 make cm 生成镜像）"; \
	fi
endif

ifeq ($(KARCH),x86_64)

# iso_root layout (SkylineBoot):
#   /boot/kernel, /boot/modules.saf, /boot/skyboot.cfg
#   /boot/skyboot-bios.bin        BIOS El Torito (no emulation) boot image
#   /boot/efiboot.img             UEFI El Torito FAT12 image with EFI/BOOT/BOOTX64.EFI
#   /EFI/BOOT/BOOTX64.EFI         also visible on the ISO9660 filesystem
$(IMAGE_NAME).iso: kernel boot tools
	rm -rf iso_root
	mkdir -p iso_root/boot iso_root/EFI/BOOT
	cp -v kernel/bin-x86_64/kernel iso_root/boot/
	cp -v kernel/bin-x86_64/modules.saf iso_root/boot/modules.saf
	cp -v res/skyboot.cfg iso_root/boot/skyboot.cfg
	cp -v boot/build/skyboot-bios.bin iso_root/boot/skyboot-bios.bin
	cp -v boot/build/BOOTX64.EFI iso_root/EFI/BOOT/BOOTX64.EFI
	@if [ -f programs/programs.saf ]; then cp -v programs/programs.saf iso_root/boot/programs.saf; fi
	tools/bin/mkfat boot/build/efiboot.img 2949120 fat12 F /EFI/BOOT/BOOTX64.EFI boot/build/BOOTX64.EFI
	cp -v boot/build/efiboot.img iso_root/boot/efiboot.img
	xorriso -as mkisofs -o $(IMAGE_NAME).iso -R -J -V SKYLINE \
		-b boot/skyboot-bios.bin -no-emul-boot -boot-load-size 4 -boot-info-table \
		-eltorito-alt-boot -e boot/efiboot.img -no-emul-boot -isohybrid-gpt-basdat \
		iso_root
	rm -rf iso_root

# HDD layout: MBR (SkylineBoot stage1) + 64 MiB FAT32 ESP at LBA 2048.
# The same FAT32 ESP holds /boot/* and /EFI/BOOT/BOOTX64.EFI so one image boots
# on both legacy BIOS and UEFI firmware.
$(IMAGE_NAME).hdd: kernel boot tools
	rm -f $(IMAGE_NAME).hdd
	tools/bin/mkbootdisk $(IMAGE_NAME).hdd boot/build/stage1.bin boot/build/stage2.bin \
		F /boot/kernel kernel/bin-x86_64/kernel \
		F /boot/modules.saf kernel/bin-x86_64/modules.saf \
		F /boot/skyboot.cfg res/skyboot.cfg \
		F /EFI/BOOT/BOOTX64.EFI boot/build/BOOTX64.EFI
	@if [ -f programs/programs.saf ]; then \
		tools/bin/mkbootdisk $(IMAGE_NAME).hdd boot/build/stage1.bin boot/build/stage2.bin \
			F /boot/kernel kernel/bin-x86_64/kernel \
			F /boot/modules.saf kernel/bin-x86_64/modules.saf \
			F /boot/skyboot.cfg res/skyboot.cfg \
			F /EFI/BOOT/BOOTX64.EFI boot/build/BOOTX64.EFI \
			F /boot/programs.saf programs/programs.saf; \
	fi

else
$(IMAGE_NAME).iso $(IMAGE_NAME).hdd:
	@echo "error: SkylineBoot currently builds only for x86_64 (KARCH=$(KARCH))" >&2; exit 1
endif

# ---------------------------------------------------------------------------
# skygui Linux 演示程序增量入盘: 把 SSFL/gui/linux_gui_demo 打进 disk.img 根目录
# （客体内 /mp/linuxgui_demo）。源 ELF 缺失时脚本自行跳过, 不影响 kernel/ISO 构建。
# ---------------------------------------------------------------------------
.PHONY: linuxgui-demo
linuxgui-demo:
	bash res/scripts/pack_linuxgui_demo.sh

# ---------------------------------------------------------------------------
# X11 / Wayland 协议栈增量入盘: 先构建 SSFL/gui 下四个协议静态 ELF（源缺则
# 跳过），再由 res/scripts/pack_linux_protocols.sh 增量打进 disk.img 根目录
# （客体内 /mp/x11_server、/mp/x11_demo、/mp/wayland_server、/mp/wayland_demo）。
# 不影响既有 linuxgui-demo 目标；源 ELF 缺失时脚本自行跳过。
# ---------------------------------------------------------------------------
.PHONY: linux-protocols
linux-protocols:
	@if [ -f SSFL/gui/Makefile ]; then $(MAKE) -C SSFL/gui; fi
	bash res/scripts/pack_linux_protocols.sh

.PHONY: clean
clean:
ifeq ($(KARCH),x86_64)
	$(MAKE) -C ablib/arch/x86_64/x86mem clean
	$(MAKE) -C programs clean
	$(MAKE) -C res/saf clean
	$(MAKE) -C lib clean
endif
	$(MAKE) -C kernel clean
	$(MAKE) -C boot clean
	$(MAKE) -C tools clean
	rm -rf iso_root *.iso *.hdd ovmf-vars.fd

.PHONY: distclean
distclean:
	$(MAKE) -C kernel distclean
	$(MAKE) -C boot clean
	$(MAKE) -C tools clean
	rm -rf iso_root *.iso *.hdd kernel-deps ovmf ovmf-vars.fd

cm:
	@$(MAKE) clean 
	@$(MAKE) -C res/saf
ifeq ($(KARCH),x86_64)
ifeq ($(NOT_COMPILE_X86MEM),0)
	$(MAKE) -C ablib/arch/x86_64/x86mem
endif
	if [ ! -f "$(PROGRAM_IMAGE_NAME).img" ]; then \
		echo "Creating program image $(PROGRAM_IMAGE_NAME).img ..."; \
		qemu-img create $(PROGRAM_IMAGE_NAME).img 1000M -f qcow2; \
		qemu-img resize $(PROGRAM_IMAGE_NAME).img 2G; \
		dd if=/dev/zero of=$(PROGRAM_IMAGE_NAME).img bs=1G count=2; \
		mkfs.ext4 -O ^metadata_csum ./$(PROGRAM_IMAGE_NAME).img; \
	else \
		echo "Program image $(PROGRAM_IMAGE_NAME).img exists - keeping it (skip mkfs; wipe manually if intended)"; \
	fi
	@$(MAKE) -C lib
	@$(MAKE) -C programs
endif
	@$(MAKE) -j$(shell nproc)
ifeq ($(KARCH),x86_64)
	@cp -f kernel/bin-$(KARCH)/$(OUTPUT)/kernel kernel
	@# kernel/programs/lib 产出后再打 OS 安装包并写入 disk.img:/os.pkg（Setup 用）
	@$(MAKE) --no-print-directory os-pkg
endif

ma:
	@$(MAKE) -C res/saf
ifeq ($(KARCH),x86_64)
	if [ ! -f "$(PROGRAM_IMAGE_NAME).img" ]; then \
		echo "Creating program image $(PROGRAM_IMAGE_NAME).img ..."; \
		qemu-img create $(PROGRAM_IMAGE_NAME).img 1000M -f qcow2; \
		qemu-img resize $(PROGRAM_IMAGE_NAME).img 2G; \
		dd if=/dev/zero of=$(PROGRAM_IMAGE_NAME).img bs=1G count=2; \
		mkfs.ext4 -O ^metadata_csum ./$(PROGRAM_IMAGE_NAME).img; \
	else \
		echo "Program image $(PROGRAM_IMAGE_NAME).img exists - keeping it (skip mkfs; wipe manually if intended)"; \
	fi
	@$(MAKE) -C programs
endif
	@$(MAKE) -j$(shell nproc)
ifeq ($(KARCH),x86_64)
	@cp -f kernel/bin-$(KARCH)/$(OUTPUT)/kernel kernel
	@# kernel/programs/lib 产出后再打 OS 安装包并写入 disk.img:/os.pkg（Setup 用）
	@$(MAKE) --no-print-directory os-pkg
endif

mk:
	$(MAKE) -j$(shell nproc)
	cp -f kernel/bin-$(KARCH)/$(OUTPUT)/kernel kernel
	
cmk:
	@$(MAKE) -C kernel clean
	@$(MAKE) -j$(shell nproc)

cmr:
	@$(MAKE) cm
	@$(MAKE) run