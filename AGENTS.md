# AGENTS.md

`ScholarRecomp` (`ds2-sotfs`): a static recompilation and native port of **Dark Souls II: Scholar of the First Sin** (PS4 revised edition, `CUSA01589` v1.02), built from the owner's own dump.

If `AGENTS.local.md` exists alongside this file (untracked, ignored by Git), read and follow it for machine-specific paths and private notes.

@AGENTS.local.md

**Target platforms:**
- **First-class:** Android (ARM64) and macOS (Apple Silicon)
- **Follow-ups:** iOS (ARM64, no-JIT static recomp) and Steam Deck (Linux x86-64)
- **Bring-up / differential oracle (Phase 0):** Windows x64 and Linux x86-64 (native execution via the forked `d3` / Dragon's Crown Pro PC runtime and vendored `shadPS4` Vulkan video core, GPL-2.0-or-later)

Start with `README.md`, `docs/architecture.md`, and `docs/03-plan.md` to see the current phase; `docs/01-research.md` holds the PC vs. PS4 binary evaluation and `docs/decisions.md` records architectural choices.

## Hard rules

- **Never commit anything derived from dumps or firmware:** `.pkg`, `.bin`, `.elf`, `.self`, `.prx`, `.sprx`, `.sfo`, `.bnd`, `.bdt`, `.bhd`, `.mp4`, `.fsb`, `.fev`, `.at9`, prepared memory images, generated lifted code, shader/pipeline caches, analysis databases, screenshots, logs, or saves. Always check `git status` before committing. Hashes, addresses, symbol names, and technical notes are fine.
- **Never commit anything local:** no absolute paths, host names, user/machine names, or tokens. Use repo-relative paths. Machine-specific notes belong in `AGENTS.local.md` (git-ignored).
- **Use only the owner's own dumps.** Treat `rom/` as read-only; write extracted, prepared, and generated artifacts only to `extracted/`, `game/`, `generated/`, or `build/`.
- **Mark unverified claims in docs as hypothesis.** Promote them only after verifying against the binary or upstream `shadPS4`.
- **Reference emulators & RE aids:** upstream `shadPS4` is the PS4 reference emulator; the owner's Steam PC DX11 installation (`DarkSoulsII.exe`, 3,569 RTTI descriptors) is an offline RE aid only—not a recomp source ([D1](docs/decisions.md)).
- **Online play is out of scope:** PSN, matchmaking, signaling, HTTP/SSL, and voice-chat libraries remain offline-stubbed (`src/runtime_offline.c`).
- **Run Python scripts that read game data with `python -I`** and pass paths as arguments. Avoid inline `python -c` with escaped quotes in PowerShell or Bash heredocs; write scripts to files instead.

## Environment & build commands (Phase 0 & Phase 1)

- **Windows x64 (MSYS2 CLANG64, Clang + CMake + Ninja):**
  - Build loader (Phase 0 oracle): `powershell -NoProfile -ExecutionPolicy Bypass -File tools\build.ps1` -> `build\cmake\clang64\bin\ds2-loader.exe` (copies required MSYS2 DLLs next to the binary).
  - Build static recompiler (Phase 1): `ninja -C build\cmake\clang64 ds2-recomp` -> `build\cmake\clang64\bin\ds2-recomp.exe`
  - Run oracle: `tools\build.ps1 -Run [--no-launcher] [--timeout <sec>]`
  - Import check (no game code executed): `tools\build.ps1 -Run -CheckImports`
- **ARM64 Static Recompiler (`ds2-recomp`, Phase 1):**
  - Analyze boot image: `ds2-recomp analyze build/image/CUSA01589-1.02/boot.bin`
  - Lift full image to sharded ARM64 `.S`: `ds2-recomp lift build/image/CUSA01589-1.02/boot.bin -o build/recomp_all --module all --shards 32`
  - Hardware differential tests (host x86-64 oracle vs. connected Android ARM64 device via `adb`): `python -I tests/recomp_diff/run_diff.py [--serial <adb_serial>]`
- **Linux x86-64 / Steam Deck:**
  - Build: `tools/build.sh` -> `build/cmake/linux/bin/ds2-loader` (`--test` builds and runs focused unit tests including `ds2-invader-tests`).
  - Release AppImage (Steam Linux Runtime 3.0 `sniper`, glibc 2.31 baseline): `bash tools/package-release-linux.sh`.
- **Android ARM64 (Android NDK r29, API 33):**
  - Build zero-game-code APK: `powershell -NoProfile -ExecutionPolicy Bypass -File tools\build_android_apk.ps1 -Strip` -> `build\android-apk\ds2-sotfs-debug.apk`.
- **Virtual Online unit tests (Windows):**
  - `ninja -C build\cmake\clang64 ds2-invader-tests` -> `build\cmake\clang64\bin\ds2-invader-tests.exe`
- **Install from fake PKGs** (base 1.00 first, then update 1.02):
  - `ds2-loader --install rom/<base_1.00.pkg>`
  - `ds2-loader --install rom/<patch_1.02.pkg>`
- **Prepare boot image directly (diagnostics):**
  - `python -I scripts/prepare_image.py <game_dir> --out build/image/CUSA01589-1.02 --modules libc.prx libSceFios2.prx`
- **Binary inventory:**
  - `python -I tools/eboot_inventory.py --ps4-module scripts --out build/inventory.json <eboot.bin> [sce_module/*.prx]`
- **Unattended bring-up loop (Git Bash):**
  - `tools/bringup.sh [seconds] [name]` (logs to `build/ds2logs/`).

## Runtime knobs & diagnostics

Internal `dcp_*` / `DCP_*` / `dcpgpu` identifiers are intentionally kept to minimize churn against upstream `d3` / `shadPS4` fixes ([D4](docs/decisions.md)). User settings live in `ds2.ini`; logs are written as `ds2port_NNN.log`.

- **Input scripting:** `DCP_PAD_FILE=<file>` holds listed button names during unattended runs.
- **Frame capture:** `DCP_FRAME_DUMP=<existing_dir>` (`_AT` seconds, `_COUNT` frames, `_EVERY` ms) dumps presented Vulkan frames (`gpu/shim/dcp_frame_dump.h`).
- **Video core toggles:** `DCP_DISABLE_OPTIMIZATIONS=<mask>` (`0` = all on; `0x2000000010` disables draw pipeline + threaded recording), `DCP_GC_PRESSURE_PERCENT` (default `60`), `DCP_FLIP_UNORDERED=1`, `DCP_FLIP_TRACE=1`, `DCP_GPU_DELAY_US=<n>`.
- **Memory & CPU diagnostics:** `DCP_RED_ZONE=0` disables load-time red-zone trampolines (`src/redzone.c`), `DCP_DMEM_MB=<mb>` tunes the direct-memory pool size (useful for testing iOS/mobile memory budgets), `DCP_WATCH_SUBMIT=1` sets a hardware write watchpoint on the submit callback.
- **Cutscenes:** `libSceAvPlayer` (`src/runtime_avplayer.c`) uses native `libmediandk` on Android and FFmpeg (when detected by `pkg-config`) on Linux/Windows to decode `movie/prologue.mp4` (H.264 NV12 + 6-ch AAC PCM16), with `DCP_AVPLAYER_STUB=1` escape hatch.

## Architecture invariants (Phase 1+ ARM64 readiness)

- Keep `src/runtime_*.c` and `src/dcpgpu.h` cleanly decoupled from x86-64-only loader internals (`src/loader.c`, `src/redzone.c`, `src/guest_hook.c`) so the upcoming ARM64 AOT static lifter can plug into the exact same Orbis HLE and GPU contracts ([architecture](docs/architecture.md)).
- Respect 16 KB page alignment (`PAGE = 16384` in `src/runtime_memory.c`) and avoid adding new Windows-only or x86-64-only assumptions outside explicit platform guards (`src/pal/`).

## Keep docs current

- Tick completed items in `docs/03-plan.md`.
- Record irreversible or expensive choices in `docs/decisions.md`.
- Record new binary facts in `docs/01-research.md` and input hashes in `docs/hashes.md`.
