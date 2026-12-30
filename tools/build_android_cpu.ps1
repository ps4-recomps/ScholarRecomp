<#
.SYNOPSIS
    Cross-compiles the headless ARM64 AOT binary (ds2-aot-cpu) for Android ARM64 (API 33).
.DESCRIPTION
    1. Builds ds2-recomp.exe (host x86-64) if needed.
    2. Lifts boot.bin into build/recomp_all (32 shards + import thunks + dispatch table).
    3. Generates build/android-cpu/build.ninja and builds build/android-cpu/ds2-aot-cpu
       with Android NDK aarch64-linux-android33-clang.
#>
param(
    [string]$BootBin = "build\image\CUSA01589-1.02\boot.bin",
    [string]$RecompDir = "build\recomp_all",
    [string]$OutDir = "build\android-cpu",
    [string]$NdkDir = "",
    [int]$ApiLevel = 33,
    [switch]$Relift,
    [switch]$SkipHostBuild
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path

function Find-Ndk {
    param([string]$Explicit)
    if ($Explicit -and (Test-Path $Explicit)) { return (Resolve-Path $Explicit).Path }
    if ($env:ANDROID_NDK_HOME -and (Test-Path $env:ANDROID_NDK_HOME)) { return (Resolve-Path $env:ANDROID_NDK_HOME).Path }
    if ($env:ANDROID_NDK_ROOT -and (Test-Path $env:ANDROID_NDK_ROOT)) { return (Resolve-Path $env:ANDROID_NDK_ROOT).Path }
    $roots = @()
    if ($env:ANDROID_HOME) { $roots += (Join-Path $env:ANDROID_HOME "ndk") }
    if ($env:ANDROID_SDK_ROOT) { $roots += (Join-Path $env:ANDROID_SDK_ROOT "ndk") }
    if ($env:LOCALAPPDATA) { $roots += (Join-Path $env:LOCALAPPDATA "Android\Sdk\ndk") }
    $roots += "C:\Android\Sdk\ndk"
    foreach ($r in $roots) {
        if (Test-Path $r) {
            $vers = Get-ChildItem -Directory $r | Sort-Object Name -Descending
            if ($vers.Count -gt 0) { return $vers[0].FullName }
        }
    }
    throw "Android NDK not found. Pass -NdkDir or set ANDROID_NDK_HOME."
}

function Find-Ninja {
    $cmd = Get-Command ninja -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $msys = "C:\msys64\clang64\bin\ninja.exe"
    if (Test-Path $msys) { return $msys }
    throw "ninja not found on PATH or in MSYS2 CLANG64."
}

$Ndk = Find-Ndk $NdkDir
$Ninja = Find-Ninja
$Clang = Join-Path $Ndk "toolchains\llvm\prebuilt\windows-x86_64\bin\clang.exe"
if (-not (Test-Path $Clang)) { throw "NDK clang not found at $Clang" }

$TargetTriple = "aarch64-linux-android$ApiLevel"
$BootPath = if ([System.IO.Path]::IsPathRooted($BootBin)) { $BootBin } else { Join-Path $RepoRoot $BootBin }
$RecompPath = if ([System.IO.Path]::IsPathRooted($RecompDir)) { $RecompDir } else { Join-Path $RepoRoot $RecompDir }
$OutPath = if ([System.IO.Path]::IsPathRooted($OutDir)) { $OutDir } else { Join-Path $RepoRoot $OutDir }
$ObjDir = Join-Path $OutPath "obj"

if (-not (Test-Path $BootPath)) { throw "boot.bin not found at $BootPath" }

# 1. Build host ds2-recomp.exe
$RecompExe = Join-Path $RepoRoot "build\cmake\clang64\bin\ds2-recomp.exe"
if (-not $SkipHostBuild) {
    $env:PATH = "C:\msys64\clang64\bin;$env:PATH"
    Write-Host "[1/3] Building ds2-recomp.exe..."
    & $Ninja -C (Join-Path $RepoRoot "build\cmake\clang64") ds2-recomp
    if ($LASTEXITCODE -ne 0) { throw "Failed to build ds2-recomp" }
}
if (-not (Test-Path $RecompExe)) { throw "ds2-recomp.exe not found at $RecompExe" }

# 2. Lift boot.bin into build/recomp_all if needed
$ThunksFile = Join-Path $RecompPath "ds2_import_thunks.S"
$NeedLift = $Relift -or (-not (Test-Path $ThunksFile)) -or ((Get-Item $RecompExe).LastWriteTime -gt (Get-Item $ThunksFile).LastWriteTime)
if ($NeedLift) {
    Write-Host "[2/3] Lifting $BootPath -> $RecompPath (32 shards)..."
    New-Item -ItemType Directory -Force -Path $RecompPath | Out-Null
    & $RecompExe lift $BootPath -o $RecompPath --module all --shards 32
    if ($LASTEXITCODE -ne 0) { throw "ds2-recomp lift failed" }
} else {
    Write-Host "[2/3] Reusing existing lifted shards in $RecompPath (pass -Relift to regenerate)"
}

# 3. Generate build.ninja for Android ARM64 headless AOT binary
New-Item -ItemType Directory -Force -Path $ObjDir | Out-Null

function NinjaPath([string]$p) {
    return ($p -replace '\\', '/' -replace ':', '$:')
}

$CFlags = "--target=$TargetTriple -O2 -g -std=gnu11 -DDCP_AOT_BACKEND=1 -Wall -Wextra -Werror -Wno-unused-function -fno-omit-frame-pointer -fmacro-prefix-map=$($RepoRoot -replace '\\','/')/= -I$($RepoRoot -replace '\\','/') -I$($RepoRoot -replace '\\','/')/src -I$($RepoRoot -replace '\\','/')/recomp/runtime"
$AtracCFlags = "--target=$TargetTriple -O2 -g -std=gnu11 -w"
$AsmFlags = "--target=$TargetTriple -O2 -g"
$LdFlags = "--target=$TargetTriple -Wl,--export-dynamic -lm -ldl -llog -lmediandk"

$RuntimeCSources = @(
    "src\loader_aot.c",
    "src\runtime.c",
    "src\runtime_ajm.c",
    "src\runtime_avplayer.c",
    "src\runtime_content.c",
    "src\runtime_dcp.c",
    "src\runtime_eventflag.c",
    "src\runtime_fiber.c",
    "src\runtime_file.c",
    "src\runtime_headless_stubs.c",
    "src\runtime_kernel.c",
    "src\runtime_log_posix.c",
    "src\runtime_memory.c",
    "src\runtime_mp3_none.c",
    "src\runtime_mutex.c",
    "src\runtime_offline.c",
    "src\runtime_rtc.c",
    "src\runtime_rwlock.c",
    "src\runtime_savedata.c",
    "src\runtime_sema.c",
    "src\runtime_services.c",
    "src\runtime_thread.c",
    "src\runtime_time.c",
    "recomp\runtime\aot_runtime.c"
)

$AtracCSources = Get-ChildItem (Join-Path $RepoRoot "third_party\LibAtrac9\C\src\*.c") | ForEach-Object { $_.FullName }
$AsmSources = @( (Join-Path $RepoRoot "recomp\runtime\aot_trampoline.S") )
$AsmSources += (Get-ChildItem (Join-Path $RecompPath "*.S") | Sort-Object Name | ForEach-Object { $_.FullName })

$sb = [System.Text.StringBuilder]::new()
[void]$sb.AppendLine("clang = $(NinjaPath $Clang)")
[void]$sb.AppendLine("cflags = $CFlags")
[void]$sb.AppendLine("atrac_cflags = $AtracCFlags")
[void]$sb.AppendLine("asmflags = $AsmFlags")
[void]$sb.AppendLine("ldflags = $LdFlags")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("rule cc")
[void]$sb.AppendLine('  command = "$clang" $cflags -MMD -MF $out.d -c $in -o $out')
[void]$sb.AppendLine("  depfile = `$out.d")
[void]$sb.AppendLine("  deps = gcc")
[void]$sb.AppendLine("  description = CC `$out")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("rule cc_atrac")
[void]$sb.AppendLine('  command = "$clang" $atrac_cflags -c $in -o $out')
[void]$sb.AppendLine("  description = CC(atrac9) `$out")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("rule as")
[void]$sb.AppendLine('  command = "$clang" $asmflags -c $in -o $out')
[void]$sb.AppendLine("  description = AS `$out")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("rule link")
[void]$sb.AppendLine('  command = "$clang" $ldflags @$out.rsp -o $out')
[void]$sb.AppendLine("  rspfile = `$out.rsp")
[void]$sb.AppendLine("  rspfile_content = `$in")
[void]$sb.AppendLine("  description = LINK `$out")
[void]$sb.AppendLine("")

$AllObjs = [System.Collections.Generic.List[string]]::new()

foreach ($rel in $RuntimeCSources) {
    $src = Join-Path $RepoRoot $rel
    $name = ($rel -replace '[\\/:]', '_') + ".o"
    $obj = Join-Path $ObjDir $name
    [void]$sb.AppendLine("build $(NinjaPath $obj): cc $(NinjaPath $src)")
    $AllObjs.Add((NinjaPath $obj))
}

foreach ($src in $AtracCSources) {
    $name = "atrac9_" + [System.IO.Path]::GetFileName($src) + ".o"
    $obj = Join-Path $ObjDir $name
    [void]$sb.AppendLine("build $(NinjaPath $obj): cc_atrac $(NinjaPath $src)")
    $AllObjs.Add((NinjaPath $obj))
}

foreach ($src in $AsmSources) {
    $name = "asm_" + [System.IO.Path]::GetFileName($src) + ".o"
    $obj = Join-Path $ObjDir $name
    [void]$sb.AppendLine("build $(NinjaPath $obj): as $(NinjaPath $src)")
    $AllObjs.Add((NinjaPath $obj))
}

$OutBin = Join-Path $OutPath "ds2-aot-cpu"
[void]$sb.AppendLine("")
[void]$sb.AppendLine("build $(NinjaPath $OutBin): link $($AllObjs -join ' ')")
[void]$sb.AppendLine("default $(NinjaPath $OutBin)")

$NinjaFile = Join-Path $OutPath "build.ninja"
[System.IO.File]::WriteAllText($NinjaFile, $sb.ToString())

Write-Host "[3/3] Cross-compiling & linking $OutBin (target: $TargetTriple)..."
& $Ninja -C $OutPath
if ($LASTEXITCODE -ne 0) { throw "Android ARM64 build failed" }

$SizeMB = [Math]::Round((Get-Item $OutBin).Length / 1MB, 2)
Write-Host "Built $OutBin ($SizeMB MiB)"
