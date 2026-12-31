# 03 — Plan

Status key: ☐ not started · ◐ in progress · ☑ done

See the [architecture overview](architecture.md), [decision log](decisions.md) and [player guide](../README.md#virtual-online).

---

## Phase 0 — Fork, Evaluation, and x86-64 Oracle Bring-up (Windows / Linux / Steam Deck) ☑

**Goal:** Boot Dark Souls II: Scholar of the First Sin (`CUSA01589` v1.02) natively on x86-64 using the forked `d3` runtime and `dcpgpu`, confirming every Orbis import and resolving DS2-specific GPU/rendering issues before introducing ARM64 lifting.

* ☑ Evaluate Steam PC (DX11) vs. PS4 (`CUSA01589` v1.02) binaries ([01-research](01-research.md)) and record [hashes](hashes.md).
* ☑ Fork `d3` git history into `ds2-sotfs`, strip Diablo III hooks/lobby/pilot/UI, and wire `CUSA01589` (1.00 + 1.02) profiles.
* ☑ Add `src/runtime_avplayer.c` (16 resolved `libSceAvPlayer` NIDs) and offline stubs for `libSceNpSignaling`, `libSceNpCommon`, `libSceAudioIn`.
* ☑ Define multi-platform static recompilation architecture ([architecture](architecture.md)).
* ☑ Build `ds2-loader` cleanly (MSYS2 CLANG64, `-Wall -Wextra -Werror`) and verify `0 missing` imports (`--check-imports`: 713/713 bound — 225 bundled, 488 host runtime).
* ☑ Install `CUSA01589` (base 1.00 + patch 1.02) from `rom/` via `ds2-loader --install`.
* ☑ Boot to title screen, save creation (`GAME0000`), main menu, `prologue.mp4` skip, Things Betwixt waking cutscene (`scn100200`), and live 1080p 60 FPS 3D gameplay with FMOD+AJM audio and pad movement.
* ☑ Diagnose and fix DS2-specific `dcpgpu` issues: `sceNpRegisterStateCallback` return value, `AvPlayer` event delivery, `DrawPipeline | ThreadedRecording` default disable mask (`0x2000000010`), and `TileManager::TileImage` readback for DS2's 64×64 `Thin1DThin` color-grading LUT staging copy (fixing black 3D scene behind HUD; no green tint or vertex explosions observed).
* ☑ **Virtual Online Mode (100% Local `127.0.0.1` FRPG2 Server, [D12](decisions.md)):** Implemented self-contained C11 FRPG2 Login/Auth/Game server + RSA-2048 CRT / AES-CWC-128 crypto (`src/runtime_vonline.c`, `src/vonline_*.c`), 1,061 curated soapstone messages across 27 areas with persisted rating bonuses (`VOM2`), cross-character player messages, and periodic simulated message appraisals (`0x03B0`), procedural White-Phantom Ghosts & Bloodstains/Pool-of-Blood Death Replays with 64 archetype-tagged DS2 Fashion Souls loadouts, local persistence, and `Online mode` + live Messages/Ghosts/Bloodstains toggles in `ds2.ini`, Launcher, and In-Game Overlay; verified live on Windows, Linux / Steam Deck, and Android.
* ☑ **Lost Bastille native invasion spike** on Windows. The [isolated fixture](01-research.md#lost-bastille-invasion-spike) selects a winning Forlorn roll and verifies the game's own invasion banner, red arrival effect and combat.
* ☑ **[Virtual Invaders](01-research.md#virtual-invaders)** adds opt-in frequency, repeat rolls, and randomized names and archetype loadouts (melee, bow, pyromancy, sorcery, hex, miracle) across 15 maps via private cloned generators (`9998`) and registrations (`99999998`), leaving stock Forlorn generators and defeat trackers untouched. Verified live on Windows, Linux / Steam Deck, and Android.
* ☑ **[Virtual Blue Sentinels](01-research.md#virtual-blue-sentinels) & [Virtual Summon Signs](01-research.md#friendly-summon-sign-investigation)** across Windows, Linux / Steam Deck, and Android. Randomized, area-scaled defenders (`role 4` blue-tinted in `ChrNetworkPhantomParam`, leaving native `role 3` Gold Heir of the Sun untouched for full phantom banners and Sunlight Medal boss-clear reward `lot 10040`) cover all 15 Virtual Invaders maps with upgraded SotFS co-op human AI (`810024/810004`); Virtual Summon Signs cover 108 bonfire and boss-gate sites across 19 maps in four area-scaled progression tiers. Verified live on Windows, Steam Deck, and Galaxy S23 Ultra (Android ARM64).
* ☑ **[Virtual Duel Signs & Virtual Covenants (Wave 3)](01-research.md#virtual-duel-signs--virtual-covenants-wave-3)** across Windows, Linux / Steam Deck, and Android (zero Android AOT bundle rebuild required — reuses `DS2AOT01` v2 bridge hook): adds bonfire Red Sign Soapstone (`role 7`) and Dragon Eye (`role 13`) voluntary PvP duelists across 19 maps (64 personas in 4 progression tiers), Bell Keeper (`role 11`) guardians in Belfry Luna/Sol, Rat King (`role 12`) guardians in Doors of Pharros/Grave of Saints, Blue Sentinel Arbiter (`role 6`) & Brotherhood of Blood Aura (`role 10`) invasion variants across all 15 invader maps, and native `ItemLotParam2_Chr` covenant reward drops (Tokens of Spite/Fidelity, Dragon Scale, Rat Tail + Pharros' Lockstone, Titanite Chunk/Slab, Human Effigy + Awestone). Verified live on Windows, Steam Deck, and Galaxy S23 Ultra (Android ARM64).
* ☑ Build Virtual Online into the Android APK and keep the standalone CPU/GPU AOT diagnostics offline. Verified local login, ghost and bloodstain delivery, and native invasion combat in Lost Bastille and Dragon Aerie on Android 15 with Adreno 740 and Turnip T30. The ARM64 audit also passed all 15 maps.
* ☑ Verify Linux x86-64 build (Steam Deck baseline) and extended gameplay across Things Betwixt, Majula, Lost Bastille, and Dragon Aerie.

**Exit:** DS2 SotFS PS4 v1.02 boots to gameplay cleanly with audio, saves, controller input, and accurate rendering on x86-64.

---

## Phase 1 — ARM64 Static Recompilation Backend (x86-64 → ARM64 AOT) ☑

**Goal:** Replace direct x86-64 execution (`src/loader.c`) with an AOT static recompiler producing native ARM64 object code (no JIT), preserving the exact `src/runtime_*.c` and `dcpgpu` ABI boundary.

* ☑ Carve out a clean `GuestContext` / guest-call boundary (`src/guest_exec.h`, portable `ABI` macro) decoupling `src/runtime_*.c` (`runtime.c`, `runtime_thread.c`, `runtime_kernel.c`, `runtime_avplayer.c`, `runtime_fiber.c`) from direct x86-64 `sysv_abi` calls.
* ☑ Lock direct x86-64 → ARM64 AOT assembly lifting architecture ([D6](decisions.md)) with pinned guest registers (`X0..X15`, `V0..V15`, `X18` untouched, `X26` image base, `X27` TLS base, `X28` `GuestContext*`), hybrid mismatch-checked returns, and universal SysV-AMD64 ↔ AAPCS64 HLE trampoline (`recomp/runtime/aot_trampoline.S` + `aot_runtime.c`).
* ☑ Implement full `DCPBOOT1` + `.eh_frame_hdr` FDE/LSDA + CFG-guided transitive function & PIC switch jump-table recovery (`recomp/` `ds2-recomp`: 123,514 functions + 749 PLT stubs, 2,106 PIC jump tables, 5,889,615 reachable instructions).
* ☑ Implement x86-64 + AVX1 (128-bit & 256-bit `YMM`) + legacy SSE + BMI1/LZCNT/MOVBE + `lock` atomics (including `cmpxchg16b`) + software x87 FPU lowering (`99.9998%` full-image coverage; `100.0000%` on `libc.prx`).
* ☑ Lift all 3 modules (`eboot.bin`, `libc.prx`, `libSceFios2.prx`) into 34 sharded native ARM64 `.S` units and verify 34/34 cross-assemble cleanly (`0` errors, 109.57 MiB `.o`).
* ☑ Build and pass automated hardware-true differential test suite (`tests/recomp_diff/`: 32/32 vectors + universal 10-int/4-float HLE trampoline verified bit-for-bit on ARM64 hardware vs. native x86-64 oracle).
* ☑ Wire lifted ARM64 archive into the Phase 2 Android/macOS loader executable and boot to Majula end-to-end on ARM64.

**Exit:** Lifted ARM64 binary boots to Majula and passes differential checks against the Phase 0 x86-64 oracle.

---

## Phase 2 — First-Class Android (ARM64) & macOS (Apple Silicon) Ports ◐

**Goal:** First-class native builds and UX on ARM64 Android devices (first) and Apple Silicon Macs, powered by the Phase 1 `ds2-recomp` AOT backend.

### Phase 2A — Android ARM64 Bring-up (First) ☑

* ☑ **ARM64 AOT Loader & End-to-End CPU Boot (`src/loader_aot.c` + `DCP_AOT_BACKEND`):**
  * Implemented `ds2_aot_call` (with re-entrant nested `GuestContext` + per-thread guest stack), `ds2_aot_set_tls_base`, unresolved-import trap, and PIE-safe RELRO dispatch/thunk tables (`recomp/runtime/aot_runtime.c`, `aot_trampoline.S`, `recomp/lifter.cpp`, `recomp/cfg.cpp` FDE-less gap splitting + RIP-LEA function-pointer discovery -> 132,288 lifted functions / 133,550 dispatch entries).
  * Built `src/loader_aot.c` + `tools/build_android_cpu.ps1` (`aarch64-linux-android33`, minSdk 33) and booted `--cpu-only` on Android ARM64 hardware through `libc.prx` & `libSceFios2.prx` initializers, all `eboot.bin` C++ constructors, 11 direct-memory mappings (661 MiB), 1,192 mutexes, 5 concurrent DS2 engine threads (`Core.Res.*`, `Bnd4FSAsync`), and into `scePadInit` with zero crashes or dispatch misses.
* ☑ **PAL — Android Virtual Memory & Faults (`src/runtime_memory.c`, `src/runtime_thread.c`, `src/runtime_fiber.c`, `src/runtime_mutex.c`, `src/runtime_kernel.c`):**
  * Fitted `LOW_MIN..USER_MIN..USER_MAX` (`0x0400000000..0x0800000000..0x4000000000`) inside 39-bit Android ARM64 user VA space while preserving 40-bit GCN GPU addressing, using `memfd_create` + `mmap(MAP_FIXED)` + `SIGSEGV` handler.
  * Added AAPCS64 `dcp_fiber_switch`, ARM64 `cntvct_el0`/`cntfrq_el0` TSC, cross-platform `GuestMutex` `+0x20` layout, and `set_gs` guard for AOT TLS.
* ☑ **GPU (`dcpgpu`) Android ARM64 + Vulkan 1.3 / Turnip (Adreno first-class):**
  * Cross-compiled `gpu/` (`libdcpgpu.a`) + `sirit` + `fsr-vulkan` + `miniz` + `SDL3` + `FreeType` + `libpng` + `fmt` + `xxHash` + `libadrenotools` for `aarch64-linux-android33` (`tools/build_android_deps.ps1`, `tools/build_android_gpu.ps1`), stripping x86-only `xbyak`/`Zydis` on ARM64.
  * Implemented a portable zero-JIT C++ SRT bytecode compiler & interpreter in `flatten_extended_userdata_pass.cpp` (for Android ARM64, macOS Apple Silicon, and no-JIT iOS), fixed `fault_buffer_process.comp` for Qualcomm Adreno 740 (`uvec2` non-aliased SSBO), added `WindowSystemType::Android` + `VK_KHR_android_surface` + `DCP_VULKAN_DRIVER` (`libadrenotools`/`dlopen` Turnip loader) + headless offscreen `Swapchain` (`DCP_HEADLESS_VULKAN=1`).
  * Verified `ds2-aot-gpu` (`0 missing` imports, 713/713 bound) booting Dark Souls II natively on Adreno 740 Vulkan 1.3.128 through shader compilation, SRT walking, 2.44 GiB direct memory, and 23 concurrent engine threads (`DrawCommandThread`, `Havok Job Thread`, `MtTaskWorkerThread`, `FaceGenManager`, `Bnd4FSAsync`) into title menu asset loading with zero crashes.
* ☑ **Native Video, Memory Stability & Android APK UX:**
  * ☑ Packaged standalone signed Android APK (`android/AndroidManifest.xml`, `android/src/com/ds2sotfs/app/Ds2Activity.java`, `tools/build_android_apk.ps1`, `libmain.so` with `-Wl,-Bsymbolic` + statically linked SDL3/dcpgpu/FreeType/LibAtrac9 + 34 lifted ARM64 shards + `libadrenotools` hook libraries, `minSdk 33`, `61.9 MiB`).
  * ☑ Fixed PIC jump-table `base_reg` register-copy tracking in `recomp/cfg.cpp` and `recomp/lifter.cpp` (+56 PIC jump tables recovered, `2,162` total), added internal executable staging of custom Turnip drivers (`<files>/driver/*.so` -> `filesDir/driver/`) in `Ds2Activity.java` (avoiding `/vendor/lib64/hw/vulkan.adreno.so` SONAME collision), and added optional `<files>/env.txt` diagnostic overrides in `src/loader_aot.c`.
  * ☑ Verified live full-assets boot and 1080p 60 FPS gameplay across Things Betwixt, Majula, and No-Man's Wharf on Android 13 / API 33 (Adreno 740 + Mesa Turnip via `libadrenotools`, edge-to-edge immersive fullscreen, AAudio low-latency sound, built-in gamepad, save data `GAME0000`).
  * ☑ Fixed DS2 FaceGen (black/purple face, missing hair, empty Character Creator preview, and face vertex explosions) on both Windows x64 and Android ARM64 by enabling `GpuReadbacksMode::Precise` by default (`emulator_settings.h`) and extending `TextureCache::RecordImageDownload` to multi-mip tiled storage readbacks.
  * ☑ **Android ARM64 Performance Optimization (Dragon Aerie 16.4 FPS → 33.9 FPS native 1080p, 60 FPS indoors, full `Precise` FaceGen & DoF/Bloom restored):**
    * Fixed `Storage::ProcessIO` (`cache_storage.cpp`) non-atomic `num_requests` data race that spun a prime CPU core at 100% and thermally throttled Adreno 740.
    * Bypassed Mesa Turnip KGSL `timeout=0` timeline-semaphore serialization on Android (`#ifdef __ANDROID__` binary `VkFence` + `dcp:VkSemWatch` watcher + per-frame binary `VkSemaphore`s + 16-slot sparse-bind binary semaphore ring in `vk_semaphore.*`, `vk_scheduler.cpp`, `vk_presenter.*`, `buffer_cache.*`; pre-waited present fences outside `Scheduler::submit_mutex`) ([D7](decisions.md)).
    * Eliminated `DrawPipe::Drain()` spin-burn (atomic futex `wait`) and Stage A/B `PatchedFlip` deadlock (`liverpool.cpp`, `vk_draw_pipe.h`, `video_out.cpp`), enabled `DrawPipeline | ThreadedRecording | ParallelCopies` by default on Android (`src/loader_aot.c`: `0ULL`), and lowered `DrawPipeWanted()` core threshold to `>= 6`.
    * Made `Precise` readbacks surgical ([D7](decisions.md)): skipped `PROT_NONE` on `ExecuteCopyShaderHLE` (`0xfefebf9f`) destinations (cutting Dragon Aerie read faults from 15–25/frame to 0/frame while keeping full FaceGen `0x3d5ebf4e` precision), waited for `DcpCopyPool` host copies before marking pages `PROT_NONE`, ported Hot Pages (`DCP_HOT_PAGES`, 8 MiB cap, `region_manager.h`, cutting write faults ~4×), ported read-only barrier merging (`image.cpp`, `DCP_RO_MERGE`), optimized `ds2_call_host_import` callee-saved register handling (`aot_trampoline.S`), and replaced global semaphore locking with O(1) per-semaphore locks (`runtime_sema.c`).
  * ☑ **Live Resolution Scaling, Fragment FP16 FSR 1.0 / RCAS Sharpen & 30/40/60 FPS Locks (`R3+L2` / `Insert` menu + `ds2.ini`):**
    * Added live-switchable 16:9 internal resolution presets (`1080p`, `900p`, `720p`, `600p`, `540p`, all divisible by 4 for half- and quarter-res DoF/bloom targets), skipped overwritten `SceneTargets` fills/resolves (`vk_scene_resolution.cpp`, `vk_runtime.cpp`, `vk_rasterizer.cpp`), and handed reduced display-buffer proxies straight to `Presenter::PrepareFrame` with zero intermediate resolve blit.
    * Added FP16 fragment-shader AMD FSR 1.0 (`fsr.frag`: `EASU`, `RCAS` with denoise, and single-pass `Linear + RCAS` stretch) rendering into `R8G8B8A8Srgb` color attachments (`FsrPass::RenderFragment`) to preserve Adreno UBWC compression and halve bandwidth vs. RGBA16F compute storage writes ([D8](decisions.md)).
    * Implemented pre-UI **Snapdragon GSR 2 (Temporal)** (`gsr2_convert.comp`, `gsr2_upscale.frag` 2-MRT fragment UBWC pass with 5-tap Catmull-Rom clamp & `Wfactor` accumulation) and **AMD FSR 3.1 (Temporal)** (vendored `fsr-vulkan` portable backend with UMA `DEVICE_LOCAL | HOST_VISIBLE` memory-type fallback in `ffx_vk.cpp`) inside `vk_ds2_gsr2.cpp`, sharing `ds2_motion.comp` (DS2 320-byte G-buffer vertex camera CB with singular skybox projection rejection, double-precision relative camera reprojection, 3×3 depth rejection, and near-field 18–45 m 3×3 neighborhood-clamped color-reprojection reactive mask). Skips FXAA pass 1 (`0xa3de0b68`) and intercepts FXAA pass 2 (`0xdd66c6ad`) to upscale the final LDR compositing target (`cb_descs[0]`) directly into native 1920×1080 while patching DS2's 1024-byte deferred fragment CBs (`invProj`/`invVP`) with `inv(J)` (`PatchFragmentConstants`) and settling Halton jitter on static cameras after convergence, leaving all HUD/UI at crisp native 1080p. Live-switchable via `Upscaler` (`Bilinear` / `AMD FSR 1.0 (Spatial)` / `Snapdragon GSR 2 (Temporal)` / `AMD FSR 3.1 (Temporal)`) in `ds2.ini`, the launcher, and the `R3+L2` menu; verified live on Adreno 740 (Android) and Steam Deck (RADV) ([D8](decisions.md)).
    * Wired live `30 / 40 / 60 / 120 FPS` vblank caps (`DcpVblankFrequency`) and Android JNI display refresh-rate matching (`Ds2Activity.setPreferredFps`: automatically selects 120 Hz for 40/120 FPS and 60 Hz for 30/60 FPS). Verified live on Adreno 740 in Dragon Aerie: `540p + FSR 1.0` hits `43.5 FPS` (`7.4 ms` render passes), `720p + FSR 1.0` hits `38.1 FPS` unlocked / locked `30.0 FPS` (`33.34 ms` median, `0.46 ms` stddev, `54 °C`).
  * ☑ Replaced `src/runtime_avplayer.c` stub on Android (`#ifdef __ANDROID__`) with native hardware MP4 decoding via NDK `libmediandk` (`AMediaExtractor` + `AMediaCodec`, H.264 → PS4 NV12 + 6-channel AAC → PCM16 with `dcpgpu_invalidate_memory`, clean mid-playback skip & guest buffer teardown); verified live 1080p `movie/prologue.mp4` video + audio playback and skip into Things Betwixt on Android 13 / Adreno 740 ([D9](decisions.md)).
  * ☑ Ported `vk_staging_buffer_pool` mobile memory trim (`other_keep_blocks = 32 MiB` for `DeviceLocal`/`HostCached` via `DCP_STAGING_KEEP_OTHER_MB`, `LOAD_IDLE_FRAMES = 60` during zone loads, `LARGE_IDLE_FRAMES = 300`) and fixed `RegionManager` range-scoped read-protection tracking (`ProtectReadRange`/`UnprotectReadRange`) for warp/reload stability.
  * ☑ Scaled the in-game `R3+L2` / `Insert` settings overlay for high-DPI Android handhelds (`36 px` rasterized DejaVu Sans, `1.80x–2.40x` DPI scaling, desktop-only options hidden) and added selectable **PlayStation / Xbox (`A/B/X/Y`) / Nintendo (`B/A/Y/X`)** button prompts (`button_prompts` in `ds2.ini` + overlay, `/app0/font/` → `<user_dir>/prompts/<layout>/font/` override in `src/runtime_file.c`, and zero-asset converter `tools/build_button_prompts.py` from the owner's own PS4 dump + Steam PC install) ([D9](decisions.md)).
  * ☑ **Zero-Game-Code APK & On-Device ARM64 Building ([D10](decisions.md)):**
    * Implemented an in-process single-pass AArch64 binary assembler (`recomp/arm64_asm.h/.cpp`) + decoupled `DS2AOT01` bundle format (`recomp/runtime/aot_bundle.h`, `ds2-recomp lift-bin`) verified **100.0000% bit-for-bit (`21,154,962 / 21,154,962` 32-bit words, `0` mismatches across all 32 shards)** against Android NDK Clang via `ds2-recomp verify-asm-dir`.
    * Decoupled `libmain.so` from all 34 lifted game shards (`-DDCP_AOT_DYNAMIC=1` in `src/loader_aot.c` + `tools/build_android_apk.ps1`): loads `game_aot.bin` via W^X anonymous `mmap(RW) → pread → patch 9 runtime pointers → __builtin___clear_cache → mprotect(RX)` (compatible with Android 10–16 SELinux / `targetSdk 35`).
    * Unified the pre-game launcher and on-device builder onto the shared cross-platform **SDL3 + Dear ImGui + TRG Launcher** (`launcher/launcher.cpp`, `launcher/host.cpp`, `launcher/aot_builder.h/.cpp`, `launcher/settings.cpp`) compiled directly into the single zero-game-code `libmain.so` (`11.88 MiB` stripped APK via `tools/build_android_apk.ps1 -Strip`) alongside `Zydis` + `BoringSSL libcrypto`, with Android SAF `.pkg` (`Package::OpenFd`) and Turnip `.zip`/`.so` pickers bridged from `Ds2Activity.java`.
    * Verified end-to-end on Snapdragon 8 Gen 2 (Android 13 / API 33): full on-device build from raw `app0/` (`eboot.bin` + `libc.prx` + `libSceFios2.prx` → `boot.bin` → `132,288` functions → `82.7 MiB` `game_aot.bin`) completes in **`4.55 s`** (`0.29 s` boot image + `1.65 s` analysis + `2.61 s` multi-threaded lift & assemble), and tapping `PLAY` in the unified launcher hands off cleanly from SDL3 renderer to Vulkan 1.3 + GSR 2 gameplay in the same `Ds2Activity`.

### Phase 2B — macOS (Apple Silicon) Bring-up ☐

* ☐ **PAL — Apple Mach Memory & Faults:** `mach_make_memory_entry_64` + `vm_remap` (native 16 KB pages matching PS4 `PAGE=16384`) + `SIGSEGV`/Mach `EXC_BAD_ACCESS` write-fault handler.
* ☐ **GPU (`dcpgpu`) on Apple Silicon:** Build `dcpgpu` against MoltenVK / KosmickKrisp (assess direct MSL shader output if needed).
* ☐ **Native Video & Packaging:** VideoToolbox for `libSceAvPlayer`; signed arm64 `.app` bundle.

**Exit:** Playable 60 FPS native ARM64 builds running on Android (Snapdragon/Turnip) and Apple Silicon macOS.

---

## Phase 3 — Follow-ups: iOS (ARM64) & Steam Deck Polish ☐

* ☐ **iOS (no-JIT static recomp):** Tune `DCP_DMEM_MB` and texture-cache GC for iOS jetsam limits (~3–4 GB), adapt VM aliasing/write-tracking, wire MoltenVK/Metal + VideoToolbox + MFi/touch controls.
* ☑ **Steam Deck / Linux x86-64 + FFmpeg `AvPlayer` ([D11](decisions.md)):**
  * Built native Linux x86-64 `ds2-loader` in Steam Linux Runtime 3.0 (`sniper`, Clang 19 + SteamRT GCC 14 static `libstdc++.a`, max GLIBC `2.30` <= `2.31` baseline, zero `libstdc++.so.6` runtime dependency) and passed Linux unit test suites (`dcp-trophy-tests` 388/388, `dcp-runtime-tests` 3563/3563, `dcp-text-tests` 206/206, `dcp-savedata-tests` 24/24, `dcp-cursor-tests` 21/21, `dcp-window-tests` 0 failures).
  * Added native **FFmpeg** `libSceAvPlayer` backend (`#ifdef DCP_AVPLAYER_FFMPEG` in `src/runtime_avplayer.c`, auto-detected via `pkg-config` in `CMakeLists.txt`, sharing the Android `libmediandk` buffer pool / A/V sync / NV12 / PCM16 pipeline) compiled against a minimal static LGPL-2.1 FFmpeg 7.1.1 (`mov` + `h264`/`hevc`/`aac` + `swscale`/`swresample` with AVX2 SIMD, zero transitive codec `.so` bloat).
  * Updated Linux AppImage packaging (`tools/package-linux.sh`, `tools/package-release-linux.sh`, `packaging/linux/AppRun`, `packaging/linux/dark-souls-2-sotfs.desktop`, `packaging/README-linux.txt`, `launcher/paths.cpp`) and Steam Deck handheld overlay scaling (`gpu/shim/dcp_overlay.cpp`), producing a clean **`17 MiB`** zero-game-code `DarkSouls2SotFS-v0.1.0-x86_64.AppImage`.
  * Verified end-to-end live on Steam Deck (SteamOS, AMD Custom GPU 0405 RADV VANGOGH, Vulkan 1.4.350, PipeWire audio, built-in Steam Deck Controller): `0 missing` imports, unified SDL3+ImGui launcher, full 1080p H.264 + 6-channel AAC `movie/prologue.mp4` FFmpeg playback (`216` video frames + `423` audio packets) with clean `touchpad` skip teardown, and live 1080p 3D gameplay in Things Betwixt.

### Friendly summon signs

* ☑ [Windows feasibility test](01-research.md#friendly-summon-sign-investigation) for white and gold previews and summons with a randomized persona.
* ☑ [Virtual Summon Signs (Windows, Linux / Steam Deck, Android)](01-research.md#virtual-summon-signs-windows-linux--steam-deck-android) with 60 area-scaled personas across four progression tiers, 108 bonfire and boss-gate placements, gold phantom chance, and untouched native Heir of the Sun role `3`. Verified live on Windows, Steam Deck, and Android (Galaxy S23 Ultra) alongside separate Blue Sentinel (`role 4`) and Virtual Invader (`9998`) encounters in Lost Bastille.
* ☐ Verify remaining placements, simultaneous defender and ally combat, boss victory Sunlight Medal award, and quest progression.
