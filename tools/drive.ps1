<#
.SYNOPSIS
  Runs the installed game once without the launcher and drives it: pad presses, keys, screenshots.
.DESCRIPTION
  Starts build\cmake\clang64\bin\ds2-loader.exe from the default paths (the installed game; see AGENTS.md) with
  --no-launcher and --timeout, presses scheduled pad buttons through DCP_PAD_FILE and keys through the window,
  and saves the window's content now and then (PrintWindow: a few of a Vulkan window's frames only; for every
  frame use DCP_FRAME_DUMP). Console output goes to build\ds2logs\console-<Name>.txt. A run still alive 30 s
  after its --timeout is dumped (build\ds2logs\hang-<Name>.dmp, tools\dump-process.ps1) and killed.
  Environment variables set by the caller (DCP_*) reach the game. DS2_LOADER_EXE runs another build of the loader.
.EXAMPLE
  tools\drive.ps1 -Name title -Seconds 60 -Every 10 -Pad '30=cross'
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Name,
    [int]$Seconds = 120,
    # Screenshot interval in seconds; 0: none.
    [int]$Every = 0,
    # "<second>=<pad tokens>[,...]": tokens as the pad file takes them (cross circle square triangle options
    # touchpad touchpad_left touchpad_right up down left right l1 r1 l2 r2 l3 r3, lx= ly= rx= ry= 0-255);
    # several at once joined with '+' (lx=0+cross); '@<ms>' holds one entry longer than -PadHoldMs
    # (lx=255@2000 walks right for two seconds). Seconds may have a fraction.
    [string]$Pad = '',
    [int]$PadHoldMs = 300,
    # "<second>=<key>[,...]": a-z, space, enter, lshift, up, down, left, right, esc (keyboard = player 1).
    [string]$Keys = '',
    # PrintWindow burst: $BurstCount captures from second $BurstAt.
    [int]$BurstAt = 0,
    [int]$BurstCount = 200,
    [string]$User = 'build\ds2user'
)

. (Join-Path $PSScriptRoot '_common.ps1')
$root = $script:RepoRoot
$tc = Resolve-Toolchain 'auto'
$logs = Join-Path $root 'build\ds2logs'
$shots = Join-Path $logs "shots-$Name"
New-Item -ItemType Directory -Force $logs, (Join-Path $root $User) | Out-Null
if ($Every -gt 0 -or $BurstAt -gt 0) { New-Item -ItemType Directory -Force $shots | Out-Null }

Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class DcpDriveWindow {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern uint MapVirtualKey(uint code, uint type);
  [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
}
"@
[DcpDriveWindow]::SetProcessDPIAware() | Out-Null

$vk = @{ enter = 0x0D; space = 0x20; esc = 0x1B; lshift = 0xA0; left = 0x25; up = 0x26; right = 0x27; down = 0x28 }
function Send-Key([IntPtr]$h, [string]$key) {
    $code = if ($vk.ContainsKey($key)) { $vk[$key] } else { [int][char]$key.ToUpper() }
    $ext = if ($code -ge 0x25 -and $code -le 0x28) { 1 } else { 0 }
    $scan = [DcpDriveWindow]::MapVirtualKey($code, 0)
    [DcpDriveWindow]::SetForegroundWindow($h) | Out-Null
    Start-Sleep -Milliseconds 100
    [DcpDriveWindow]::keybd_event($code, $scan, $ext, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 200
    [DcpDriveWindow]::keybd_event($code, $scan, 2 -bor $ext, [UIntPtr]::Zero)
}
function Save-Window([IntPtr]$h) {
    $r = New-Object DcpDriveWindow+RECT
    [DcpDriveWindow]::GetWindowRect($h, [ref]$r) | Out-Null
    $w = $r.R - $r.L; $hh = $r.B - $r.T
    if ($w -le 0 -or $hh -le 0) { return $null }
    $bmp = New-Object System.Drawing.Bitmap $w, $hh
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    # PW_RENDERFULLCONTENT (2): the window's own content, even when covered.
    $hdc = $g.GetHdc(); [DcpDriveWindow]::PrintWindow($h, $hdc, 2) | Out-Null; $g.ReleaseHdc($hdc); $g.Dispose()
    return $bmp
}
function Read-Schedule([string]$text) {
    foreach ($item in ($text -split ',' | Where-Object { $_ })) {
        $parts = $item.Split([char[]]'=', 2)
        $value, $hold = $parts[1].Split([char[]]'@', 2)
        [pscustomobject]@{ At = [double]$parts[0]; Value = ($value -replace '\+', ' '); Hold = $hold; Done = $false }
    }
}
$keyPlan = @(Read-Schedule $Keys)
$padPlan = @(Read-Schedule $Pad)

$padFile = Join-Path $logs "pad-$Name.txt"
Set-Content -Path $padFile -Value '' -NoNewline -Encoding ascii
$env:DCP_PAD_FILE = $padFile
$env:PATH = "$($tc.Bin);$env:PATH"
$exe = Join-Path $root 'build\cmake\clang64\bin\ds2-loader.exe'
# DS2_LOADER_EXE=<path>: another build of the loader (A/B variants in tools\runs.ps1); same game and user folder.
if ($env:DS2_LOADER_EXE) { $exe = $env:DS2_LOADER_EXE }
$arguments = @('--user', $User, '--logs', 'build\ds2logs', '--no-launcher', '--timeout', "$Seconds")
$p = Start-Process -FilePath $exe -ArgumentList $arguments -WorkingDirectory $root -PassThru `
    -RedirectStandardOutput (Join-Path $logs "console-$Name.txt") -RedirectStandardError (Join-Path $logs "console-$Name-err.txt")
$t0 = Get-Date
$nextShot = $Every
while ($true) {
    Start-Sleep -Milliseconds 250
    $t = ((Get-Date) - $t0).TotalSeconds
    if ($p.HasExited) { "exited with code 0x{0:X8} after {1} s" -f $p.ExitCode, [int]$t; break }
    if ($t -gt $Seconds + 30) {
        $dump = Join-Path $logs "hang-$Name.dmp"
        $result = & (Join-Path $PSScriptRoot 'dump-process.ps1') -ProcessId $p.Id -Out $dump
        Stop-Process -Id $p.Id -Force
        "killed after $([int]$t) s (memory dump: $result)"
        break
    }
    $p.Refresh()
    $h = $p.MainWindowHandle
    if ($h -eq [IntPtr]::Zero) { continue }
    foreach ($s in $keyPlan) {
        if (-not $s.Done -and $t -ge $s.At) { Send-Key $h $s.Value; $s.Done = $true; "t=$([int]$t)s: key $($s.Value)" }
    }
    foreach ($s in $padPlan) {
        if (-not $s.Done -and $t -ge $s.At) {
            Set-Content -Path $padFile -Value $s.Value -NoNewline -Encoding ascii
            Start-Sleep -Milliseconds $(if ($s.Hold) { [int]$s.Hold } else { $PadHoldMs })
            Set-Content -Path $padFile -Value '' -NoNewline -Encoding ascii
            $s.Done = $true
            "t=$([int]$t)s: pad $($s.Value)"
        }
    }
    if ($BurstAt -gt 0 -and $t -ge $BurstAt) {
        # As fast as PrintWindow goes, kept in memory, saved afterwards.
        $BurstAt = 0
        $frames = New-Object System.Collections.ArrayList
        $sw = [Diagnostics.Stopwatch]::StartNew()
        for ($i = 0; $i -lt $BurstCount; ++$i) {
            $bmp = Save-Window $h
            if ($bmp) { [void]$frames.Add($bmp) }
        }
        $ms = $sw.ElapsedMilliseconds
        for ($i = 0; $i -lt $frames.Count; ++$i) {
            $frames[$i].Save((Join-Path $shots ("b{0:D4}.png" -f $i)), [System.Drawing.Imaging.ImageFormat]::Png)
            $frames[$i].Dispose()
        }
        "t=$([int]$t)s: burst of $($frames.Count) in $ms ms"
    }
    if ($Every -le 0 -or $t -lt $nextShot) { continue }
    $nextShot += $Every
    $bmp = Save-Window $h
    if (-not $bmp) { continue }
    $bmp.Save((Join-Path $shots ("t{0:D3}.png" -f [int]$t)), [System.Drawing.Imaging.ImageFormat]::Png)
    "t=$([int]$t)s: shot $($bmp.Width)x$($bmp.Height)"
    $bmp.Dispose()
}
