<#
.SYNOPSIS
    Fetches and cross-compiles Android ARM64 (API 33) dependencies for dcpgpu and the Android port.
.DESCRIPTION
    Installs static libraries and isolated headers into build/android-deps/install-arm64-api33:
      - Header-only: boost, tsl/robin_map, vma, vulkan (C++ vulkan.hpp)
      - Static libs: fmt, xxHash, libpng, FreeType, SDL3, libadrenotools
#>
param(
    [string]$NdkDir = "",
    [int]$ApiLevel = 33,
    [string]$HostIncludeDir = "C:\msys64\clang64\include",
    [string]$OutRoot = "build\android-deps"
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
    throw "ninja not found."
}

$Ndk = Find-Ndk $NdkDir
$Ninja = Find-Ninja
$Toolchain = Join-Path $Ndk "build\cmake\android.toolchain.cmake"
$Clang = Join-Path $Ndk "toolchains\llvm\prebuilt\windows-x86_64\bin\clang.exe"
$LlvmAr = Join-Path $Ndk "toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-ar.exe"

$DepsRoot = if ([System.IO.Path]::IsPathRooted($OutRoot)) { $OutRoot } else { Join-Path $RepoRoot $OutRoot }
$SrcDir = Join-Path $DepsRoot "src"
$BuildDir = Join-Path $DepsRoot "b"
$InstallDir = Join-Path $DepsRoot "install-arm64-api$ApiLevel"
$IncDir = Join-Path $InstallDir "include"
$LibDir = Join-Path $InstallDir "lib"

New-Item -ItemType Directory -Force -Path $SrcDir, $BuildDir, $IncDir, $LibDir | Out-Null

function Ensure-Repo {
    param([string]$Name, [string]$Url, [string]$Tag, [switch]$Recursive)
    $dst = Join-Path $SrcDir $Name
    if (Test-Path $dst) { return $dst }
    Write-Host "Cloning $Name ($Tag)..."
    $args = @("clone", "--depth", "1")
    if ($Tag) { $args += @("--branch", $Tag) }
    if ($Recursive) { $args += "--recursive" }
    $args += @($Url, $dst)
    & git @args | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "git clone $Name failed" }
    return $dst
}

function Build-CMakeDep {
    param([string]$Name, [string]$Src, [string]$CheckFile, [string[]]$ExtraArgs)
    if (Test-Path (Join-Path $InstallDir $CheckFile)) {
        Write-Host "[skip] $Name already installed ($CheckFile)"
        return
    }
    Write-Host "[build] $Name (arm64-v8a, android-$ApiLevel)..."
    $b = Join-Path $BuildDir $Name
    $cmakeArgs = @(
        "-S", $Src, "-B", $b, "-G", "Ninja",
        "-DCMAKE_MAKE_PROGRAM=$Ninja",
        "-DCMAKE_TOOLCHAIN_FILE=$Toolchain",
        "-DANDROID_ABI=arm64-v8a",
        "-DANDROID_PLATFORM=android-$ApiLevel",
        "-DANDROID_STL=c++_static",
        "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_INSTALL_PREFIX=$InstallDir",
        "-DCMAKE_PREFIX_PATH=$InstallDir",
        "-DBUILD_SHARED_LIBS=OFF"
    ) + $ExtraArgs
    & cmake @cmakeArgs
    if ($LASTEXITCODE -ne 0) { throw "cmake configure $Name failed" }
    & cmake --build $b
    if ($LASTEXITCODE -ne 0) { throw "cmake build $Name failed" }
    & cmake --install $b
    if ($LASTEXITCODE -ne 0) { throw "cmake install $Name failed" }
}

# 1. Isolated header-only libraries (boost, tsl, vma, vulkan C++ headers)
foreach ($hdr in @("tsl", "vma", "vulkan", "vk_video", "boost")) {
    $srcHdr = Join-Path $HostIncludeDir $hdr
    $dstHdr = Join-Path $IncDir $hdr
    if (-not (Test-Path $dstHdr) -and (Test-Path $srcHdr)) {
        Write-Host "[copy] header-only $hdr -> $dstHdr..."
        & robocopy $srcHdr $dstHdr /E /NFL /NDL /NJH /NJS /NC /NS /MT:8 | Out-Null
        if ($LASTEXITCODE -gt 7) { throw "robocopy $hdr failed ($LASTEXITCODE)" }
    }
}

# 2. fmt
$fmtSrc = Ensure-Repo "fmt" "https://github.com/fmtlib/fmt.git" "11.1.4"
Build-CMakeDep "fmt" $fmtSrc "lib\libfmt.a" @("-DFMT_TEST=OFF", "-DFMT_DOC=OFF", "-DFMT_FUZZ=OFF")

# 3. xxHash (single C translation unit)
$xxSrc = Ensure-Repo "xxHash" "https://github.com/Cyan4973/xxHash.git" "v0.8.3"
$xxLib = Join-Path $LibDir "libxxhash.a"
if (-not (Test-Path $xxLib)) {
    Write-Host "[build] xxHash (arm64-v8a, android-$ApiLevel)..."
    $xxObj = Join-Path $BuildDir "xxhash.o"
    & $Clang "--target=aarch64-linux-android$ApiLevel" -O3 -fPIC -c (Join-Path $xxSrc "xxhash.c") -o $xxObj
    if ($LASTEXITCODE -ne 0) { throw "xxhash compile failed" }
    & $LlvmAr rcs $xxLib $xxObj
    if ($LASTEXITCODE -ne 0) { throw "xxhash archive failed" }
    Copy-Item (Join-Path $xxSrc "xxhash.h") (Join-Path $IncDir "xxhash.h") -Force
} else {
    Write-Host "[skip] xxHash already installed"
}

# 4. libpng
$pngSrc = Ensure-Repo "libpng" "https://github.com/pnggroup/libpng.git" "v1.6.47"
Build-CMakeDep "libpng" $pngSrc "lib\libpng16.a" @(
    "-DPNG_SHARED=OFF", "-DPNG_STATIC=ON", "-DPNG_TESTS=OFF", "-DPNG_TOOLS=OFF",
    "-DPNG_FRAMEWORK=OFF", "-DPNG_HARDWARE_OPTIMIZATIONS=ON"
)

# 5. FreeType
$ftSrc = Ensure-Repo "freetype" "https://github.com/freetype/freetype.git" "VER-2-13-3"
Build-CMakeDep "freetype" $ftSrc "lib\libfreetype.a" @(
    "-DFT_DISABLE_BZIP2=ON", "-DFT_DISABLE_PNG=ON", "-DFT_DISABLE_HARFBUZZ=ON", "-DFT_DISABLE_BROTLI=ON"
)

# 6. SDL3
$sdlSrc = Ensure-Repo "SDL" "https://github.com/libsdl-org/SDL.git" "release-3.2.8"
Build-CMakeDep "SDL3" $sdlSrc "lib\libSDL3.a" @(
    "-DSDL_SHARED=OFF", "-DSDL_STATIC=ON", "-DSDL_TESTS=OFF", "-DSDL_EXAMPLES=OFF",
    "-DSDL_TEST_LIBRARY=OFF"
)

# 7. libadrenotools (custom Mesa Turnip driver loading on Adreno)
$adrenoSrc = Ensure-Repo "libadrenotools" "https://github.com/bylaws/libadrenotools.git" "" -Recursive
$adrenoLib = Join-Path $LibDir "libadrenotools.a"
if (-not (Test-Path $adrenoLib)) {
    Write-Host "[build] libadrenotools (arm64-v8a, android-$ApiLevel)..."
    $ab = Join-Path $BuildDir "libadrenotools"
    & cmake -S $adrenoSrc -B $ab -G Ninja `
        "-DCMAKE_MAKE_PROGRAM=$Ninja" `
        "-DCMAKE_TOOLCHAIN_FILE=$Toolchain" `
        "-DANDROID_ABI=arm64-v8a" `
        "-DANDROID_PLATFORM=android-$ApiLevel" `
        "-DANDROID_STL=c++_static" `
        "-DCMAKE_BUILD_TYPE=Release" `
        "-DBUILD_SHARED_LIBS=OFF"
    if ($LASTEXITCODE -ne 0) { throw "cmake configure libadrenotools failed" }
    & cmake --build $ab --target adrenotools main_hook hook_impl file_redirect_hook gsl_alloc_hook
    if ($LASTEXITCODE -ne 0) { throw "cmake build libadrenotools failed" }
    $builtAdreno = Get-ChildItem -Recurse $ab -Filter "libadrenotools.a" | Select-Object -First 1
    if (-not $builtAdreno) { throw "libadrenotools.a not found after build" }
    Copy-Item $builtAdreno.FullName $adrenoLib -Force
    $builtLinker = Get-ChildItem -Recurse $ab -Filter "liblinkernsbypass.a" | Select-Object -First 1
    if ($builtLinker) { Copy-Item $builtLinker.FullName (Join-Path $LibDir "liblinkernsbypass.a") -Force }
    foreach ($hookSo in @("libmain_hook.so", "libhook_impl.so", "libfile_redirect_hook.so", "libgsl_alloc_hook.so")) {
        $builtHook = Get-ChildItem -Recurse $ab -Filter $hookSo | Select-Object -First 1
        if ($builtHook) { Copy-Item $builtHook.FullName (Join-Path $LibDir $hookSo) -Force }
    }
    Copy-Item (Join-Path $adrenoSrc "include\adrenotools") (Join-Path $IncDir "adrenotools") -Recurse -Force
} else {
    Write-Host "[skip] libadrenotools already installed"
}

# 8. Zydis + Zycore (x86-64 decoder + formatter for on-device ARM64 AOT lifting)
$zydisSrc = Ensure-Repo "zydis" "https://github.com/zyantific/zydis.git" "v4.1.1" -Recursive
Build-CMakeDep "zydis" $zydisSrc "lib\libZydis.a" @(
    "-DZYDIS_BUILD_TOOLS=OFF", "-DZYDIS_BUILD_EXAMPLES=OFF", "-DZYDIS_BUILD_MAN=OFF",
    "-DZYDIS_BUILD_DOXYGEN=OFF", "-DZYDIS_FEATURE_ENCODER=OFF", "-DZYDIS_FEATURE_FORMATTER=ON",
    "-DZYAN_NO_LIBC=OFF"
)
if (-not (Test-Path (Join-Path $LibDir "libZycore.a"))) {
    $zycoreLib = Join-Path $BuildDir "zydis\zycore\libZycore.a"
    if (Test-Path $zycoreLib) { Copy-Item $zycoreLib (Join-Path $LibDir "libZycore.a") -Force }
}
if (-not (Test-Path (Join-Path $IncDir "Zycore\Defines.h"))) {
    Copy-Item (Join-Path $zydisSrc "dependencies\zycore\include\Zycore") (Join-Path $IncDir "Zycore") -Recurse -Force
    $zyExport = Join-Path $BuildDir "zydis\zycore\ZycoreExportConfig.h"
    if (Test-Path $zyExport) { Copy-Item $zyExport (Join-Path $IncDir "ZycoreExportConfig.h") -Force }
}

# 9. BoringSSL libcrypto (hardware ARMv8 AES/SHA2 + RSA for on-device PKG extraction & boot_image)
$bsslSrc = Ensure-Repo "boringssl" "https://github.com/google/boringssl.git" "0.20251124.0"
$bsslLib = Join-Path $LibDir "libcrypto.a"
if (-not (Test-Path $bsslLib)) {
    Write-Host "[build] boringssl libcrypto (arm64-v8a, android-$ApiLevel)..."
    $bb = Join-Path $BuildDir "boringssl"
    & cmake -S $bsslSrc -B $bb -G Ninja `
        "-DCMAKE_MAKE_PROGRAM=$Ninja" `
        "-DCMAKE_TOOLCHAIN_FILE=$Toolchain" `
        "-DANDROID_ABI=arm64-v8a" `
        "-DANDROID_PLATFORM=android-$ApiLevel" `
        "-DANDROID_STL=c++_static" `
        "-DCMAKE_BUILD_TYPE=Release" `
        "-DBUILD_SHARED_LIBS=OFF" `
        "-DBORINGSSL_ALLOW_CXX_RUNTIME=1"
    if ($LASTEXITCODE -ne 0) { throw "cmake configure boringssl failed" }
    & cmake --build $bb --target crypto
    if ($LASTEXITCODE -ne 0) { throw "cmake build boringssl crypto failed" }
    $builtCrypto = Get-ChildItem -Recurse $bb -Filter "libcrypto.a" | Select-Object -First 1
    if (-not $builtCrypto) { throw "libcrypto.a not found after build" }
    Copy-Item $builtCrypto.FullName $bsslLib -Force
    Copy-Item (Join-Path $bsslSrc "include\openssl") (Join-Path $IncDir "openssl") -Recurse -Force
} else {
    Write-Host "[skip] boringssl libcrypto already installed"
}

Write-Host "All Android ARM64 API $ApiLevel dependencies installed to $InstallDir"
