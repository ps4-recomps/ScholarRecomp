<#
.SYNOPSIS
  Runs upstream shadPS4 (the reference emulator) on the game for a while: scheduled keys, screenshots.
.DESCRIPTION
  For comparisons with the port (AGENTS.md: compare against the reference before guessing). shadPS4's keyboard
  bindings: cross = n, circle = b, options = enter. Screenshots go to build\ds2logs\shots-<Name>.
.EXAMPLE
  tools\shadps4-run.ps1 -Name sps1 -Game build\test\app-enus\eboot.bin -Seconds 110 -Every 50 -Keys '30=n'
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Name,
    [Parameter(Mandatory)][string]$Game,
    # Default: the first build\tools\shadps4-*\shadPS4.exe.
    [string]$Exe = '',
    [int]$Seconds = 120,
    [int]$Every = 10,
    # "<second>=<key>[,...]": a-z, enter, space, up, down, left, right, esc
    [string]$Keys = ''
)

. (Join-Path $PSScriptRoot '_common.ps1')
$root = $script:RepoRoot
if (-not $Exe) {
    $Exe = (Get-ChildItem (Join-Path $root 'build\tools') -Filter shadPS4.exe -Recurse -ErrorAction SilentlyContinue |
            Select-Object -First 1).FullName
    if (-not $Exe) { Stop-Tool 'shadPS4.exe not found under build\tools; pass -Exe.' }
}
$Game = (Resolve-Path (Join-Path $root $Game)).Path
$shots = Join-Path $root "build\d3logs\shots-$Name"
New-Item -ItemType Directory -Force $shots | Out-Null

Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class DcpShadWindow {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern uint MapVirtualKey(uint code, uint type);
  [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
}
"@
[DcpShadWindow]::SetProcessDPIAware() | Out-Null
$vk = @{ enter = 0x0D; space = 0x20; esc = 0x1B; left = 0x25; up = 0x26; right = 0x27; down = 0x28 }
function Send-Key([IntPtr]$h, [string]$key) {
    $code = if ($vk.ContainsKey($key)) { $vk[$key] } else { [int][char]$key.ToUpper() }
    $ext = if ($code -ge 0x25 -and $code -le 0x28) { 1 } else { 0 }
    $scan = [DcpShadWindow]::MapVirtualKey($code, 0)
    [DcpShadWindow]::SetForegroundWindow($h) | Out-Null
    Start-Sleep -Milliseconds 100
    [DcpShadWindow]::keybd_event($code, $scan, $ext, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 150
    [DcpShadWindow]::keybd_event($code, $scan, 2 -bor $ext, [UIntPtr]::Zero)
}
$schedule = foreach ($item in ($Keys -split ',' | Where-Object { $_ })) {
    $parts = $item.Split('=')
    [pscustomobject]@{ At = [int]$parts[0]; Key = $parts[1]; Done = $false }
}

$p = Start-Process -FilePath $Exe -ArgumentList @('-g', "`"$Game`"") -WorkingDirectory (Split-Path $Exe) -PassThru
$t0 = Get-Date
Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
$ae = [System.Windows.Automation.AutomationElement]
for ($k = 0; $k -lt 30 -and -not $p.HasExited; $k++) {
    Start-Sleep -Milliseconds 500
    $cond = New-Object System.Windows.Automation.PropertyCondition($ae::NameProperty, 'Save Migration')
    $dialog = $ae::RootElement.FindFirst([System.Windows.Automation.TreeScope]::Children, $cond)
    if (-not $dialog) { continue }
    $bcond = New-Object System.Windows.Automation.PropertyCondition($ae::NameProperty, 'Do nothing')
    $button = $dialog.FindFirst([System.Windows.Automation.TreeScope]::Descendants, $bcond)
    if ($button) {
        $button.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
        "save migration dialog: answered 'Do nothing' at $([int]((Get-Date) - $t0).TotalSeconds) s"
    }
    break
}

$nextShot = $Every
while ($true) {
    Start-Sleep -Milliseconds 250
    $t = ((Get-Date) - $t0).TotalSeconds
    if ($t -ge $Seconds) { break }
    if ($p.HasExited) { "exited with code $($p.ExitCode) after $([int]$t) s"; break }
    $p.Refresh()
    $h = $p.MainWindowHandle
    if ($h -eq [IntPtr]::Zero) { continue }
    foreach ($s in $schedule) {
        if (-not $s.Done -and $t -ge $s.At) { Send-Key $h $s.Key; $s.Done = $true; "t=$([int]$t)s: key $($s.Key)" }
    }
    if ($Every -le 0 -or $t -lt $nextShot) { continue }
    $nextShot += $Every
    $r = New-Object DcpShadWindow+RECT
    [DcpShadWindow]::GetWindowRect($h, [ref]$r) | Out-Null
    $w = $r.R - $r.L; $hh = $r.B - $r.T
    if ($w -le 0 -or $hh -le 0) { continue }
    $bmp = New-Object System.Drawing.Bitmap $w, $hh
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $hdc = $g.GetHdc(); [DcpShadWindow]::PrintWindow($h, $hdc, 2) | Out-Null; $g.ReleaseHdc($hdc)
    $bmp.Save((Join-Path $shots ("t{0:D3}.png" -f [int]$t)), [System.Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $bmp.Dispose()
    "t=$([int]$t)s: shot"
}
if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force; "stopped after $Seconds s" }
