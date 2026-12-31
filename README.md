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
- **Live Upscaling & Frame Pacing (`Insert` or `Hold Select 2s`):** Live internal resolution presets (`1080p` / `900p` / `720p` / `600p` / `540p`), FP16 fragment **AMD FSR 1.0 + RCAS**, **Snapdragon GSR 2** pre-UI temporal upscaling (keeping HUD at native 1080p), and `30 / 40 / 60 / 120 FPS` caps with display refresh-rate matching.
- **Native Cutscene Decoding:** Hardware `libmediandk` on Android and minimal static LGPL FFmpeg on Linux / Steam Deck for `movie/prologue.mp4` (1080p H.264 NV12 + 6-channel 48 kHz AAC).
- **[Virtual Online](#virtual-online)** adds local messages, ghosts, bloodstains, **Virtual Invaders**, **[Virtual Blue Sentinels](#virtual-blue-sentinels)**, **[Virtual Summon Signs](#virtual-summon-signs)**, **[Virtual Duel Signs](#virtual-duel-signs)** (Red Sign Soapstone & Dragon Eye), and **[Virtual Covenants](#virtual-covenants)** (Blue Sentinel Arbiters, Brotherhood of Blood Aura invaders, Bell Keepers, and Rat King guardians with native covenant reward drops) across Windows, Linux / Steam Deck, and Android.
- **Custom Button Prompts:** Supports PlayStation, Xbox (`A/B/X/Y`), and Nintendo (`B/A/Y/X`) layouts generated locally from your own files via `tools/build_button_prompts.py`.

## Virtual Online

The game stays single-player. Virtual Online runs on your device at `127.0.0.1` and needs no internet connection, PSN account or other players. Choose **Gameplay → Online mode** in the launcher or open the overlay with **Insert** or **Hold Select (2s)**.

| Setting | Default | Takes effect |
|---|---|---|
| Online mode | Virtual Online | On restart. Choose Offline to disable all local online features. |
| Soapstone messages | On | Immediately |
| Player ghosts | On | Immediately |
| Bloodstains | On | Immediately |
| Virtual Invaders | Off | On restart, with Virtual Online enabled |
| Virtual Blue Sentinels | Off | On restart, with Virtual Invaders enabled |
| Sentinel summon chance | 100% | On restart |
| [Virtual Summon Signs](#virtual-summon-signs) | Off | On restart, with Virtual Online enabled |
| Gold phantom chance | 50% | On restart, with Virtual Summon Signs enabled |
| [Virtual Duel Signs](#virtual-duel-signs) | Off | On restart, with Virtual Online enabled |
| [Virtual Covenants](#virtual-covenants) | Off | On restart, with Virtual Online enabled |

Each visit samples from 1,061 curated messages. White phantoms and bloodstain replays use 64 equipment sets. Your own messages, ghost recordings, death replays, worldwide death tally, and Victors' Stone rank stay in your user folder (`vonline_*.bin`). While Virtual Online is active, the bonfire **Travel** menu displays dynamic **orange borders** around active Soul Memory / covenant hotspots (`0x03fa`), the Majula Far Fire obelisk tracks **Worldwide Deaths** (`0x03f0`), and the Majula **Victors' Stone** serves a 50-champion Company of Champions leaderboard with live player registration (`0x03f3`–`0x03f8`).

### Virtual Invaders

**Back up your save before trying this experimental feature.** Virtual Invaders spawn through private cloned generators (`9998`) and registrations (`99999998`) so vanilla Forlorn generators, registrations, and defeat trackers stay intact; the game still autosaves normally.

1. In **Gameplay**, select **Virtual Online** and set **Virtual Invaders** to **25%, 50%, 75% or 100%**.
2. Restart the game and enter a [supported area](docs/01-research.md#virtual-invaders).
3. Explore the area. A successful roll selects one native Forlorn trigger. Even at 100%, you must enter that zone and meet the game's invasion conditions.

The game rolls again when it reloads the area's event script. Resting at a bonfire may keep the area loaded. Each launch draws from 256 names and 64 Fashion Souls loadouts spanning melee, bow, pyromancy, sorcery, hex, and miracle archetypes, with four opponents per area. Set the chance to **Off** and restart to restore stock encounters.

Windows, Linux / Steam Deck, and Android testing confirmed combat in Lost Bastille and Dragon Aerie. Automated checks cover all 45 triggers across 15 maps.

**Android graphics tip** — On the Galaxy S23 Ultra running Android 15, the stock Adreno driver failed to create a graphics pipeline in Lost Bastille. Turnip T23 and R8 showed a black screen. If you see these symptoms, select Turnip T30 in the launcher and restart the app.

### Virtual Summon Signs

On Windows, Linux / Steam Deck, and Android, enable **Virtual Online** in **Gameplay**, then set **Virtual Summon Signs** to **Bonfires**, **Boss gates** or **Both**. Restart the game. You can leave Virtual Invaders off.

In human form, look for a sign near the bonfire or on the approach to the fog. Touch it to preview the ally and confirm to summon. Use a Human Effigy first if hollow. Native summon restrictions still apply.

**Gold phantom chance** sets the share of new signs that roll gold at startup. The default is 50%. Choose 0% for all white or 100% for all gold. Names and loadouts shuffle when the map loads across four area-scaled progression tiers (early, mid, late, DLC). Gold signs stay on untouched native Heir of the Sun role `3` even when Virtual Blue Sentinels are enabled, preserving the full phantom title and native Sunlight Medal boss-clear reward. Existing signs keep their own characters. [Placement and test coverage](docs/01-research.md#friendly-summon-sign-investigation).

### Virtual Blue Sentinels

Android users upgrading from an earlier build need to rebuild the local game code once in the launcher.

On Windows, Linux / Steam Deck, and Android, enable Virtual Online and Virtual Invaders, then choose **Virtual Blue Sentinels** in **Gameplay**. **Always** allows help regardless of covenant. **Way of Blue** requires membership when the invasion begins. **Off** disables defenders.

Set **Sentinel summon chance** to **25%, 50%, 75% or 100%** and restart. This roll is separate from invasion frequency. With both settings at 50%, roughly one in four map loads will pass both rolls.

All 15 Virtual Invaders areas support per-area HP-scaled defenders using upgraded SotFS co-op human AI. If a red phantom (standard Dark Spirit or Brotherhood of Blood Aura invader) is still present after eight seconds, an eligible defender arrives with a randomized name and archetype loadout. Voluntary duelists, Blue Arbiters, Bell Keepers, and Rat King guardians do not summon Way of Blue defenders, matching original DS2 rules. The surviving defender returns home after the invasion. [Test coverage and limitations](docs/01-research.md#virtual-blue-sentinels).

### Virtual Duel Signs

On Windows, Linux / Steam Deck, and Android, enable **Virtual Online** in **Gameplay** and set **Virtual Duel Signs** to **Red Signs**, **Dragon Eye**, or **Both**, then restart. You can leave Virtual Invaders off.

Look near bonfires across the 20 supported areas (including Undead Purgatory and Cathedral of Blue) for glowing crimson Red Sign Soapstone signs (`role 7`, `"Touch Summon Sign"`) and Dragon Eye remnants (`role 13`, `"Touch dragon remnants"`), placed along the bonfire approach arc (`±65°` at `1.85 m`, clear of friendly co-op signs). Touch a sign to preview the duelist and confirm to summon an area-scaled hostile PvP opponent across four progression tiers (64 personas total). Defeating a Red duelist drops a **Token of Spite + Cracked Red Eye Orb** (`ItemLot 84700000`), and defeating a Dragon spirit drops a **Dragon Scale** (`ItemLot 99991000`).

### Virtual Covenants

Enable **Virtual Online** and turn on **Virtual Covenants** in **Gameplay**, then restart.

- **Territory Guardians (works even with Virtual Invaders off):** Spawns randomized Bell Keeper grey spirits (`role 11`, dropping **Titanite Chunk** + Twinkling Titanite / Petrified Dragon Bone / Titanite Slab via `ItemLot 99991002`) in **Belfry Luna** and **Belfry Sol**, and Rat King grey guardians (`role 12`, dropping **Rat Tail + Pharros' Lockstone** via `ItemLot 99991001`) in **Doors of Pharros** and **Grave of Saints**, via private cloned generators (`9994`/`9995`) without modifying stock encounters.
- **Invader Factions (when Virtual Invaders is also enabled):** Mixes **Blue Sentinel Arbiters** (`role 6`, dropping **Token of Fidelity + Cracked Blue Eye Orb** via `ItemLot 84710000`) and **Brotherhood of Blood Aura** invaders (`role 10`, Rank-2 neon-red aura, dropping **Token of Spite + Cracked Red Eye Orb** via `ItemLot 84700000`) into the 15-map Virtual Invaders pool alongside standard Dark Spirits (`role 8`, dropping **Human Effigy + Awestone** via `ItemLot 99991003`). Blue Sentinel Arbiter frequency scales automatically from your live in-game **Sin** level (`0x03b8` telemetry: `15%` innocent, `40%` Sinner, `60%` Wretch). [Technical details and verification](docs/01-research.md#virtual-duel-signs--virtual-covenants-wave-3).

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
- **Qualcomm Snapdragon GSR 2** (BSD-3-Clause), **AMD FidelityFX Super Resolution 1 / 3** (MIT), **FFmpeg** (LGPL-2.1-or-later), **Zydis**, **SDL3**, **Dear ImGui**, **sirit**, **LibAtrac9**, **FreeType**, **BoringSSL / OpenSSL**, and **libadrenotools** — see [THIRD-PARTY-LICENSES.txt](packaging/licenses/THIRD-PARTY-LICENSES.txt).

Dark Souls II: Scholar of the First Sin is © FromSoftware / Bandai Namco. This project is an independent open-source preservation effort and is not affiliated with or endorsed by FromSoftware, Bandai Namco, or Sony Interactive Entertainment.
