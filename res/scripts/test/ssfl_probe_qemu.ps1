# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT

#Requires -Version 5.1
# ============================================================================
# res/scripts/test/ssfl_probe_qemu.ps1 - SSFL eco=1 用户态探针的无头 QEMU 回归.
#
# 与 SSFL/tests/run_probe_qemu.sh 同一套链路，Windows 侧入口：
#   1) WSL gcc 静态编译 tests/ssfl_probe.c + readelf ELF 检查（等价 CI probe job）;
#   2) 存在已暂存 ext4 测试盘时，把探针注入为盘内 /hw.elf（先备份、回读大小校验）;
#   3) Windows QEMU 无头启动 ISO + 测试盘，串口落日志;
#   4) 抓取 PROBE_SUMMARY / PROBE_FAILED / PROBE_PASS，禁止看门狗/panic/保护错误。
#
# 用法:
#   powershell -File res/scripts/test/ssfl_probe_qemu.ps1 [-Root <repo>]
#       [-Qemu <qemu.exe>] [-Disk <disk.img>] [-WaitSeconds 120]
#       [-WslDistro Ubuntu-24.04] [-HostOnly] [-NoInject] [-KeepDisk]
#
# 退出码: 0 PASS; 1 探针/致命模式失败; 2 环境缺失 (QEMU/ISO/工具链);
#         3 SKIP (缺测试盘等前置未就位).
#
# 阻塞说明（阶段一）: 本机当前没有当前版本 ext4 测试盘 disk.img，仓库不随附；
# 新 ext4 镜像在主仓 CI 由 truncate + mkfs.ext4 生成，本地禁用 mkfs.ext4 后
# 无法自行生成，GitHub 发布页也没有根镜像产物。缺盘时本脚本在注入/启动前以
# 退出码 3 SKIP，不白等 QEMU。拿到完整宿主构建暂存的 disk.img（或后续 CI 上传
# 的 artifact）后，同一条命令即可端到端跑通。本脚本不调用 mkfs.ext4。
# ============================================================================
param(
    [string]$Root = "",
    [string]$Qemu = "",
    [string]$Disk = "",
    [int]$WaitSeconds = 120,
    [string]$WslDistro = "Ubuntu-24.04",
    [switch]$HostOnly,
    [switch]$NoInject,
    [switch]$KeepDisk
)

$ErrorActionPreference = "Continue"

$root = if ($Root) { $Root }
        elseif ($env:SKYLINE_ROOT) { $env:SKYLINE_ROOT }
        else { Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) }
$qemu = if ($Qemu) { $Qemu }
        elseif ($env:SKYLINE_QEMU) { $env:SKYLINE_QEMU }
        else { "C:\Program Files\qemu\qemu-system-x86_64.exe" }

$iso = Join-Path $root "SkylineSystem-x86_64.iso"
if (-not $Disk) { $Disk = Join-Path $root "disk.img" }
$serial = Join-Path $root "ssfl_probe_serial.log"
$probeSrc = Join-Path $root (Join-Path "SSFL" "tests/ssfl_probe.c")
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

Write-Host "SSFL PROBE QEMU: root=$root"

# ---- 1) 静态编译 + ELF 检查（宿主侧） ------------------------------------
if (-not (Test-Path $probeSrc)) {
    Write-Host "FAIL: 探针源码缺失: $probeSrc"
    exit 2
}
if (-not (Wsl-Has "gcc")) {
    Write-Host "FAIL: WSL 缺少 gcc"
    exit 2
}

$wslRoot = Wsl-Path $root
$compile = Invoke-Wsl @'
set -eu
cd '__ROOT__'
gcc -nostdlib -static -no-pie -fno-stack-protector -fno-builtin -O2 `
  -I SSFL/include -o /tmp/ssfl_probe SSFL/tests/ssfl_probe.c
readelf -h /tmp/ssfl_probe | grep -q 'Type:[[:space:]]*EXEC'
if readelf -l /tmp/ssfl_probe | grep -q INTERP; then echo "BAD INTERP"; exit 1; fi
if readelf -d /tmp/ssfl_probe 2>/dev/null | grep -q NEEDED; then echo "BAD NEEDED"; exit 1; fi
echo "ELF OK"
'@.Replace('__ROOT__', $wslRoot)
Write-Host $compile.Trim()
if ($LASTEXITCODE -ne 0 -or $compile -notmatch 'ELF OK') {
    Write-Host "FAIL: 探针静态编译 / ELF 检查未通过"
    exit 1
}

if ($HostOnly) {
    Write-Host "SSFL PROBE QEMU: PASS (host-only，未启动 QEMU)"
    exit 0
}

# ---- 2) 定位测试盘；缺盘 SKIP --------------------------------------------
if (-not (Test-Path $Disk)) {
    $alt = Join-Path $root "build\disk.img"
    if (Test-Path $alt) { $Disk = $alt }
}
if (-not (Test-Path $Disk)) {
    Write-Host "SKIP: 缺当前版本 ext4 测试盘 disk.img（-Disk 指定，或先做完整宿主构建暂存 programs）。"
    Write-Host "      本地禁用 mkfs.ext4 后无法自行生成新 ext4 镜像，发布页也无根镜像产物。"
    exit 3
}
if (-not (Test-Path $iso)) {
    Write-Host "FAIL: ISO 缺失: $iso（先构建主仓 iso 目标）"
    exit 2
}
if (-not (Test-Path $qemu)) {
    Write-Host "FAIL: QEMU 缺失: $qemu"
    exit 2
}

# ---- 3) 注入探针为 /hw.elf ----------------------------------------------
if (-not $NoInject) {
    if (-not (Wsl-Has "e2ls") -or -not (Wsl-Has "e2cp") -or -not (Wsl-Has "e2rm")) {
        Write-Host "SKIP: 缺少 e2tools（e2ls/e2cp/e2rm），无法注入探针到 $Disk"
        exit 3
    }
    $wslDisk = Wsl-Path $Disk
    $backup = [System.IO.Path]::ChangeExtension($Disk, ".probe-backup.img")
    if (-not $KeepDisk) {
        Copy-Item $Disk $backup -Force
        Write-Host "备份测试盘 -> $backup"
    }
    $inject = Invoke-Wsl "e2rm '$wslDisk':/hw.elf 2>/dev/null || true; e2cp /tmp/ssfl_probe '$wslDisk':/hw.elf"
    if ($LASTEXITCODE -ne 0) {
        Write-Host "FAIL: e2cp 探针失败"
        if (-not $KeepDisk) { Copy-Item $backup $Disk -Force }
        exit 1
    }
    $readback = Invoke-Wsl "e2cp '$wslDisk':/hw.elf /tmp/_probe_readback.elf >/dev/null 2>&1 && stat -c '%s' /tmp/_probe_readback.elf"
    $srcSize = (Invoke-Wsl "stat -c '%s' /tmp/ssfl_probe").Trim()
    if ($readback.Trim() -ne $srcSize) {
        Write-Host "FAIL: 回读大小不符（源=$srcSize 镜像=$($readback.Trim())）"
        if (-not $KeepDisk) { Copy-Item $backup $Disk -Force }
        exit 1
    }
    Write-Host "注入并回读校验 OK ($srcSize B)"
} else {
    Write-Host "-NoInject: 保留盘内现有 /hw.elf"
}

# ---- 4) 无头启动 QEMU ----------------------------------------------------
Remove-Item $serial -ErrorAction SilentlyContinue
$qemuArgs = @(
    '-machine', 'q35', '-cpu', 'max', '-m', '2G', '-smp', '4',
    '-cdrom', $iso,
    '-drive', "file=$Disk,if=none,id=d0,format=raw",
    '-device', 'ide-hd,drive=d0,bus=ide.0',
    '-snapshot', '-display', 'none',
    '-serial', "file:$serial",
    '-net', 'nic', '-net', 'user', '-no-reboot'
)
$qemuBefore = @(Get-Process -Name qemu-system-x86_64 -ErrorAction SilentlyContinue |
                ForEach-Object { $_.Id })

Write-Host "SSFL PROBE QEMU: qemu=$qemu wait=${WaitSeconds}s"
$p = Start-Process $qemu -ArgumentList $qemuArgs -PassThru -WindowStyle Hidden
if (-not $p) { Write-Error "failed to start QEMU"; exit 2 }

Start-Sleep -Seconds $WaitSeconds
if (-not $p.HasExited) {
    try { $p.Kill() } catch { }
    for ($i = 0; $i -lt 5; $i++) {
        $newProcs = @(Get-Process -Name qemu-system-x86_64 -ErrorAction SilentlyContinue |
                      Where-Object { $qemuBefore -notcontains $_.Id })
        if ($newProcs.Count -eq 0) { break }
        foreach ($qp in $newProcs) { try { $qp.Kill() } catch { } }
        $p.WaitForExit(2000) | Out-Null
        Start-Sleep -Milliseconds 500
    }
}

if (-not (Test-Path $serial)) {
    Write-Host "FAIL: 未产生串口日志"
    exit 1
}
$raw = $null
for ($attempt = 0; $attempt -lt 10 -and -not $raw; $attempt++) {
    try {
        $fs = [System.IO.File]::Open($serial, [System.IO.FileMode]::Open,
                                     [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
        $sr = New-Object System.IO.StreamReader($fs)
        $raw = $sr.ReadToEnd()
        $sr.Close(); $fs.Close()
    } catch { Start-Sleep -Milliseconds 300 }
}
if (-not $raw) { Write-Host "FAIL: 串口日志为空"; exit 1 }

# ---- 5) 串口断言 ----------------------------------------------------------
function Need-Pattern([string]$pattern, [string]$label) {
    $m = Select-String -Path $serial -Pattern $pattern -ErrorAction SilentlyContinue
    if ($m) { Write-Host "PASS: $label" }
    else { Write-Host "FAIL 缺少: $label"; $script:fail = 1 }
}
function Forbid-Pattern([string]$pattern, [string]$label) {
    $m = Select-String -Path $serial -Pattern $pattern -ErrorAction SilentlyContinue
    if ($m) {
        Write-Host "FAIL 致命模式: $label"
        $m | Select-Object -First 3 | ForEach-Object { Write-Host "  $($_.Line)" }
        $script:fail = 1
    } else { Write-Host "OK   无 $label" }
}

Need-Pattern 'kernel\.ssfl\.linux ready'            'SSFL 模块就绪打点'
Need-Pattern 'boot load: [0-9]+ requested, [0-9]+ ready' '内核模块加载完成'
Need-Pattern 'PROBE_SUMMARY passed=[0-9]+'          '探针汇总打点'
Need-Pattern 'PROBE_PASS'                             '探针整体 PASS'
Forbid-Pattern 'STALL WATCHDOG'      '看门狗卡死'
Forbid-Pattern 'PANIC'              '内核 panic'
Forbid-Pattern 'General protection'  '通用保护错误'
Forbid-Pattern 'Unhandled Exception' '未处理异常'
Forbid-Pattern 'SYSTEM HALTED'       '系统停机'
Forbid-Pattern 'Segmentation fault'  '段错误'
Forbid-Pattern 'KMOD_SELFTEST FAIL'  'kmod 自检失败'

$summary = (Select-String -Path $serial -Pattern 'PROBE_SUMMARY passed=.*' -ErrorAction SilentlyContinue |
            Select-Object -Last 1).Line
$failedLine = (Select-String -Path $serial -Pattern 'PROBE_FAILED=.*' -ErrorAction SilentlyContinue |
              Select-Object -Last 1).Line
Write-Host "汇总: $summary $failedLine"

if ($fail) {
    Write-Host "---- serial.log tail ----"
    Get-Content $serial -Tail 25 -ErrorAction SilentlyContinue | ForEach-Object { Write-Host "  $_" }
    Write-Host "SSFL PROBE QEMU: FAIL"
    exit 1
}
Write-Host "SSFL PROBE QEMU: PASS"
exit 0
