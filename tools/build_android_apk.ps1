<#
.SYNOPSIS
    Builds libmain.so (arm64-v8a, API 33) and packages a signed debug Android APK (build/android-apk/ds2-sotfs-debug.apk).
.DESCRIPTION
    1. Updates build/android-gpu/libdcpgpu.a.
    2. Compiles C runtime + loader_aot.c (-DDCP_ANDROID_APK=1) and links lib/arm64-v8a/libmain.so
       reusing lifted ARM64 shard objects from build/android-cpu/obj.
    3. Compiles Ds2Activity.java + SDL3-3.2.8.jar -> classes.dex via javac + d8.
    4. Packages, aligns, and signs build/android-apk/ds2-sotfs-debug.apk via aapt2 + zipalign + apksigner
       using an ephemeral local debug keystore under git-ignored build/android-apk/.
#>
param(
    [string]$SdkDir = "",
    [string]$NdkDir = "",
    [int]$ApiLevel = 33,
    [string]$DepsDir = "build\android-deps\install-arm64-api33",
    [string]$GpuBuildDir = "build\android-gpu",
    [string]$CpuObjDir = "build\android-cpu\obj",
    [string]$OutDir = "build\android-apk",
    [switch]$Strip
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path

function Find-Sdk {
    param([string]$Explicit)
    if ($Explicit -and (Test-Path $Explicit)) { return (Resolve-Path $Explicit).Path }
    if ($env:ANDROID_HOME -and (Test-Path $env:ANDROID_HOME)) { return (Resolve-Path $env:ANDROID_HOME).Path }
    if ($env:ANDROID_SDK_ROOT -and (Test-Path $env:ANDROID_SDK_ROOT)) { return (Resolve-Path $env:ANDROID_SDK_ROOT).Path }
    if (Test-Path "C:\Android\Sdk") { return "C:\Android\Sdk" }
    throw "Android SDK not found."
}

function Find-Ndk {
    param([string]$Explicit, [string]$Sdk)
    if ($Explicit -and (Test-Path $Explicit)) { return (Resolve-Path $Explicit).Path }
    if ($env:ANDROID_NDK_HOME -and (Test-Path $env:ANDROID_NDK_HOME)) { return (Resolve-Path $env:ANDROID_NDK_HOME).Path }
    $ndkRoot = Join-Path $Sdk "ndk"
    if (Test-Path $ndkRoot) {
        $vers = Get-ChildItem -Directory $ndkRoot | Sort-Object Name -Descending
        if ($vers.Count -gt 0) { return $vers[0].FullName }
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

$Sdk = Find-Sdk $SdkDir
$Ndk = Find-Ndk $NdkDir $Sdk
$Ninja = Find-Ninja

$BuildTools = (Get-ChildItem -Directory (Join-Path $Sdk "build-tools") | Sort-Object Name -Descending | Select-Object -First 1).FullName
$PlatformDir = (Get-ChildItem -Directory (Join-Path $Sdk "platforms") | Sort-Object Name -Descending | Select-Object -First 1).FullName
$AndroidJar = Join-Path $PlatformDir "android.jar"
$Aapt2 = Join-Path $BuildTools "aapt2.exe"
$D8 = Join-Path $BuildTools "d8.bat"
$ZipAlign = Join-Path $BuildTools "zipalign.exe"
$ApkSigner = Join-Path $BuildTools "apksigner.bat"

$Clang = Join-Path $Ndk "toolchains\llvm\prebuilt\windows-x86_64\bin\clang.exe"
$ClangXX = Join-Path $Ndk "toolchains\llvm\prebuilt\windows-x86_64\bin\clang++.exe"

$DepsPath = if ([System.IO.Path]::IsPathRooted($DepsDir)) { $DepsDir } else { Join-Path $RepoRoot $DepsDir }
$GpuPath = if ([System.IO.Path]::IsPathRooted($GpuBuildDir)) { $GpuBuildDir } else { Join-Path $RepoRoot $GpuBuildDir }
$CpuObjs = if ([System.IO.Path]::IsPathRooted($CpuObjDir)) { $CpuObjDir } else { Join-Path $RepoRoot $CpuObjDir }
$OutPath = if ([System.IO.Path]::IsPathRooted($OutDir)) { $OutDir } else { Join-Path $RepoRoot $OutDir }
$ObjDir = Join-Path $OutPath "obj"
$StageDir = Join-Path $OutPath "stage"
$LibArm64Dir = Join-Path $StageDir "lib\arm64-v8a"
$ClassesDir = Join-Path $OutPath "classes"

New-Item -ItemType Directory -Force -Path $ObjDir, $LibArm64Dir, $ClassesDir | Out-Null

# 1. Update libdcpgpu.a
Write-Host "[1/4] Updating libdcpgpu.a..."
& cmake --build $GpuPath
if ($LASTEXITCODE -ne 0) { throw "Failed to build libdcpgpu.a" }

# 2. Build libmain.so
function NinjaPath([string]$p) { return ($p -replace '\\', '/' -replace ':', '$:') }

$TargetTriple = "aarch64-linux-android$ApiLevel"
$RepoFwd = $RepoRoot -replace '\\', '/'
$DepsFwd = $DepsPath -replace '\\', '/'
$NotoSans = "$RepoFwd/third_party/fonts/NotoSans-Regular.ttf"

$PortVersion = "0.1.1"
$CMakeText = Get-Content -LiteralPath (Join-Path $RepoRoot "CMakeLists.txt") -Raw
if ($CMakeText -match 'set\(DCP_PORT_VERSION "([^"]+)"\)') { $PortVersion = $Matches[1] }

$CFlags = "--target=$TargetTriple -fPIC -O2 -g -std=gnu11 -DDCP_AOT_BACKEND=1 -DDCP_AOT_DYNAMIC=1 -DDCP_ANDROID_APK=1 -Wall -Wextra -Werror -Wno-unused-function -fno-omit-frame-pointer -fmacro-prefix-map=$RepoFwd/= -I$RepoFwd -I$RepoFwd/src -I$RepoFwd/launcher -I$RepoFwd/recomp/runtime -I$RepoFwd/third_party/orbis-common/vonline/include -I$RepoFwd/third_party/orbis-common/vonline/include/orbis_vonline -I$DepsFwd/include -I$DepsFwd/include/freetype2"
$TrgCxxFlags = "--target=$TargetTriple -fPIC -O2 -std=c++17 -fexceptions -Wno-deprecated-declarations -fmacro-prefix-map=$RepoFwd/= -I$RepoFwd/third_party/trg-launcher/include -I$RepoFwd/gpu/third_party/imgui -I$DepsFwd/include"
$LauncherCxxFlags = "--target=$TargetTriple -fPIC -O2 -std=c++20 -fexceptions -DDCP_AOT_DYNAMIC=1 -DDCP_PORT_VERSION=\`"$PortVersion\`" -Wall -Wextra -Wno-unused-parameter -fmacro-prefix-map=$RepoFwd/= -I$RepoFwd -I$RepoFwd/launcher -I$RepoFwd/recomp -I$RepoFwd/src -I$RepoFwd/gpu/shim -I$RepoFwd/gpu/third_party/imgui -I$RepoFwd/third_party/trg-launcher/include -I$RepoFwd/third_party/orbis-common/pkg/include -I$RepoFwd/third_party/orbis-common/pkg/include/orbis_pkg -I$DepsFwd/include"
$Atrac9CFlags = "--target=$TargetTriple -fPIC -O2 -w -std=gnu11"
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
    "src\runtime_vonline.c",
    "third_party\orbis-common\vonline\src\vonline_crypto.c",
    "src\vonline_ghosts.c",
    "src\vonline_messages.c",
    "src\vonline_server.c",
    "src\vonline_world.c",
    "src\runtime_pad.c",
    "src\runtime_rtc.c",
    "src\runtime_rwlock.c",
    "src\runtime_savedata.c",
    "src\runtime_sema.c",
    "src\runtime_services.c",
    "src\runtime_thread.c",
    "src\runtime_time.c",
    "launcher\resolution.c",
    "recomp\runtime\aot_runtime.c"
)

$TrgCxxSources = @(
    "third_party\trg-launcher\src\settings.cpp",
    "third_party\trg-launcher\src\platform.cpp",
    "third_party\trg-launcher\src\launcher.cpp",
    "third_party\trg-launcher\src\headers.cpp"
)

$LauncherCxxSources = @(
    "src\vonline_invaders.cpp",
    "gpu\third_party\imgui\backends\imgui_impl_sdl3.cpp",
    "gpu\third_party\imgui\backends\imgui_impl_sdlrenderer3.cpp",
    "launcher\aot_builder.cpp",
    "launcher\boot_image.cpp",
    "launcher\controllers.cpp",
    "third_party\orbis-common\pkg\src\crypto_openssl.cpp",
    "launcher\file_browser.cpp",
    "launcher\game_files.cpp",
    "launcher\game_install.cpp",
    "launcher\game_profile.cpp",
    "launcher\host.cpp",
    "launcher\launcher.cpp",
    "launcher\options.cpp",
    "launcher\package_browser.cpp",
    "third_party\orbis-common\pkg\src\pkg_extract.cpp",
    "launcher\problem_dialog.cpp",
    "launcher\settings.cpp",
    "launcher\shift_key.cpp",
    "launcher\trophy_content.cpp",
    "src\trophies\trophy_data.cpp",
    "src\trophies\trophy_key.cpp",
    "src\trophies\trophy_pack.cpp",
    "src\trophies\trophy_runtime.cpp",
    "src\trophies\trophy_service.cpp",
    "src\trophies\trophy_store.cpp",
    "src\trophies\trophy_view.cpp",
    "src\trophies\trp_archive.cpp",
    "recomp\boot_image.cpp",
    "recomp\eh_frame.cpp",
    "recomp\cfg.cpp",
    "recomp\arm64_emit.cpp",
    "recomp\arm64_asm.cpp",
    "recomp\lifter.cpp",
    "recomp\lifter_simd.cpp"
)

$Atrac9Sources = @(Get-ChildItem (Join-Path $RepoRoot "third_party\LibAtrac9\C\src") -Filter "*.c" | Sort-Object Name | ForEach-Object { $_.FullName })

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
    (Join-Path $DepsPath "lib\libZydis.a"),
    (Join-Path $DepsPath "lib\libZycore.a"),
    (Join-Path $DepsPath "lib\libcrypto.a"),
    (Join-Path $DepsPath "lib\libadrenotools.a"),
    (Join-Path $DepsPath "lib\liblinkernsbypass.a")
)

# Keep SDL3 JNI_OnLoad & Java_org_libsdl_app_* + Ds2Activity SAF callbacks exported;
# -Bsymbolic keeps internal symbols tightly bound inside libmain.so.
$StripFlag = if ($Strip) { " -Wl,--strip-debug" } else { "" }
$LdFlags = "--target=$TargetTriple -shared -static-libstdc++ -Wl,-Bsymbolic -Wl,--exclude-libs,liblinkernsbypass.a -Wl,--exclude-libs,libadrenotools.a -Wl,--gc-sections$StripFlag -Wl,-u,JNI_OnLoad -Wl,-u,SDL_main -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeOnPkgPicked -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeOnDriverPicked -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeSetTouchPadState -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeSetDrawerOpen -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeReloadSettings -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeSetGamePaused -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeSetVibrationEnabled -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeSetPadRemap -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeGetTrophiesJson -lvulkan -lz -landroid -lmediandk -llog -lOpenSLES -lGLESv2 -lEGL -lm -ldl"

$sb = [System.Text.StringBuilder]::new()
[void]$sb.AppendLine("clang = $(NinjaPath $Clang)")
[void]$sb.AppendLine("clangxx = $(NinjaPath $ClangXX)")
[void]$sb.AppendLine("cflags = $CFlags")
[void]$sb.AppendLine("trg_cxxflags = $TrgCxxFlags")
[void]$sb.AppendLine("launcher_cxxflags = $LauncherCxxFlags")
[void]$sb.AppendLine("atrac9_cflags = $Atrac9CFlags")
[void]$sb.AppendLine("font_cflags = $FontCFlags")
[void]$sb.AppendLine("ldflags = $LdFlags")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("rule cc")
[void]$sb.AppendLine('  command = "$clang" $cflags -MMD -MF $out.d -c $in -o $out')
[void]$sb.AppendLine("  depfile = `$out.d")
[void]$sb.AppendLine("  deps = gcc")
[void]$sb.AppendLine("  description = CC `$out")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("rule cxx_trg")
[void]$sb.AppendLine('  command = "$clangxx" $trg_cxxflags -MMD -MF $out.d -c $in -o $out')
[void]$sb.AppendLine("  depfile = `$out.d")
[void]$sb.AppendLine("  deps = gcc")
[void]$sb.AppendLine("  description = CXX(trg) `$out")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("rule cxx_launcher")
[void]$sb.AppendLine('  command = "$clangxx" $launcher_cxxflags -MMD -MF $out.d -c $in -o $out')
[void]$sb.AppendLine("  depfile = `$out.d")
[void]$sb.AppendLine("  deps = gcc")
[void]$sb.AppendLine("  description = CXX(launcher) `$out")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("rule cc_atrac9")
[void]$sb.AppendLine('  command = "$clang" $atrac9_cflags -MMD -MF $out.d -c $in -o $out')
[void]$sb.AppendLine("  depfile = `$out.d")
[void]$sb.AppendLine("  deps = gcc")
[void]$sb.AppendLine("  description = CC(atrac9) `$out")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("rule cc_font")
[void]$sb.AppendLine('  command = "$clang" $font_cflags -MMD -MF $out.d -c $in -o $out')
[void]$sb.AppendLine("  depfile = `$out.d")
[void]$sb.AppendLine("  deps = gcc")
[void]$sb.AppendLine("  description = CC(font) `$out")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("rule as")
[void]$sb.AppendLine('  command = "$clang" --target=' + $TargetTriple + ' -fPIC -c $in -o $out')
[void]$sb.AppendLine("  description = AS `$out")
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

$trampSrc = Join-Path $RepoRoot "recomp\runtime\aot_trampoline.S"
$trampObj = Join-Path $ObjDir "recomp_runtime_aot_trampoline.S.o"
[void]$sb.AppendLine("build $(NinjaPath $trampObj): as $(NinjaPath $trampSrc)")
$LinkInputs.Add((NinjaPath $trampObj))

foreach ($src in $Atrac9Sources) {
    $name = "atrac9_" + [System.IO.Path]::GetFileName($src) + ".o"
    $obj = Join-Path $ObjDir $name
    [void]$sb.AppendLine("build $(NinjaPath $obj): cc_atrac9 $(NinjaPath $src)")
    $LinkInputs.Add((NinjaPath $obj))
}
foreach ($rel in $TrgCxxSources) {
    $src = Join-Path $RepoRoot $rel
    $name = "trg_" + ($rel -replace '[\\/:]', '_') + ".o"
    $obj = Join-Path $ObjDir $name
    [void]$sb.AppendLine("build $(NinjaPath $obj): cxx_trg $(NinjaPath $src)")
    $LinkInputs.Add((NinjaPath $obj))
}
foreach ($rel in $LauncherCxxSources) {
    $src = Join-Path $RepoRoot $rel
    $name = "launcher_" + ($rel -replace '[\\/:]', '_') + ".o"
    $obj = Join-Path $ObjDir $name
    [void]$sb.AppendLine("build $(NinjaPath $obj): cxx_launcher $(NinjaPath $src)")
    $LinkInputs.Add((NinjaPath $obj))
}
foreach ($l in $StaticLibs) { if (Test-Path $l) { $LinkInputs.Add((NinjaPath $l)) } }

Remove-Item (Join-Path $LibArm64Dir "libds2builder.so") -ErrorAction SilentlyContinue
$LibMain = Join-Path $LibArm64Dir "libmain.so"
[void]$sb.AppendLine("")
[void]$sb.AppendLine("build $(NinjaPath $LibMain): link $($LinkInputs -join ' ')")
[void]$sb.AppendLine("default $(NinjaPath $LibMain)")
[System.IO.File]::WriteAllText((Join-Path $OutPath "build.ninja"), $sb.ToString())

Write-Host "[2/4] Linking $LibMain..."
& $Ninja -C $OutPath
if ($LASTEXITCODE -ne 0) { throw "Failed to link libmain.so" }

# 3. Compile Java + DEX
Write-Host "[3/4] Compiling Java sources + SDL3 -> classes.dex..."
$SdlJar = (Get-ChildItem (Join-Path $DepsPath "share\java\SDL3") -Filter "SDL3-*.jar" | Where-Object { $_.Name -notlike "*-sources.jar" } | Select-Object -First 1).FullName
if (-not $SdlJar) { throw "SDL3 jar not found in $DepsPath\share\java\SDL3" }

Remove-Item -Recurse -Force $ClassesDir -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path $ClassesDir | Out-Null
$JavaSrcs = @(
    Get-ChildItem (Join-Path $RepoRoot "android\src\org\ps4recomps\scholarrecomp") -Filter "*.java" | Sort-Object Name | ForEach-Object { $_.FullName }
    Get-ChildItem (Join-Path $RepoRoot "third_party\orbis-common\android-ui\src\org\ps4recomps\androidui") -Filter "*.java" | Sort-Object Name | ForEach-Object { $_.FullName }
)
& javac --release 11 -classpath "$AndroidJar;$SdlJar" -d $ClassesDir @JavaSrcs
if ($LASTEXITCODE -ne 0) { throw "javac failed" }

$ClassFiles = @(Get-ChildItem -Recurse $ClassesDir -Filter "*.class" | ForEach-Object { $_.FullName })
& $D8 --min-api $ApiLevel --lib $AndroidJar --output $StageDir $SdlJar @ClassFiles
if ($LASTEXITCODE -ne 0) { throw "d8 failed" }

# 4. Package, align, and sign debug APK
Write-Host "[4/4] Packaging & signing APK..."
$Manifest = Join-Path $RepoRoot "android\AndroidManifest.xml"
$ResDir = Join-Path $RepoRoot "android\res"
$StagedResDir = Join-Path $OutPath "res"
$IconsDir = Join-Path $RepoRoot "packaging\icons"
$ResZip = Join-Path $OutPath "res.zip"
$RawApk = Join-Path $OutPath "ds2-sotfs-raw.apk"
$AlignedApk = Join-Path $OutPath "ds2-sotfs-aligned.apk"
$FinalApk = Join-Path $OutPath "ds2-sotfs-debug.apk"

Remove-Item $ResZip, $RawApk, $AlignedApk, $FinalApk -ErrorAction SilentlyContinue
Remove-Item -Recurse -Force $StagedResDir -ErrorAction SilentlyContinue

$LinkResArgs = @()
if (Test-Path $ResDir) {
    Copy-Item -Recurse -Force $ResDir $StagedResDir
    $IconBuckets = @(
        @("mdpi", 48, 108),
        @("hdpi", 72, 162),
        @("xhdpi", 96, 216),
        @("xxhdpi", 144, 324),
        @("xxxhdpi", 192, 432)
    )
    foreach ($b in $IconBuckets) {
        $dst = Join-Path $StagedResDir "mipmap-$($b[0])"
        New-Item -ItemType Directory -Force -Path $dst | Out-Null
        Copy-Item -Force (Join-Path $IconsDir "app-icon-android-$($b[1]).png") (Join-Path $dst "ic_launcher.png")
        Copy-Item -Force (Join-Path $IconsDir "app-icon-android-round-$($b[1]).png") (Join-Path $dst "ic_launcher_round.png")
        Copy-Item -Force (Join-Path $IconsDir "app-icon-android-fg-$($b[2]).png") (Join-Path $dst "ic_launcher_foreground.png")
    }
    & $Aapt2 compile --dir $StagedResDir -o $ResZip
    if ($LASTEXITCODE -ne 0) { throw "aapt2 compile failed" }
    $LinkResArgs = @($ResZip)
}

& $Aapt2 link -I $AndroidJar --manifest $Manifest --min-sdk-version $ApiLevel --target-sdk-version 35 -o $RawApk @LinkResArgs
if ($LASTEXITCODE -ne 0) { throw "aapt2 link failed" }

# Stage optional libadrenotools hook libraries so custom Mesa Turnip drivers can load from nativeLibraryDir.
foreach ($hookLib in @("libmain_hook.so", "libhook_impl.so", "libfile_redirect_hook.so", "libgsl_alloc_hook.so")) {
    $candidates = @(
        (Join-Path $DepsPath "lib\$hookLib"),
        (Join-Path $RepoRoot "build\android-deps\b\libadrenotools\src\hook\$hookLib")
    )
    foreach ($c in $candidates) {
        if (Test-Path $c) {
            Copy-Item -Force $c (Join-Path $LibArm64Dir $hookLib)
            break
        }
    }
}

# Add classes.dex and lib/arm64-v8a/*.so into the APK zip
Push-Location $StageDir
try {
    & jar uf $RawApk classes.dex lib
    if ($LASTEXITCODE -ne 0) { throw "jar uf failed" }
} finally {
    Pop-Location
}

& $ZipAlign -f -p 4 $RawApk $AlignedApk
if ($LASTEXITCODE -ne 0) { throw "zipalign failed" }

$Keystore = Join-Path $OutPath "debug.keystore"
if (-not (Test-Path $Keystore)) {
    & keytool -genkeypair -v -keystore $Keystore -storepass android -alias androiddebugkey -keypass android -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Android Debug,O=Android,C=US" | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "keytool failed" }
}

& $ApkSigner sign --ks $Keystore --ks-pass pass:android --key-pass pass:android --ks-key-alias androiddebugkey --out $FinalApk $AlignedApk
if ($LASTEXITCODE -ne 0) { throw "apksigner failed" }

$ApkMB = [Math]::Round((Get-Item $FinalApk).Length / 1MB, 2)
Write-Host "Built & signed $FinalApk ($ApkMB MiB)"
