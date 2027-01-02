#!/usr/bin/env bash
# Builds ds2-loader natively on macOS Apple Silicon (arm64, zero Rosetta 2, AOT ARM64 + Vulkan/MoltenVK).
#
#   tools/build-macos-arm64.sh            build build/cmake/macos/bin/ds2-loader
#   tools/build-macos-arm64.sh --clean    delete build/cmake/macos first
#   tools/build-macos-arm64.sh --test     also build and run the focused unit tests
#   tools/build-macos-arm64.sh --run [args...]  launch ds2-loader after building
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/.." && pwd)
build_dir=$root/build/cmake/macos
config=RelWithDebInfo
clean=0 test=0 run=0
loader_args=()
while (($#)); do
    case $1 in
        --clean) clean=1 ;;
        --test) test=1 ;;
        --run) run=1; shift; loader_args=("$@"); break ;;
        -h|--help) sed -n '2,8p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "Unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

step() { printf '\n==> %s\n' "$*"; }
die() { echo "ERROR: $*" >&2; exit 1; }

[[ $(uname -s) == Darwin && $(uname -m) == arm64 ]] || die 'This script builds for macOS Apple Silicon (arm64) only.'

export PATH="/opt/homebrew/bin:$PATH"
cc=${CC:-clang} cxx=${CXX:-clang++}
missing=()
for tool in "$cc" "$cxx" cmake ninja pkg-config git curl; do
    command -v "$tool" >/dev/null || missing+=("$tool")
done
command -v glslang >/dev/null || command -v glslangValidator >/dev/null || missing+=(glslang)
if ((${#missing[@]})); then
    echo "Missing tools: ${missing[*]}" >&2
    echo "Install with: brew install cmake ninja pkgconf sdl3 freetype libpng fmt boost robin-map xxhash glslang vulkan-headers vulkan-loader molten-vk zydis openssl@3 ffmpeg" >&2
    exit 1
fi

step "Toolchain $($cc --version | head -1), $config"

step 'Video core dependencies (gpu/deps.txt)'
while read -r path url commit; do
    [[ -z ${path:-} || $path == \#* ]] && continue
    dir=$root/gpu/$path
    [[ -f $dir/.dcp_commit && $(<"$dir/.dcp_commit") == "$commit" ]] && continue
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
done < "$root/gpu/deps.txt"

# VulkanMemoryAllocator header (v3.3.0, MIT) — Homebrew does not ship a vma formula.
vma_hdr="$root/gpu/third_party/vma/include/vma/vk_mem_alloc.h"
if [[ ! -f $vma_hdr ]]; then
    step 'Fetching VulkanMemoryAllocator v3.3.0 header'
    mkdir -p "$(dirname "$vma_hdr")"
    curl -fsSL https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/v3.3.0/include/vk_mem_alloc.h -o "$vma_hdr"
fi

brew_prefix=$(brew --prefix 2>/dev/null || echo /opt/homebrew)
openssl_root=$(brew --prefix openssl@3 2>/dev/null || echo "$brew_prefix/opt/openssl@3")
export PKG_CONFIG_PATH="$brew_prefix/lib/pkgconfig:$openssl_root/lib/pkgconfig:${PKG_CONFIG_PATH:-}"

((clean)) && { step 'Cleaning build/cmake/macos'; rm -rf "$build_dir"; }
if [[ -f $build_dir/CMakeCache.txt ]] && ! grep -qsFx "CMAKE_HOME_DIRECTORY:INTERNAL=$root" "$build_dir/CMakeCache.txt"; then
    step 'Cleaning build/cmake/macos (source directory moved)'
    rm -rf "$build_dir"
fi
if ! grep -qs "CMAKE_BUILD_TYPE:STRING=$config" "$build_dir/CMakeCache.txt" || [[ ! -f $build_dir/build.ninja ]]; then
    step 'Configuring'
    cmake -S "$root" -B "$build_dir" -G Ninja \
        -DCMAKE_BUILD_TYPE=$config \
        -DCMAKE_C_COMPILER="$cc" \
        -DCMAKE_CXX_COMPILER="$cxx" \
        -DCMAKE_PREFIX_PATH="$brew_prefix;$openssl_root" \
        -DOPENSSL_ROOT_DIR="$openssl_root"
fi

step 'Building'
targets=(ds2-loader ds2-recomp)
((test)) && targets+=(dcp-trophy-tests dcp-text-tests dcp-savedata-tests dcp-cursor-tests dcp-window-tests)
ninja -C "$build_dir" "${targets[@]}"
loader=$build_dir/bin/ds2-loader
[[ -x $loader ]] || die "Missing $loader"

if ((test)); then
    step 'Running the trophy tests'
    "$build_dir/bin/dcp-trophy-tests"
    step 'Running the text tests (text dialog, system font set)'
    "$build_dir/bin/dcp-text-tests"
    step 'Running the save-data tests'
    "$build_dir/bin/dcp-savedata-tests"
    step 'Running the cursor auto-hide tests'
    "$build_dir/bin/dcp-cursor-tests"
    step 'Running the window fit tests'
    "$build_dir/bin/dcp-window-tests"
fi

printf '\nBuilt %s\n' "$loader"
((run)) || exit 0
cd -- "$(dirname -- "$loader")"
exec "$loader" "${loader_args[@]}"
