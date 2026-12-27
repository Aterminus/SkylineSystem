# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT

#Requires -Version 5.1
# ============================================================================
# res/scripts/test/linux_gui_smoke.ps1 - skygui Linux GUI desktop window smoke gate.
#
# Same headless serial approach as kmod_smoke.ps1: consume the prebuilt ISO +
# disk.img, boot QEMU headless, wait a fixed time, terminate, assert the serial
# log. All matching is ASCII-only on purpose (serial payload may be UTF-8).
#
# Covered chain (see lib/include/graphic/skygui_abi.h):
#   1) desktop boots and spawns /mp/linuxgui_demo via slot 402 tool_id=1;
#   2) SSFL-native bridge slot 403 PING becomes ready;
#   3) bridge ENUM hands the Linux window to the desktop WM for mounting;
#   4) the eco=1 client runs and prints [linuxgui] demo start.
#
# Serial markers (aligned with programs/desktop/synthesizer/linux_gui.cpp and
# SSFL/gui/linux_gui_demo.c):
#   [linuxgui] demo launch rc=<n>      spawn failed (rc<0)
#   [linuxgui] demo launched pid=<n>  demo process spawned via 402 (pid>0)
#   [linuxgui] bridge ready            403 bridge PING passed
#   [linuxgui] bridge not ready rc=<n> 403 bridge not exported yet
#   [linuxgui] enum rc=<n>             ENUM return value
#   [linuxgui] window id=<n> pid=<n>   Linux window mounted by desktop WM
#   [linuxgui] demo start              client-side start marker
#   [linuxgui] demo exit               client-side exit marker
#
# Usage:
#   powershell -File res/scripts/test/linux_gui_smoke.ps1 [-Root <repo>]
#              [-Qemu <qemu-system-x86_64.exe>] [-WaitSeconds 150]
#              [-WslDistro Ubuntu-24.04] [-HostOnly] [-AllowPending]
#
# Exit codes: 0 = PASS; 1 = assertion failed; 2 = env missing; 3 = SKIP (the
#   demo artifact / prerequisites have not landed yet).
#   -HostOnly: run host-side checks only (ABI layout + packaging dry-run),
#              do not start QEMU.
#   -AllowPending: treat missing bridge/window markers as WARN instead of FAIL
#              while the other work streams are still landing.
# ============================================================================
param(
    [string]$Root = "",
    [string]$Qemu = "",
    [int]$WaitSeconds = 150,
    [string]$WslDistro = "Ubuntu-24.04",
    [switch]$HostOnly,
    [switch]$AllowPending
)

$ErrorActionPreference = "Continue"

# ---- Path resolution: explicit args > env vars > repo root from script path ----
$root = if ($Root) { $Root }
        elseif ($env:SKYLINE_ROOT) { $env:SKYLINE_ROOT }
        else { Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) }
$qemu = if ($Qemu) { $Qemu }
        elseif ($env:SKYLINE_QEMU) { $env:SKYLINE_QEMU }
        else { "C:\Program Files\qemu\qemu-system-x86_64.exe" }

$iso = Join-Path $root "SkylineSystem-x86_64.iso"
$disk = Join-Path $root "disk.img"
$serial = Join-Path $root "linux_gui_serial.log"
$fail = 0
$warn = 0

function Wsl-Path([string]$winPath) {
    if ($winPath -match '^([A-Za-z]):\\(.*)$') {
        $drive = $Matches[1].ToLower()
        $rest = $Matches[2] -replace '\\', '/'
        return "/mnt/$drive/$rest"
    }
    return $winPath -replace '\\', '/'
}

function Invoke-Wsl([string]$bashCommand) {
    $out = & wsl.exe -d $WslDistro -e bash -lc $bashCommand 2>&1
    return ($out | Out-String)
}

function Wsl-Has([string]$tool) {
    $out = Invoke-Wsl "command -v $tool"
    return ($out -match $tool)
}

# ----------------------------------------------------------------------------
# Host-side checks: frozen ABI layout + packaging script dry-run (no QEMU)
# ----------------------------------------------------------------------------
Write-Host "LINUXGUI SMOKE: root=$root"

if (-not (Wsl-Has "e2ls")) {
    Write-Host "WARN: WSL e2tools unavailable, in-image file check skipped"
    $warn++
} else {
    $wslDisk = Wsl-Path $disk
    $listOut = Invoke-Wsl "e2ls '$wslDisk':/ 2>/dev/null | tr -s ' \t' '\n'"
    # Substring match on purpose: Out-String joins lines with CRLF, so an
    # anchored ^...$ regex would miss the trailing \r.
    $hasDemo = ($listOut -match 'linuxgui_demo')
    $hasLd = ($listOut -match 'linux_ld\.so')
    if (-not $hasDemo) {
        Write-Host "SKIP: /mp/linuxgui_demo absent from image (pack it via make linuxgui-demo)"
        Write-Host "LINUXGUI SMOKE: SKIP"
        exit 3
    }
    Write-Host "LINUXGUI SMOKE: image contains linuxgui_demo"
    if (-not $hasLd) {
        Write-Host "WARN: linux_ld.so absent from image, dynamic ELF cannot be launched"
        $warn++
    }
}

# Host ABI layout check: build tests/skygui/abi_check and run it.
Write-Host "LINUXGUI SMOKE: host ABI check (CMake: skygui_abi_check)"
$abiOut = Invoke-Wsl "cd '$(Wsl-Path $root)' && cmake -S . -B build -G Ninja && cmake --build build --target skygui_abi_check && ./tests/bin/skygui_abi_check"
Write-Host $abiOut.Trim()
if ($abiOut -notmatch 'PASS') {
    Write-Host "FAIL: skygui ABI host check did not pass"
    $fail = 1
}

# Packaging dry-run: do not touch the image; only verify the script runs and
# skips gracefully when the source ELF is missing.
$packOut = Invoke-Wsl "bash '$(Wsl-Path $root)/res/scripts/pack_linuxgui_demo.sh' --dry-run"
Write-Host $packOut.Trim()
if ($LASTEXITCODE -ne 0) {
    Write-Host "FAIL: packaging script dry-run exited non-zero"
    $fail = 1
}

if ($HostOnly) {
    if ($fail -gt 0) { Write-Host "LINUXGUI SMOKE: FAIL (host only)"; exit 1 }
    Write-Host "LINUXGUI SMOKE: PASS (host only, $warn warning(s))"
    exit 0
}

# ----------------------------------------------------------------------------
# Headless QEMU boot
# ----------------------------------------------------------------------------
if (-not (Test-Path $qemu)) { Write-Error "QEMU not found: $qemu"; exit 2 }
if (-not (Test-Path $iso)) { Write-Error "ISO not found, build it first: $iso"; exit 2 }
if (-not (Test-Path $disk)) { Write-Error "disk.img not found: $disk"; exit 2 }

Remove-Item $serial -ErrorAction SilentlyContinue

$qemuArgs = @(
    '-M', 'q35', '-cpu', 'max',
    '-cdrom', $iso,
    '-m', '2G', '-smp', '4',
    '-serial', "file:$serial",
    '-display', 'none',
    '-drive', "file=$disk,if=none,id=d0",
    '-device', 'ide-hd,drive=d0,bus=ide.0',
    '-no-reboot'
)
$qemuBefore = @(Get-Process -Name qemu-system-x86_64 -ErrorAction SilentlyContinue |
                ForEach-Object { $_.Id })

Write-Host "LINUXGUI SMOKE: qemu=$qemu wait=${WaitSeconds}s"
$p = Start-Process $qemu -ArgumentList $qemuArgs -PassThru -WindowStyle Hidden
if (-not $p) { Write-Error "failed to start QEMU"; exit 2 }

Start-Sleep -Seconds $WaitSeconds
if (-not $p.HasExited) {
    try { $p.Kill() } catch { }
    for ($attempt = 0; $attempt -lt 5; $attempt++) {
        $newProcs = @(Get-Process -Name qemu-system-x86_64 -ErrorAction SilentlyContinue |
                      Where-Object { $qemuBefore -notcontains $_.Id })
        if ($newProcs.Count -eq 0) { break }
        foreach ($qp in $newProcs) { try { $qp.Kill() } catch { } }
        $p.WaitForExit(2000) | Out-Null
        Start-Sleep -Milliseconds 500
    }
    $left = @(Get-Process -Name qemu-system-x86_64 -ErrorAction SilentlyContinue |
              Where-Object { $qemuBefore -notcontains $_.Id })
    if ($left.Count -gt 0) {
        foreach ($qp in $left) { & taskkill /F /PID $qp.Id 2>$null | Out-Null }
        Start-Sleep -Milliseconds 500
    }
    Start-Sleep -Milliseconds 300
} else {
    Write-Host "LINUXGUI SMOKE: QEMU exited by itself (exit=$($p.ExitCode))"
}

# ---- Read serial (QEMU may still hold the file open: share read) ----
if (-not (Test-Path $serial)) {
    Write-Host "FAIL: serial.log not produced (QEMU gave no serial output)"
    Write-Host "LINUXGUI SMOKE: FAIL"; exit 1
}
$raw = $null
for ($attempt = 0; $attempt -lt 10 -and -not $raw; $attempt++) {
    try {
        $fs = [System.IO.File]::Open($serial, [System.IO.FileMode]::Open,
                                     [System.IO.FileAccess]::Read,
                                     [System.IO.FileShare]::ReadWrite)
        $sr = New-Object System.IO.StreamReader($fs)
        $raw = $sr.ReadToEnd()
        $sr.Close(); $fs.Close()
    } catch { Start-Sleep -Milliseconds 300 }
}
if (-not $raw) { Write-Host "FAIL: serial.log is empty"; Write-Host "LINUXGUI SMOKE: FAIL"; exit 1 }

$lineCount = ($raw -split "`n" | Measure-Object -Line).Lines
Write-Host "LINUXGUI SMOKE: serial.log $lineCount lines"

function Last-Match([string]$pattern, [bool]$simple) {
    if ($simple) {
        $m = Select-String -Path $serial -Pattern $pattern -SimpleMatch -ErrorAction SilentlyContinue
    } else {
        $m = Select-String -Path $serial -Pattern $pattern -ErrorAction SilentlyContinue
    }
    if ($m) { return ($m | Select-Object -Last 1).Line }
    return $null
}

function Report([string]$name, [bool]$ok, [string]$pattern, [bool]$simple, [bool]$pending) {
    if ($ok) {
        Write-Host "PASS: $name"
    } elseif ($pending -and $AllowPending) {
        Write-Host "WARN: $name (pending; -AllowPending)"; $script:warn++
    } else {
        Write-Host "FAIL: $name"
        $last = Last-Match $pattern $simple
        if ($last) { Write-Host "  last match: $last" }
        $script:fail = 1
    }
}

# ---- (a) existing boot behaviour preserved: desktop process came up ----
$desktop = Select-String -Path $serial -Pattern 'desktop PROCESS' -SimpleMatch -ErrorAction SilentlyContinue
Report "(a) desktop PROCESS preserved" ([bool]$desktop) 'desktop' $true $false

# ---- (b) demo spawned via 402 tool_id=1 ----
$launched = Select-String -Path $serial -Pattern '\[linuxgui\] demo launched pid=' -ErrorAction SilentlyContinue
$launchFail = Select-String -Path $serial -Pattern '\[linuxgui\] demo launch rc=-' -ErrorAction SilentlyContinue
$bOk = [bool]$launched -and -not [bool]$launchFail
Report "(b) demo spawned (402 tool_id=1, launched pid>0)" $bOk 'demo launch rc=-' $false $true

# ---- (c) 403 native bridge PING ready ----
$bridge = Select-String -Path $serial -Pattern '\[linuxgui\] bridge ready' -ErrorAction SilentlyContinue
Report "(c) native bridge 403 PING ready" ([bool]$bridge) 'bridge not ready' $false $true

# ---- (d) Linux window mounted by desktop WM ----
$window = Select-String -Path $serial -Pattern '\[linuxgui\] window id=' -ErrorAction SilentlyContinue
Report "(d) Linux window attached to desktop WM" ([bool]$window) 'window id=' $false $true

# ---- (e) client-side start marker ----
$client = Select-String -Path $serial -Pattern '\[linuxgui\] demo start' -ErrorAction SilentlyContinue
Report "(e) client [linuxgui] demo start" ([bool]$client) 'demo start' $false $true

# ---- (e2) first committed frame mirrored into desktop surface ----
$frame = Select-String -Path $serial -Pattern '\[linuxgui\] first frame id=' -ErrorAction SilentlyContinue
Report "(e2) first Linux frame mirrored into desktop" ([bool]$frame) 'first frame id=' $false $true

# ---- (f) no crash / panic ----
$bad = Select-String -Path $serial -Pattern 'Exception|Panic|Kernel crash|General protection|SMASHING|STALL WATCHDOG|SYSTEM HALTED' -ErrorAction SilentlyContinue
if ($bad) {
    Write-Host "FAIL: (f) crash/panic keyword found in serial.log"
    $bad | Select-Object -First 3 | ForEach-Object { Write-Host "  $($_.Line)" }
    $fail = 1
} else {
    Write-Host "PASS: (f) no crash/panic keywords"
}

# ---- Keep the [linuxgui] markers for the record ----
Write-Host "---- [linuxgui] serial markers ----"
$guiLines = Select-String -Path $serial -Pattern '\[linuxgui\]' -ErrorAction SilentlyContinue
if ($guiLines) { $guiLines | Select-Object -First 20 | ForEach-Object { Write-Host "  $($_.Line)" } }
else { Write-Host "  (no [linuxgui] markers)" }

if ($fail) {
    Write-Host "---- serial.log tail ----"
    Get-Content $serial -Tail 25 -ErrorAction SilentlyContinue | ForEach-Object { Write-Host "  $_" }
    Write-Host "LINUXGUI SMOKE: FAIL"
    exit 1
}

Write-Host "LINUXGUI SMOKE: PASS ($warn warning(s))"
exit 0
