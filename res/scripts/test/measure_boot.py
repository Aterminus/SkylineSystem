#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT
"""Measure wall-clock QEMU boot markers from the serial stream.

This is a diagnostic aid for boot/module-load performance work.  It runs a
headless QEMU with serial on stdout and records the host monotonic time at which
each marker regex is first observed.  It does not replace qemu_smoke.sh.
"""
import argparse
import os
import re
import select
import signal
import subprocess
import sys
import time

MARKERS = [
    ("arch_init", r"INIT x86_64 ARCH"),
    ("serial_ready", r"Serial:"),
    ("scheduler_online", r"\[sched\]"),
    ("kmod_init", r"\[kmod\] core ready"),
    ("saf_ingest", r"\[kmod\] saf:"),
    ("kmod_ingest_done", r"\[kmod\] boot ingest:"),
    ("kmod_boot_done", r"\[kmod\] boot load:"),
    ("selftest_pass", r"KMOD_SELFTEST PASS"),
    ("selftest_done", r"\[kmod\] boot selftest done"),
    ("sysinfo", r"sysinfo|SysInfo|sys_sysinfo"),
    ("desktop_ready", r"desktop ready"),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--iso", default="SkylineSystem-x86_64.iso")
    ap.add_argument("--disk", default="")
    ap.add_argument("--wait", type=float, default=60.0)
    ap.add_argument("--smp", default="4")
    ap.add_argument("--mem", default="2G")
    ap.add_argument("--log", default="")
    ap.add_argument("--repeat", type=int, default=1)
    args = ap.parse_args()

    iso = os.path.abspath(args.iso)
    disk = os.path.abspath(args.disk) if args.disk else ""
    if not os.path.isfile(iso):
        sys.exit("ISO not found: " + iso)

    for run in range(args.repeat):
        cmd = [
            "qemu-system-x86_64", "-machine", "q35", "-cpu", "max",
            "-m", args.mem, "-smp", args.smp, "-cdrom", iso,
            "-display", "none", "-serial", "stdio", "-net", "nic",
            "-net", "user", "-no-reboot", "-snapshot",
        ]
        if disk:
            cmd += ["-drive", "file=%s,if=none,id=d0,format=raw" % disk,
                    "-device", "ide-hd,drive=d0,bus=ide.0"]
        t0 = time.monotonic()
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        os.set_blocking(p.stdout.fileno(), False)
        seen = {}
        buf = b""
        raw = bytearray()
        deadline = t0 + args.wait
        while time.monotonic() < deadline:
            if p.poll() is not None:
                break
            r, _, _ = select.select([p.stdout], [], [], 0.05)
            if not r:
                continue
            try:
                chunk = os.read(p.stdout.fileno(), 65536)
            except BlockingIOError:
                continue
            if not chunk:
                break
            raw += chunk
            buf += chunk
            now = time.monotonic() - t0
            # serial often uses \r\n; split on both, keep tail
            parts = re.split(rb"[\r\n]+", buf)
            buf = parts[-1]
            text = b"\n".join(parts[:-1]).decode("utf-8", "replace")
            for name, pat in MARKERS:
                if name not in seen and re.search(pat, text):
                    seen[name] = now
            if "desktop_ready" in seen:
                break
        p.terminate()
        try:
            p.wait(timeout=3)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()
        total = time.monotonic() - t0
        if args.log:
            path = args.log if args.repeat == 1 else "%s.%d" % (args.log, run + 1)
            with open(path, "wb") as f:
                f.write(raw)
        print("run %d total=%.3fs" % (run + 1, total))
        for name, _ in MARKERS:
            if name in seen:
                print("  %-18s %.3fs" % (name, seen[name]))
            else:
                print("  %-18s MISSING" % name)


if __name__ == "__main__":
    main()
