# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT

#Requires -Version 5.1
# ============================================================================
# res/scripts/test/linux_gui_protocol_smoke.ps1 - X11 / Wayland 协议栈冒烟门禁.
#
# 与 linux_gui_smoke.ps1 同一套无头串口思路: 消费预构建 ISO + disk.img, 无头
# 启动 QEMU, 固定等待后终止, 断言串口日志。匹配全部 ASCII（串口负载可能是
# UTF-8）。
#
# 覆盖链路（契约 X11_WAYLAND_CONTRACT.md v1）:
#   1) 原 skygui 通道不回归: 槽 403 桥就绪、Linux 窗口挂载、两条首帧;
#   2) X11 栈: x11_server 监听 /tmp/.X11-unix/X0, 握手建窗并 PutImage 合成进
#      skygui 窗口; x11_demo 完成握手并 ready;
#   3) Wayland 栈: wayland_server 监听 /tmp/wayland-0, 注册全局、提交表面并
#      合成首帧; wayland_demo 完成握手并 ready;
#   4) 全程无 panic / fault / 看门狗。
#
# 串口关键字（与 SSFL/gui/x11、SSFL/gui/wayland 下源码打点对齐）:
#   原 skygui : [linuxgui] bridge ready / [linuxgui] window id= /
#               [linuxgui] first frame id=
#   X11 服务端: [x11srv] listening / client connected / setup sent /
#               window mapped / putimage / done
#   X11 客户端: [x11demo] connected / mapped / expose / ready / exit
#   Wayland 服务端: [wlsrv] listening / client connected / registry sent /
#               surface committed / first frame / done
#   Wayland 客户端: [wldemo] connected / globals / configured / ready / exit
#   桌面栈拉起: [linuxgui] x11 stack launched ... / wayland stack launched ...
#
# 用法:
#   powershell -File res/scripts/test/linux_gui_protocol_smoke.ps1 [-Root <repo>]
#              [-Qemu <qemu-system-x86_64.exe>] [-WaitSeconds 150]
#              [-WslDistro Ubuntu-24.04] [-HostOnly] [-AllowPending]
#
# 退出码: 0 = PASS; 1 = 断言失败; 2 = 环境缺失 (QEMU/ISO/镜像); 3 = SKIP
#   (协议二进制 / 前置接线尚未落地)。
#   -HostOnly: 只跑宿主侧检查 (镜像条目 + ABI 布局 + 打包 dry-run), 不启动 QEMU。
#   -AllowPending: 把缺失的协议打点按 WARN 处理而不是 FAIL（其它并行线尚未落地时）。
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
$serial = Join-Path $root "linux_gui_protocol_serial.log"
$fail = 0
$warn = 0

# 协议栈四个镜像内文件名（与 pack_linux_protocols.sh 对齐）。
$protoNames = @("x11_server", "x11_demo", "wayland_server", "wayland_demo")
# 协议栈四个宿主源文件（相对 SSFL/gui）。
$protoSrcs = @(
    "x11/x11_server.c",
    "x11/x11_demo.c",
    "wayland/wayland_server.c",
    "wayland/wayland_demo.c"
)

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
# Host-side checks: image entries + frozen ABI layout + packaging dry-run (no QEMU)
# ----------------------------------------------------------------------------
Write-Host "LINUXGUI PROTOCOL SMOKE: root=$root"

$presentCount = 0
if (-not (Wsl-Has "e2ls")) {
    Write-Host "WARN: WSL e2tools unavailable, in-image file check skipped"
    $warn++
} else {
    $wslDisk = Wsl-Path $disk
    $listOut = Invoke-Wsl "e2ls '$wslDisk':/ 2>/dev/null | tr -s ' \t' '\n'"
    foreach ($name in $protoNames) {
        if ($listOut -match [regex]::Escape($name)) {
            Write-Host "image contains /$name"
            $presentCount++
        } else {
            Write-Host "WARN: /$name absent from image (pack via make linux-protocols)"
            $warn++
        }
    }
}

# 宿主源文件落地情况: 只报告, 不作为硬失败（并行线交付节奏不同）。
foreach ($src in $protoSrcs) {
    $full = Join-Path $root (Join-Path "SSFL\gui" $src)
    if (Test-Path $full) {
        Write-Host "source present: SSFL/gui/$src"
    } else {
        Write-Host "WARN: source not yet landed: SSFL/gui/$src"
        $warn++
    }
}

# 宿主 ABI 布局检查: 与旧冒烟同一套 skygui ABI 冻结头校验。
Write-Host "LINUXGUI PROTOCOL SMOKE: host ABI check (CMake: skygui_abi_check)"
$abiOut = Invoke-Wsl "cd '$(Wsl-Path $root)' && cmake -S . -B build -G Ninja && cmake --build build --target skygui_abi_check && ./tests/bin/skygui_abi_check"
Write-Host $abiOut.Trim()
if ($abiOut -notmatch 'PASS') {
    Write-Host "FAIL: skygui ABI host check did not pass"
    $fail = 1
}

# 打包 dry-run: 不触碰镜像, 只验证脚本可跑且缺源时优雅跳过。
$packOut = Invoke-Wsl "bash '$(Wsl-Path $root)/res/scripts/pack_linux_protocols.sh' --dry-run"
Write-Host $packOut.Trim()
if ($LASTEXITCODE -ne 0) {
    Write-Host "FAIL: protocol packaging script dry-run exited non-zero"
    $fail = 1
}

# 四个协议二进制一个都没进镜像: 前置尚未集成, 直接 SKIP, 不启动 QEMU 白等。
if ($presentCount -eq 0) {
    Write-Host "LINUXGUI PROTOCOL SMOKE: SKIP (no protocol binary in image yet)"
    exit 3
}

if ($HostOnly) {
    if ($fail -gt 0) { Write-Host "LINUXGUI PROTOCOL SMOKE: FAIL (host only)"; exit 1 }
    Write-Host "LINUXGUI PROTOCOL SMOKE: PASS (host only, $warn warning(s))"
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

Write-Host "LINUXGUI PROTOCOL SMOKE: qemu=$qemu wait=${WaitSeconds}s"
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
    Write-Host "LINUXGUI PROTOCOL SMOKE: QEMU exited by itself (exit=$($p.ExitCode))"
}

# ---- Read serial (QEMU may still hold the file open: share read) ----
if (-not (Test-Path $serial)) {
    Write-Host "FAIL: serial.log not produced (QEMU gave no serial output)"
    Write-Host "LINUXGUI PROTOCOL SMOKE: FAIL"; exit 1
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
if (-not $raw) { Write-Host "FAIL: serial.log is empty"; Write-Host "LINUXGUI PROTOCOL SMOKE: FAIL"; exit 1 }

$lineCount = ($raw -split "`n" | Measure-Object -Line).Lines
Write-Host "LINUXGUI PROTOCOL SMOKE: serial.log $lineCount lines"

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

# ---- (A) 原 skygui 通道不回归 ----
$bridge = Select-String -Path $serial -Pattern '\[linuxgui\] bridge ready' -ErrorAction SilentlyContinue
Report "A1) [linuxgui] bridge ready" ([bool]$bridge) 'bridge ready' $false $true

$window = Select-String -Path $serial -Pattern '\[linuxgui\] window id=' -ErrorAction SilentlyContinue
Report "A2) [linuxgui] window id= (Linux window attached)" ([bool]$window) 'window id=' $false $true

$titleX11 = Select-String -Path $serial -Pattern 'X11 - x11_demo' -SimpleMatch -ErrorAction SilentlyContinue
Report "A3) window title 'X11 - x11_demo'" ([bool]$titleX11) 'X11 - x11_demo' $true $true

$titleWl = Select-String -Path $serial -Pattern 'Wayland - wayland_demo' -SimpleMatch -ErrorAction SilentlyContinue
Report "A4) window title 'Wayland - wayland_demo'" ([bool]$titleWl) 'Wayland - wayland_demo' $true $true

$frameMatches = @(Select-String -Path $serial -Pattern '\[linuxgui\] first frame id=' -ErrorAction SilentlyContinue)
Report "A5) at least two [linuxgui] first frame (X11 + Wayland)" ($frameMatches.Count -ge 2) 'first frame id=' $false $true

# ---- (B) X11 栈 ----
$b1 = Select-String -Path $serial -Pattern '\[x11srv\] listening' -ErrorAction SilentlyContinue
Report "B1) [x11srv] listening" ([bool]$b1) 'x11srv] listening' $false $true

$b2 = Select-String -Path $serial -Pattern '\[x11srv\] client connected' -ErrorAction SilentlyContinue
Report "B2) [x11srv] client connected" ([bool]$b2) 'x11srv] client connected' $false $true

$b3 = Select-String -Path $serial -Pattern '\[x11srv\] setup sent' -ErrorAction SilentlyContinue
Report "B3) [x11srv] setup sent" ([bool]$b3) 'x11srv] setup sent' $false $true

$b4 = Select-String -Path $serial -Pattern '\[x11srv\] window mapped' -ErrorAction SilentlyContinue
Report "B4) [x11srv] window mapped" ([bool]$b4) 'x11srv] window mapped' $false $true

$b5 = Select-String -Path $serial -Pattern '\[x11srv\] putimage' -ErrorAction SilentlyContinue
Report "B5) [x11srv] putimage" ([bool]$b5) 'x11srv] putimage' $false $true

$b6 = Select-String -Path $serial -Pattern '\[x11demo\] ready' -ErrorAction SilentlyContinue
Report "B6) [x11demo] ready" ([bool]$b6) 'x11demo] ready' $false $true

# ---- (C) Wayland 栈 ----
$c1 = Select-String -Path $serial -Pattern '\[wlsrv\] listening' -ErrorAction SilentlyContinue
Report "C1) [wlsrv] listening" ([bool]$c1) 'wlsrv] listening' $false $true

$c2 = Select-String -Path $serial -Pattern '\[wlsrv\] client connected' -ErrorAction SilentlyContinue
Report "C2) [wlsrv] client connected" ([bool]$c2) 'wlsrv] client connected' $false $true

$c3 = Select-String -Path $serial -Pattern '\[wlsrv\] registry sent' -ErrorAction SilentlyContinue
Report "C3) [wlsrv] registry sent" ([bool]$c3) 'wlsrv] registry sent' $false $true

$c4 = Select-String -Path $serial -Pattern '\[wlsrv\] surface committed' -ErrorAction SilentlyContinue
Report "C4) [wlsrv] surface committed" ([bool]$c4) 'wlsrv] surface committed' $false $true

$c5 = Select-String -Path $serial -Pattern '\[wlsrv\] first frame' -ErrorAction SilentlyContinue
Report "C5) [wlsrv] first frame" ([bool]$c5) 'wlsrv] first frame' $false $true

$c6 = Select-String -Path $serial -Pattern '\[wldemo\] ready' -ErrorAction SilentlyContinue
Report "C6) [wldemo] ready" ([bool]$c6) 'wldemo] ready' $false $true

# ---- (D) 无崩溃 / panic ----
$bad = Select-String -Path $serial -Pattern 'Exception|Panic|Kernel crash|General protection|SMASHING|STALL WATCHDOG|SYSTEM HALTED|Segmentation fault|#GP|GPF' -ErrorAction SilentlyContinue |
    Where-Object { $_.Line -notmatch '\[hw\] msr_safe:' }
if ($bad) {
    Write-Host "FAIL: (D) crash/panic keyword found in serial.log"
    $bad | Select-Object -First 3 | ForEach-Object { Write-Host "  $($_.Line)" }
    $fail = 1
} else {
    Write-Host "PASS: (D) no crash/panic keywords"
}

# ---- 记录额外打点备查（不参与断言） ----
Write-Host "---- protocol serial markers (info) ----"
$infoLines = Select-String -Path $serial -Pattern '\[x11srv\]|\[x11demo\]|\[wlsrv\]|\[wldemo\]|\[linuxgui\]' -ErrorAction SilentlyContinue
if ($infoLines) { $infoLines | Select-Object -First 40 | ForEach-Object { Write-Host "  $($_.Line)" } }
else { Write-Host "  (no protocol markers)" }

if ($fail) {
    Write-Host "---- serial.log tail ----"
    Get-Content $serial -Tail 25 -ErrorAction SilentlyContinue | ForEach-Object { Write-Host "  $_" }
    Write-Host "LINUXGUI PROTOCOL SMOKE: FAIL"
    exit 1
}

Write-Host "LINUXGUI PROTOCOL SMOKE: PASS ($warn warning(s))"
exit 0
