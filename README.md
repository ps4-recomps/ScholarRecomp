# ScholarRecomp

A static recompilation and native port of **Dark Souls II: Scholar of the First Sin** (PS4 `CUSA01589` v1.02), built from your own legally obtained copy of the game.

> **No game files, firmware, or game-derived code are included in this repository or in any release package.** You supply your own decrypted PS4 game dump (`CUSA01589` base 1.00 + update 1.02); all lifted code and caches are generated locally on your device ([D2](docs/decisions.md)).

## Platform Status

| Platform | Execution | Video Core | Cutscenes (`libSceAvPlayer`) | Status |
|---|---|---|---|---|
| **Android (ARM64, API 33+)** | AOT x86-64 → ARM64 static recompiler (`ds2-recomp`, in-process `DS2AOT01` encoder, **zero-game-code APK**) | Vulkan 1.3 (`dcpgpu`, system Adreno + Mesa Turnip via `libadrenotools`) | Native `libmediandk` (`AMediaExtractor` + `AMediaCodec`) | **Playable** — on-device build (~4.6 s), unified SDL3+ImGui launcher, 30/40/60 FPS, FSR 1.0 & Snapdragon GSR 2 temporal upscaling |
| **Steam Deck / Linux x86-64** | Native x86-64 (`ds2-loader`, `AppImage` glibc 2.31 baseline) | Vulkan 1.3 (AMD RADV / Mesa) | Native FFmpeg (`mov` / H.264 / 6-ch AAC) | **Playable** — unified launcher, PipeWire audio, built-in Steam Deck controls, 1080p 60 FPS |
| **Windows x64** | Native x86-64 (`ds2-loader.exe`, Phase 0 differential oracle) | Vulkan 1.3 | Optional FFmpeg (`pkg-config`) / stub | **Playable** — 1080p 60 FPS oracle |
| **macOS (Apple Silicon)** | AOT ARM64 static recompiler (planned Phase 2B) | Vulkan / MoltenVK | VideoToolbox (planned) | Planned |
| **iOS (ARM64, no-JIT)** | AOT ARM64 static recompiler (planned Phase 3) | MoltenVK / Metal | VideoToolbox (planned) | Planned |

## Key Features

- **Direct x86-64 → ARM64 Static Recompiler (`recomp/`):** Lifts `eboot.bin` + `libc.prx` + `libSceFios2.prx` (132,288 functions, 2,162 PIC jump tables) into a reloc-free `DS2AOT01` binary directly on-device with zero external toolchain required, verified bit-for-bit against LLVM/Clang across 21.15M emitted instructions and validated against real x86-64 hardware via `tests/recomp_diff/run_diff.py`.
- **Unified Cross-Platform Launcher (`launcher/`):** Single SDL3 + Dear ImGui launcher shared across Android, Steam Deck / Linux, and Windows for `.pkg` installation, on-device ARM64 compilation, custom Turnip driver selection, and graphics/control settings (`ds2.ini`).
- **Live Upscaling & Frame Pacing (`Insert` or `R3 + L2`):** Live internal resolution presets (`1080p` / `900p` / `720p` / `600p` / `540p`), FP16 fragment **AMD FSR 1.0 + RCAS**, **Snapdragon GSR 2** pre-UI temporal upscaling (keeping HUD at native 1080p), and `30 / 40 / 60 / 120 FPS` caps with display refresh-rate matching.
- **Native Cutscene Decoding:** Hardware `libmediandk` on Android and minimal static LGPL FFmpeg on Linux / Steam Deck for `movie/prologue.mp4` (1080p H.264 NV12 + 6-channel 48 kHz AAC).
- **Virtual Online Mode (100% Local, Optional):** Runs a self-contained in-process C11 FRPG2 server bound strictly to `127.0.0.1` (zero external network traffic; [D12](docs/decisions.md)) that brings Dark Souls II's ambient asynchronous online features back to life:
  - **1,061 curated soapstone messages** across all 27 playable areas with per-visit randomized subset sampling, ratings, and local persistence for player-written messages (`<user_dir>/vonline_messages.bin`).
  - **Ambient White-Phantom Player Ghosts** and **Bloodstains / Pool of Blood Death Replays** synthesized procedurally from **64 verified DS2 Fashion Souls armor & weapon loadouts** across all 27 areas, seamlessly mixed with your own recorded ghosts and deaths (`vonline_ghosts.bin`, `vonline_stains.bin`).
  - Toggle **Online mode** (`Virtual Online` / `Offline` — strictly offline via `src/runtime_offline.c` as before) in the Launcher or In-Game Overlay, plus live individual toggles for **Soapstone messages**, **Player ghosts**, and **Bloodstains** (`ds2.ini` / Gameplay page / `Insert` or `R3+L2` overlay).
  - **Virtual Invaders** replaces Forlorn encounters in [15 areas](docs/01-research.md#virtual-invaders) with local red phantoms using randomized names and equipment. Enable Virtual Online, choose **25%, 50%, 75% or 100%** in Gameplay and restart. **Off** (default) keeps stock encounters. The chance applies each time the game loads the area's event script. Even at 100%, you must enter the selected zone and meet the game's invasion conditions. Native combat can affect your save. Back it up before trying this experimental feature.
- **Custom Button Prompts:** Supports PlayStation, Xbox (`A/B/X/Y`), and Nintendo (`B/A/Y/X`) layouts generated locally from your own files via `tools/build_button_prompts.py`.

## Building from Source

- **Windows x64 (MSYS2 CLANG64, Clang + CMake + Ninja):**
  - Build loader: `powershell -NoProfile -ExecutionPolicy Bypass -File tools\build.ps1`
  - Build static recompiler: `ninja -C build\cmake\clang64 ds2-recomp`
  - Import check: `tools\build.ps1 -Run -CheckImports`
- **Linux x86-64 / Steam Deck (Clang + CMake + Ninja):**
  - Build & test: `bash tools/build.sh --test`
  - Package AppImage (glibc 2.31 baseline): `bash tools/package-linux.sh`
- **Android ARM64 (Android NDK r29, API 33):**
  - Build zero-game-code APK: `powershell -NoProfile -ExecutionPolicy Bypass -File tools\build_android_apk.ps1 -Strip`

## Documentation

| Doc | Contents |
|---|---|
| [docs/architecture.md](docs/architecture.md) | Pluggable execution architecture (native x86-64 oracle + AOT ARM64 static lifter), PAL, and GPU strategy |
| [docs/03-plan.md](docs/03-plan.md) | Phased roadmap and completed milestones |
| [docs/decisions.md](docs/decisions.md) | Engineering and architectural decision log (`D1`–`D12`) |
| [docs/01-research.md](docs/01-research.md) | Binary evaluation, import & opcode inventory |
| [docs/hashes.md](docs/hashes.md) | Expected input package and extracted binary SHA-256 hashes |
| [docs/REFERENCES.md](docs/REFERENCES.md) | Upstream lineage and third-party attributions |

## Credits & License

Original project code is licensed under **GPL-2.0-or-later** ([LICENSE](LICENSE)).

This project builds on and owes a huge debt to:
- **[shadPS4](https://github.com/shadps4-emu/shadPS4)** (GPL-2.0-or-later) — Vulkan video core, GCN shader recompiler, GnmDriver, VideoOut, and PKG extractor lineage.
- **[saulob/dragons-crown-pro-pc](https://github.com/saulob/dragons-crown-pro-pc)** (GPL-2.0-or-later) — Orbis HLE runtime, loader, launcher, overlay, and packaging architecture lineage.
- **Qualcomm Snapdragon GSR 2** (BSD-3-Clause), **AMD FidelityFX Super Resolution 1 / 3** (MIT), **FFmpeg** (LGPL-2.1-or-later), **Zydis**, **SDL3**, **Dear ImGui**, **sirit**, **LibAtrac9**, **FreeType**, **BoringSSL / OpenSSL**, and **libadrenotools** — see [THIRD-PARTY-LICENSES.txt](packaging/licenses/THIRD-PARTY-LICENSES.txt).

Dark Souls II: Scholar of the First Sin is © FromSoftware / Bandai Namco. This project is an independent open-source preservation effort and is not affiliated with or endorsed by FromSoftware, Bandai Namco, or Sony Interactive Entertainment.
