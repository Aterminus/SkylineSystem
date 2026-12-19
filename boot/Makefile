# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: GPL-2.0-only

MAKEFLAGS += -rR
.SUFFIXES:

ROOT ?= $(abspath ..)
BUILD ?= build
CLANG ?= clang
LDLLD ?= ld.lld
LLDLLD ?= $(shell command -v lld-link-18 || command -v lld-link)
OBJCOPY ?= $(shell command -v llvm-objcopy-18 || command -v llvm-objcopy)
NASM ?= nasm

CLANG_INC := -nostdinc -isystem $(shell $(CLANG) -print-resource-dir)/include
COMMON_INC := -I$(ROOT)/boot/include -I$(ROOT)/kernel/include
CFLAGS_COMMON := -ffreestanding -O2 -fno-builtin -fno-stack-protector \
	-fno-pic -fno-pie -fno-asynchronous-unwind-tables -fno-unwind-tables \
	-mno-mmx -mno-sse -mno-sse2 -mno-80387 -Wall -Wextra -MMD -MP
CFLAGS32 := $(CFLAGS_COMMON) --target=i386-elf -m32
CFLAGS64 := $(CFLAGS_COMMON) --target=x86_64-unknown-windows -mno-red-zone \
	-mno-stack-arg-probe

COMMON_SRCS := util.c font_data.c console.c memory.c fs.c config.c elf.c paging.c acpi.c ap.c multiboot.c handoff.c
COMMON_OBJS32 := $(patsubst %.c,$(BUILD)/b32/%.o,$(COMMON_SRCS))
COMMON_OBJS64 := $(patsubst %.c,$(BUILD)/b64/%.o,$(COMMON_SRCS))

BIOS_OBJS := $(BUILD)/b32/platform_bios.o $(BUILD)/b32/start32.o $(BUILD)/b32/ap_embed_bios.o
UEFI_OBJS := $(COMMON_OBJS64) $(BUILD)/b64/platform_uefi.o $(BUILD)/b64/helpers.o $(BUILD)/b64/ap_embed_uefi.o

.PHONY: all clean bios uefi
all: $(BUILD)/stage1.bin $(BUILD)/skyboot-bios.bin $(BUILD)/BOOTX64.EFI

$(BUILD):
	mkdir -p $(BUILD)/b32 $(BUILD)/b64

$(BUILD)/ap_trampoline.bin: $(ROOT)/boot/common/ap_trampoline.asm | $(BUILD)
	$(NASM) -f bin $< -o $@

$(BUILD)/mb_stub.bin: $(ROOT)/boot/uefi/mb_stub.asm | $(BUILD)
	$(NASM) -f bin $< -o $@

$(BUILD)/b32/%.o: $(ROOT)/boot/common/%.c | $(BUILD)
	$(CLANG) $(CFLAGS32) $(CLANG_INC) $(COMMON_INC) -c $< -o $@

$(BUILD)/b64/%.o: $(ROOT)/boot/common/%.c | $(BUILD)
	$(CLANG) $(CFLAGS64) $(CLANG_INC) $(COMMON_INC) -c $< -o $@

-include $(wildcard $(BUILD)/b32/*.d $(BUILD)/b64/*.d)

$(BUILD)/b32/platform_bios.o: $(ROOT)/boot/bios/platform_bios.c | $(BUILD)
	$(CLANG) $(CFLAGS32) $(CLANG_INC) $(COMMON_INC) -c $< -o $@

$(BUILD)/b64/platform_uefi.o: $(ROOT)/boot/uefi/platform_uefi.c | $(BUILD)
	$(CLANG) $(CFLAGS64) $(CLANG_INC) $(COMMON_INC) -c $< -o $@

$(BUILD)/b32/start32.o: $(ROOT)/boot/bios/start32.asm | $(BUILD)
	$(NASM) -f elf32 $< -o $@

$(BUILD)/b32/ap_embed_bios.o: $(ROOT)/boot/bios/ap_embed.asm $(BUILD)/ap_trampoline.bin | $(BUILD)
	$(NASM) -f elf32 -I$(BUILD)/ $< -o $@

$(BUILD)/b64/helpers.o: $(ROOT)/boot/uefi/helpers.asm $(BUILD)/mb_stub.bin | $(BUILD)
	$(NASM) -f win64 -I$(BUILD)/ $< -o $@

$(BUILD)/b64/ap_embed_uefi.o: $(ROOT)/boot/uefi/ap_embed.asm $(BUILD)/ap_trampoline.bin | $(BUILD)
	$(NASM) -f win64 -I$(BUILD)/ $< -o $@

$(BUILD)/stage1.bin: $(ROOT)/boot/bios/stage1.asm | $(BUILD)
	$(NASM) -f bin $< -o $@

$(BUILD)/stage2_head.bin: $(ROOT)/boot/bios/stage2_head.asm | $(BUILD)
	$(NASM) -f bin $< -o $@

$(BUILD)/bios_loader.elf: $(COMMON_OBJS32) $(BIOS_OBJS) $(ROOT)/boot/bios/linker.ld | $(BUILD)
	$(LDLLD) -m elf_i386 -T $(ROOT)/boot/bios/linker.ld --gc-sections -nostdlib -o $@ $(COMMON_OBJS32) $(BIOS_OBJS)

$(BUILD)/bios_loader.bin: $(BUILD)/bios_loader.elf | $(BUILD)
	$(OBJCOPY) -O binary $< $@

$(BUILD)/stage2.bin: $(BUILD)/stage2_head.bin $(BUILD)/bios_loader.bin | $(BUILD)
	cat $(BUILD)/stage2_head.bin $(BUILD)/bios_loader.bin > $@
	sz=$$(stat -c%s $@); pad=$$(( (2048 - (sz % 2048)) % 2048 )); \
	if [ $$pad -ne 0 ]; then dd if=/dev/zero bs=1 count=$$pad >> $@ 2>/dev/null; fi

$(BUILD)/skyboot-bios.bin: $(BUILD)/stage1.bin $(BUILD)/stage2.bin | $(BUILD)
	dd if=$(BUILD)/stage1.bin of=$@ bs=2048 conv=sync status=none
	cat $(BUILD)/stage2.bin >> $@

$(BUILD)/BOOTX64.EFI: $(COMMON_OBJS64) $(BUILD)/b64/platform_uefi.o $(BUILD)/b64/helpers.o $(BUILD)/b64/ap_embed_uefi.o | $(BUILD)
	$(LLDLLD) -subsystem:efi_application -entry:efi_main -nodefaultlib -base:0x10000000 \
		-machine:x64 -out:$@ $(UEFI_OBJS)

bios: $(BUILD)/skyboot-bios.bin
uefi: $(BUILD)/BOOTX64.EFI

clean:
	rm -rf $(BUILD)
