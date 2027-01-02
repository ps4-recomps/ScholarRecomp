# Decisions

Irreversible or expensive choices for `ds2-sotfs`, newest last.

## D1 — Target the PS4 build (`CUSA01589` v1.02) on top of the forked `d3` runtime (accepted, 2026-12-29)

**Context:** [01-research](01-research.md). Both the Steam PC DX11 install and PS4 `CUSA01589` (base 1.00 + patch 1.02) fake PKGs were measured directly.

**Decision:**
- Base the port on **PS4 `CUSA01589` v1.02** (`eboot.bin` + `libc.prx` + `libSceFios2.prx`).
- Fork `d3` (Dragon's Crown Pro PC / shadPS4 lineage, GPL-2.0-or-later) to reuse its battle-tested Orbis HLE runtime (`src/runtime_*.c`), decoupled Vulkan video core (`dcpgpu`), PKG installer, and test tooling.
- Keep the Steam PC DX11 installation strictly as a **reverse-engineering reference** (3,569 RTTI class names vs. stripped PS4 `eboot.bin`).

**Rejected:** Steam PC (`DarkSoulsII.exe`) as the static-recomp source — blocked by **Arxan GuardIT** (2.70 MB obfuscated `.text[1]`, 4,387 `jmp` + 84 `call` splices, `VirtualProtect` / `AddVectoredExceptionHandler` / `GetThreadContext` anti-tamper). Xbox 360 (`ReXGlue`) — old-gen DX9/30 FPS edition, out of scope.

## D2 — Nothing derived from dumps or firmware is committed (carried over from `d3`, 2026-12-29)

**Decision:** Never commit `.pkg`, `.bin`, `.elf`, `.self`, `.prx`, `.sprx`, `.sfo`, `.bnd`, `.bdt`, `.bhd`, `.mp4`, `.fsb`, `.fev`, prepared images, generated lifted code, shader caches, analysis DBs, screenshots, logs, or saves. Keep `rom/` read-only. Never commit local paths or machine identifiers.

## D3 — Dual execution backends: x86-64 native oracle + pluggable ARM64 AOT static lifter (accepted, 2026-12-29)

**Context:** [architecture](architecture.md). Our first-class targets are **Android (ARM64)** and **macOS (Apple Silicon)**, with **iOS (no JIT)** and **Steam Deck (Linux x86-64)** as follow-ups.

**Decision:**
- Keep the x86-64 native loader (`src/loader.c`) for **Phase 0 bring-up**, **Steam Deck**, and **differential verification**.
- Introduce an explicit execution-engine boundary so an **ARM64 AOT static recompiler** (lifting `eboot.bin`'s 117,621 `.eh_frame_hdr` FDEs + bundled PRXs) plugs into the exact same `src/runtime_*.c` and `dcpgpu` contracts in Phase 1.
- Evaluate direct x86-64→ARM64 assembly lifting vs. sharded LLVM IR lifting on a small Phase 1 vertical slice (focused on DS2's 691k AVX1 instructions and iOS static-linking constraints) before locking the lifter implementation.

## D4 — Keep internal `dcp_*` / `dcpgpu` identifiers (carried over from `d3` D10, 2026-12-29)

**Decision:** Rename user-facing binaries (`ds2-loader`), settings (`ds2.ini`), logs (`ds2port_*.log`), launcher branding, and game profiles to Dark Souls II: SotFS, while keeping internal `dcp_*` / `DCP_*` / `dcpgpu` symbols intact to avoid gratuitous churn and simplify porting upstream fixes from `d3` / `shadPS4`.

## D5 — Initial offline runtime and video stubs (2026-12-29)

D9 and D11 cover native video playback. D12 adds local online simulation alongside the offline runtime.

**Decision:** All PSN / matchmaking / signaling / voice-chat libraries stay offline-stubbed (`src/runtime_offline.c`, extended with `libSceNpSignaling`, `libSceNpCommon`, `libSceAudioIn`). `libSceAvPlayer` (16 imports, used only for `movie/prologue.mp4`) is stubbed in `src/runtime_avplayer.c` for Phase 0 bring-up and replaced with native decoding (VideoToolbox / MediaCodec / FFmpeg) in a later phase.

## D6 — Direct x86-64 → ARM64 AOT assembly lifter (`ds2-recomp`) with pinned guest registers & universal HLE trampoline (accepted, 2026-12-29)

**Context:** CFG-guided Zydis analysis of `boot.bin` (`eboot.bin` + `libc.prx` + `libSceFios2.prx`) established exact static metrics: 123,514 functions (120,435 FDEs + 3,079 extra leaf/vtable functions) + 749 PLT stubs, 5,889,612 reachable instructions, only 371 unique mnemonics, 681,316 AVX1 instructions (99.0% 128-bit XMM, only 6,768 256-bit YMM), 67 legacy SSE, 1,636 `lock` atomics, 6,638 `gs:[0]` TLS loads (0 `fs:`), 2,106 PIC switch jump tables, and 0 variadic HLE imports.

**Decision:**
- Implement **`recomp/` (`ds2-recomp`)** in C++20 + Zydis as a **direct x86-64 → ARM64 AOT assembly emitter** producing sharded `.s` files assembled by Clang into static `.a`/`.o` archives (zero JIT, fast seconds-scale rebuilds, full iOS/macOS/Android compatibility).
- **Pinned ARM64 Guest ABI:** `X0..X15` = `RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8..R15` (guest stack in `X4`, separate from host `SP`); `X16, X17, X24, X25` = intra-instruction scratch; `X18` untouched (Apple Silicon / Android SCS safe); `X26` = guest `image_base` (PIE-safe); `X27` = guest TLS base (`gs:[0]` in 1 instruction); `X28` = `GuestContext*` (`ymm_hi[16]`, x87 stack, `mxcsr`, `df`, `pf`, dispatch table); `V0..V15` = `XMM0..XMM15`; `V16..V23` = NEON scratch.
- **Hybrid native call/return:** Each non-leaf prologue pushes `{x30, expected_guest_ret}` (`stp x30, x16, [sp, #-16]!`); `ret` pops guest return VA from `[x4]` and executes hardware `ret` on match (fast RAS/BTB path) or branches to `ds2_ret_mismatch` → indirect dispatch on mismatch (`push+ret` / `longjmp` safe).
- **Universal SysV-AMD64 ↔ AAPCS64 HLE trampoline:** Because 0 host HLE imports are variadic and both ABIs pass up to 6 integer args and 8 FP args in registers, a single trampoline marshals `RDI..R9` + guest stack args `[RSP+8..]` + `XMM0..7` → `X0..X7` + stack + `V0..V7`, invokes the host C function, and writes back `X0`→`RAX`, `X1`→`RDX`, `V0`→`XMM0`.
- **Verification:** Cross-compile ARM64 differential test harnesses with Android NDK Clang and run them on real ARM64 hardware (`adb`) against native Windows x86-64 oracle execution.

## D7 — Android Vulkan binary-fence synchronization & surgical `Precise` readbacks (accepted, 2026-12-29)

**Context:** Live profiling on Android 13 / Snapdragon 8 Gen 2 (Adreno 740 + Mesa Turnip KGSL) revealed two major bottlenecks that capped heavy outdoor vistas (Dragon Aerie) at ~16.4 FPS and caused Dark Souls II's dynamic quality scaler to shed Depth of Field and Bloom:
1. Unpatched Mesa Turnip KGSL drivers (prior to upstream Mesa MR !44838) poll pending timeline points with `timeout = 0` inside both `vkGetSemaphoreCounterValue` and `vkQueueSubmit` (`vk_sync_timeline_gc`), which KGSL treats as an indefinite blocking wait, serializing CPU and GPU on every submit and stalling Adreno 740 at ~401 MHz.
2. Under `GpuReadbacksMode::Precise` (required for DS2 FaceGen compute shader `0x3d5ebf4e` on load and Character Creator), `ExecuteCopyShaderHLE` (`0xfefebf9f`) marked 4 KiB pages shared with CPU-read buffers `PROT_NONE`, triggering 15–25 synchronous `scheduler.Finish()` readback faults per frame during steady-state gameplay.

**Decision:**
- Under `#ifdef __ANDROID__`, replace Vulkan timeline semaphores (`MasterSemaphore`, `Frame::ready_semaphore`, `BufferCache::SubmitPendingArenaBinds`) with standard binary `VkFence` pools completed asynchronously by a dedicated watcher thread (`dcp:VkSemWatch` using finite 100 ms waits) and per-frame / sparse-bind binary `VkSemaphore`s, and wait on present completion outside `Scheduler::submit_mutex`. Keep the desktop/x86-64 timeline semaphore path untouched.
- Keep `GpuReadbacksMode::Precise` enabled by default, but skip `PROT_NONE` read-fault arming specifically on `ExecuteCopyShaderHLE` destinations (preserving GPU coherency bits and full `Precise` readbacks for FaceGen and all real shaders), flush `scheduler.WaitHostCopies()` before arming `PROT_NONE` so `ParallelCopies` cannot deadlock, and enable `DCP_HOT_PAGES` (8 MiB cap) + `DrawPipeline | ThreadedRecording | ParallelCopies` (`0ULL`) by default on Android.

## D8 — Fragment FP16 FSR 1.0 / RCAS, live `SceneTargets` scaling, and pre-UI Temporal Upscaling (Snapdragon GSR 2 & AMD FSR 3.1) (accepted, 2026-12-30)

**Context:** On Adreno 740, compute-shader FSR 1.0 writing to `R16G16B16A16Sfloat` storage images disables UBWC tiled compression and doubles bandwidth, while `SceneTargets::NativeAccess` previously blitted reduced proxies up to 1080p with `vk::Filter::eNearest` before `Presenter::PrepareFrame` ever saw them. Temporal upscalers (Snapdragon GSR 2 and vendored AMD FSR 3.1) require DS2-specific camera View-Projection matrix extraction, world-draw Halton jitter injection, pre-UI final-LDR-target interception, deferred `invProj`/`invVP` un-jittering, and reactive/dynamic-object masking.

**Decision:**
- Hand reduced `vo_surface` scene proxies directly from `Rasterizer::SampleSceneProxy` into `Presenter::PrepareFrame` (zero intermediate resolve blit) and render AMD FSR 1.0 (`EASU`, `RCAS` with denoise, and single-pass `Linear + RCAS` stretch) via FP16 fragment shaders (`fsr.frag`) into `R8G8B8A8Srgb` color attachments (keeping UBWC compression, sRGB shadow precision, and 4 B/px bandwidth; compute path kept as fallback for HDR or `DCP_FSR_FRAG=0`).
- Expose live `scene_resolution` (`1080p / 900p / 720p / 600p / 540p`), `upscaler` (`off` / `fsr1` / `gsr2` / `fsr3`), `rcas`, `rcas_strength`, and `frame_rate_cap` (`30 / 40 / 60 / 120 FPS`, with Android `preferredDisplayModeId` refresh-rate matching for even 40 FPS pacing on 120 Hz panels) in `ds2.ini`, the pre-game launcher, and the `Hold Select 2s` / `Insert` in-game overlay.
- Implement both **Snapdragon GSR 2 (Temporal)** (Qualcomm BSD-3 2-pass shaders with MRT fragment output for Adreno UBWC, 5-tap Catmull-Rom history clamping, and `Wfactor` accumulation) and **AMD FSR 3.1 (Temporal)** (vendored `fsr-vulkan` portable backend with UMA `DEVICE_LOCAL | HOST_VISIBLE` memory-type fallback in `ffx_vk.cpp`) inside `vk_ds2_gsr2.cpp`, sharing a single `ds2_motion.comp` pass that computes double-precision camera reprojection, 3×3 moving-object depth rejection, and a near-field (18–45 m) 3×3 neighborhood-clamped color-reprojection reactive mask (`R8Unorm`).
- Skip DS2's FXAA pass 1 (`0xa3de0b68`) and intercept FXAA pass 2 (`0xdd66c6ad`) whose `cb_descs[0]` is the final LDR compositing buffer, upscaling its reduced proxy directly into its native 1920×1080 image before dropping `scene_started` so all HUD/UI draws render at crisp native 1080p; patch DS2's 1024-byte deferred fragment CBs (`invProj` at `+0`/`+304`, `invVP` at `+0`) with `inv(J)` (`PatchFragmentConstants`) so deferred lighting and shadows match the jittered G-buffer, and smoothly settle Halton jitter to zero after 24 static-camera frames (`DCP_GSR2_STILL_SETTLE=0` to disable) so animated grazing specular water remains calm when standing still.

## D9 — Android `libmediandk` AvPlayer & user-built Xbox/Nintendo button-prompt overrides (accepted, 2026-12-29)

**Context:** Dark Souls II uses `libSceAvPlayer` for `movie/prologue.mp4` (1920×1080 H.264 + 6-channel 48 kHz AAC) and renders all controller button prompts from sheet 0 (`FeFont_Big_0000` / `FeFont_Small_0000`, 512×512 BC3/DXT5) inside `font/<lang>/fefont_{big,small}.fontbnd.dcx`, whose `.ccm` UV tables are byte-for-byte identical between PS4 and Steam PC. Committing copyrighted prompt textures violates [D2](decisions.md).

**Decision:**
- Implement `#ifdef __ANDROID__` hardware video/audio decoding directly in `src/runtime_avplayer.c` using Android NDK `libmediandk` (`AMediaExtractor` + `AMediaCodec`, zero extra third-party binaries, `DCP_AVPLAYER_STUB=1` escape hatch), keeping all guest allocator/event callbacks on the calling game thread and invalidating GPU memory via `dcpgpu_invalidate_memory` around NV12 copies.
- Keep zero copyrighted prompt textures in the repository: ship `tools/build_button_prompts.py`, which reads the owner's own prepared PS4 dump and Steam PC DX11 installation to build PS4 `Thin1DThin`-swizzled `xbox` (Start/Back aligned to PS4 OPTIONS/Touchpad) and `nintendo` (`Y↔X` and `B↔A` swapped) font packs under git-ignored `<user_dir>/prompts/<layout>/`. `src/runtime_file.c` transparently redirects `/app0/font/...` reads when `button_prompts` is set to `xbox` or `nintendo` in `ds2.ini` or the handheld-scaled `Hold Select 2s` settings overlay.

## D10 — Zero-game-code APK via in-process AArch64 encoder (`DS2AOT01`) & on-device Android builder (accepted, 2026-12-29)

**Context:** Statically linking all 34 lifted ARM64 game shards into `libmain.so` embeds game-derived machine code directly inside the APK (making public APK distribution impossible under [D2](decisions.md)). Bundling LLVM/Clang inside an APK is heavy (+120 MiB) and runs afoul of Android 10+ SELinux `app_data_file:execute` denials on both subprocess `execve()` and `dlopen()` of shared objects written to `filesDir`.

**Decision:**
- Implement a self-contained, single-pass in-process AArch64 binary assembler (`recomp/arm64_asm.h/.cpp`) covering every ARM64 instruction emitted by `ds2-recomp`, verified bit-for-bit against Android NDK Clang across all 32 DS2 shards (`21,154,962 / 21,154,962` 32-bit words, `0` mismatches via `ds2-recomp verify-asm-dir`).
- Emit a flat, reloc-free executable bundle format **`DS2AOT01`** (`recomp/runtime/aot_bundle.h`, `game_aot.bin`) whose contiguous ~81 MiB code section stays well within ARM64's ±128 MiB `B`/`BL` direct branch range and begins with a 256-byte runtime bridge (9 host pointers + 5 direct veneers). `src/loader_aot.c` (`-DDCP_AOT_DYNAMIC=1`) loads `game_aot.bin` via W^X anonymous `mmap(RW) → pread → patch 9 pointers → __builtin___clear_cache → mprotect(PROT_READ|PROT_EXEC)`, requiring zero `dlopen()` of writable storage and zero game code inside `libmain.so`.
- Unify the pre-game launcher and on-device builder across Windows, Linux/Steam Deck, macOS, and Android using the shared **SDL3 + Dear ImGui + TRG Launcher** (`launcher/launcher.cpp`, `launcher/host.cpp`, `launcher/aot_builder.h/.cpp`, `recomp/`, `Zydis`, `BoringSSL libcrypto`) compiled directly into the single zero-game-code `libmain.so` (`11.88 MiB` stripped APK), with thin OS file-picker hooks (Win32/AppleScript/zenity on desktop, Android SAF `ParcelFileDescriptor` + `Package::OpenFd` in `Ds2Activity.java`) and live `ds2.ini` editing (`scene_resolution`, `upscaler`, `rcas`, `frame_rate_cap`, `button_prompts`) matching the in-game `Hold Select 2s` / `Insert` overlay.

## D11 — Minimal static LGPL FFmpeg `AvPlayer` & Steam Deck x86-64 AppImage (accepted, 2026-12-29)

**Context:** Linux x86-64 and Steam Deck lack Android's `libmediandk` and previously fell back to the stub `src/runtime_avplayer.c`, skipping `movie/prologue.mp4`. Linking against a distro's full shared `libavformat`/`libavcodec` drags 80+ transitive codec/GUI libraries (`librsvg`, `libicudata`, `libgnutls`, `libkrb5`, etc., >100 MiB) into the AppImage and collides across distro FFmpeg SONAME versions (Debian 11 `libavcodec.so.58` vs. SteamOS `libavcodec.so.62`).

**Decision:**
- Add a native FFmpeg `libSceAvPlayer` backend (`#ifdef DCP_AVPLAYER_FFMPEG` in `src/runtime_avplayer.c`, auto-enabled when `pkg-config` finds `libavformat`/`libavcodec`/`libavutil`/`libswscale`/`libswresample` in `CMakeLists.txt`), sharing the exact buffer pool, ready FIFOs, A/V sync clock, and PS4 NV12 / PCM16 ABI handlers with the Android `libmediandk` backend (`#ifdef DCP_AVPLAYER_NATIVE`) and supporting both FFmpeg 4.x/5.x and FFmpeg 6/7 `AVChannelLayout` APIs.
- Build the Steam Deck / Linux release AppImage (`DarkSouls2SotFS-v0.1.0-x86_64.AppImage`, `17 MiB`, max GLIBC `2.30`) inside Steam Linux Runtime 3.0 (`sniper`, glibc 2.31 baseline) with Clang 19 + static SteamRT GCC 14 `libstdc++.a` and a minimal static LGPL-2.1 FFmpeg (`mov` demuxer + `h264`/`hevc`/`aac`/`mp3`/`pcm_s16le` decoders + `swscale`/`swresample` with AVX2 SIMD), eliminating both `libstdc++.so.6` and FFmpeg SONAME compatibility issues across SteamOS and desktop Linux distributions.

## D12 — Embedded 100% local Virtual Online FRPG2 server (`127.0.0.1` only) (accepted, 2026-12-30)

**Context:** Dark Souls II's world atmosphere relies heavily on asynchronous online features—soapstone messages, ambient white-phantom player ghosts, and bloodstain death replays—which are absent when PSN/FRPG2 libraries are offline-stubbed ([D5](decisions.md)). Official PS4 servers are external and out of scope, and external mock servers would break single-binary / mobile / Steam Deck usability.

**Decision:**
- Implement an optional, self-contained **Virtual Online** mode (`virtual_online = 1` in `ds2.ini`, env override `DCP_VIRTUAL_ONLINE=0/1`, switchable to strictly `Offline` in both the Launcher and In-Game Overlay) backed by an in-process C11 FRPG2 server (`src/vonline_server.c`, `src/vonline_crypto.c`, `src/vonline_messages.c`, `src/vonline_ghosts.c`) bound strictly to `127.0.0.1` loopback with zero external network traffic.
- Confine all guest `libSceNet` sockets in `src/runtime_vonline.c` to `127.0.0.1` and patch the game's built-in FRPG2 RSA-2048 public key in memory at load time (never touching disk files) to match our compiled-in RSA-2048 keypair (`src/vonline_rsa_key.inc`). Implement RSA-2048 CRT OAEP/X9.31 and AES-CWC-128 (`GF(2^127-1)`) directly in portable C11 (`src/vonline_crypto.c`) with zero OpenSSL/Python runtime dependency.
- Serve **1,061 curated soapstone messages** across all 27 playable areas (`src/vonline_messages_data.inc`) with per-visit randomized subset sampling, rating updates, and local persistence of player-written messages (`<user_dir>/vonline_messages.bin`).
- Serve **White-Phantom Player Ghosts** (`0x03B1` / `0x03B2`, using PS4 DS2's `RequestGetGhostDataListResponse` field `2`) and **Bloodstains + Pool of Blood Death Replays** (`0x0391` / `0x0392` / `0x0400` / `0x0393`, rewriting embedded `player_id` at bloodstain metadata offset `+4` so locally recorded stains aren't filtered out as self-deaths) synthesized procedurally in C from **64 verified DS2 Fashion Souls armor & weapon loadouts** across all 27 areas, mixed seamlessly with player-recorded ghosts/stains (`vonline_ghosts.bin`, `vonline_stains.bin`).
- Expose live per-feature toggles (`virtual_online_messages`, `virtual_online_ghosts`, `virtual_online_bloodstains`) in `ds2.ini`, the Launcher Gameplay page, and the In-Game Overlay. Keep real multiplayer / PSN / matchmaking strictly out of scope.

## D13 — Native Virtual Invaders for existing Forlorn encounters (2026-12-31)

Use the game's Forlorn event groups and enemy AI for hostile phantoms. The local ghost service provides recordings for ambient playback and cannot drive combat. Limit substitutions to the [15 maps with identified triggers](01-research.md#virtual-invaders). Keep the original game files intact by serving replacements through the [runtime file layer](architecture.md#5-virtual-online-and-native-encounters).

Default `virtual_invaders_percent` to 0 so existing players retain stock encounters. A nonzero setting replaces the normal lottery on supported maps and takes effect on restart with Virtual Online enabled. Rolls follow script loads, so a bonfire rest does not guarantee another encounter. Returning to stock settings cannot undo saved outcomes.

## D14 — Cross-platform Virtual Encounters, Private Invader Generators, and Role 4/3 Separation (accepted, 2026-12-31)

**Context:** Initial Virtual Blue Sentinels and Virtual Summon Signs were Windows-gated, Virtual Invaders overwrote stock Forlorn generator/registration rows (mixing invader defeat tracking with vanilla Forlorn progress), and native Blue Sentinel helper `role 5` is blocked offline by DS2's phantom slot allocator (`0x10bb280`), which requires an active online P2P session invader count (`count(role 8) + count(role 10) > 0`). Earlier workarounds repurposed `role 3` (Gold Heir of the Sun), which conflicted with Gold Summon Signs.

**Decision:**
- **3-Platform Parity (Windows x64, Linux / Steam Deck x86-64, Android ARM64):** Remove `_WIN32`/`__ANDROID__` gating across settings, launcher, overlay, and `vonline_invaders.cpp`/`vonline_signs.inc`, reusing the existing `DS2AOT01` v2 AOT bridge hook (`0x4ac040`) on ARM64 without bumping the AOT bundle format.
- **Private Cloned Invader Generators (`9998` / `99999998`):** Clone Forlorn's generator, location, and registration into private ID `9998` / `99999998` (zeroing cooldown `+92` only on `9998`) and patch only the zone helper call argument, leaving stock Forlorn generators, registrations, and defeat trackers untouched. Tag all 64 Fashion Souls loadouts with combat archetypes (`MELEE`, `BOW`, `PYRO`, `SORCERY`, `HEX`, `MIRACLE`) with verified spells, rings, arrows/bolts, bare-fist backups, and upgraded SotFS co-op human AI (`810024`/`810004`).
- **Role `4` Blue Sentinels vs. Untouched Role `3` Gold Heir of the Sun:** Disassembly of `0x17c36e0`, `0x10bb280`, and `0x1bac58` proved that unused co-op `role 4` (Gold Shade, `table[4] = [3, 2, 1, 2, 2, 0, ...]`) passes `0x10bb280` unconditionally offline without triggering `0x1bac58`'s boss-clear Sunlight Medal (`ItemLot 10040`, gated on `table[role][1] != 2`). Copy `ChrNetworkPhantomParam` row `3` into row `4` with Blue Sentinel color `3` for Virtual Blue Sentinels (`SENTINEL_ROLE = 4`) and keep Virtual Summon Signs on untouched native `role 3` (`GOLD_SIGN_ROLE = 3`) across four area-scaled HP tiers (`0.78x`, `1.15x`, `1.75x`, `2.15x`).
- **FRPG2 Persistence & Polish:** Persist curated message rating bonuses in `VOM2` (`vonline_messages.bin`, backwards-compatible with `VOM1`), support cross-character player messages, simulate periodic organic message appraisals on `0x03B0` (triggering DS2's native appraisal toast & HP heal), fix ghost slot-budget reservation, and harden UDP fragment ordering and session table ring eviction.

## D15 — Virtual Duel Signs, Covenant Territories, Faction Invaders & Native Reward Drops (Wave 3) (accepted, 2026-12-31)

**Context:** Waves 1–2 brought co-op summon signs, standard red Dark Spirit invaders, and Way of Blue defenders to 3-platform parity, but left DS2's voluntary PvP duel covenants (Red Sign Soapstone, Dragon Remnants), covenant invasion factions (Blue Sentinel Arbiters, Brotherhood of Blood Rank-2 Aura), territory-defense covenants (Bell Keepers, Rat King), and online-gated covenant upgrade tokens unrepresented.

**Decision:**
- **Reuse Native Phantom Roles `6, 7, 10, 11, 12, 13` via Existing Role Hook:** Binary analysis of `0x10bb280`, `0x255350`, `0x256b70`, `0x259010`, and `0x258da3` confirmed that DS2's offline phantom slot validator and `NpcSignContainer` ActionButton pipeline natively accept roles `6` (Blue Sentinel Arbiter), `7` (Red Sign Soapstone, `sign_kind 5`, `act=12` `"Touch Summon Sign"`), `10` (Brotherhood of Blood Aura), `11` (Bell Keeper), `12` (Rat King), and `13` (Dragon Eye, `sign_kind 6`, `act=44` `"Touch dragon remnants"`) with full native banners, preview holograms, and shader tints. Wire all six through `vonline_resolve_role` in `src/sentinel_runtime.h`, reusing the existing `DS2AOT01` v2 hook at `0x4ac040` on Android ARM64 with zero AOT bundle rebuild required.
- **Way of Blue Defender Parity:** Restrict `sentinel_update()` so automatic Blue Sentinels (`role 4`) intervene only against hostile red invaders (`role 8` Dark Spirit and `role 10` Brotherhood of Blood Aura), never interrupting voluntary duels (`7`/`13`), Blue Arbiters (`6`), or grey territory guardians (`11`/`12`), matching original DS2 covenant rules.
- **Approach-Arc Duel Sign Placement (`±65°` at `1.85 m`):** `NetworkParam` (#158) enforces a `1.00 m` horizontal interaction radius (`height = 2.20 m`). Placing Red (`+65°`) and Dragon (`-65°`) signs at `1.85 m` along each bonfire's approach arc keeps them clear of room corners/props while staying ~1.9 m clear of both the bonfire and friendly co-op sign (`0°`, `1.7 m`).
- **Private Territory Generators & Native `ItemLotParam2_Chr` Drops:** Clone Bell Keeper (`9994` / `99999994` in `m10_16`, `m10_19`) and Rat King (`9995` / `99999995` in `m10_33`, `m10_34`) into private rows leaving stock NPCs intact, wire Arbiter (`99999996`) and Blood Aura (`99999997`) registrations into all 15 Virtual Invader maps, and append custom `ItemLotParam2_Chr` (#120) reward rows (`99991000` Dragon Scale, `99991001` Rat Tail + Pharros' Lockstone, `99991002` Titanite Chunk + rare upgrade mat, `99991003` Human Effigy + Awestone) alongside stock lots `84700000` (Token of Spite + Cracked Red Eye Orb) and `84710000` (Token of Fidelity + Cracked Blue Eye Orb). Keep both `virtual_duel_signs` (`0..3`) and `virtual_covenants` (`0/1`) opt-in (`0` by default) in `ds2.ini`, the Launcher, and the In-Game Overlay.

## D16 — FRPG2 World Services, Live Player Telemetry & Sin-Aware Arbiters (Wave 4) (accepted, 2027-01-01)

**Context:** Even with Waves 1–3 complete, DS2 still sent several unhandled FRPG2 world requests that received empty stubs (`0x03b8` `RequestUpdatePlayerStatus`, `0x03fa` `RequestGetRightMatchingArea`, `0x03f0`–`0x03f2` Majula Worldwide Deaths, and `0x03f3`–`0x03f8` Majula Victors' Stone leaderboard), Blue Sentinel Arbiter (`role 6`) weighting did not reflect the player's actual in-game Sin, and Undead Purgatory (`m10_29`, Brotherhood of Blood HQ) lacked duel signs because it has zero native co-op signs.

**Decision:**
- **Disassembly-Verified FRPG2 Wire Schemas (`src/vonline_world.h/.c`, `src/vonline_server.c`):** Implement `0x03b8` (`AllStatus` → `PlayerStatus` fields `1,3,6,15,19`, tracking field-presence bitmasks so DS2's partial delta updates never zero out `sinner_level` or `covenant`, and skipping protobuf group field `8` `phantom_leave_at`), `0x03fa` (`RequestGetRightMatchingAreaResponse` using protobuf `START_GROUP`/`END_GROUP` wire types `3`/`4` for `repeated group Area_info = 1` with `NetworkAreaParam` 8-digit map IDs matched to Soul Memory tier + covenant territory boost + 10-minute hotspot rotation), `0x03f0`/`0x03f1`/`0x03f2` (Majula Worldwide Deaths community baseline + organic drift + persisted player deaths), and `0x03f3`/`0x03f4`/`0x03f5`/`0x03f8` (Majula Victors' Stone 50-champion leaderboard with live player registration and re-ranking), persisted in `<user_dir>/vonline_world.bin` (`VOW1`).
- **Sin-Aware Blue Sentinel Arbiters (`src/vonline_invaders.cpp`):** Feed live `vonline_world_sinner_level()` directly into `pick_invader_reg()` (`15%` Arbiter / `30%` Blood Aura / `55%` Dark Spirit when innocent; `40%` / `25%` / `35%` as Sinner; `60%` / `20%` / `20%` as Wretch), keeping `DCP_INVADER_FLAVOR` and `DCP_SINNER_LEVEL` test overrides.
- **Undead Purgatory (`m10_29`) Duel Signs (`src/vonline_signs.inc`):** Allow duel-only sign injection on `m10_29` (tier 1, `friendly_allowed = false`) so both PvP Covenant HQs (Undead Purgatory and Cathedral of Blue) host bonfire Red Sign & Dragon Eye duelists without modifying the 19-map friendly co-op set. Zero Android AOT bundle rebuild required.

## D17 — Native macOS Apple Silicon (`arm64` Mach-O + `DS2AOT01` LSE Atomics + 16 KiB `PageManager` + MoltenVK 1.4.2) (accepted, 2027-01-02)

**Context:** Bringing `ScholarRecomp` to Apple Silicon macOS natively (zero Rosetta 2, zero game code in `ScholarRecomp.app`) exposed four Apple Silicon / MoltenVK hardware and driver constraints during live 3D Lost Bastille bring-up on Apple M5:
1. **16 KiB hardware VM pages vs. 4 KiB GPU tracker:** Apple Silicon's `mprotect` granularity is 16 KiB, whereas `PageManager`/`RegionManager` tracked 4 KiB pages — causing infinite `SIGBUS` re-fault loops when protecting one 4 KiB subpage made neighboring untracked subpages read-only.
2. **MoltenVK 1.4.2 capability gaps:** MoltenVK does not expose `sparseResidencyBuffer`, `nullDescriptor`, or `robustBufferAccess2`, and crashes inside `MVKCmdCopyImage<4>::encode` on cross-aspect depth↔color copies under `VK_KHR_maintenance8`.
3. **32K×32K attachment-less render passes on Metal TBDR:** `Rasterizer::BeginRenderingFull` defaulted `renderArea` to `maxFramebufferWidth × maxFramebufferHeight` (`32768×32768` on MoltenVK), causing Apple Silicon's tile-based GPU to bin 1B+ pixels on DS2's attachment-less passes (~65 ms/frame).
4. **128-byte reservation-granule LL/SC livelock:** DS2's spinlocks place adjacent lock/unlock `XCHG` words 8 bytes apart (`[rdi+0]` and `[rdi+8]`), sharing a single 128-byte Apple Silicon cache-line reservation granule. Under `ldaxr`/`stlxr` loops, spinning threads (`dcp:guest_main` + `MtTaskWorkerThread`) continuously invalidated the lock holder's `stlxr` unlock for 50–200 ms per frame (~15 FPS).

**Decision:**
- **PAL & Main Thread:** Reuse `third_party/orbis-common/pal/src/compat_macos.c` (`mach_make_memory_entry_64` + `vm_remap`) in `< 1 TiB` VA space (`0x8000000000`–`0xfc00000000`), forward both `SIGSEGV` and `SIGBUS` to `dcpgpu_handle_fault`, run guest execution on a dedicated `dcp:guest_main` thread (16 MiB stack) while keeping Thread 0 in `dcpgpu_run_window_loop()` for Cocoa/SDL3, and ship the unified SDL3/ImGui launcher + in-process `ds2-recomp` builder in a zero-game-code, ad-hoc-signed `ScholarRecomp.app` (`65 MiB`).
- **16 KiB `PageManager` on Apple Silicon:** Set `TRACKER_PAGE_BITS = 14` (`16_KB`) under `#if defined(__APPLE__) && defined(__aarch64__)` across `region_definitions.h`, `page_manager.cpp`, `region_manager.h`, and `readback_queue.h` for exact 1:1 host page alignment (and 4× smaller `PageManager` state).
- **MoltenVK 1.4.2 Rendering Path:** Enable `VK_KHR_portability_enumeration`/`VK_KHR_portability_subset`, `MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS=1` + `MVK_CONFIG_FAST_MATH_ENABLED=1`, dummy 4 KiB null buffer + 1×1 null image view when `!IsNullDescriptorSupported()`, 64 MiB dense `DeviceLocal` arenas when `!IsSparseBindingSupported()`, disable `VK_KHR_maintenance8` on `__APPLE__` (using the safe intermediate-buffer copy path), and clamp attachment-less render passes to the active guest scissor (`<= 2048`, fallback `1920×1080`).
- **ARMv8.1 LSE Hardware Atomics in `ds2-recomp`:** Emit single-instruction `swpal*`, `casal*`, and `ldaddal*` for `XCHG`/`CMPXCHG`/`XADD` under `#ifdef __APPLE__` (`recomp/arm64_asm.cpp`, `recomp/lifter.cpp`), eliminating LL/SC livelocks while keeping ARMv8.0 LL/SC compatibility on Android. Live Apple M5 Lost Bastille 3D improved from `11.2 FPS` to `53.4–54.0 FPS` (`median 16.67 ms`, `worst 33.3 ms`) at full `2560×1440` Retina output (`100%` 1080p internal) with `60.0 FPS` menus, full Virtual Online, and ATRAC9 audio.
