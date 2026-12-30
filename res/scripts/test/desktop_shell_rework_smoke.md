<!-- SPDX-FileCopyrightText: 2026 Yo-yo-ooo -->
<!-- SPDX-License-Identifier: MIT -->

# desktop_shell_rework_smoke.ps1 — headless QEMU smoke gate (draft)

Headless PowerShell + QEMU HMP gate for the desktop shell rework stream.
Pure PowerShell; no Python. Covers three parallel feature workstreams:

- **A** — Icon labels: unregistered programs show `short_label(title)` on the
  taskbar / Dock pill slot: first the existing `first_word` rules (whole-title
  alias, path strip, separator + camelCase split, brand-prefix strip), then the
  first word's first 3 ASCII alphanumeric chars (case preserved); ≤3 chars
  verbatim; non-ASCII / invalid fallback `?`. Coverage: Notepad, Settings,
  Explorer, Console, X11, Wayland. Examples: Notepad→Not, Settings→Set,
  Explorer→Exp, Installer→Ins, `Installer / Setup`→Set, DOS→DOS,
  GCC Toolchain→GCC, X11 client→X11, Wayland - wayland_demo→Way,
  Linux GUI Demo→Lin, Skyline Console→Con.
- **B** — Taskbar / bottom-bar pills: mouse drag reorder, bar top/bottom move,
  no mis-tap on plain click, drag order persisted, theme compatibility.
- **C** — Win11-style Task View: taskbar button + shortcut open, thumbnail
  grid with titles / close buttons / focus, Esc or button click closes,
  window add/remove refreshes the grid.

## Run

```powershell
powershell -File res/scripts/test/desktop_shell_rework_smoke.ps1 `
    -OutDir test-results/desktop_shell_rework
```

Dry-run (resolve paths, print planned QEMU args + marker regexes, do not boot):

```powershell
powershell -File res/scripts/test/desktop_shell_rework_smoke.ps1 -DryRun
```

## Login gate (autologin)

The desktop boots straight into the default account: there is no login card and
no password submit. After the `desktop ready` serial marker the script:

- waits for `[desktop] autologin user=<name> uid=<uid>` and reports
  `login gate: no login screen (autologin)` PASS/FAIL;
- asserts the legacy login-submit path never printed: the serial log must not
  contain `[desktop] login ok`;
- takes the first post-autologin desktop frame as `shots/01_desktop.ppm`.

The old script steps (Tab to the password field, type `root`, submit, wait for
`[desktop] login ok user=root uid=0`) are removed; no login key sequence is
sent.

## Parameters

| Parameter | Default | Meaning |
|---|---|---|
| `-Root` | repo root from script path | Repository root. |
| `-Qemu` | `SKYLINE_QEMU` env, else `C:\Program Files\qemu\qemu-system-x86_64.exe` | QEMU binary. |
| `-Iso` | `<Root>\SkylineSystem-x86_64.iso` | Boot ISO. |
| `-DiskImage` | auto-discovered | Existing ext4 disk image; never `mkfs.ext4`. |
| `-KernelDir` | unused (ISO boot) | Reserved for a later standalone kernel boot. |
| `-OutDir` | `<Root>\test-results\desktop_shell_rework` | Serial log, `shots/` frames, `work/` disposable disk copy. |
| `-WaitSeconds` | 90 | Timeout for the desktop-ready marker. |
| `-ActionWaitSeconds` | 12 | Per-action wait for a feature marker. |
| `-MonitorPort` | 0 (free ephemeral port) | Fixed HMP telnet port. |
| `-SnapshotFormat` | `ppm` | `ppm` or `png` (QEMU `screendump format=`). |
| `-ReadOnlyDisk` | off | Attach the original disk read-only instead of copying it. |
| `-DryRun` | off | Validate paths/args only; do not start QEMU. |
| `-AllowPending` | off | Missing new-feature markers are WARN instead of FAIL. |
| `-RequireMarkers` | off | Hard-fail on missing markers (default behaviour). |
| `-TaskViewKey` | `ctrl-alt-tab` | Sendkey that opens/closes Task View; empty falls back to clicking the taskbar button. |
| `-BarToggleKey` | none | Optional sendkey that toggles the bar top/bottom; otherwise the bar grip is dragged between the bottom and top bands. |
| `-MarkerOverrides` | `""` | Replace default marker regexes, `;`-separated `name=regex`, e.g. `taskview_open=tv open n=(?<n>\d+)`. |

## Disk safety

- Default: the original disk is copied into `work/disk_copy.img` and the copy
  is attached; the original is never written.
- `-ReadOnlyDisk`: attach the original with `readonly=on` plus `-snapshot`.
- The script **never** runs `mkfs.ext4` and does not modify product source or
  CI configuration.

Disk discovery order: `-DiskImage`, `SKYLINE_DISK`, `<Root>\disk.img`,
`<Root>\build\disk.img`, `<Root>\build-agent1\disk.img`, then a local reference
copy when present. A missing disk exits **3 (SKIP)** with an explicit message.

## Serial markers (defaults)

| Name | Default regex |
|---|---|
| `autologin` | `\[desktop\]\s+autologin\s+user=(?<user>\S+)\s+uid=(?<uid>\d+)` |
| `appicon` | `\[appicon\]\s+label\s+title=(?<title>.+?)\s+word=(?<word>\S+)` |
| `drag_begin` | `\[shell\]\s+drag\s+begin` |
| `reorder` | `\[shell\]\s+reorder\s+id=(?<id>\d+)\s+from=(?<from>\d+)\s+to=(?<to>\d+)` |
| `bar_pos` | `\[shell\]\s+bar_pos=(?<pos>top\|bottom)\s+saved` |
| `taskview_open` | `\[taskview\]\s+open\s+n=(?<n>\d+)` |
| `taskview_focus` | `\[taskview\]\s+focus\s+title=(?<title>.+)` |
| `taskview_close_win` | `\[taskview\]\s+close_window\s+title=(?<title>.+)` |
| `taskview_close` | `\[taskview\]\s+close\s+reason=(?<reason>\S+)` |

If the implementing agent lands slightly different payloads, override the whole
regex per name through `-MarkerOverrides`; the script also cross-checks that
`word` equals `sky_app_label::short_label(title)` (first word truncated to its
first 3 ASCII alphanumeric chars, case preserved).

The `[taskview]` payloads (`open n=`, `focus title=`, `close_window title=`,
`close reason=`) match the current desktop build. The `[appicon]` and
`[shell]` (`drag begin`, `reorder`, `bar_pos ... saved`) payloads follow the
agreed convention; if the host wiring lands a different tag or field layout,
adjust the matching regex through `-MarkerOverrides`.

## Coordinate basis

The guest pointer is a PS2 relative mouse; HMP `mouse_move <dx> <dy>` is
relative. Geometry defaults to 1280x800 and is re-probed from the first PPM
header. Positions are framebuffer fractions:

- bottom-bar pill row `y = H - barH/2` (`barH` fallback 36 px);
- pill 1 center `x = W*0.12`, pill 2 center `x = W*0.24`;
- Task View button `x = W-30`, `y = H - barH/2`;
- card 1 center `(W*0.22, H*0.42)`, close button `card center + (cardW/2-10, -cardH/2+10)`.

Hit boxes depend on the running theme; a miss surfaces as a missing serial
marker (WARN/FAIL), not a crash.

## Spawn shortcuts (existing global bindings)

`ctrl-alt-n` Notepad, `ctrl-alt-s` Settings, `ctrl-alt-e` Explorer,
`ctrl-alt-t` DOS Console, `ctrl-alt-g` Linux GUI (X11), `ctrl-alt-tab` Task
View. Wayland has no global binding in the current build and its icon check
stays pending.

## Exit codes

| Code | Meaning |
|---|---|
| 0 | PASS (WARNs allowed unless markers are required) |
| 1 | Assertion failure |
| 2 | Environment/setup failure (QEMU / ISO missing) |
| 3 | SKIP (no usable disk; prerequisites not landed) |

## Known blockers / limitations

- A current-build `disk.img` is not shipped in the repository; it is produced
  by the CI `kernel-build` job. Without it the gate exits 3.
- Task View open/close and bar top/bottom may expose a dedicated shortcut in
  the final build; pass `-TaskViewKey` / `-BarToggleKey` when it does.
- PS2 relative pointer means clicks are best-effort; rely on serial markers
  for the real assertions, screenshots for visual evidence.
