#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Package a zero-game-code, ad-hoc-signed macOS Apple Silicon (arm64) application bundle:
#   dist/ScholarRecomp.app
# Contains ZERO game dumps, keys, firmware, saves, or compiled AOT binaries (boot.bin and
# game_aot.bin are generated locally in-process on first launch from the user's own CUSA01589 dump).
set -euo pipefail

export PATH="/opt/homebrew/bin:$PATH"
repo_root=$(cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$repo_root"

skip_build=0
version=""
while (($#)); do
    case $1 in
        --skip-build) skip_build=1 ;;
        --version) version=$2; shift ;;
        *) echo "Unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

[[ $(uname -s) == Darwin && $(uname -m) == arm64 ]] || { echo "Requires Apple Silicon macOS (arm64)." >&2; exit 1; }

if [[ -z $version ]]; then
    version=$(sed -n 's/^set(DCP_PORT_VERSION "\([^"]*\)").*/\1/p' CMakeLists.txt | head -n 1)
    version=${version:-0.3.0}
fi

if ((!skip_build)); then
    bash tools/build-macos-arm64.sh
fi

app_dir="dist/ScholarRecomp.app"
macos_dir="$app_dir/Contents/MacOS"
fw_dir="$app_dir/Contents/Frameworks"
res_dir="$app_dir/Contents/Resources"
icd_dir="$res_dir/vulkan/icd.d"

rm -rf "$app_dir"
mkdir -p "$macos_dir" "$fw_dir" "$icd_dir"

cp -f build/cmake/macos/bin/ds2-loader "$macos_dir/ScholarRecomp"
if [[ -x build/cmake/macos/bin/ds2-recomp ]]; then
    cp -f build/cmake/macos/bin/ds2-recomp "$macos_dir/ds2-recomp"
fi

brew_prefix=$(brew --prefix 2>/dev/null || echo /opt/homebrew)

# Bundle MoltenVK ICD + dylib so the .app runs self-contained with zero Homebrew dependency.
mvk_lib=""
for cand in "$brew_prefix/lib/libMoltenVK.dylib" "/opt/homebrew/lib/libMoltenVK.dylib" "/usr/local/lib/libMoltenVK.dylib"; do
    if [[ -f $cand ]]; then
        mvk_lib=$cand
        break
    fi
done
if [[ -n $mvk_lib ]]; then
    cp -L "$mvk_lib" "$fw_dir/libMoltenVK.dylib"
    chmod 755 "$fw_dir/libMoltenVK.dylib"
    install_name_tool -id "@rpath/libMoltenVK.dylib" "$fw_dir/libMoltenVK.dylib" 2>/dev/null || true
    cat > "$icd_dir/MoltenVK_icd.json" <<'EOF'
{
    "file_format_version": "1.0.0",
    "ICD": {
        "library_path": "../../../Frameworks/libMoltenVK.dylib",
        "api_version": "1.4.0",
        "is_portability_driver": true
    }
}
EOF
else
    echo "WARNING: libMoltenVK.dylib not found; .app will rely on system MoltenVK." >&2
fi

# Bundle non-system (Homebrew) dylib dependencies recursively into Contents/Frameworks.
bundle_deps() {
    local target=$1
    local deps
    deps=$(otool -L "$target" | tail -n +2 | awk '{print $1}' | grep -E '^(/opt/homebrew|/usr/local|@rpath/lib|@loader_path/lib)' || true)
    for dep in $deps; do
        local base resolved=""
        base=$(basename "$dep")
        if [[ "$dep" == /* && -f "$dep" ]]; then
            resolved="$dep"
        elif [[ "$dep" == @rpath/* || "$dep" == @loader_path/* ]]; then
            for dir in "$brew_prefix/lib" "$brew_prefix/opt/openssl@3/lib" "$brew_prefix/opt/ffmpeg/lib" /opt/homebrew/lib /usr/local/lib; do
                if [[ -f "$dir/$base" ]]; then
                    resolved="$dir/$base"
                    break
                fi
            done
        fi
        [[ -n "$resolved" ]] || continue
        if [[ ! -f "$fw_dir/$base" ]]; then
            cp -L "$resolved" "$fw_dir/$base"
            chmod 755 "$fw_dir/$base"
            install_name_tool -id "@rpath/$base" "$fw_dir/$base" 2>/dev/null || true
            bundle_deps "$fw_dir/$base"
        fi
        install_name_tool -change "$dep" "@rpath/$base" "$target" 2>/dev/null || true
    done
}

for f in "$macos_dir"/* "$fw_dir"/*.dylib; do
    [[ -f "$f" ]] || continue
    chmod 755 "$f"
    bundle_deps "$f"
    install_name_tool -add_rpath "@executable_path/../Frameworks" "$f" 2>/dev/null || true
    install_name_tool -add_rpath "@loader_path" "$f" 2>/dev/null || true
done

# Non-game resources & license files
cp -f packaging/icons/app-icon.icns "$res_dir/ScholarRecomp.icns"
for f in LICENSE README.md; do
    [[ -f $f ]] && cp -f "$f" "$res_dir/"
done

cat > "$app_dir/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key><string>en</string>
    <key>CFBundleExecutable</key><string>ScholarRecomp</string>
    <key>CFBundleIconFile</key><string>ScholarRecomp</string>
    <key>CFBundleIdentifier</key><string>org.ps4recomps.scholarrecomp</string>
    <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
    <key>CFBundleName</key><string>ScholarRecomp</string>
    <key>CFBundleDisplayName</key><string>ScholarRecomp</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>${version}</string>
    <key>CFBundleVersion</key><string>${version}</string>
    <key>LSMinimumSystemVersion</key><string>14.0</string>
    <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
EOF

# Zero-game-code invariant guard
if find "$app_dir" -type f \( -name "*.pkg" -o -name "*.bin" -o -name "*.prx" -o -name "*.bdt" -o -name "*.bhd" -o -name "*.dcx" \) | grep -q .; then
    echo "ERROR: Forbidden game-derived file detected inside $app_dir!" >&2
    exit 1
fi

# Ad-hoc sign frameworks first, then executables, then outer bundle
for lib in "$fw_dir"/*.dylib; do
    [[ -f "$lib" ]] && codesign -f -s - "$lib" >/dev/null 2>&1
done
for bin in "$macos_dir"/*; do
    [[ -f "$bin" ]] && codesign -f -s - "$bin" >/dev/null 2>&1
done
codesign -f -s - "$app_dir" >/dev/null 2>&1

echo "==> Packaged zero-game-code macOS Apple Silicon bundle: $app_dir"
du -sh "$app_dir"
