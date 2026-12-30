# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
#
# SkylineSystem root CMake build.
#
# CMake is the single build entry point for the main repository. The legacy
# hand-written Makefiles have been retired; SSFL/ remains an independent
# repository built through its own Makefile as an external target.
#
# Quick start (WSL Ubuntu 24.04):
#   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build --target kernel
#   cmake --build build --target iso
#   ctest --test-dir build

cmake_minimum_required(VERSION 3.20)
project(SkylineSystem LANGUAGES C CXX ASM)

enable_testing()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(SkyConfig)
include(SkyTools)

# ---------------------------------------------------------------------------
# Global settings
# ---------------------------------------------------------------------------
set(SKY_ARCH "${SKY_ARCH_CONFIG}" CACHE STRING
    "Target architecture: x86_64/aarch64/riscv64/loongarch64")
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_C_STANDARD 17)
set(CMAKE_CXX_STANDARD 17)

# Host suites/tools are built with the old Makefile's -O2 -g baseline (no
# Release -DNDEBUG: some host-only stats members are guarded by NDEBUG).
set(CMAKE_C_FLAGS_RELEASE "-O2 -g" CACHE STRING "" FORCE)
set(CMAKE_CXX_FLAGS_RELEASE "-O2 -g" CACHE STRING "" FORCE)

# Root-only aggregate targets, declared before subdirectories so subdirs may
# wire dependencies to them. (Per-component aggregates tools/kernel/boot/lib/
# programs/... are created by their own subdirectory.)
add_custom_target(menuconfig)
add_custom_target(userspace)

# SSFL external repository target must exist before kernel/CMakeLists.txt wires
# modules-saf -> ssfl so ssfl_linux.ko is packed into modules.saf on clean CI.
if(SKY_ARCH_CONFIG STREQUAL "x86_64" AND SKY_HAVE_SSFL)
  add_custom_target(ssfl
    COMMAND make -C "${SKY_SSFL_DIR}"
    WORKING_DIRECTORY "${SKY_ROOT_DIR}"
    BYPRODUCTS "${SKY_KERNEL_BIN}/modules/ssfl_linux.ko"
    COMMENT "External build: SSFL/Makefile"
    VERBATIM)
endif()

# ---------------------------------------------------------------------------
# Subdirectories. Target-level dependencies enforce the real build order.
# ---------------------------------------------------------------------------
add_subdirectory(tools)
add_subdirectory(res/saf)
add_subdirectory(kernel)

# x86_64-only userspace / bootloader / image pipeline. AArch64 bring-up
# ships a bare-metal ELF kernel linked directly by QEMU; the userspace C
# library, bootloader ELF/PE, programs and host suites stay x86-only for now.
if(SKY_ARCH_CONFIG STREQUAL "x86_64")
  add_subdirectory(ablib)
  add_subdirectory(lib)
  add_subdirectory(boot)
  add_subdirectory(programs)
  add_subdirectory(tests)
endif()

# ---------------------------------------------------------------------------
# Aggregate targets (legacy make-goal names, contract §10).
# ---------------------------------------------------------------------------
set(IMAGE_NAME "SkylineSystem-${SKY_ARCH_CONFIG}")

if(SKY_ARCH_CONFIG STREQUAL "x86_64")
# ---- ISO ------------------------------------------------------------------
set(ISO_IMAGE "${SKY_ROOT_DIR}/${IMAGE_NAME}.iso")
set(ISO_ROOT  "${CMAKE_BINARY_DIR}/iso_root")
add_custom_command(
  OUTPUT "${ISO_IMAGE}"
  COMMAND ${CMAKE_COMMAND} -E rm -rf "${ISO_ROOT}"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${ISO_ROOT}/boot"
          "${ISO_ROOT}/EFI/BOOT"
  COMMAND ${CMAKE_COMMAND} -E copy "${SKY_KERNEL_BIN}/kernel" "${ISO_ROOT}/boot/"
  COMMAND ${CMAKE_COMMAND} -E copy "${SKY_KERNEL_BIN}/modules.saf" "${ISO_ROOT}/boot/"
  COMMAND ${CMAKE_COMMAND} -E copy "${SKY_ROOT_DIR}/res/skyboot.cfg" "${ISO_ROOT}/boot/"
  COMMAND ${CMAKE_COMMAND} -E copy "${SKY_BOOT_BUILD}/skyboot-bios.bin" "${ISO_ROOT}/boot/"
  COMMAND ${CMAKE_COMMAND} -E copy "${SKY_BOOT_BUILD}/BOOTX64.EFI" "${ISO_ROOT}/EFI/BOOT/"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${SKY_ROOT_DIR}/programs/programs.saf" "${ISO_ROOT}/boot/programs.saf"
  COMMAND "${SKY_ROOT_DIR}/tools/bin/mkfat" "${SKY_BOOT_BUILD}/efiboot.img"
          2949120 fat12 F /EFI/BOOT/BOOTX64.EFI
          "${SKY_BOOT_BUILD}/BOOTX64.EFI"
  COMMAND ${CMAKE_COMMAND} -E copy "${SKY_BOOT_BUILD}/efiboot.img" "${ISO_ROOT}/boot/"
  COMMAND "${SKY_XORRISO}" -as mkisofs -o "${ISO_IMAGE}" -R -J -V SKYLINE
          -b boot/skyboot-bios.bin -no-emul-boot -boot-load-size 4 -boot-info-table
          -eltorito-alt-boot -e boot/efiboot.img -no-emul-boot
          -isohybrid-gpt-basdat "${ISO_ROOT}"
  COMMAND ${CMAKE_COMMAND} -E rm -rf "${ISO_ROOT}"
  DEPENDS kernel boot tools programs
          "${SKY_KERNEL_BIN}/kernel" "${SKY_KERNEL_BIN}/modules.saf"
          "${SKY_BOOT_BUILD}/skyboot-bios.bin" "${SKY_BOOT_BUILD}/BOOTX64.EFI"
          "${SKY_ROOT_DIR}/programs/programs.saf"
  COMMENT "Building ${IMAGE_NAME}.iso"
  VERBATIM)
add_custom_target(iso DEPENDS "${ISO_IMAGE}")

# ---- HDD ------------------------------------------------------------------
set(HDD_IMAGE "${SKY_ROOT_DIR}/${IMAGE_NAME}.hdd")
add_custom_command(
  OUTPUT "${HDD_IMAGE}"
  COMMAND ${CMAKE_COMMAND} -E rm -f "${HDD_IMAGE}"
  COMMAND "${SKY_ROOT_DIR}/tools/bin/mkbootdisk" "${HDD_IMAGE}"
          "${SKY_BOOT_BUILD}/stage1.bin" "${SKY_BOOT_BUILD}/stage2.bin"
          F /boot/kernel "${SKY_KERNEL_BIN}/kernel"
          F /boot/modules.saf "${SKY_KERNEL_BIN}/modules.saf"
          F /boot/skyboot.cfg "${SKY_ROOT_DIR}/res/skyboot.cfg"
          F /EFI/BOOT/BOOTX64.EFI "${SKY_BOOT_BUILD}/BOOTX64.EFI"
  DEPENDS kernel boot tools
          "${SKY_KERNEL_BIN}/kernel" "${SKY_KERNEL_BIN}/modules.saf"
          "${SKY_BOOT_BUILD}/stage1.bin" "${SKY_BOOT_BUILD}/stage2.bin"
          "${SKY_BOOT_BUILD}/BOOTX64.EFI"
  COMMENT "Building ${IMAGE_NAME}.hdd"
  VERBATIM)
add_custom_target(hdd DEPENDS "${HDD_IMAGE}")

# ---- OS install package (os.pkg -> disk.img, optional e2cp) ----------------
add_custom_target(os-pkg
  COMMAND "${SKY_ROOT_DIR}/tools/bin/build_os_pkg"
  WORKING_DIRECTORY "${SKY_ROOT_DIR}"
  COMMENT "Building os.pkg"
  VERBATIM)
add_dependencies(os-pkg tools)

# ---- Linux GUI demo / protocol ELFs into disk.img --------------------------
add_custom_target(linuxgui-demo
  COMMAND bash "${SKY_ROOT_DIR}/res/scripts/pack_linuxgui_demo.sh"
  WORKING_DIRECTORY "${SKY_ROOT_DIR}"
  COMMENT "Packing linuxgui_demo into disk.img"
  VERBATIM)

add_custom_target(linux-protocols
  COMMAND bash "${SKY_ROOT_DIR}/res/scripts/pack_linux_protocols.sh"
  WORKING_DIRECTORY "${SKY_ROOT_DIR}"
  COMMENT "Packing X11/Wayland protocol ELFs into disk.img"
  VERBATIM)
if(SKY_HAVE_SSFL AND EXISTS "${SKY_SSFL_DIR}/gui/Makefile")
  add_custom_target(ssfl_gui
    COMMAND make -C "${SKY_SSFL_DIR}/gui"
    COMMENT "External build: SSFL/gui protocol ELFs"
    VERBATIM)
  add_dependencies(linux-protocols ssfl_gui)
  # Build the four protocol ELFs before programs staging, so the post-pack
  # scripts in StageProgramsImage.cmake find them in a default build. Guarded
  # by TARGET: on architectures without a `programs` target (or clean checkout
  # without SSFL) this is a no-op. `check`/host-suites only build `tests`, so
  # they do not pull ssfl_gui in.
  if(TARGET programs)
    add_dependencies(programs ssfl_gui)
  endif()
endif()
endif()

# ---- Config header stamp (menuconfig output) ------------------------------
add_custom_target(config
  COMMAND ${CMAKE_COMMAND} -E echo
    "Config header: ${SKY_CONFIG_HEADER} (from ${SKY_CONFIG_FILE})"
  COMMENT "Show active menuconfig header")

# ---- Host test gate --------------------------------------------------------
add_custom_target(check
  COMMAND ${CMAKE_CTEST_COMMAND} --test-dir "${CMAKE_BINARY_DIR}" --output-on-failure
  COMMENT "Running CTest host suites"
  VERBATIM)

if(SKY_ARCH_CONFIG STREQUAL "x86_64")
  add_dependencies(userspace lib programs)

  # ---- SSFL external repository (present only in local dev checkouts) -----
  if(SKY_HAVE_SSFL)
    add_dependencies(iso ssfl)
  endif()

  # Default build: everything the ISO needs.
  add_custom_target(skyline-default ALL DEPENDS iso)
else()
  # AArch64 bring-up: default build is the bare-metal ELF kernel only.
  add_custom_target(skyline-default ALL DEPENDS kernel)
endif()
