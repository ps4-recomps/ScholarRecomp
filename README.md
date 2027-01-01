# ScholarRecomp

A static recompilation and native port of **Dark Souls II: Scholar of the First Sin** (PS4 `CUSA01589` v1.02), built from your own legally obtained copy of the game.

> **No game files, firmware, or game-derived code are included in this repository or in any release package.** You supply your own decrypted PS4 game dump (`CUSA01589` base 1.00 + update 1.02); all lifted code and caches are generated locally on your device ([D2](docs/decisions.md)).

## Platform Status

| Platform | Execution | Video Core | Cutscenes (`libSceAvPlayer`) | Status |
|---|---|---|---|---|
| **Android (ARM64, API 33+)** | AOT x86-64 → ARM64 static recompiler (`ds2-recomp`, in-process `DS2AOT01` encoder, **zero-game-code APK**, `org.ps4recomps.scholarrecomp`) | Vulkan 1.3 (`dcpgpu`, system Adreno + Mesa Turnip via `libadrenotools`) | Native `libmediandk` (`AMediaExtractor` + `AMediaCodec`) | **Playable** — on-device build (~4.6 s), native Android sliding drawer + PlayStation touch controls, live Pause, Trophies, 30/40/60/120 FPS, FSR 1.0 / GSR 2 / FSR 3.1 upscaling |
| **Steam Deck / Linux x86-64** | Native x86-64 (`ds2-loader`, `AppImage` glibc 2.31 baseline) | Vulkan 1.3 (AMD RADV / Mesa) | Native FFmpeg (`mov` / H.264 / 6-ch AAC) | **Playable** — unified launcher, PipeWire audio, built-in Steam Deck controls, 1080p 60 FPS |
| **Windows x64** | Native x86-64 (`ds2-loader.exe`, Phase 0 differential oracle) | Vulkan 1.3 | Optional FFmpeg (`pkg-config`) / stub | **Playable** — 1080p 60 FPS oracle |
| **macOS (Apple Silicon)** | AOT ARM64 static recompiler (planned Phase 2B) | Vulkan / MoltenVK | VideoToolbox (planned) | Planned |
| **iOS (ARM64, no-JIT)** | AOT ARM64 static recompiler (planned Phase 3) | MoltenVK / Metal | VideoToolbox (planned) | Planned |

## Key Features

- **Direct x86-64 → ARM64 Static Recompiler (`recomp/`):** Lifts `eboot.bin` + `libc.prx` + `libSceFios2.prx` (132,288 functions, 2,162 PIC jump tables) into a reloc-free `DS2AOT01` binary directly on-device with zero external toolchain required, verified bit-for-bit against LLVM/Clang across 21.15M emitted instructions and validated against real x86-64 hardware via `tests/recomp_diff/run_diff.py`.
- **Unified Desktop Launcher & Native Android Mobile Shell:** Desktop / Steam Deck (`launcher/`) uses the shared SDL3 + Dear ImGui launcher & `Insert` / `Hold Select 2s` overlay; Android (`org.ps4recomps.scholarrecomp`, powered by shared `third_party/orbis-common/android-ui/`) provides a native Back-triggered sliding drawer over live gameplay with PlayStation touch controls (drag/pinch layout editor, opacity slider, touch-anywhere camera), live Pause, physical gamepad remapping & vibration toggle, native Trophies viewer, Turnip GPU driver downloader, Save backup/restore, Update checker, Problem report zip exporter, and Debug options.
- **Live Upscaling & Frame Pacing (`Insert` or `Hold Select 2s`):** Live internal resolution presets (`1080p` / `900p` / `720p` / `600p` / `540p`), FP16 fragment **AMD FSR 1.0 + RCAS**, **Snapdragon GSR 2** pre-UI temporal upscaling (keeping HUD at native 1080p), and `30 / 40 / 60 / 120 FPS` caps with display refresh-rate matching.
- **Native Cutscene Decoding:** Hardware `libmediandk` on Android and minimal static LGPL FFmpeg on Linux / Steam Deck for `movie/prologue.mp4` (1080p H.264 NV12 + 6-channel 48 kHz AAC).
- **[Virtual Online](docs/virtual-online.md)** recreates DS2's online world locally on `127.0.0.1` across Windows, Linux / Steam Deck, and Android: curated [messages, ghosts, bloodstains & world services](docs/virtual-online.md#messages-ghosts-bloodstains--world-services) (orange bonfire Travel borders, Majula Worldwide Deaths & Victors' Stone), [Virtual Invaders](docs/virtual-online.md#virtual-invaders), [Virtual Summon Signs](docs/virtual-online.md#virtual-summon-signs), [Virtual Blue Sentinels](docs/virtual-online.md#virtual-blue-sentinels), [Virtual Duel Signs](docs/virtual-online.md#virtual-duel-signs), and [Virtual Covenants](docs/virtual-online.md#virtual-covenants).
- **Custom Button Prompts:** Supports PlayStation, Xbox (`A/B/X/Y`), and Nintendo (`B/A/Y/X`) layouts generated locally from your own files via `tools/build_button_prompts.py`.

## Virtual Online

The game stays single-player: Virtual Online runs locally on your device at `127.0.0.1` and needs no internet connection, PSN account, or other players. Configure it under **Gameplay** in the launcher or the in-game overlay (**Insert** or **Hold Select 2s**).

See the full **[Virtual Online Guide](docs/virtual-online.md)** for setup instructions, supported maps, reward drops, and `ds2.ini` options:

- **[Messages, Ghosts, Bloodstains & World Services](docs/virtual-online.md#messages-ghosts-bloodstains--world-services)** — 1,061 curated messages, 64-set white ghosts & bloodstain replays, dynamic **orange bonfire Travel borders**, **Majula Worldwide Deaths**, and the 50-champion **Victors' Stone** leaderboard.
- **[Virtual Invaders](docs/virtual-online.md#virtual-invaders)** — Opt-in randomized invaders (256 names, 64 archetype Fashion Souls loadouts) across 15 maps via private cloned generators without touching vanilla Forlorn progression.
- **[Virtual Summon Signs](docs/virtual-online.md#virtual-summon-signs)** — White and Golden Heir of the Sun co-op signs at 108 bonfire and boss-gate sites across 19 maps in 4 progression tiers, preserving native Sunlight Medal boss-clear rewards.
- **[Virtual Blue Sentinels](docs/virtual-online.md#virtual-blue-sentinels)** — Automatic area-scaled Way of Blue defenders across all 15 invasion maps following original DS2 intervention rules.
- **[Virtual Duel Signs](docs/virtual-online.md#virtual-duel-signs)** — Bonfire Red Sign Soapstone and Dragon Eye PvP duelists across 20 maps (including Undead Purgatory) with native Token of Spite and Dragon Scale drops.
- **[Virtual Covenants](docs/virtual-online.md#virtual-covenants)** — Bell Keeper (Belfry Luna/Sol) and Rat King (Doors of Pharros / Grave of Saints) territory guardians plus Sin-aware Blue Sentinel Arbiters and Brotherhood of Blood Aura invaders.
- **[Settings Reference (`ds2.ini`)](docs/virtual-online.md#settings-reference)** — All UI toggles, config keys, persistence files (`vonline_*.bin`), and platform troubleshooting notes.

## Building from Source

- **Windows x64 (MSYS2 CLANG64, Clang + CMake + Ninja):**
  - Build loader: `powershell -NoProfile -ExecutionPolicy Bypass -File tools\build.ps1`
  - Build static recompiler: `ninja -C build\cmake\clang64 ds2-recomp`
  - Import check: `tools\build.ps1 -Run -CheckImports`
- **Linux x86-64 / Steam Deck (Clang + CMake + Ninja):**
  - Build & test: `bash tools/build.sh --test`
  - Package AppImage (glibc 2.31 baseline): `bash tools/package-linux.sh` (or `bash tools/package-release-linux.sh` in Steam Linux Runtime 3.0 `sniper`)
- **Android ARM64 (Android NDK r29, API 33):**
  - Build zero-game-code APK: `powershell -NoProfile -ExecutionPolicy Bypass -File tools\build_android_apk.ps1 -Strip`

## Documentation

| Doc | Contents |
|---|---|
| [docs/virtual-online.md](docs/virtual-online.md) | Complete Virtual Online guide: settings, world services, invaders, summon/duel signs, covenants, and reward drops |
| [docs/architecture.md](docs/architecture.md) | Pluggable execution architecture (native x86-64 oracle + AOT ARM64 static lifter), PAL, and GPU strategy |
| [docs/03-plan.md](docs/03-plan.md) | Phased roadmap and completed milestones |
| [docs/decisions.md](docs/decisions.md) | Engineering and architectural decision log (`D1`–`D16`) |
| [docs/01-research.md](docs/01-research.md) | Binary inventory, supported invasion maps and test procedures |
| [docs/hashes.md](docs/hashes.md) | Expected input package and extracted binary SHA-256 hashes |
| [docs/REFERENCES.md](docs/REFERENCES.md) | Upstream lineage and third-party attributions |

## Credits & License

Original project code is licensed under **GPL-2.0-or-later** ([LICENSE](LICENSE)).

This project builds on and owes a huge debt to:
- **[shadPS4](https://github.com/shadps4-emu/shadPS4)** (GPL-2.0-or-later) — Vulkan video core, GCN shader recompiler, GnmDriver, VideoOut, and PKG extractor lineage.
- **[saulob/dragons-crown-pro-pc](https://github.com/saulob/dragons-crown-pro-pc)** (GPL-2.0-or-later) — Orbis HLE runtime, loader, launcher, overlay, and packaging architecture lineage.
- **[TLeonardUK/ds3os](https://github.com/TLeonardUK/ds3os)** (*Dark Souls - Open Server*, MIT) — Reverse engineering of FromSoftware's FRPG2 multiplayer protocol, protobuf schemas, AES-CWC-128 transport encryption, and UDP framing referenced by ScholarRecomp's local Virtual Online server.
- **Qualcomm Snapdragon GSR 2** (BSD-3-Clause), **AMD FidelityFX Super Resolution 1 / 3** (MIT), **FFmpeg** (LGPL-2.1-or-later), **Zydis**, **SDL3**, **Dear ImGui**, **sirit**, **LibAtrac9**, **FreeType**, **BoringSSL / OpenSSL**, and **libadrenotools** — see [THIRD-PARTY-LICENSES.txt](packaging/licenses/THIRD-PARTY-LICENSES.txt).

Dark Souls II: Scholar of the First Sin is © FromSoftware / Bandai Namco. This project is an independent open-source preservation effort and is not affiliated with or endorsed by FromSoftware, Bandai Namco, or Sony Interactive Entertainment.
