# SPDX-FileCopyrightText: 2026 Yo-yo-ooo
# SPDX-License-Identifier: MIT

#Requires -Version 5.1
# ============================================================================
# res/scripts/test/desktop_shell_rework_smoke.ps1
#   Headless QEMU smoke gate for the desktop shell rework stream (parallel
#   feature work):
#
#     A) Icon labels for unregistered programs: on the taskbar / Dock pill
#        slot short_label(title) is shown: first the existing first_word rules
#        (whole-title alias, path strip, separator + camelCase split, brand
#        prefix strip), then the first word's first 3 ASCII alphanumeric chars
#        (case preserved); <=3 chars verbatim; non-ASCII/invalid fallback "?".
#        Coverage matrix: Notepad / Settings / Explorer / Console / X11 /
#        Wayland.
#     B) Taskbar / bottom-bar pills: mouse drag reorder, bar moved top/bottom,
#        no mis-tap on plain click, drag order persisted, theme compatibility.
#     C) Win11-style Task View: taskbar button + shortcut open, grid of
#        thumbnails with titles / close buttons / focus interaction, Esc or
#        button click closes, window add/remove refreshes the grid.
#
# LOGIN GATE
#   The desktop boots straight into the default account: there is no login
#   card and no password submit. After the desktop-ready marker the script
#   waits for `[desktop] autologin user=<name> uid=<uid>`, asserts the legacy
#   `[desktop] login ok` submit path never printed, and takes the first
#   post-autologin desktop frame as 01_desktop.ppm.
#
# FLOW
#   1) resolve QEMU / ISO / disk / output dir; locate an existing disk.img
#      (this script never runs mkfs.ext4 and never writes the original disk);
#   2) prepare a disposable disk: default copies the original image into the
#      output work dir and attaches the copy; -ReadOnlyDisk attaches the
#      original read-only instead;
#   3) boot QEMU headless (serial file + HMP telnet monitor + screendump),
#      wait for the desktop-ready serial marker, then the autologin marker;
#      grab the initial frame;
#   4) drive the session through HMP: sendkey spawn shortcuts, mouse_move /
#      mouse_button for clicks and drags, screendump after every step;
#   5) assert the agreed serial markers (regex overridable via -MarkerOverrides);
#      collect PASS / WARN / FAIL and dump the evidence screenshots.
#
# SERIAL MARKERS (defaults; override whole regex per name through
# -MarkerOverrides @{ '<name>' = '<regex>' }):
#   autologin          [desktop] autologin user=<name> uid=<uid>
#   appicon            [appicon] label title=<title> word=<word>
#   drag_begin         [shell] drag begin
#   reorder            [shell] reorder id=<n> from=<a> to=<b>
#   bar_pos            [shell] bar_pos=<top|bottom> saved
#   taskview_open     [taskview] open n=<n>
#   taskview_focus    [taskview] focus title=<title>
#   taskview_close_win [taskview] close_window title=<title>
#   taskview_close    [taskview] close reason=<reason>
#
# COORDINATE BASIS
#   The guest pointer is a PS2 relative mouse (programs/desktop/main.cpp reads
#   the PS2 state page); HMP `mouse_move <dx> <dy>` is therefore relative.
#   Geometry defaults to 1280x800 and is re-probed from the first PPM header
#   (cols/rows). Positions are fractions of the framebuffer so they adapt to
#   other resolutions:
#     bottom-bar pill row y  = H - barH/2            (barH fallback 36 px)
#     pill 1 center x        = W * 0.12
#     pill 2 center x        = W * 0.24
#     Task View button x/y  = W - 30, H - barH/2
#     card 1 center          = W * 0.22, H * 0.42
#     card close button      = card center + (cardW/2 - 10, -cardH/2 + 10)
#   Exact hit boxes depend on the running theme; misses show up as a missing
#   serial marker and are reported as WARN/FAIL, not as a hard crash.
#
# USAGE
#   powershell -File res/scripts/test/desktop_shell_rework_smoke.ps1
#       [-Root <repo>] [-Qemu <qemu-system-x86_64.exe>] [-Iso <path>]
#       [-DiskImage <disk.img>] [-KernelDir <dir>] [-OutDir <dir>]
#       [-WaitSeconds 90] [-ActionWaitSeconds 12] [-MonitorPort 0]
#       [-SnapshotFormat ppm|png] [-ReadOnlyDisk] [-DryRun]
#       [-AllowPending] [-RequireMarkers] [-TaskViewKey ctrl-alt-tab]
#       [-BarToggleKey <sendkey>] [-MarkerOverrides "name=regex;name=regex"]
#
# EXIT CODES: 0 = PASS (WARNs allowed unless -RequireMarkers),
#             1 = assertion failure,
#             2 = environment/setup failure (QEMU / ISO missing),
#             3 = SKIP (no usable disk image; prerequisites not landed).
#
# NOTES: no Python dependency; pure PowerShell + QEMU HMP. Existing smoke
# gates reused for patterns: linux_gui_smoke.ps1, ssfl_probe_qemu.ps1,
# desktop_features_smoke.ps1, qemu_smoke.sh.
# ============================================================================
param(
    [string]$Root = "",
    [string]$Qemu = "",
    [string]$Iso = "",
    [string]$DiskImage = "",
    [string]$KernelDir = "",
    [string]$OutDir = "",
    [int]$WaitSeconds = 90,
    [int]$ActionWaitSeconds = 12,
    [int]$MonitorPort = 0,
    [ValidateSet('ppm', 'png')]
    [string]$SnapshotFormat = "ppm",
    [switch]$ReadOnlyDisk,
    [switch]$DryRun,
    [switch]$AllowPending,
    [switch]$RequireMarkers,
    [string]$TaskViewKey = "ctrl-alt-tab",
    [string]$BarToggleKey = "",
    [string]$MarkerOverrides = ""
)

$ErrorActionPreference = "Continue"
$script:FailCount = 0
$script:WarnCount = 0
$script:PassCount = 0

# ----------------------------------------------------------------------------
# Path resolution
# ----------------------------------------------------------------------------
$scriptDir = $PSScriptRoot
if (-not $scriptDir) { $scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path }
$root = if ($Root) { $Root }
        elseif ($env:SKYLINE_ROOT) { $env:SKYLINE_ROOT }
        else { Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $scriptDir)) }
try { $root = [System.IO.Path]::GetFullPath($root) } catch { }

$qemu = if ($Qemu) { $Qemu }
        elseif ($env:SKYLINE_QEMU) { $env:SKYLINE_QEMU }
        else { "C:\Program Files\qemu\qemu-system-x86_64.exe" }

$isoPath = if ($Iso) { $Iso } else { Join-Path $root "SkylineSystem-x86_64.iso" }
try { $isoPath = [System.IO.Path]::GetFullPath($isoPath) } catch { }

$outDir = if ($OutDir) { $OutDir } else { Join-Path $root "test-results\desktop_shell_rework" }
try { $outDir = [System.IO.Path]::GetFullPath($outDir) } catch { }
$workDir = Join-Path $outDir "work"
$shotDir = Join-Path $outDir "shots"
$serialPath = Join-Path $outDir "serial.log"

# ----------------------------------------------------------------------------
# Marker table (default regexes; -MarkerOverrides replaces the whole pattern)
# ----------------------------------------------------------------------------
$script:Markers = [ordered]@{
    'autologin'          = '\[desktop\]\s+autologin\s+user=(?<user>\S+)\s+uid=(?<uid>\d+)'
    'appicon'            = '\[appicon\]\s+label\s+title=(?<title>.+?)\s+word=(?<word>\S+)'
    'drag_begin'         = '\[shell\]\s+drag\s+begin'
    'reorder'            = '\[shell\]\s+reorder\s+id=(?<id>\d+)\s+from=(?<from>\d+)\s+to=(?<to>\d+)'
    'bar_pos'            = '\[shell\]\s+bar_pos=(?<pos>top|bottom)\s+saved'
    'taskview_open'      = '\[taskview\]\s+open\s+n=(?<n>\d+)'
    'taskview_focus'     = '\[taskview\]\s+focus\s+title=(?<title>.+)'
    'taskview_close_win' = '\[taskview\]\s+close_window\s+title=(?<title>.+)'
    'taskview_close'     = '\[taskview\]\s+close\s+reason=(?<reason>\S+)'
}
if ($MarkerOverrides) {
    foreach ($entry in ($MarkerOverrides -split ';')) {
        if (-not $entry.Trim()) { continue }
        $eq = $entry.IndexOf('=')
        if ($eq -le 0) { Write-Host "WARN: bad -MarkerOverrides entry '$entry' (want name=regex)"; continue }
        $ovKey = $entry.Substring(0, $eq).Trim()
        $ovPat = $entry.Substring($eq + 1).Trim()
        if ($script:Markers.Contains($ovKey)) { $script:Markers[$ovKey] = $ovPat }
        else { Write-Host "WARN: unknown marker override name '$ovKey' (ignored)" }
    }
}

# App spawn shortcut map (global Ctrl+Alt bindings, programs/desktop/main.cpp):
#   n Notepad, s Settings, e Explorer, t DOS Console, g Linux GUI (X11).
# Wayland has no global key in the current build; its icon check stays pending.
$script:AppSpawn = [ordered]@{
    'Notepad'  = 'ctrl-alt-n'
    'Settings' = 'ctrl-alt-s'
    'Explorer' = 'ctrl-alt-e'
    'Console'  = 'ctrl-alt-t'
    'X11'      = 'ctrl-alt-g'
}

# ============================================================================
# Shared helpers
# ============================================================================
function Write-Step { param([string]$Text) Write-Host ("STEP: " + $Text) }
function Info { param([string]$Text) Write-Host ("      " + $Text) }

# Mirrors programs/desktop/sky_app_label.cpp short_label(): first the
# first_word rules (whole-title alias, path strip, separator + camelCase
# split, ASCII-only tokens, brand-prefix strip), then keep the first 3 ASCII
# alphanumeric chars of that word (case preserved); <=3 chars verbatim;
# non-ASCII / invalid fallback "?".
function Get-AppIconExpectedWord {
    param([string]$Title)
    if (-not $Title) { return '?' }

    # 1) explicit alias: case-insensitive whole-string match. The alias word
    #    still goes through the same <=3-char / first-3-alnum short_label step.
    $aliasMap = @{ 'skyline console' = 'Console' }
    $low = $Title.Trim().ToLowerInvariant()
    if ($aliasMap.ContainsKey($low)) {
        $first = $aliasMap[$low]
    } else {
        # 2) path strip: keep the last segment after '/' or '\'.
        $base = $Title
        $lastSlash = [Math]::Max($base.LastIndexOf('/'), $base.LastIndexOf('\'))
        if ($lastSlash -ge 0) { $base = $base.Substring($lastSlash + 1) }

        # 3) separator split; track ASCII per token.
        $words = New-Object System.Collections.ArrayList
        $tokens = @($base -split '[\s\-_\./\\:]+' | Where-Object { $_ -ne '' })
        foreach ($tok in $tokens) {
            $isAscii = ($tok -cmatch '^[\x00-\x7F]+$')
            # 4) camelCase / PascalCase split inside the token: lower->upper, or
            #    upper->lower after a run of uppercase (HTTPClient -> HTTP | Client).
            $camel = [regex]::Split($tok, '(?<=[a-z])(?=[A-Z])|(?<=[A-Z])(?=[A-Z][a-z])')
            foreach ($seg in $camel) {
                if ($seg -ne '') { [void]$words.Add([pscustomobject]@{ Text = $seg; Ascii = $isAscii }) }
            }
        }

        # 5) brand-prefix strip: multi-word and first ASCII word is a brand ->
        #    skip to the second word; non-ASCII words are skipped entirely.
        $brands = @('skyline', 'sky', 'system', 'os', 'app', 'application')
        $pick = -1
        for ($i = 0; $i -lt $words.Count; $i++) {
            if (-not $words[$i].Ascii) { continue }
            if ($i -eq 0) { $pick = $i; continue }
            if ($i -eq 1 -and $words[0].Ascii) {
                $firstLow = $words[0].Text.ToLowerInvariant()
                if ($brands -contains $firstLow) { $pick = $i } else { $pick = 0 }
                break
            }
            $pick = $i
            break
        }
        if ($pick -lt 0) { return '?' }
        $first = $words[$pick].Text
    }

    # 6) short_label: <=3 chars verbatim; else first 3 ASCII alphanumeric chars
    #    (case preserved), no ellipsis; no alnum at all -> fallback "?".
    if ($first.Length -le 3) { return $first }
    $alnum = [regex]::Matches($first, '[A-Za-z0-9]')
    if ($alnum.Count -eq 0) { return '?' }
    $keep = [Math]::Min(3, $alnum.Count)
    $sb = ""
    for ($i = 0; $i -lt $keep; $i++) { $sb += $alnum[$i].Value }
    return $sb
}

function Report {
    param([string]$Name, [bool]$Ok, [string]$Detail = "")
    if ($Ok) {
        $script:PassCount++
        Write-Host ("PASS: " + $Name)
    } elseif ($AllowPending -and -not $RequireMarkers) {
        $script:WarnCount++
        Write-Host ("WARN: " + $Name + " (pending; -AllowPending)")
    } else {
        $script:FailCount++
        Write-Host ("FAIL: " + $Name)
    }
    if ($Detail) { Info $Detail }
}

function Get-FreeTcpPort {
    $listener = $null
    try {
        $listener = New-Object System.Net.Sockets.TcpListener([System.Net.IPAddress]::Loopback, 0)
        $listener.Start()
        $port = [int]$listener.LocalEndpoint.Port
        $listener.Stop()
        if ($port -gt 0) { return $port }
    } catch {
        if ($listener) { try { $listener.Stop() } catch { } }
    }
    return 4444
}

function Get-QemuProcessIds {
    try {
        return @(Get-Process -Name qemu-system-x86_64 -ErrorAction SilentlyContinue | ForEach-Object { [int]$_.Id })
    } catch { return @() }
}

function Stop-QemuProcesses {
    param([int[]]$Before, $Proc)
    if ($Proc) {
        try { if (-not $Proc.HasExited) { $Proc.Kill(); [void]$Proc.WaitForExit(3000) } } catch { }
    }
    for ($attempt = 1; $attempt -le 6; $attempt++) {
        $newProcs = @(Get-QemuProcessIds | Where-Object { $Before -notcontains $_ })
        if ($newProcs.Count -eq 0) { return $true }
        foreach ($qpid in $newProcs) {
            try { $qp = Get-Process -Id $qpid -ErrorAction SilentlyContinue; if ($qp) { $qp.Kill() } } catch { }
        }
        if ($Proc) { try { [void]$Proc.WaitForExit(1500) } catch { } }
        Start-Sleep -Milliseconds 500
    }
    $left = @(Get-QemuProcessIds | Where-Object { $Before -notcontains $_ })
    foreach ($qpid in $left) { try { & taskkill /F /PID $qpid 2>$null | Out-Null } catch { } }
    if ($left.Count -gt 0) { Start-Sleep -Milliseconds 600 }
    return (@(Get-QemuProcessIds | Where-Object { $Before -notcontains $_ }).Count -eq 0)
}

function Format-MonitorText {
    param([string]$Text)
    if (-not $Text) { return "<empty>" }
    $clean = $Text -replace '[^\x20-\x7E\r\n]', ' '
    $clean = $clean -replace '\s+', ' '
    $clean = $clean.Trim()
    if ($clean.Length -gt 300) { $clean = $clean.Substring(0, 300) + "..." }
    return $clean
}

function Read-MonitorUntil {
    param([System.Net.Sockets.NetworkStream]$Stream, [string]$Token, [int]$TimeoutMs)
    $buffer = New-Object byte[] 4096
    $sb = New-Object System.Text.StringBuilder
    $deadline = [DateTime]::UtcNow.AddMilliseconds($TimeoutMs)
    while ([DateTime]::UtcNow -lt $deadline) {
        $read = -1
        try {
            if ($Stream.DataAvailable) { $read = [int]$Stream.Read($buffer, 0, $buffer.Length) }
        } catch { break }
        if ($read -gt 0) {
            [void]$sb.Append([System.Text.Encoding]::ASCII.GetString($buffer, 0, $read))
            if ($sb.ToString().Contains($Token)) { break }
        } elseif ($read -eq 0) { break } else { Start-Sleep -Milliseconds 80 }
    }
    return $sb.ToString()
}

function Open-MonitorSession {
    param([string]$HostName = '127.0.0.1', [int]$Port, [int]$TimeoutMs = 15000)
    $result = [pscustomobject]@{ Ok = $false; Error = ""; Client = $null; Stream = $null }
    $lastError = ""
    for ($attempt = 1; $attempt -le 6; $attempt++) {
        $candidate = $null
        try {
            $candidate = New-Object System.Net.Sockets.TcpClient
            $iar = $candidate.BeginConnect($HostName, $Port, $null, $null)
            if (-not $iar.AsyncWaitHandle.WaitOne(3000)) { throw "connect timed out" }
            $candidate.EndConnect($iar)
            $stream = $candidate.GetStream()
            $banner = Read-MonitorUntil -Stream $stream -Token '(qemu)' -TimeoutMs $TimeoutMs
            if (-not $banner.Contains('(qemu)')) {
                $lastError = ("no monitor prompt (output: {0})" -f (Format-MonitorText $banner))
                try { $candidate.Close() } catch { }
                Start-Sleep -Milliseconds 600
                continue
            }
            $result.Ok = $true; $result.Client = $candidate; $result.Stream = $stream
            return $result
        } catch {
            $lastError = $_.Exception.Message
            if ($candidate) { try { $candidate.Close() } catch { } }
            Start-Sleep -Milliseconds 600
        }
    }
    $result.Error = ("cannot open HMP monitor on {0}:{1} ({2})" -f $HostName, $Port, $lastError)
    return $result
}

function Invoke-MonitorCommand {
    param($Session, [string]$Command, [int]$TimeoutMs = 8000)
    if ($null -eq $Session -or -not $Session.Ok) { return "" }
    try {
        $payload = [System.Text.Encoding]::ASCII.GetBytes($Command + "`n")
        $Session.Stream.Write($payload, 0, $payload.Length)
        $Session.Stream.Flush()
        return (Read-MonitorUntil -Stream $Session.Stream -Token '(qemu)' -TimeoutMs $TimeoutMs)
    } catch {
        $Session.Ok = $false
        $Session.Error = $_.Exception.Message
        return ""
    }
}

function Send-MonitorKey {
    param($Session, [string]$Keys, [int]$TimeoutMs = 8000)
    $out = Invoke-MonitorCommand -Session $Session -Command ("sendkey " + $Keys) -TimeoutMs $TimeoutMs
    $err = [regex]::Match($out, '(?im)(unknown key[^\r\n]*|invalid[^\r\n]*|error[^\r\n]*|expects[^\r\n]*|unsupported[^\r\n]*)')
    if ($err.Success) {
        return [pscustomobject]@{ Ok = $false; Output = (Format-MonitorText $out); Error = $err.Value.Trim() }
    }
    return [pscustomobject]@{ Ok = $true; Output = (Format-MonitorText $out); Error = "" }
}

function Send-MonitorText {
    param($Session, [string]$Command, [int]$TimeoutMs = 8000)
    return (Invoke-MonitorCommand -Session $Session -Command $Command -TimeoutMs $TimeoutMs)
}

# ---- serial capture (QEMU may still hold the file open) ----------------------
function Get-SerialSnapshot {
    param([string]$Path, [int]$Attempts = 2)
    if (-not (Test-Path -LiteralPath $Path)) { return $null }
    for ($attempt = 1; $attempt -le $Attempts; $attempt++) {
        try {
            $fs = [System.IO.File]::Open($Path, [System.IO.FileMode]::Open,
                                         [System.IO.FileAccess]::Read,
                                         [System.IO.FileShare]::ReadWrite)
            $sr = New-Object System.IO.StreamReader($fs)
            $raw = $sr.ReadToEnd()
            $sr.Close(); $fs.Close()
            return $raw
        } catch { Start-Sleep -Milliseconds 300 }
    }
    return $null
}

function Get-PatternCount {
    param([string]$Text, [string]$Pattern)
    if (-not $Text) { return 0 }
    return ([regex]::Matches($Text, $Pattern)).Count
}

function Wait-SerialMarker {
    param([string]$Path, [string]$Pattern, [int]$TimeoutSeconds, [string]$Label)
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        $snap = Get-SerialSnapshot -Path $Path -Attempts 1
        if ($null -ne $snap -and (Get-PatternCount -Text $snap -Pattern $Pattern) -ge 1) { return $true }
        Start-Sleep -Milliseconds 400
    }
    return $false
}

function Wait-MarkerCount {
    param([string]$Path, [string]$Pattern, [int]$MinCount, [int]$TimeoutSeconds, [string]$Label)
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        $snap = Get-SerialSnapshot -Path $Path -Attempts 1
        if ($null -ne $snap -and (Get-PatternCount -Text $snap -Pattern $Pattern) -ge $MinCount) { return $true }
        Start-Sleep -Milliseconds 400
    }
    return $false
}

# Mirrors programs/desktop/sky_taskview.cpp tv_layout_cards(); returns the first
# card's full-card center and top-right close button center.
function Get-TvFirstCard {
    param([int]$N, [int]$W, [int]$H, [int]$Index = 0)
    if ($N -lt 1 -or $W -le 48 -or $H -le 96 -or $Index -lt 0 -or $Index -ge $N) { return $null }
    $TV_TITLE_H = 26; $TV_PAD = 8; $TV_GAP = 16; $TV_MARGIN = 24
    $TV_TOP = 72; $TV_BOTTOM = 24; $TV_MIN_W = 120; $TV_MAX_COLS = 6
    $availW = $W - 2 * $TV_MARGIN; $availH = $H - $TV_TOP - $TV_BOTTOM
    $cols = [int](($availW + $TV_GAP) / ($TV_MIN_W + $TV_GAP))
    if ($cols -lt 1) { $cols = 1 }; if ($cols -gt $TV_MAX_COLS) { $cols = $TV_MAX_COLS }
    if ($cols -gt $N) { $cols = $N }
    $rows = [int](($N + $cols - 1) / $cols)
    $cardW = [int](($availW - $TV_GAP * ($cols - 1)) / $cols)
    $thumbH = [int]($cardW * 10 / 16)
    $cardH = $thumbH + $TV_TITLE_H
    $gridH = $rows * $cardH + $TV_GAP * ($rows - 1)
    if ($gridH -gt $availH) {
        $wantH = $rows * $thumbH + $TV_GAP * ($rows - 1)
        if ($wantH -gt 0) {
            $scaled = $availH - $rows * $TV_TITLE_H
            if ($scaled -gt 0) {
                $thumbH = [int]([int64]$thumbH * $scaled / $wantH)
                if ($thumbH -lt 40) { $thumbH = 40 }
                $cardW = [int]($thumbH * 16 / 10); $cardH = $thumbH + $TV_TITLE_H
            }
        }
    }
    $gridW = $cols * $cardW + $TV_GAP * ($cols - 1)
    $gridH2 = $rows * $cardH + $TV_GAP * ($rows - 1)
    $gridX = $TV_MARGIN + [int](($availW - $gridW) / 2)
    $gridY = $TV_TOP + [int](($availH - $gridH2) / 2)
    if ($gridX -lt $TV_MARGIN) { $gridX = $TV_MARGIN }
    if ($gridY -lt $TV_TOP) { $gridY = $TV_TOP }
    $col = $Index % $cols; $row = [int][Math]::Floor($Index / $cols)
    $cx0 = $gridX + $col * ($cardW + $TV_GAP)
    $cy0 = $gridY + $row * ($cardH + $TV_GAP)
    return [pscustomobject]@{
        X = $cx0; Y = $cy0; W = $cardW; H = $cardH
        CX = $cx0 + [int]($cardW / 2); CY = $cy0 + [int]($cardH / 2)
        CloseX = $cx0 + $cardW - $TV_PAD - 22 + 11
        CloseY = $cy0 + $TV_PAD + 12
    }
}

function Get-MarkerMatches {
    param([string]$Text, [string]$Pattern)
    $list = New-Object System.Collections.ArrayList
    if (-not $Text) { return $list }
    foreach ($m in [regex]::Matches($Text, $Pattern)) {
        $obj = [pscustomobject]@{ Line = $m.Value; Groups = @{} }
        foreach ($g in $m.Groups) { $obj.Groups[$g.Name] = $g.Value }
        [void]$list.Add($obj)
    }
    return $list
}

# ---- PPM header probe (cols/rows only; no full pixel parse) -----------------
function Get-PpmGeometry {
    param([string]$Path)
    if (-not (Test-Path -LiteralPath $Path)) { return $null }
    function Read-Token([System.IO.BinaryReader]$reader) {
        $sb = New-Object System.Text.StringBuilder
        while ($true) {
            $c = $reader.ReadByte()
            if ($c -eq -1) { break }
            if ($c -le 32) { if ($sb.Length -gt 0) { break } else { continue } }
            [void]$sb.Append([char]$c)
        }
        return $sb.ToString()
    }
    try {
        $fs = [System.IO.File]::Open($Path, [System.IO.FileMode]::Open,
                                     [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
        $br = New-Object System.IO.BinaryReader($fs)
        $magic = Read-Token $br
        $wTok = Read-Token $br
        $hTok = Read-Token $br
        $br.Close(); $fs.Close()
        if ($magic -ne 'P6' -and $magic -ne 'P5') { return $null }
        $nc = 0; $nr = 0
        if ([int]::TryParse($wTok, [ref]$nc) -and [int]::TryParse($hTok, [ref]$nr)) {
            return [pscustomobject]@{ W = $nc; H = $nr }
        }
    } catch { }
    return $null
}

# ---- screendump -------------------------------------------------------------
function Get-ScreendumpStagingPath {
    param([string]$RequestedPath)
    if ($RequestedPath -and ($RequestedPath -notmatch '\s')) { return $RequestedPath }
    try {
        $tmp = [System.IO.Path]::GetTempPath()
        $candidate = [System.IO.Path]::Combine($tmp, ("desktop_rework_shot_{0}.ppm" -f $PID))
        if ($candidate -notmatch '\s') { return $candidate }
    } catch { }
    return $null
}

function Save-Screenshot {
    param($Session, [string]$Path, [int]$Retries = 3)
    if ($null -eq $Session -or -not $Session.Ok) {
        return [pscustomobject]@{ Ok = $false; Path = $Path; Error = "no monitor session" }
    }
    $staging = Get-ScreendumpStagingPath -RequestedPath $Path
    if (-not $staging) {
        return [pscustomobject]@{ Ok = $false; Path = $Path; Error = "no whitespace-free staging path" }
    }
    $lastError = ""
    for ($attempt = 1; $attempt -le $Retries; $attempt++) {
        if (Test-Path -LiteralPath $staging) { Remove-Item -LiteralPath $staging -Force -ErrorAction SilentlyContinue }
        $hmpPath = $staging.Replace('\', '/')
        $fmt = if ($SnapshotFormat -eq 'png') { " format=png" } else { "" }
        $out = Send-MonitorText -Session $Session -Command ("screendump " + $hmpPath + $fmt) -TimeoutMs 20000
        $fileOk = $false
        for ($wait = 0; $wait -lt 12; $wait++) {
            if (Test-Path -LiteralPath $staging) {
                $len = 0
                try { $len = (Get-Item -LiteralPath $staging).Length } catch { }
                if ($len -gt 100) { $fileOk = $true; break }
            }
            Start-Sleep -Milliseconds 200
        }
        if ($fileOk) {
            if ($staging -ne $Path) {
                try { Copy-Item -LiteralPath $staging -Destination $Path -Force } catch { }
                Remove-Item -LiteralPath $staging -Force -ErrorAction SilentlyContinue
            }
            return [pscustomobject]@{ Ok = $true; Path = $Path; Error = "" }
        }
        $lastError = Format-MonitorText $out
        Start-Sleep -Milliseconds 700
    }
    return [pscustomobject]@{ Ok = $false; Path = $Path; Error = ("screendump failed: " + $lastError) }
}

# ============================================================================
# Disk discovery (read-only probe; never mkfs.ext4)
# ============================================================================
function Find-DiskImage {
    param([string]$Explicit)
    if ($Explicit) { if (Test-Path -LiteralPath $Explicit) { return $Explicit } else { return $null } }
    $candidates = @(
        (Join-Path $root "disk.img"),
        (Join-Path $root "build\disk.img"),
        (Join-Path $root "build-agent1\disk.img"),
        "C:\ZSY\OS参考\SkylineSystem\disk.img"
    )
    if ($env:SKYLINE_DISK) { $candidates = @($env:SKYLINE_DISK) + $candidates }
    foreach ($c in $candidates) { if ($c -and (Test-Path -LiteralPath $c)) { return $c } }
    return $null
}

$diskFound = Find-DiskImage -Explicit $DiskImage

# ----------------------------------------------------------------------------
# Report header
# ----------------------------------------------------------------------------
Write-Host "DESKTOP SHELL REWORK: ================================================="
Write-Host "DESKTOP SHELL REWORK: shell rework smoke gate (A icon labels / B drag / C Task View)"
Write-Host ("DESKTOP SHELL REWORK: root      = " + $root)
Write-Host ("DESKTOP SHELL REWORK: qemu      = " + $qemu)
Write-Host ("DESKTOP SHELL REWORK: iso       = " + $isoPath)
Write-Host ("DESKTOP SHELL REWORK: disk      = " + ($(if ($diskFound) { $diskFound } else { "<none>" })))
Write-Host ("DESKTOP SHELL REWORK: outdir    = " + $outDir)
Write-Host ("DESKTOP SHELL REWORK: kerneldir = " + ($(if ($KernelDir) { $KernelDir } else { "<unused (ISO boot)" })))

# ---- DryRun: validate parameter/path logic only, do not launch QEMU ----------
if ($DryRun) {
    Write-Host ""
    Write-Host "DRY RUN: resolved paths"
    Write-Host ("  qemu exists : {0}" -f (Test-Path -LiteralPath $qemu))
    Write-Host ("  iso  exists : {0}" -f (Test-Path -LiteralPath $isoPath))
    Write-Host ("  disk exists : {0}" -f ($(if ($diskFound) { 'yes' } else { 'no' })))
    Write-Host ("  outdir      : {0} (will be created on a real run)" -f $outDir)
    Write-Host ""
    Write-Host "DRY RUN: marker regexes"
    foreach ($name in $script:Markers.Keys) { Write-Host ("  {0,-18} {1}" -f $name, $script:Markers[$name]) }
    Write-Host ""
    Write-Host "DRY RUN: planned QEMU arguments"
    $planned = @(
        '-M', 'q35', '-cpu', 'max', '-m', '2G', '-smp', '4',
        '-cdrom', $isoPath,
        '-serial', ("file:{0}" -f $serialPath),
        '-monitor', 'telnet:127.0.0.1:<free-port>,server,nowait',
        '-display', 'none', '-vga', 'std', '-no-reboot', '-no-shutdown',
        '-drive', 'file=<disk-copy-or-readonly>,if=none,id=drive0,format=raw',
        '-device', 'ide-hd,drive=drive0,bus=ide.0'
    )
    Write-Host ("  " + ($planned -join ' '))
    Write-Host ""
    Write-Host "DRY RUN: coordinate basis = 1280x800 default, re-probed from first PPM header;"
    Write-Host "         PS2 relative pointer; HMP mouse_move / mouse_button."
    Write-Host "DESKTOP SHELL REWORK: DRY RUN OK"
    exit 0
}

# ----------------------------------------------------------------------------
# Environment checks
# ----------------------------------------------------------------------------
if (-not (Test-Path -LiteralPath $qemu)) {
    Write-Host ("ERROR: QEMU not found: " + $qemu)
    Write-Host "DESKTOP SHELL REWORK: FAIL (environment)"
    exit 2
}
if (-not (Test-Path -LiteralPath $isoPath)) {
    Write-Host ("ERROR: ISO not found, build it first: " + $isoPath)
    Write-Host "DESKTOP SHELL REWORK: FAIL (environment)"
    exit 2
}
if (-not $diskFound) {
    Write-Host "SKIP: no usable disk.img found. Searched: -DiskImage, SKYLINE_DISK,"
    Write-Host "      <root>\disk.img, <root>\build\disk.img, <root>\build-agent1\disk.img,"
    Write-Host "      C:\ZSY\OS参考\SkylineSystem\disk.img."
    Write-Host "      This script does not run mkfs.ext4; stage a host-built disk.img first."
    Write-Host "DESKTOP SHELL REWORK: SKIP"
    exit 3
}

if (-not (Test-Path -LiteralPath $outDir)) { New-Item -ItemType Directory -Force -Path $outDir | Out-Null }
if (-not (Test-Path -LiteralPath $workDir)) { New-Item -ItemType Directory -Force -Path $workDir | Out-Null }
if (-not (Test-Path -LiteralPath $shotDir)) { New-Item -ItemType Directory -Force -Path $shotDir | Out-Null }
Remove-Item -LiteralPath $serialPath -Force -ErrorAction SilentlyContinue

# ---- Disk: disposable copy by default; original never touched ----------------
$attachDisk = $diskFound
if (-not $ReadOnlyDisk) {
    $copyDisk = Join-Path $workDir "disk_copy.img"
    Write-Step ("copying original disk -> " + $copyDisk)
    Copy-Item -LiteralPath $diskFound -Destination $copyDisk -Force
    if (-not (Test-Path -LiteralPath $copyDisk)) {
        Write-Host ("ERROR: disk copy failed; original left untouched: " + $diskFound)
        Write-Host "DESKTOP SHELL REWORK: FAIL (environment)"
        exit 2
    }
    $attachDisk = $copyDisk
    Info ("original: " + $diskFound)
} else {
    Info ("attach original read-only: " + $diskFound)
}

$existingQemu = @(Get-QemuProcessIds)
if ($existingQemu.Count -gt 0) {
    Write-Host ("ERROR: another QEMU is already running (PID: {0}); stop it first" -f ($existingQemu -join ', '))
    Write-Host "DESKTOP SHELL REWORK: FAIL (environment)"
    exit 2
}

# ============================================================================
# Boot QEMU headless
# ============================================================================
$port = if ($MonitorPort -gt 0) { [int]$MonitorPort } else { [int](Get-FreeTcpPort) }
$driveArgs = if ($ReadOnlyDisk) {
    ("file={0},if=none,id=drive0,format=raw,readonly=on" -f $attachDisk)
} else {
    ("file={0},if=none,id=drive0,format=raw" -f $attachDisk)
}
$qemuArgs = @(
    '-M', 'q35', '-cpu', 'max',
    '-m', '2G', '-smp', '4',
    '-cdrom', $isoPath,
    '-serial', ("file:{0}" -f $serialPath),
    '-monitor', ("telnet:127.0.0.1:{0},server,nowait" -f $port),
    '-display', 'none',
    '-vga', 'std',
    '-no-reboot', '-no-shutdown',
    '-drive', $driveArgs,
    '-device', 'ide-hd,drive=drive0,bus=ide.0'
)
if ($ReadOnlyDisk) { $qemuArgs += '-snapshot' }

$quoted = @($qemuArgs | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } })
Write-Step ("starting QEMU (monitor telnet:127.0.0.1:{0})" -f $port)
Write-Host ("CMD: " + $qemu + " " + ($quoted -join ' '))

$qemuBefore = @(Get-QemuProcessIds)
$proc = $null
try {
    $proc = Start-Process -FilePath $qemu -ArgumentList $quoted -PassThru -WindowStyle Hidden
} catch {
    Write-Host ("ERROR: failed to start QEMU: " + $_.Exception.Message)
    Write-Host "DESKTOP SHELL REWORK: FAIL (environment)"
    exit 2
}
Start-Sleep -Milliseconds 1200
if ($proc.HasExited) {
    Write-Host ("ERROR: QEMU exited immediately (exit code {0})" -f $proc.ExitCode)
    Stop-QemuProcesses -Before $qemuBefore -Proc $proc | Out-Null
    Write-Host "DESKTOP SHELL REWORK: FAIL (environment)"
    exit 2
}

$monitor = $null
$geometry = $null
try {
    # ---- wait for desktop ready --------------------------------------------
    $bootSpecs = @(
        [pscustomobject]@{ Name = 'desktop ready'; Pattern = 'desktop ready' }
    )
    $bootStart = Get-Date
    $deadline = $bootStart.AddSeconds($WaitSeconds)
    $bootText = ""
    $missing = @()
    while ((Get-Date) -lt $deadline) {
        $snap = Get-SerialSnapshot -Path $serialPath -Attempts 1
        if ($null -ne $snap) { $bootText = $snap }
        $missing = @()
        foreach ($spec in $bootSpecs) {
            if ((Get-PatternCount -Text $bootText -Pattern $spec.Pattern) -lt 1) { $missing += $spec.Name }
        }
        if ($missing.Count -eq 0) { break }
        $fatal = [regex]::Match($bootText, 'Kernel panic|Kernel crash|General protection|SMASHING|\[desktop\] FATAL|SYSTEM HALTED')
        if ($fatal.Success) { break }
        try { if ($proc.HasExited) { break } } catch { }
        Start-Sleep -Milliseconds 400
    }
    Report "boot: desktop ready marker" ($missing.Count -eq 0) ($missing -join ', ')

    $monitor = Open-MonitorSession -HostName '127.0.0.1' -Port $port
    if (-not $monitor.Ok) {
        Write-Host ("ERROR: " + $monitor.Error)
        Stop-QemuProcesses -Before $qemuBefore -Proc $proc | Out-Null
        Write-Host "DESKTOP SHELL REWORK: FAIL (environment)"
        exit 2
    }
    Write-Step ("HMP monitor connected (port {0})" -f $port)
    Start-Sleep -Seconds 2

    # ---- initial frame + geometry probe -------------------------------------
    $initialShot = Join-Path $shotDir "00_initial.ppm"
    $shot = Save-Screenshot -Session $monitor -Path $initialShot
    Report "initial screendump captured" $shot.Ok $shot.Error
    if ($shot.Ok) {
        $geometry = Get-PpmGeometry -Path $initialShot
        if ($geometry) { Info ("framebuffer probed: {0}x{1}" -f $geometry.W, $geometry.H) }
        else { $geometry = [pscustomobject]@{ W = 1280; H = 800 }; Info "framebuffer probe failed; fallback 1280x800" }
    } else {
        $geometry = [pscustomobject]@{ W = 1280; H = 800 }
    }
    $W = $geometry.W; $H = $geometry.H
    $barH = 44
    $barY = $H - [int]($barH / 2)

    # ---- mouse helpers (PS2 relative; tracked, chunked absolute moves) -------
    # HMP mouse_move feeds the PS/2 relative queue. Huge single deltas (e.g.
    # -32767) leave a long negative backlog that takes hundreds of ms to drain,
    # so the cursor appears stuck at (0,0). Keep a script-side pointer tracker
    # and move in <=100px chunks; the guest starts at (0,0) before any move.
    $script:MouseX = 0
    $script:MouseY = 0
    function Move-MouseTo {
        param([int]$X, [int]$Y)
        if ($X -lt 0) { $X = 0 }; if ($X -gt ($W - 1)) { $X = $W - 1 }
        if ($Y -lt 0) { $Y = 0 }; if ($Y -gt ($H - 1)) { $Y = $H - 1 }
        $guard = 0
        while (($script:MouseX -ne $X -or $script:MouseY -ne $Y) -and $guard -lt 80) {
            $dx = $X - $script:MouseX; $dy = $Y - $script:MouseY
            $sx = [Math]::Max(-100, [Math]::Min(100, $dx))
            $sy = [Math]::Max(-100, [Math]::Min(100, $dy))
            [void](Send-MonitorText -Session $monitor -Command ("mouse_move {0} {1}" -f $sx, $sy) -TimeoutMs 6000)
            $script:MouseX += $sx; $script:MouseY += $sy
            $guard++
            Start-Sleep -Milliseconds 30
        }
        Start-Sleep -Milliseconds 80
    }
    function Click-Left {
        param([int]$TargetX, [int]$TargetY)
        Move-MouseTo -X $TargetX -Y $TargetY
        [void](Send-MonitorText -Session $monitor -Command 'mouse_button 1' -TimeoutMs 6000)
        Start-Sleep -Milliseconds 450
        [void](Send-MonitorText -Session $monitor -Command 'mouse_button 0' -TimeoutMs 6000)
        Start-Sleep -Milliseconds 350
    }
    function Drag-Pill {
        param([int]$FromX, [int]$FromY, [int]$ToX, [int]$ToY, [int]$Steps = 8)
        Move-MouseTo -X $FromX -Y $FromY
        [void](Send-MonitorText -Session $monitor -Command 'mouse_button 1' -TimeoutMs 6000)
        Start-Sleep -Milliseconds 500
        for ($i = 1; $i -le $Steps; $i++) {
            $tx = [int]($FromX + ($ToX - $FromX) * $i / $Steps)
            $ty = [int]($FromY + ($ToY - $FromY) * $i / $Steps)
            Move-MouseTo -X $tx -Y $ty
            Start-Sleep -Milliseconds 100
        }
        Start-Sleep -Milliseconds 120
        [void](Send-MonitorText -Session $monitor -Command 'mouse_button 0' -TimeoutMs 6000)
        Start-Sleep -Milliseconds 350
    }

    # ========================================================================
    # Login gate: the desktop boots straight into the default account — no
    # login card, no password submit. Wait for the autologin marker, and assert
    # the legacy login-submit path (`[desktop] login ok`) never printed.
    # ========================================================================
    Write-Step "login gate: autologin into default account"
    $autoOk = Wait-SerialMarker -Path $serialPath -Pattern $script:Markers['autologin'] -TimeoutSeconds $ActionWaitSeconds -Label 'autologin'
    $gateSnap = Get-SerialSnapshot -Path $serialPath -Attempts 3
    $legacyLoginCount = Get-PatternCount -Text $gateSnap -Pattern '\[desktop\]\s+login ok'
    Report "login gate: no login screen (autologin)" ($autoOk -and $legacyLoginCount -eq 0) ("autologin marker present={0}; legacy 'login ok' count={1}" -f $autoOk, $legacyLoginCount)
    if ($autoOk) {
        Start-Sleep -Milliseconds 800
        $desktopShot = Join-Path $shotDir "01_desktop.ppm"
        [void](Save-Screenshot -Session $monitor -Path $desktopShot)
    }

    # ========================================================================
    # A) Icon labels: spawn apps, assert [appicon] title/word markers
    # ========================================================================
    Write-Step "A) icon labels: spawning Notepad / Settings / Explorer / Console / X11"
    foreach ($app in $script:AppSpawn.Keys) {
        $key = $script:AppSpawn[$app]
        $r = Send-MonitorKey -Session $monitor -Keys $key
        if (-not $r.Ok) { Info ("sendkey {0} -> {1}" -f $key, $r.Error) }
        Start-Sleep -Milliseconds 700
    }
    Start-Sleep -Seconds $ActionWaitSeconds
    [void](Wait-SerialMarker -Path $serialPath -Pattern '\[appicon\]\s+label\s+title=X11 client\s+word=' -TimeoutSeconds 6 -Label 'appicon_x11')
    [void](Wait-SerialMarker -Path $serialPath -Pattern '\[appicon\]\s+label\s+title=Wayland - wayland_demo\s+word=' -TimeoutSeconds 6 -Label 'appicon_wayland')
    $snapA = Get-SerialSnapshot -Path $serialPath -Attempts 3
    $iconMatches = @(Get-MarkerMatches -Text $snapA -Pattern $script:Markers['appicon'])
    Report "A) [appicon] markers emitted" ($iconMatches.Count -ge 1) ("{0} match(es)" -f $iconMatches.Count)

    # per-app title/word cross-check: word must equal sky_app_label::short_label(title)
    $checked = 0
    $badWord = 0
    foreach ($m in $iconMatches) {
        $title = $m.Groups['title']
        $word = $m.Groups['word']
        if ($title -and $word) {
            $expect = Get-AppIconExpectedWord $title
            $checked++
            if ($word -ne $expect) { $badWord++ }
        }
    }
    if ($checked -gt 0) {
        Report "A) appicon word == sky_app_label short label" ($badWord -eq 0) ("checked={0} mismatch={1}" -f $checked, $badWord)
    } else {
        Report "A) appicon word == sky_app_label short label" $false "no title/word groups captured"
    }
    $shotA = Join-Path $shotDir "10_appicons.ppm"
    [void](Save-Screenshot -Session $monitor -Path $shotA)

    # X11 / Wayland protocol stacks open their own skygui windows at boot;
    # assert both labels reached the taskbar/appicon marker stream.
    $x11Match = @(Get-MarkerMatches -Text $snapA -Pattern '\[appicon\]\s+label\s+title=X11 client\s+word=X11\b')
    $wlMatch = @(Get-MarkerMatches -Text $snapA -Pattern '\[appicon\]\s+label\s+title=Wayland - wayland_demo\s+word=Way\b')
    Report "A) X11 icon label coverage" ($x11Match.Count -ge 1) ("title=X11 client -> X11; matches={0}" -f $x11Match.Count)
    Report "A) Wayland icon label coverage" ($wlMatch.Count -ge 1) ("title=Wayland - wayland_demo -> Way; matches={0}" -f $wlMatch.Count)

    # ========================================================================
    # B) Drag reorder + bar position + persistence
    # ========================================================================
    Write-Step "B) taskbar pill drag reorder"
    $pill1X = 140; $pill2X = 250
    Drag-Pill -FromX $pill1X -FromY $barY -ToX $pill2X -ToY $barY
    Start-Sleep -Seconds 2
    $snapB = Get-SerialSnapshot -Path $serialPath -Attempts 3
    Report "B) [shell] drag begin marker" (Get-PatternCount $snapB $script:Markers['drag_begin'] -ge 1)
    $reorder = @(Get-MarkerMatches -Text $snapB -Pattern $script:Markers['reorder'])
    Report "B) [shell] reorder id/from/to marker" ($reorder.Count -ge 1) ($reorder.Count.ToString() + " match(es)")
    $shotB1 = Join-Path $shotDir "20_reorder.ppm"
    [void](Save-Screenshot -Session $monitor -Path $shotB1)

    Write-Step "B) bar moved to top/bottom + persistence marker"
    if ($BarToggleKey) {
        [void](Send-MonitorKey -Session $monitor -Keys $BarToggleKey)
    } else {
        # no dedicated key in the current bindings: drag the bar grip from the
        # bottom band up into the top band (SnapAt host path), best-effort.
        # Drag a real pill vertically into the top snap band; snap is part of the
    # same shell-drag state machine (there is no separate bar grip hit box).
    $topBarY = [int]($barH / 2)
    Drag-Pill -FromX $pill1X -FromY $barY -ToX $pill1X -ToY ([int]($H * 0.10))
    }
    $barOk = Wait-SerialMarker -Path $serialPath -Pattern $script:Markers['bar_pos'] -TimeoutSeconds $ActionWaitSeconds -Label 'bar_pos'
    Report "B) [shell] bar_pos=<top|bottom> saved" $barOk
    $shotB2 = Join-Path $shotDir "21_barpos.ppm"
    [void](Save-Screenshot -Session $monitor -Path $shotB2)
    # drag the bar back to the bottom band so the next phase starts on default
    if (-not $BarToggleKey) {
        Drag-Pill -FromX $pill1X -FromY $topBarY -ToX $pill1X -ToY $barY
    } else {
        [void](Send-MonitorKey -Session $monitor -Keys $BarToggleKey)
    }
    Start-Sleep -Seconds 1

    # ========================================================================
    # C) Task View: open / focus / close / dynamic refresh
    # ========================================================================
    Write-Step "C) Task View open"
    $tvBtnX = $W - 30; $tvBtnY = $barY
    if ($TaskViewKey) {
        [void](Send-MonitorKey -Session $monitor -Keys $TaskViewKey)
    } else {
        Click-Left -TargetX $tvBtnX -TargetY $tvBtnY
    }
    $openOk = Wait-MarkerCount -Path $serialPath -Pattern $script:Markers['taskview_open'] -MinCount 1 -TimeoutSeconds $ActionWaitSeconds -Label 'taskview_open'
    Report "C) [taskview] open n=<n>" $openOk
    Start-Sleep -Milliseconds 300
    $snapC1 = Get-SerialSnapshot -Path $serialPath -Attempts 3
    $open1 = @(Get-MarkerMatches -Text $snapC1 -Pattern $script:Markers['taskview_open'])
    $n1 = if ($open1.Count -ge 1) { [int]$open1[-1].Groups['n'] } else { 0 }
    $card1 = Get-TvFirstCard -N $n1 -W $W -H $H
    $shotC1 = Join-Path $shotDir "30_taskview_open.ppm"
    [void](Save-Screenshot -Session $monitor -Path $shotC1)

    Write-Step "C) Task View: focus first card"
    if ($null -ne $card1) {
        Click-Left -TargetX $card1.CX -TargetY $card1.CY
    } else {
        $card1 = [pscustomobject]@{ CX = 0; CY = 0; CloseX = 0; CloseY = 0 }
    }
    $focusOk = Wait-SerialMarker -Path $serialPath -Pattern $script:Markers['taskview_focus'] -TimeoutSeconds $ActionWaitSeconds -Label 'taskview_focus'
    Report "C) [taskview] focus title=<...>" $focusOk
    $focusClosedOk = Wait-SerialMarker -Path $serialPath -Pattern '\[taskview\]\s+close\s+reason=focus' -TimeoutSeconds 2 -Label 'taskview_close_focus'
    Report "C) [taskview] close reason=focus after card focus" $focusClosedOk
    $shotC2 = Join-Path $shotDir "31_focus.ppm"
    [void](Save-Screenshot -Session $monitor -Path $shotC2)

    Write-Step "C) Task View: close window from card"
    if ($TaskViewKey) { [void](Send-MonitorKey -Session $monitor -Keys $TaskViewKey) } else { Click-Left -TargetX $tvBtnX -TargetY $tvBtnY }
    $reopen1Ok = Wait-MarkerCount -Path $serialPath -Pattern $script:Markers['taskview_open'] -MinCount 2 -TimeoutSeconds $ActionWaitSeconds -Label 'taskview_open_again'
    if ($reopen1Ok) { Start-Sleep -Milliseconds 300 }
    $snapC2 = Get-SerialSnapshot -Path $serialPath -Attempts 3
    $open2 = @(Get-MarkerMatches -Text $snapC2 -Pattern $script:Markers['taskview_open'])
    $n2 = if ($open2.Count -ge 2) { [int]$open2[-1].Groups['n'] } else { 0 }
    # Card order: index 0 = Console, index 1 = Notepad.  Close Notepad
    # (respawnable via Ctrl+Alt+N), so we can later spawn Installer (+1) and
    # a fresh Notepad (+1): net = (n-1)+2 = n+1 > n.
    $card2 = Get-TvFirstCard -N $n2 -W $W -H $H -Index 1
    if ($null -ne $card2) {
        Click-Left -TargetX $card2.CloseX -TargetY $card2.CloseY
    }
    $closeWinOk = Wait-SerialMarker -Path $serialPath -Pattern $script:Markers['taskview_close_win'] -TimeoutSeconds $ActionWaitSeconds -Label 'taskview_close_win'
    Report "C) [taskview] close_window title=<...>" $closeWinOk
    $layoutOk = $false
    if ($reopen1Ok -and $n2 -ge 2) {
        $layoutOk = Wait-SerialMarker -Path $serialPath -Pattern ("\[taskview\]\s+layout\s+n=" + ($n2 - 1) + "\b") -TimeoutSeconds $ActionWaitSeconds -Label 'taskview_layout_shrink'
    }
    Report "C) grid count refreshed after close_window" $layoutOk ("n {0}->{1}" -f $n2, ($n2 - 1))
    $shotC3 = Join-Path $shotDir "32_close.ppm"
    [void](Save-Screenshot -Session $monitor -Path $shotC3)

    Write-Step "C) Task View: close via Esc"
    [void](Send-MonitorKey -Session $monitor -Keys 'esc')
    $closeOk = Wait-SerialMarker -Path $serialPath -Pattern '\[taskview\]\s+close\s+reason=esc' -TimeoutSeconds $ActionWaitSeconds -Label 'taskview_close_esc'
    Report "C) [taskview] close reason=esc" $closeOk
    $shotC4 = Join-Path $shotDir "33_closed.ppm"
    [void](Save-Screenshot -Session $monitor -Path $shotC4)

    Write-Step "C) Task View: dynamic add/remove refresh"
    # The card close removed Notepad (n-1). Ctrl+Alt+I spawns Installer
    # (+1, previously not open); wait for its slow first-boot spawn to finish
    # before sending Ctrl+Alt+N to respawn Notepad (+1), so the grid should
    # grow to (n-1)+2 = n+1 > n.
    [void](Send-MonitorKey -Session $monitor -Keys 'ctrl-alt-i')
    [void](Wait-SerialMarker -Path $serialPath -Pattern '\[wm\]\s+spawn\s+Installer' -TimeoutSeconds $ActionWaitSeconds -Label 'installer_spawn_dynamic')
    # Installer's first-boot Lua theme reload keeps the desktop busy briefly;
    # wait until it has settled before sending the next global shortcut.
    Start-Sleep -Seconds 5
    [void](Send-MonitorKey -Session $monitor -Keys 'ctrl-alt-n')
    Start-Sleep -Seconds 3
    if ($TaskViewKey) { [void](Send-MonitorKey -Session $monitor -Keys $TaskViewKey) } else { Click-Left -TargetX $tvBtnX -TargetY $tvBtnY }
    $dynOk = Wait-MarkerCount -Path $serialPath -Pattern $script:Markers['taskview_open'] -MinCount 3 -TimeoutSeconds $ActionWaitSeconds -Label 'taskview_open_dynamic'
    Report "C) [taskview] re-open reflects added windows" $dynOk
    if ($dynOk) { Start-Sleep -Milliseconds 300 }
    $snapC = Get-SerialSnapshot -Path $serialPath -Attempts 3
    $openCounts = @(Get-MarkerMatches -Text $snapC -Pattern $script:Markers['taskview_open'] | ForEach-Object { [int]$_.Groups['n'] })
    if ($openCounts.Count -ge 3) {
        Report "C) grid count updated after add" ($openCounts[-1] -gt $openCounts[0]) ("open n: " + ($openCounts -join ', '))
    }
    $shotC5 = Join-Path $shotDir "34_dynamic.ppm"
    [void](Save-Screenshot -Session $monitor -Path $shotC5)
    [void](Send-MonitorKey -Session $monitor -Keys 'esc')

    # ---- fatal pattern scan -------------------------------------------------
    $snapFinal = Get-SerialSnapshot -Path $serialPath -Attempts 3
    $fatalPatterns = @(
        'STALL WATCHDOG', 'PANIC', 'General protection', 'Unhandled Exception',
        'SYSTEM HALTED', 'Segmentation fault', 'KMOD_SELFTEST FAIL'
    )
    $fatalHit = @()
    foreach ($fp in $fatalPatterns) {
        if (Get-PatternCount $snapFinal $fp) { $fatalHit += $fp }
    }
    Report "no fatal crash/panic keyword in serial" ($fatalHit.Count -eq 0) ($fatalHit -join ', ')

} finally {
    # ---- stop QEMU -----------------------------------------------------------
    if ($monitor -and $monitor.Ok) {
        try { [void](Send-MonitorText -Session $monitor -Command 'quit' -TimeoutMs 3000) } catch { }
    }
    if ($monitor -and $monitor.Client) { try { $monitor.Client.Close() } catch { } }
    $clean = Stop-QemuProcesses -Before $qemuBefore -Proc $proc
    if (-not $clean) { Write-Host "WARN: QEMU may still be running after the kill sweep" }
    Start-Sleep -Milliseconds 300
}

# ----------------------------------------------------------------------------
# Summary
# ----------------------------------------------------------------------------
Write-Host ""
Write-Host ("DESKTOP SHELL REWORK: serial log = " + $serialPath)
Write-Host ("DESKTOP SHELL REWORK: screenshots = " + $shotDir)
Write-Host ("DESKTOP SHELL REWORK: PASS={0} WARN={1} FAIL={2}" -f $script:PassCount, $script:WarnCount, $script:FailCount)

if ($script:FailCount -gt 0) {
    Write-Host "---- serial.log tail ----"
    Get-Content $serialPath -Tail 25 -ErrorAction SilentlyContinue | ForEach-Object { Write-Host ("  " + $_) }
    Write-Host "DESKTOP SHELL REWORK: FAIL"
    exit 1
}

if ($script:WarnCount -gt 0 -and -not $AllowPending) {
    Write-Host "DESKTOP SHELL REWORK: PASS with warnings (run with -AllowPending to accept pending markers)"
} else {
    Write-Host "DESKTOP SHELL REWORK: PASS"
}
exit 0
