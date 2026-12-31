#!/bin/sh
# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT

# Headless QEMU boot smoke gate (Linux/macOS/WSL, POSIX sh, no PowerShell).
#
# Boots SkylineSystem-x86_64.iso with serial output to a file, waits for the
# expected boot markers, then fails on panic/stall patterns. Exits as soon as
# the final marker appears instead of always burning the full timeout.
#
# Release builds (CONFIG_BUILD_DEBUG=n) ship no boot-time self-tests and no
# demo/inject/regression modules, so the default run does NOT require the
# KMOD_SELFTEST / VMM split self-test PASS lines. Pass --require-selftest on
# a Debug build (config/debug.config) to additionally assert those PASS.
#
# Usage:
#   sh res/scripts/test/qemu_smoke.sh [--iso PATH] [--qemu PATH]
#        [--wait SECONDS] [--mem 2G] [--smp 4] [--no-desktop] [--disk PATH]
#        [--require-selftest]
#
# Exit codes: 0 = PASS, 1 = marker missing / fatal pattern, 2 = usage/env error.
set -u

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
ISO="$ROOT/SkylineSystem-x86_64.iso"
QEMU="${QEMU:-qemu-system-x86_64}"
WAIT=90
MEM=2G
SMP=4
DESKTOP=1
REQUIRE_SELFTEST=0
DISK=""
LOG=$(mktemp "${TMPDIR:-/tmp}/skyline-qemu-XXXXXX.log")

while [ $# -gt 0 ]; do
    case "$1" in
        --iso) ISO="$2"; shift 2 ;;
        --qemu) QEMU="$2"; shift 2 ;;
        --wait) WAIT="$2"; shift 2 ;;
        --mem) MEM="$2"; shift 2 ;;
        --smp) SMP="$2"; shift 2 ;;
        --disk) DISK="$2"; shift 2 ;;
        --no-desktop) DESKTOP=0; shift ;;
        --require-selftest) REQUIRE_SELFTEST=1; shift ;;
        -h|--help) sed -n '2,21p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

if [ ! -f "$ISO" ]; then
    echo "qemu-smoke: ISO not found: $ISO" >&2
    exit 2
fi
if ! command -v "$QEMU" >/dev/null 2>&1; then
    echo "qemu-smoke: qemu not found: $QEMU" >&2
    exit 2
fi

DRIVE_ARGS=""
if [ -n "$DISK" ] && [ -f "$DISK" ]; then
    case "$DISK" in
        *" "*) echo "qemu-smoke: disk path must not contain spaces" >&2; exit 2 ;;
    esac
    DRIVE_ARGS="-drive file=$DISK,if=none,id=d0,format=raw -device ide-hd,drive=d0,bus=ide.0"
fi

echo "qemu-smoke: booting $ISO (wait=${WAIT}s mem=$MEM smp=$SMP desktop=$DESKTOP selftest=$REQUIRE_SELFTEST)"
# shellcheck disable=SC2086
"$QEMU" -machine q35 -cpu max -m "$MEM" -smp "$SMP" \
    -cdrom "$ISO" $DRIVE_ARGS -snapshot -display none \
    -serial "file:$LOG" -net nic -net user -no-reboot >/dev/null 2>&1 &
QPID=$!

# Boot load marker: N requested, N ready, 0 failed. The exact N depends on
# whether Debug demos are packaged, so the count is generic; only a zero
# failed count is asserted.
BOOT_LOAD_RE='boot load: [0-9]+ requested, [0-9]+ ready, 0 failed'

FINAL="desktop ready"
[ "$DESKTOP" -eq 0 ] && FINAL="$BOOT_LOAD_RE"

now() { date +%s; }
deadline=$(( $(now) + WAIT ))
while [ "$(now)" -lt "$deadline" ]; do
    if grep -aqE "$FINAL" "$LOG" 2>/dev/null; then break; fi
    if ! kill -0 "$QPID" 2>/dev/null; then break; fi
    sleep 1
done
kill "$QPID" 2>/dev/null
wait "$QPID" 2>/dev/null

fail=0
need() {
    if grep -aqE "$1" "$LOG"; then
        echo "qemu-smoke: OK   $2"
    else
        echo "qemu-smoke: FAIL missing: $2" >&2
        fail=1
    fi
}
forbid() {
    if grep -aqE "$1" "$LOG"; then
        echo "qemu-smoke: FAIL fatal pattern: $2" >&2
        fail=1
    else
        echo "qemu-smoke: OK   no $2"
    fi
}

# Always required: the boot graph came up cleanly and the kernel export table
# was published. Module counts vary between Release and Debug builds, so the
# checks are intentionally count-agnostic.
need "$BOOT_LOAD_RE" "boot modules ready (0 failed)"
need "kernel exports: [0-9]+ symbol" "kernel exports published"
[ "$DESKTOP" -eq 1 ] && need "desktop ready" "desktop ready"

# Debug-only self-test gates. Absent by design on Release builds.
if [ "$REQUIRE_SELFTEST" -eq 1 ]; then
    need "VMM: huge-page split self-test: PASS" "huge-page split self-test"
    need "VMM: 1GB split self-test: PASS"       "1GB split self-test"
    need "KMOD_SELFTEST PASS [0-9]+/[0-9]+"      "kmod selftest PASS"
else
    echo "qemu-smoke: selftest checks disabled (Release default; pass --require-selftest for Debug)"
fi

forbid "STALL WATCHDOG"      "stall watchdog"
forbid "PANIC"               "panic"
forbid "Unhandled Exception" "unhandled exception"
forbid "SYSTEM HALTED"       "system halted"
forbid "KMOD_SELFTEST FAIL"  "kmod selftest failure"

if [ "$fail" -ne 0 ]; then
    echo "qemu-smoke: serial log kept at $LOG" >&2
    echo "qemu-smoke: serial log tail (last 80 lines):" >&2
    tail -n 80 "$LOG" >&2 || true
    echo "qemu-smoke: end of serial log" >&2
    exit 1
fi
rm -f "$LOG"
echo "qemu-smoke: PASS"
exit 0
