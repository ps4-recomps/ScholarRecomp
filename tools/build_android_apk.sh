#!/usr/bin/env bash
# Portable Linux / CI builder for the zero-game-code ScholarRecomp Android ARM64 APK (API 33+).
# Mirrors tools/build_android_deps.ps1 + tools/build_android_gpu.ps1 + tools/build_android_apk.ps1.
#
# Usage:
#   tools/build_android_apk.sh [--deps-only] [--skip-deps] [--strip] [--api 33] [--out path/to.apk]
#
# Environment:
#   ANDROID_HOME / ANDROID_SDK_ROOT   Android SDK with platforms;android-33 and build-tools;35.0.0
#   ANDROID_NDK_HOME / ANDROID_NDK_ROOT  Android NDK r29+
#   ANDROID_KEYSTORE                  Optional release keystore path (falls back to a local debug keystore)
#   ANDROID_KEYSTORE_PASSWORD         Required when ANDROID_KEYSTORE is set
#   ANDROID_KEY_ALIAS                 Required when ANDROID_KEYSTORE is set
#   ANDROID_KEY_PASSWORD              Required when ANDROID_KEYSTORE is set
set -euo pipefail

root=$(cd -- "$(dirname -- "$0")/.." && pwd)
api_level=33
deps_only=0
skip_deps=0
strip_so=0
out_apk=""

while (($#)); do
    case $1 in
        --deps-only) deps_only=1 ;;
        --skip-deps) skip_deps=1 ;;
        --strip) strip_so=1 ;;
        --api) api_level=${2:?--api needs an integer}; shift ;;
        --out) out_apk=${2:?--out needs a file path}; shift ;;
        -h|--help) sed -n '2,15p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "Unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

step() { printf '\n==> %s\n' "$*"; }
die() { echo "ERROR: $*" >&2; exit 1; }

sdk=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}
[[ -n $sdk && -d $sdk ]] || die "Set ANDROID_HOME or ANDROID_SDK_ROOT to your Android SDK"

ndk=${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}
if [[ -z $ndk || ! -d $ndk ]]; then
    if [[ -d $sdk/ndk ]]; then
        ndk=$(find "$sdk/ndk" -mindepth 1 -maxdepth 1 -type d | sort -V | tail -1)
    fi
fi
[[ -n $ndk && -d $ndk ]] || die "Android NDK not found (set ANDROID_NDK_HOME)"

host_tag=linux-x86_64
[[ $(uname -s) == Darwin ]] && host_tag=darwin-x86_64
toolchain=$ndk/build/cmake/android.toolchain.cmake
llvm_bin=$ndk/toolchains/llvm/prebuilt/$host_tag/bin
clang=$llvm_bin/clang
clangxx=$llvm_bin/clang++
llvm_ar=$llvm_bin/llvm-ar
[[ -x $clang ]] || die "Missing $clang"

build_tools=$(find "$sdk/build-tools" -mindepth 1 -maxdepth 1 -type d | sort -V | tail -1)
[[ -n $build_tools && -x $build_tools/aapt2 ]] || die "Android build-tools not found under $sdk/build-tools"
android_jar=$sdk/platforms/android-$api_level/android.jar
if [[ ! -f $android_jar ]]; then
    android_jar=$(find "$sdk/platforms" -name android.jar | sort -V | tail -1)
fi
[[ -f $android_jar ]] || die "android.jar not found under $sdk/platforms"

deps_root=$root/build/android-deps
src_dir=$deps_root/src
b_dir=$deps_root/b
install_dir=$deps_root/install-arm64-api$api_level
inc_dir=$install_dir/include
lib_dir=$install_dir/lib
gpu_dir=$root/build/android-gpu
apk_dir=$root/build/android-apk

mkdir -p "$src_dir" "$b_dir" "$inc_dir" "$lib_dir"

ensure_repo() { # name url tag [recursive]
    local name=$1 url=$2 tag=$3 rec=${4:-0}
    local dst=$src_dir/$name
    [[ -d $dst ]] && return 0
    echo "Cloning $name (${tag:-HEAD})..."
    local args=(clone --depth 1 -c advice.detachedHead=false)
    [[ -n $tag ]] && args+=(--branch "$tag")
    ((rec)) && args+=(--recursive)
    git "${args[@]}" "$url" "$dst"
}

build_cmake_dep() { # name src check_file extra_cmake_args...
    local name=$1 src=$2 check=$3
    shift 3
    if [[ -f $install_dir/$check ]]; then
        echo "[skip] $name already installed ($check)"
        return 0
    fi
    echo "[build] $name (arm64-v8a, android-$api_level)..."
    local b=$b_dir/$name
    cmake -S "$src" -B "$b" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$toolchain" \
        -DANDROID_ABI=arm64-v8a \
        -DANDROID_PLATFORM="android-$api_level" \
        -DANDROID_STL=c++_static \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$install_dir" \
        -DCMAKE_PREFIX_PATH="$install_dir" \
        -DBUILD_SHARED_LIBS=OFF \
        "$@"
    cmake --build "$b"
    cmake --install "$b"
}

if (( ! skip_deps )); then
    step "Building Android ARM64 API $api_level static dependencies"

    # 1. Header-only: Vulkan-Headers, VMA, tsl/robin_map, Boost headers
    if [[ ! -f $inc_dir/vulkan/vulkan.hpp ]]; then
        ensure_repo vulkan-headers https://github.com/KhronosGroup/Vulkan-Headers.git vulkan-sdk-1.4.350.1
        cmake -S "$src_dir/vulkan-headers" -B "$b_dir/vulkan-headers" -G Ninja -DCMAKE_INSTALL_PREFIX="$install_dir"
        cmake --install "$b_dir/vulkan-headers"
    fi
    if [[ ! -f $inc_dir/vma/vk_mem_alloc.h ]]; then
        mkdir -p "$inc_dir/vma"
        curl -fsSL --retry 3 -o "$inc_dir/vma/vk_mem_alloc.h" \
            https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/v3.4.0/include/vk_mem_alloc.h
        cp "$inc_dir/vma/vk_mem_alloc.h" "$inc_dir/vk_mem_alloc.h"
    fi
    if [[ ! -f $inc_dir/tsl/robin_map.h ]]; then
        ensure_repo robin-map https://github.com/Tessil/robin-map.git v1.2.1
        mkdir -p "$inc_dir/tsl"
        cp -a "$src_dir/robin-map/include/tsl/." "$inc_dir/tsl/"
    fi
    if [[ ! -f $inc_dir/boost/version.hpp ]]; then
        echo "[fetch] Boost 1.87.0 headers..."
        boost_tar=$src_dir/boost_1_87_0.tar.bz2
        [[ -f $boost_tar ]] || curl -fsSL --retry 3 -o "$boost_tar" \
            https://archives.boost.io/release/1.87.0/source/boost_1_87_0.tar.bz2
        mkdir -p "$src_dir/boost"
        tar -xjf "$boost_tar" -C "$src_dir/boost" --strip-components=1 boost_1_87_0/boost
        cp -a "$src_dir/boost/boost" "$inc_dir/"
    fi

    # 2. fmt
    ensure_repo fmt https://github.com/fmtlib/fmt.git 11.1.4
    build_cmake_dep fmt "$src_dir/fmt" lib/libfmt.a -DFMT_TEST=OFF -DFMT_DOC=OFF -DFMT_FUZZ=OFF

    # 3. xxHash
    ensure_repo xxHash https://github.com/Cyan4973/xxHash.git v0.8.3
    if [[ ! -f $lib_dir/libxxhash.a ]]; then
        echo "[build] xxHash (arm64-v8a, android-$api_level)..."
        "$clang" --target="aarch64-linux-android$api_level" -O3 -fPIC -c "$src_dir/xxHash/xxhash.c" -o "$b_dir/xxhash.o"
        "$llvm_ar" rcs "$lib_dir/libxxhash.a" "$b_dir/xxhash.o"
        cp "$src_dir/xxHash/xxhash.h" "$inc_dir/xxhash.h"
    fi

    # 4. libpng
    ensure_repo libpng https://github.com/pnggroup/libpng.git v1.6.47
    build_cmake_dep libpng "$src_dir/libpng" lib/libpng16.a \
        -DPNG_SHARED=OFF -DPNG_STATIC=ON -DPNG_TESTS=OFF -DPNG_TOOLS=OFF \
        -DPNG_FRAMEWORK=OFF -DPNG_HARDWARE_OPTIMIZATIONS=ON

    # 5. FreeType
    ensure_repo freetype https://github.com/freetype/freetype.git VER-2-13-3
    build_cmake_dep freetype "$src_dir/freetype" lib/libfreetype.a \
        -DFT_DISABLE_BZIP2=ON -DFT_DISABLE_PNG=ON -DFT_DISABLE_HARFBUZZ=ON -DFT_DISABLE_BROTLI=ON

    # 6. SDL3 (static + SDL3 Java jar)
    ensure_repo SDL https://github.com/libsdl-org/SDL.git release-3.2.8
    build_cmake_dep SDL3 "$src_dir/SDL" lib/libSDL3.a \
        -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF \
        -DSDL_TEST_LIBRARY=OFF -DSDL_ANDROID_JAR=ON

    # 7. libadrenotools
    ensure_repo libadrenotools https://github.com/bylaws/libadrenotools.git "" 1
    if [[ ! -f $lib_dir/libadrenotools.a ]]; then
        echo "[build] libadrenotools (arm64-v8a, android-$api_level)..."
        cmake -S "$src_dir/libadrenotools" -B "$b_dir/libadrenotools" -G Ninja \
            -DCMAKE_TOOLCHAIN_FILE="$toolchain" \
            -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM="android-$api_level" \
            -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF
        cmake --build "$b_dir/libadrenotools" --target adrenotools main_hook hook_impl file_redirect_hook gsl_alloc_hook
        cp "$(find "$b_dir/libadrenotools" -name libadrenotools.a | head -1)" "$lib_dir/"
        cp "$(find "$b_dir/libadrenotools" -name liblinkernsbypass.a | head -1)" "$lib_dir/"
        for h in libmain_hook.so libhook_impl.so libfile_redirect_hook.so libgsl_alloc_hook.so; do
            found=$(find "$b_dir/libadrenotools" -name "$h" | head -1 || true)
            [[ -n $found ]] && cp "$found" "$lib_dir/"
        done
        cp -a "$src_dir/libadrenotools/include/adrenotools" "$inc_dir/"
    fi

    # 8. Zydis + Zycore
    ensure_repo zydis https://github.com/zyantific/zydis.git v4.1.1 1
    build_cmake_dep zydis "$src_dir/zydis" lib/libZydis.a \
        -DZYDIS_BUILD_TOOLS=OFF -DZYDIS_BUILD_EXAMPLES=OFF -DZYDIS_BUILD_MAN=OFF \
        -DZYDIS_BUILD_DOXYGEN=OFF -DZYDIS_FEATURE_ENCODER=OFF -DZYDIS_FEATURE_FORMATTER=ON \
        -DZYAN_NO_LIBC=OFF
    [[ -f $lib_dir/libZycore.a ]] || cp "$(find "$b_dir/zydis" -name libZycore.a | head -1)" "$lib_dir/"
    if [[ ! -f $inc_dir/Zycore/Defines.h ]]; then
        cp -a "$src_dir/zydis/dependencies/zycore/include/Zycore" "$inc_dir/"
        zycore_exp=$(find "$b_dir/zydis" -name ZycoreExportConfig.h | head -1 || true)
        [[ -n $zycore_exp ]] && cp "$zycore_exp" "$inc_dir/"
    fi

    # 9. BoringSSL libcrypto
    ensure_repo boringssl https://github.com/google/boringssl.git 0.20251124.0
    if [[ ! -f $lib_dir/libcrypto.a ]]; then
        echo "[build] boringssl libcrypto (arm64-v8a, android-$api_level)..."
        cmake -S "$src_dir/boringssl" -B "$b_dir/boringssl" -G Ninja \
            -DCMAKE_TOOLCHAIN_FILE="$toolchain" \
            -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM="android-$api_level" \
            -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
            -DBORINGSSL_ALLOW_CXX_RUNTIME=1
        cmake --build "$b_dir/boringssl" --target crypto
        cp "$(find "$b_dir/boringssl" -name libcrypto.a | head -1)" "$lib_dir/"
        cp -a "$src_dir/boringssl/include/openssl" "$inc_dir/"
    fi

    echo "Android ARM64 API $api_level dependencies ready in $install_dir"
fi

((deps_only)) && exit 0

step "Fetching video core & launcher dependencies (gpu/deps.txt)"
while read -r path url commit; do
    [[ -z ${path:-} || $path == \#* ]] && continue
    dir=$root/gpu/$path
    [[ -f $dir/.dcp_commit && $(tr -d '\r' <"$dir/.dcp_commit") == "$commit" ]] && continue
    echo "Fetching $path (${commit:0:7})"
    rm -rf "$dir"
    mkdir -p "$dir"
    git -C "$dir" init --quiet
    git -C "$dir" fetch --quiet --depth 1 "$url" "$commit"
    git -C "$dir" -c advice.detachedHead=false checkout --quiet FETCH_HEAD
    [[ -f $dir/.gitmodules ]] && git -C "$dir" submodule update --quiet --init --recursive --depth 1
    for patch in "$root/gpu/patches/$(basename "$path")"/*.patch; do
        [[ -f $patch ]] && git -C "$dir" apply "$patch"
    done
    echo "$commit" > "$dir/.dcp_commit"
done < <(tr -d '\r' < "$root/gpu/deps.txt")

step "[1/4] Building libdcpgpu.a for Android ARM64 API $api_level"
glslang=$(command -v glslang || command -v glslangValidator) || die "glslang / glslangValidator not found"
cmake -S "$root/gpu" -B "$gpu_dir" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$toolchain" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM="android-$api_level" \
    -DANDROID_STL=c++_static \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_FIND_ROOT_PATH="$install_dir" \
    -DCMAKE_PREFIX_PATH="$install_dir" \
    -DVulkan_INCLUDE_DIR="$inc_dir" \
    -DGLSLANG_COMPILER="$glslang"
cmake --build "$gpu_dir"

step "[2/4] Building zero-game-code libmain.so"
stage_dir=$apk_dir/stage
lib_arm64_dir=$stage_dir/lib/arm64-v8a
obj_dir=$apk_dir/obj
classes_dir=$apk_dir/classes
mkdir -p "$lib_arm64_dir" "$obj_dir" "$classes_dir"

version=$(sed -n 's/^set(DCP_PORT_VERSION "\([^"]*\)").*/\1/p' "$root/CMakeLists.txt")
version=${version:-0.1.0}
target_triple="aarch64-linux-android$api_level"
noto_sans="$root/third_party/fonts/NotoSans-Regular.ttf"

cflags="--target=$target_triple -fPIC -O2 -g -std=gnu11 -DDCP_AOT_BACKEND=1 -DDCP_AOT_DYNAMIC=1 -DDCP_ANDROID_APK=1 -Wall -Wextra -Werror -Wno-unused-function -fno-omit-frame-pointer -fmacro-prefix-map=$root/= -I$root -I$root/src -I$root/launcher -I$root/recomp/runtime -I$root/third_party/orbis-common/vonline/include -I$root/third_party/orbis-common/vonline/include/orbis_vonline -I$inc_dir -I$inc_dir/freetype2"
trg_cxxflags="--target=$target_triple -fPIC -O2 -std=c++17 -fexceptions -Wno-deprecated-declarations -fmacro-prefix-map=$root/= -I$root/third_party/trg-launcher/include -I$root/gpu/third_party/imgui -I$inc_dir"
launcher_cxxflags="--target=$target_triple -fPIC -O2 -std=c++20 -fexceptions -DDCP_AOT_DYNAMIC=1 -DDCP_PORT_VERSION=\\\"$version\\\" -Wall -Wextra -Wno-unused-parameter -fmacro-prefix-map=$root/= -I$root -I$root/launcher -I$root/recomp -I$root/src -I$root/gpu/shim -I$root/gpu/third_party/imgui -I$root/third_party/trg-launcher/include -I$root/third_party/orbis-common/pkg/include -I$root/third_party/orbis-common/pkg/include/orbis_pkg -I$inc_dir"
atrac9_cflags="--target=$target_triple -fPIC -O2 -w -std=gnu11"
font_cflags="$cflags -DDCP_NOTO_SANS_PATH=\\\"$noto_sans\\\""
strip_flag=""
((strip_so)) && strip_flag=" -Wl,--strip-debug"
ldflags="--target=$target_triple -shared -static-libstdc++ -Wl,-Bsymbolic -Wl,--exclude-libs,liblinkernsbypass.a -Wl,--exclude-libs,libadrenotools.a -Wl,--gc-sections$strip_flag -Wl,-u,JNI_OnLoad -Wl,-u,SDL_main -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeOnPkgPicked -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeOnDriverPicked -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeSetTouchPadState -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeSetDrawerOpen -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeReloadSettings -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeSetGamePaused -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeSetVibrationEnabled -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeSetPadRemap -Wl,-u,Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeGetTrophiesJson -lvulkan -lz -landroid -lmediandk -llog -lOpenSLES -lGLESv2 -lEGL -lm -ldl"

runtime_c_sources=(
    src/loader_aot.c src/runtime.c src/runtime_ajm.c src/runtime_audio.c src/runtime_avplayer.c
    src/runtime_content.c src/runtime_dcp.c src/runtime_eventflag.c src/runtime_fiber.c src/runtime_file.c
    src/runtime_kernel.c src/runtime_log_posix.c src/runtime_memory.c src/runtime_mp3_none.c
    src/runtime_mutex.c src/runtime_offline.c src/runtime_pad.c src/runtime_rtc.c src/runtime_rwlock.c
    src/runtime_vonline.c third_party/orbis-common/vonline/src/vonline_crypto.c src/vonline_ghosts.c src/vonline_messages.c src/vonline_server.c src/vonline_world.c
    src/runtime_savedata.c src/runtime_sema.c src/runtime_services.c src/runtime_thread.c
    src/runtime_time.c launcher/resolution.c recomp/runtime/aot_runtime.c
)
trg_cxx_sources=(
    third_party/trg-launcher/src/settings.cpp third_party/trg-launcher/src/platform.cpp
    third_party/trg-launcher/src/launcher.cpp third_party/trg-launcher/src/headers.cpp
)
launcher_cxx_sources=(
    src/vonline_invaders.cpp
    gpu/third_party/imgui/backends/imgui_impl_sdl3.cpp
    gpu/third_party/imgui/backends/imgui_impl_sdlrenderer3.cpp
    launcher/aot_builder.cpp launcher/boot_image.cpp launcher/controllers.cpp third_party/orbis-common/pkg/src/crypto_openssl.cpp
    launcher/file_browser.cpp launcher/game_files.cpp launcher/game_install.cpp launcher/game_profile.cpp
    launcher/host.cpp launcher/launcher.cpp launcher/options.cpp launcher/package_browser.cpp
    third_party/orbis-common/pkg/src/pkg_extract.cpp launcher/problem_dialog.cpp launcher/settings.cpp launcher/shift_key.cpp
    launcher/trophy_content.cpp src/trophies/trophy_data.cpp src/trophies/trophy_key.cpp src/trophies/trophy_pack.cpp
    src/trophies/trophy_runtime.cpp src/trophies/trophy_service.cpp src/trophies/trophy_store.cpp
    src/trophies/trophy_view.cpp src/trophies/trp_archive.cpp
    recomp/boot_image.cpp recomp/eh_frame.cpp recomp/cfg.cpp recomp/arm64_emit.cpp
    recomp/arm64_asm.cpp recomp/lifter.cpp recomp/lifter_simd.cpp
)
static_libs=(
    "$gpu_dir/libdcpgpu.a"
    "$gpu_dir/third_party/sirit/src/libsirit.a"
    "$gpu_dir/third_party/fsr-vulkan/libffx_vulkan_portable.a"
    "$gpu_dir/third_party/fsr-vulkan/libffx_vulkan_fsr3_vk_backend_1_1_4.a"
    "$gpu_dir/third_party/fsr-vulkan/libffx_vulkan_fsr3_host_1_1_4.a"
    "$gpu_dir/third_party/miniz/libminiz.a"
    "$lib_dir/libSDL3.a" "$lib_dir/libfreetype.a" "$lib_dir/libpng16.a"
    "$lib_dir/libfmt.a" "$lib_dir/libxxhash.a" "$lib_dir/libZydis.a" "$lib_dir/libZycore.a"
    "$lib_dir/libcrypto.a" "$lib_dir/libadrenotools.a" "$lib_dir/liblinkernsbypass.a"
)

ninja_file=$apk_dir/build.ninja
{
    cat <<EOF
clang = $clang
clangxx = $clangxx
cflags = $cflags
trg_cxxflags = $trg_cxxflags
launcher_cxxflags = $launcher_cxxflags
atrac9_cflags = $atrac9_cflags
font_cflags = $font_cflags
ldflags = $ldflags

rule cc
  command = "\$clang" \$cflags -MMD -MF \$out.d -c \$in -o \$out
  depfile = \$out.d
  deps = gcc
  description = CC \$out

rule cxx_trg
  command = "\$clangxx" \$trg_cxxflags -MMD -MF \$out.d -c \$in -o \$out
  depfile = \$out.d
  deps = gcc
  description = CXX(trg) \$out

rule cxx_launcher
  command = "\$clangxx" \$launcher_cxxflags -MMD -MF \$out.d -c \$in -o \$out
  depfile = \$out.d
  deps = gcc
  description = CXX(launcher) \$out

rule cc_atrac9
  command = "\$clang" \$atrac9_cflags -MMD -MF \$out.d -c \$in -o \$out
  depfile = \$out.d
  deps = gcc
  description = CC(atrac9) \$out

rule cc_font
  command = "\$clang" \$font_cflags -MMD -MF \$out.d -c \$in -o \$out
  depfile = \$out.d
  deps = gcc
  description = CC(font) \$out

rule as
  command = "\$clang" --target=$target_triple -fPIC -c \$in -o \$out
  description = AS \$out

rule link
  command = "\$clangxx" @\$out.rsp \$ldflags -o \$out
  rspfile = \$out.rsp
  rspfile_content = \$in
  description = LINK \$out

EOF
    link_inputs=()
    for rel in "${runtime_c_sources[@]}"; do
        obj="$obj_dir/${rel//\//_}.o"
        echo "build $obj: cc $root/$rel"
        link_inputs+=("$obj")
    done
    font_obj="$obj_dir/src_runtime_font.c.o"
    echo "build $font_obj: cc_font $root/src/runtime_font.c"
    link_inputs+=("$font_obj")

    tramp_obj="$obj_dir/recomp_runtime_aot_trampoline.S.o"
    echo "build $tramp_obj: as $root/recomp/runtime/aot_trampoline.S"
    link_inputs+=("$tramp_obj")

    for src in "$root"/third_party/LibAtrac9/C/src/*.c; do
        obj="$obj_dir/atrac9_$(basename "$src").o"
        echo "build $obj: cc_atrac9 $src"
        link_inputs+=("$obj")
    done
    for rel in "${trg_cxx_sources[@]}"; do
        obj="$obj_dir/trg_${rel//\//_}.o"
        echo "build $obj: cxx_trg $root/$rel"
        link_inputs+=("$obj")
    done
    for rel in "${launcher_cxx_sources[@]}"; do
        obj="$obj_dir/launcher_${rel//\//_}.o"
        echo "build $obj: cxx_launcher $root/$rel"
        link_inputs+=("$obj")
    done
    for l in "${static_libs[@]}"; do
        [[ -f $l ]] && link_inputs+=("$l")
    done
    echo ""
    echo "build $lib_arm64_dir/libmain.so: link ${link_inputs[*]}"
    echo "default $lib_arm64_dir/libmain.so"
} > "$ninja_file"

ninja -C "$apk_dir"

step "[3/4] Compiling Java sources + SDL3 -> classes.dex"
sdl_jar=$(find "$install_dir/share/java/SDL3" -name 'SDL3-*.jar' ! -name '*-sources.jar' | head -1)
[[ -f $sdl_jar ]] || die "SDL3 jar not found in $install_dir/share/java/SDL3"

rm -rf "$classes_dir"
mkdir -p "$classes_dir"
javac --release 11 -classpath "$android_jar:$sdl_jar" -d "$classes_dir" \
    "$root"/android/src/org/ps4recomps/scholarrecomp/*.java \
    "$root"/third_party/orbis-common/android-ui/src/org/ps4recomps/androidui/*.java
mapfile -t class_files < <(find "$classes_dir" -name '*.class')
"$build_tools/d8" --min-api "$api_level" --lib "$android_jar" --output "$stage_dir" "$sdl_jar" "${class_files[@]}"

step "[4/4] Packaging, aligning, and signing APK"
res_zip=$apk_dir/res.zip
raw_apk=$apk_dir/ds2-sotfs-raw.apk
aligned_apk=$apk_dir/ds2-sotfs-aligned.apk
final_apk=${out_apk:-$apk_dir/DarkSouls2SotFS-v$version-android-arm64.apk}
mkdir -p "$(dirname "$final_apk")"
rm -f "$res_zip" "$raw_apk" "$aligned_apk" "$final_apk" "$final_apk.idsig"

link_res=()
if [[ -d $root/android/res ]]; then
    staged_res=$apk_dir/res
    rm -rf "$staged_res"
    cp -a "$root/android/res" "$staged_res"
    for spec in "mdpi:48:108" "hdpi:72:162" "xhdpi:96:216" "xxhdpi:144:324" "xxxhdpi:192:432"; do
        IFS=: read -r density legacy_px fg_px <<< "$spec"
        mkdir -p "$staged_res/mipmap-$density"
        cp -f "$root/packaging/icons/app-icon-android-$legacy_px.png" "$staged_res/mipmap-$density/ic_launcher.png"
        cp -f "$root/packaging/icons/app-icon-android-round-$legacy_px.png" "$staged_res/mipmap-$density/ic_launcher_round.png"
        cp -f "$root/packaging/icons/app-icon-android-fg-$fg_px.png" "$staged_res/mipmap-$density/ic_launcher_foreground.png"
    done
    "$build_tools/aapt2" compile --dir "$staged_res" -o "$res_zip"
    link_res=("$res_zip")
fi
"$build_tools/aapt2" link -I "$android_jar" --manifest "$root/android/AndroidManifest.xml" \
    --min-sdk-version "$api_level" --target-sdk-version 35 -o "$raw_apk" "${link_res[@]}"

for h in libmain_hook.so libhook_impl.so libfile_redirect_hook.so libgsl_alloc_hook.so; do
    [[ -f $lib_dir/$h ]] && cp -f "$lib_dir/$h" "$lib_arm64_dir/$h"
done

(cd "$stage_dir" && jar uf "$raw_apk" classes.dex lib)
"$build_tools/zipalign" -f -p 4 "$raw_apk" "$aligned_apk"

if [[ -n ${ANDROID_KEYSTORE:-} && -f ${ANDROID_KEYSTORE:-} ]]; then
    "$build_tools/apksigner" sign \
        --ks "$ANDROID_KEYSTORE" \
        --ks-pass "pass:${ANDROID_KEYSTORE_PASSWORD:?ANDROID_KEYSTORE_PASSWORD required}" \
        --ks-key-alias "${ANDROID_KEY_ALIAS:?ANDROID_KEY_ALIAS required}" \
        --key-pass "pass:${ANDROID_KEY_PASSWORD:?ANDROID_KEY_PASSWORD required}" \
        --out "$final_apk" "$aligned_apk"
else
    debug_ks=$apk_dir/debug.keystore
    if [[ ! -f $debug_ks ]]; then
        keytool -genkeypair -v -keystore "$debug_ks" -storepass android -alias androiddebugkey \
            -keypass android -keyalg RSA -keysize 2048 -validity 10000 \
            -dname "CN=Android Debug,O=Android,C=US" >/dev/null 2>&1
    fi
    "$build_tools/apksigner" sign --ks "$debug_ks" --ks-pass pass:android \
        --key-pass pass:android --ks-key-alias androiddebugkey \
        --out "$final_apk" "$aligned_apk"
fi
rm -f "$final_apk.idsig"
printf 'Built & signed %s (%s)\n' "$final_apk" "$(du -h "$final_apk" | cut -f1)"
