<#
.SYNOPSIS
    Cross-compiles and links the full Vulkan 1.3 GPU-enabled ARM64 AOT binary (ds2-aot-gpu) for Android API 33.
.DESCRIPTION
    Reuses lifted ARM64 shard objects from build/android-cpu/obj, builds build/android-gpu/libdcpgpu.a,
    compiles the full C runtime (including SDL3 audio/pad + FreeType fonts), and links ds2-aot-gpu.
#>
param(
    [string]$NdkDir = "",
    [int]$ApiLevel = 33,
    [string]$DepsDir = "build\android-deps\install-arm64-api33",
    [string]$GpuBuildDir = "build\android-gpu",
    [string]$CpuObjDir = "build\android-cpu\obj",
    [string]$OutDir = "build\android-gpu-bin"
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
    throw "Android NDK not found."
}

function Find-Ninja {
    $cmd = Get-Command ninja -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $msys = "C:\msys64\clang64\bin\ninja.exe"
    if (Test-Path $msys) { return $msys }
    throw "ninja not found."
}

$Ndk = Find-Ndk $NdkDir
$Ninja = Find-Ninja
$Clang = Join-Path $Ndk "toolchains\llvm\prebuilt\windows-x86_64\bin\clang.exe"
$ClangXX = Join-Path $Ndk "toolchains\llvm\prebuilt\windows-x86_64\bin\clang++.exe"

$DepsPath = if ([System.IO.Path]::IsPathRooted($DepsDir)) { $DepsDir } else { Join-Path $RepoRoot $DepsDir }
$GpuPath = if ([System.IO.Path]::IsPathRooted($GpuBuildDir)) { $GpuBuildDir } else { Join-Path $RepoRoot $GpuBuildDir }
$CpuObjs = if ([System.IO.Path]::IsPathRooted($CpuObjDir)) { $CpuObjDir } else { Join-Path $RepoRoot $CpuObjDir }
$OutPath = if ([System.IO.Path]::IsPathRooted($OutDir)) { $OutDir } else { Join-Path $RepoRoot $OutDir }
$ObjDir = Join-Path $OutPath "obj"

if (-not (Test-Path (Join-Path $CpuObjs "asm_shard_000.S.o"))) {
    throw "Run tools\build_android_cpu.ps1 first to assemble the 32 lifted ARM64 shards."
}

# 1. Build/update libdcpgpu.a
Write-Host "[1/2] Updating libdcpgpu.a (Android ARM64 API $ApiLevel)..."
& cmake --build $GpuPath
if ($LASTEXITCODE -ne 0) { throw "Failed to build libdcpgpu.a" }

# 2. Compile full runtime + link ds2-aot-gpu
New-Item -ItemType Directory -Force -Path $ObjDir | Out-Null

function NinjaPath([string]$p) {
    return ($p -replace '\\', '/' -replace ':', '$:')
}

$TargetTriple = "aarch64-linux-android$ApiLevel"
$RepoFwd = $RepoRoot -replace '\\', '/'
$DepsFwd = $DepsPath -replace '\\', '/'
$NotoSans = "$RepoFwd/third_party/fonts/NotoSans-Regular.ttf"

$CFlags = "--target=$TargetTriple -O2 -g -std=gnu11 -DDCP_AOT_BACKEND=1 -Wall -Wextra -Werror -Wno-unused-function -fno-omit-frame-pointer -fmacro-prefix-map=$RepoFwd/= -I$RepoFwd -I$RepoFwd/src -I$RepoFwd/launcher -I$RepoFwd/recomp/runtime -I$DepsFwd/include -I$DepsFwd/include/freetype2"
$FontCFlags = "$CFlags -DDCP_NOTO_SANS_PATH=\`"$NotoSans\`""

$RuntimeCSources = @(
    "src\loader_aot.c",
    "src\runtime.c",
    "src\runtime_ajm.c",
    "src\runtime_audio.c",
    "src\runtime_avplayer.c",
    "src\runtime_content.c",
    "src\runtime_dcp.c",
    "src\runtime_eventflag.c",
    "src\runtime_fiber.c",
    "src\runtime_file.c",
    "src\runtime_kernel.c",
    "src\runtime_log_posix.c",
    "src\runtime_memory.c",
    "src\runtime_mp3_none.c",
    "src\runtime_mutex.c",
    "src\runtime_offline.c",
    "src\runtime_pad.c",
    "src\runtime_rtc.c",
    "src\runtime_rwlock.c",
    "src\runtime_savedata.c",
    "src\runtime_sema.c",
    "src\runtime_services.c",
    "src\runtime_thread.c",
    "src\runtime_time.c",
    "src\runtime_trophy_stubs.c",
    "recomp\runtime\aot_runtime.c"
)

$ReuseObjs = @()
$ReuseObjs += (Get-ChildItem (Join-Path $CpuObjs "asm_*.o") | Sort-Object Name | ForEach-Object { $_.FullName })
$ReuseObjs += (Get-ChildItem (Join-Path $CpuObjs "atrac9_*.o") | Sort-Object Name | ForEach-Object { $_.FullName })

$StaticLibs = @(
    (Join-Path $GpuPath "libdcpgpu.a"),
    (Join-Path $GpuPath "third_party\sirit\src\libsirit.a"),
    (Join-Path $GpuPath "third_party\fsr-vulkan\libffx_vulkan_portable.a"),
    (Join-Path $GpuPath "third_party\fsr-vulkan\libffx_vulkan_fsr3_vk_backend_1_1_4.a"),
    (Join-Path $GpuPath "third_party\fsr-vulkan\libffx_vulkan_fsr3_host_1_1_4.a"),
    (Join-Path $GpuPath "third_party\miniz\libminiz.a"),
    (Join-Path $DepsPath "lib\libSDL3.a"),
    (Join-Path $DepsPath "lib\libfreetype.a"),
    (Join-Path $DepsPath "lib\libpng16.a"),
    (Join-Path $DepsPath "lib\libfmt.a"),
    (Join-Path $DepsPath "lib\libxxhash.a"),
    (Join-Path $DepsPath "lib\libadrenotools.a"),
    (Join-Path $DepsPath "lib\liblinkernsbypass.a")
)

$LdFlags = "--target=$TargetTriple -static-libstdc++ -Wl,--exclude-libs,ALL -Wl,--gc-sections -lvulkan -lz -landroid -lmediandk -llog -lOpenSLES -lGLESv2 -lEGL -lm -ldl"

$sb = [System.Text.StringBuilder]::new()
[void]$sb.AppendLine("clang = $(NinjaPath $Clang)")
[void]$sb.AppendLine("clangxx = $(NinjaPath $ClangXX)")
[void]$sb.AppendLine("cflags = $CFlags")
[void]$sb.AppendLine("font_cflags = $FontCFlags")
[void]$sb.AppendLine("ldflags = $LdFlags")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("rule cc")
[void]$sb.AppendLine('  command = "$clang" $cflags -MMD -MF $out.d -c $in -o $out')
[void]$sb.AppendLine("  depfile = `$out.d")
[void]$sb.AppendLine("  deps = gcc")
[void]$sb.AppendLine("  description = CC `$out")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("rule cc_font")
[void]$sb.AppendLine('  command = "$clang" $font_cflags -MMD -MF $out.d -c $in -o $out')
[void]$sb.AppendLine("  depfile = `$out.d")
[void]$sb.AppendLine("  deps = gcc")
[void]$sb.AppendLine("  description = CC(font) `$out")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("rule link")
[void]$sb.AppendLine('  command = "$clangxx" @$out.rsp $ldflags -o $out')
[void]$sb.AppendLine("  rspfile = `$out.rsp")
[void]$sb.AppendLine("  rspfile_content = `$in")
[void]$sb.AppendLine("  description = LINK `$out")
[void]$sb.AppendLine("")

$LinkInputs = [System.Collections.Generic.List[string]]::new()

foreach ($rel in $RuntimeCSources) {
    $src = Join-Path $RepoRoot $rel
    $name = ($rel -replace '[\\/:]', '_') + ".o"
    $obj = Join-Path $ObjDir $name
    [void]$sb.AppendLine("build $(NinjaPath $obj): cc $(NinjaPath $src)")
    $LinkInputs.Add((NinjaPath $obj))
}

$fontSrc = Join-Path $RepoRoot "src\runtime_font.c"
$fontObj = Join-Path $ObjDir "src_runtime_font.c.o"
[void]$sb.AppendLine("build $(NinjaPath $fontObj): cc_font $(NinjaPath $fontSrc)")
$LinkInputs.Add((NinjaPath $fontObj))

foreach ($o in $ReuseObjs) { $LinkInputs.Add((NinjaPath $o)) }
foreach ($l in $StaticLibs) {
    if (Test-Path $l) { $LinkInputs.Add((NinjaPath $l)) }
}

$OutBin = Join-Path $OutPath "ds2-aot-gpu"
[void]$sb.AppendLine("")
[void]$sb.AppendLine("build $(NinjaPath $OutBin): link $($LinkInputs -join ' ')")
[void]$sb.AppendLine("default $(NinjaPath $OutBin)")

[System.IO.File]::WriteAllText((Join-Path $OutPath "build.ninja"), $sb.ToString())

Write-Host "[2/2] Linking $OutBin (target: $TargetTriple)..."
& $Ninja -C $OutPath
if ($LASTEXITCODE -ne 0) { throw "Failed to link ds2-aot-gpu" }

$SizeMB = [Math]::Round((Get-Item $OutBin).Length / 1MB, 2)
Write-Host "Built $OutBin ($SizeMB MiB)"
