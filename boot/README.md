<!-- SPDX-FileCopyrightText: 2026 Yo-yo-ooo -->
<!-- SPDX-License-Identifier: GPL-2.0-only -->

# SkylineBoot

SkylineBoot is SkylineSystem's in-tree x86_64 bootloader. It boots the native kernel through **Skyline Boot Protocol v1 (SBP v1)** and
also loads **Multiboot1 / Multiboot2** kernels, without any external prebuilt
bootloader dependency.

## Firmware and protocols

| Platform | Native SBP v1 | Multiboot1 | Multiboot2 |
|---|---|---|---|
| Legacy BIOS (MBR HDD, El Torito CD) | yes | yes | yes |
| UEFI x86_64 (`BOOTX64.EFI`, El Torito ESP) | yes | yes | yes |

- **BIOS**: `stage1` (512 B MBR / El Torito boot image with a Boot Info Table
  at offset 8) loads `stage2` to `0x8000`; the low-memory head collects E820
  and sets a 32bpp VBE mode, then enters the 32-bit C loader at `0xA000`.
  Legacy 8259 PICs are remapped to `0x20/0x28` and masked before handoff.
- **UEFI**: a PE32+ application talking directly to UEFI protocols (BlockIO,
  GOP, ConIn, memory map, ACPI RSDP). Before handoff it exits boot services,
  enables `EFER.NXE`, loads its own GDT and switches to the loader page tables.
- **Multiboot**: loads ELF32 kernels below 4 GiB, supplies Multiboot1/2 command
  line, modules, bootloader name, memory map, basic memory info and framebuffer
  tags. UEFI boots a small compatibility-mode stub that removes long mode and
  paging before jumping to the 32-bit Multiboot entry.

## Files

```
boot/
├── include/boot.h        shared types, low-memory layout, platform hooks
├── common/               console, FAT12/16/32, ISO9660, ELF64/32, config,
│                         paging, ACPI/MADT, AP trampoline, Multiboot, handoff
├── bios/                 stage1.asm, stage2_head.asm, start32.asm,
│                         platform_bios.c, linker.ld
├── uefi/                 efi.h, platform_uefi.c, helpers.asm, mb_stub.asm
└── Makefile              builds all BIOS + UEFI artifacts into build/
```

Build outputs: `boot/build/stage1.bin` (512 B), `stage2.bin`, `skyboot-bios.bin`
(stage1 padded to 2048 B + stage2; El Torito BIOS image), and `BOOTX64.EFI`.

Host tools:
- `tools/mkfat.c` + `tools/fatwrite.h` — pure-C FAT12/16/32 image writer,
  used to create the UEFI El Torito `efiboot.img`.
- `tools/mkbootdisk.c` — builds the raw HDD image: MBR (`stage1`) + 64 MiB
  FAT32 ESP at LBA 2048 containing `/boot/*` and `/EFI/BOOT/BOOTX64.EFI`.

## Configuration: `/boot/skyboot.cfg`

Loaded from the first block device with a readable FAT or ISO9660 filesystem.
If absent, a default native entry (`/boot/kernel`, `/boot/modules.saf`) is used.

```
# SkylineBoot configuration (SBP v1)
timeout: 0          # seconds to wait in the boot menu
default: 0          # default entry index
entry {
    name: SkylineSystem
    protocol: skyline        # skyline | multiboot1 | multiboot2
    kernel: /boot/kernel
    cmdline: root=/dev/sda1  # optional kernel command line
    module: /boot/modules.saf
    # module: /boot/initrd.img rdinit=/init   # module args after the path
    # kaslr: no
}
```

## Native handoff (SBP v1)

`kernel/include/boot/skyboot.h` is the single source of truth for the ABI.
SkylineBoot enters the kernel in 64-bit long mode with:

- kernel PT_LOAD segments at their link virtual addresses (ELF64 `ET_EXEC`;
  `ET_DYN` relative relocations are supported, KASLR slide is currently 0);
- the HHDM (`0xffff888000000000`) and an identity map covering RAM, ACPI and
  framebuffer;
- `RDI = HHDM + phys(skyboot_info)`, where `skyboot_info` carries the HHDM
  offset, kernel physical/virtual base, 4-level paging marker, RSDP, boot time,
  memory map, modules, command line, framebuffer and MP CPU table;
- APs parked in the loader's real-mode/firmware-neutral trampoline at physical
  `0x7000`, available through the SBP `mp_response` table;
- `CR4.SMEP/SMAP` left to the kernel; interrupts disabled.

Low memory on BIOS: `0x1000` E820 buffer, `0x2000` VBE controller info,
`0x2200` VBE mode info, `0x7000` AP trampoline, `0x7C00` stage1, `0x8000`
stage2 head, `0x9000` GDT, `0x9D00` BIOS DAP/scratch, `0x9E00` register frame.

## Build and test

```bash
make boot                       # build BIOS + UEFI loaders
make tools                      # build mkfat / mkbootdisk + other host tools
make SkylineSystem-x86_64.iso   # hybrid BIOS + UEFI ISO
make SkylineSystem-x86_64.hdd   # BIOS + UEFI raw HDD (MBR + FAT32 ESP)
make run-bios                   # QEMU legacy BIOS from ISO
make run-x86_64                 # QEMU OVMF from ISO
make run-hdd-bios               # QEMU legacy BIOS from HDD
make run-hdd-x86_64             # QEMU OVMF from HDD
```

`QEMU_ACCEL` defaults to `tcg`; override with `QEMU_ACCEL=kvm` on bare metal.
OVMF paths can be overridden with `OVMF_CODE=` and `OVMF_VARS=`.

Verified in QEMU (SeaBIOS and OVMF): BIOS HDD, BIOS CD, UEFI HDD, UEFI CD boot
to the SkylineSystem kernel and `KMOD_SELFTEST PASS 14/14`; Multiboot1 and
Multiboot2 test kernels (with command line, module, memory map and framebuffer
info) boot on both firmware paths.
