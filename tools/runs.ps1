<#
.SYNOPSIS
  Repeated driven runs (tools\drive.ps1) over one or more variants, with a line of results per run.
.DESCRIPTION
  Each variant is a set of environment variables ("NAME=value;NAME=value"; '' = the defaults); variants
  alternate run by run so slow drifts hit all of them. Before each run the user folder can be restored from a
  saved state (-Template, a folder under build\, e.g. a hero in adventure mode; saves stay outside git).
  Frame stats are always on (DCP_FRAME_STATS=1). Per run it prints: how the run ended, the first fault, the
  average frame rate of the last third of the run, stale flips (VideoOut: stale flip, a hint only) and, with
  -FrameDump, the frame scan's events (tools\frame_scan.py; the dump is deleted afterwards unless -Keep).
  A run alive 30 s past its --timeout counts as hung (drive.ps1 dumps its memory first).
.EXAMPLE
  # Draw pipeline on and off in the Act V town, three runs each:
  tools\runs.ps1 -Name town -Runs 3 -Seconds 190 -Template d3user-adventure -PadHoldMs 250 `
      -Pad '30=cross,40=cross,78=down,84=r1,88=r1,93=lx=0,99=cross,106=cross' `
      -Variants 'DCP_DISABLE_OPTIMIZATIONS=0x2000000010', ''
  # UI flicker under stress: every frame from the start, scanned:
  tools\runs.ps1 -Name ui -Runs 2 -Seconds 100 -FrameDump 0,4800 -Scan ui -MinCells 3 `
      -Pad '30=cross,48=circle,54=circle,60=circle,66=down,70=down'
  # Start-up hangs: many short runs without input:
  tools\runs.ps1 -Name start -Runs 60 -Seconds 20
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Name,
    [int]$Runs = 1,
    [string[]]$Variants = @(''),
    [int]$Seconds = 120,
    [string]$Pad = '',
    [int]$PadHoldMs = 300,
    [string]$Keys = '',
    # A folder under build\ copied over the user folder before each run.
    [string]$Template = '',
    # "<seconds after the first frame>,<frames>": DCP_FRAME_DUMP for each run, then scanned.
    [int[]]$FrameDump = @(),
    [ValidateSet('ui', 'strict', 'flash')][string]$Scan = 'ui',
    [int]$MinCells = 1,
    [switch]$Keep,
    # Screenshot interval passed to drive.ps1.
    [int]$Every = 0
)

. (Join-Path $PSScriptRoot '_common.ps1')
$root = $script:RepoRoot
$logs = Join-Path $root 'build\d3logs'
$python = Get-Python
$user = 'build\d3user'
$summary = @{}
$env:DCP_FRAME_STATS = '1'
foreach ($i in 1..$Runs) {
    $v = 0
    foreach ($variant in $Variants) {
        ++$v
        $run = if ($Variants.Count -gt 1) { "$Name$i-v$v" } else { "$Name$i" }
        $set = @()
        foreach ($pair in ($variant -split ';' | Where-Object { $_ })) {
            $k, $val = $pair.Split([char[]]'=', 2)
            Set-Item -Path "env:$k" -Value $val
            $set += $k
        }
        if ($Template) {
            robocopy (Join-Path $root "build\$Template") (Join-Path $root $user) /MIR /NFL /NDL /NJH /NJS | Out-Null
        }
        $dump = $null
        if ($FrameDump.Count -eq 2) {
            $dump = Join-Path $logs "dump-$run"
            if (Test-Path $dump) { Remove-Item -Recurse -Force $dump }
            New-Item -ItemType Directory -Force $dump | Out-Null
            $env:DCP_FRAME_DUMP = $dump
            $env:DCP_FRAME_DUMP_AT = "$($FrameDump[0])"
            $env:DCP_FRAME_DUMP_COUNT = "$($FrameDump[1])"
        }
        $end = & (Join-Path $PSScriptRoot 'drive.ps1') -Name $run -Seconds $Seconds -Every $Every -Pad $Pad `
            -PadHoldMs $PadHoldMs -Keys $Keys -User $user | Select-Object -Last 1
        foreach ($k in $set + @('DCP_FRAME_DUMP', 'DCP_FRAME_DUMP_AT', 'DCP_FRAME_DUMP_COUNT')) {
            Set-Item -Path "env:$k" -Value $null
        }

        $console = Join-Path $logs "console-$run.txt"
        $errors = Join-Path $logs "console-$run-err.txt"
        $first = Select-String -Path $console, $errors -Pattern '^Fault|^STOP|Unhandled|fault storm' `
                     -ErrorAction SilentlyContinue | Select-Object -First 1
        $fault = if ($first) { $first.Line } else { '' }
        $stats = @(Select-String -Path $console -Pattern 'Frame stats: ([0-9.]+) FPS')
        $tail = @($stats | Select-Object -Last ([Math]::Max(1, [int]($stats.Count / 3))))
        $fps = if ($stats.Count) { ($tail | ForEach-Object { [double]$_.Matches[0].Groups[1].Value } |
                                    Measure-Object -Average).Average } else { 0 }
        $stale = @(Select-String -Path $console -Pattern 'VideoOut: stale flip').Count
        $events = ''
        if ($dump) {
            $scanArgs = @('-I', (Join-Path $PSScriptRoot 'frame_scan.py'), $Scan, $dump, '--save', "$dump-events")
            if ($Scan -eq 'ui') { $scanArgs += @('--min-cells', "$MinCells") }
            $out = & $python.Exe @($python.Args) @scanArgs
            $events = ($out | Select-Object -First 1) -replace '^.*: ', ''
            if (-not $Keep) { Get-ChildItem $dump -Filter *.ppm | Remove-Item -Force }
        }
        $hung = $end -match '^killed'
        $line = "{0} [{1}]: {2:N1} FPS, stale flips {3}{4}, end=[{5}] fault=[{6}]" -f $run, $variant, $fps, $stale,
            $(if ($dump) { ", $events" } else { '' }), $end, $fault
        $line
        if (-not $summary.ContainsKey($variant)) { $summary[$variant] = @{ runs = 0; failed = 0; fps = @() } }
        $summary[$variant].runs++
        if ($hung -or $fault) { $summary[$variant].failed++ }
        $summary[$variant].fps += $fps
    }
}
$env:DCP_FRAME_STATS = $null
foreach ($variant in $Variants) {
    $s = $summary[$variant]
    "SUMMARY $Name [{0}]: {1} runs, {2} hung or faulted, {3:N1} FPS average" -f $variant, $s.runs, $s.failed,
        (($s.fps | Measure-Object -Average).Average)
}
