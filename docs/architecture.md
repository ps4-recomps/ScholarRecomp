# Architecture — Multi-Platform DS2 SotFS Static Recompilation & Native Port

This document defines the target architecture for bringing **Dark Souls II: Scholar of the First Sin** (`CUSA01589` v1.02) to **Android (ARM64)** and **macOS (Apple Silicon)** as first-class platforms, with **iOS (ARM64)** and **Steam Deck (Linux x86-64)** as follow-ups.

---

## 1. High-Level Layered Design

The codebase is split into **three clean boundaries** so that CPU execution, OS/Orbis services, and GPU translation evolve independently:

```text
+-----------------------------------------------------------------------+
|  1. Guest Execution Engine (Pluggable per host ISA)                   |
|   - x86-64 Native Backend (Phase 0 / Steam Deck / Oracle):            |
|       src/loader.c + redzone.c (direct execution of boot.bin)         |
|   - ARM64 AOT Static Recompiler Backend (Phase 1+ / macOS/Android/iOS)|
|       Offline lifter: eboot.bin (117,621 FDEs) + libc/Fios2 ->        |
|       native ARM64 library (.dylib/.so/.a) + GuestContext bridge      |
+-----------------------------------------------------------------------+
                                   |
                   Clean C Orbis ABI / NID Bridge
                                   |
+-----------------------------------------------------------------------+
|  2. Portable Orbis HLE Runtime + Platform Abstraction Layer (PAL)     |
|   - Portable C11 logic: src/runtime_*.c (threads, mutex, file, save,  |
|     pad, audio/AJM, avplayer, rtc, services, offline stubs, trophies) |
|   - PAL (src/pal/):                                                   |
|       * Virtual Memory & Aliasing (Win32 / Linux+Android / Apple Mach)|
|       * Write-Fault Traps (Win32 VEH / POSIX SIGSEGV / Mach exc port) |
|       * Video Decoder (Phase 0 stub -> VideoToolbox/MediaCodec/FFmpeg)|
+-----------------------------------------------------------------------+
                                   |
                        src/dcpgpu.h C Contract
                                   |
+-----------------------------------------------------------------------+
|  3. GPU Core (gpu/ — shadPS4 Liverpool + GCN Shader Recompiler)       |
|   - Linux x86-64 / Steam Deck / Windows: Vulkan 1.3                   |
|   - Android ARM64: Vulkan 1.3 via Turnip (Adreno first-class)         |
|   - macOS Apple Silicon / iOS: MoltenVK / KosmickKrisp (or direct MSL)|
+-----------------------------------------------------------------------+
```

---

## 2. Why Dual Execution Backends (Native Oracle + Static Lifter)

Keeping the inherited **x86-64 native loader** (`src/loader.c`) alongside the **ARM64 static recompiler** solves the biggest debugging problem in static recompilation:

1. **Zero-ambiguity ground truth:** Phase 0 boots DS2 SotFS PS4 on x86-64 Windows/Linux (and Steam Deck) first. Every Orbis HLE behavior and every `dcpgpu` graphical bug (e.g., shadPS4's known green-tint / vertex glitches in DS2) is isolated and fixed while the CPU is 100% hardware-exact.
2. **Differential testing of the lifter:** Individual functions or full boot runs of the AOT-recompiled binary can be cross-checked directly against the native x86-64 loader running the exact same `runtime_*.c` and `dcpgpu` state.

---

## 3. CPU Static Lifting Architecture

DS2's `eboot.bin` gives us **117,621 `.eh_frame_hdr` FDEs** covering 24.90 MB of clean, unobfuscated code, with **691,735 AVX1 (`v*`) instructions** and **1,443 `lock` atomics**. The two bundled PRXs (`libc.prx`: 2,164 FDEs, `libSceFios2.prx`: 650 FDEs) are small enough to lift with the same pipeline (or HLE `libc` where host libc semantics match).

Three viable lifting strategies are tracked for [D3](decisions.md):

| Approach | Examples | Pros for DS2 | Cons / Risks |
|---|---|---|---|
| **A. x86-64 → Direct ARM64 Assembly Lifter (Recommended Primary)** | `wie-project/PS4Recomp`, `Lazaer-YZY/ds3-recomp` | Very fast AOT compile times (seconds–minutes even on-device); direct register-to-register mapping (`RAX`–`R15` → `X0`–`X15`, `XMM0`–`XMM15` → `V0`–`V15` + upper-128 YMM spill); exact control over flags, TSO barriers, and stack/red-zone; produces clean static `.a`/`.dylib`/`.so` for **no-JIT iOS**. | Must implement/verify x86-64 + AVX1 lowering (~402 unique mnemonics in DS2) and jump-table recovery carefully. |
| **B. x86-64 → LLVM IR (via custom lifter / Remill)** | `Remill` / LLVM-based lifters | LLVM handles dead-flag elimination, AVX1→NEON vector legalization, and targets both ARM64 and x86-64 for host testing automatically. | Compiling 25 MB of lifted x86-64 (6.47M instructions) through LLVM `-O2` takes huge RAM/time unless sharded aggressively; harder to run on-device on Android. |
| **C. x86-64 → Portable C** | `bloodborne-recomp` | Human-inspectable generated code; any C compiler builds it for macOS/Android/iOS. | Same heavy Clang compile-time / code-bloat cost as LLVM IR unless aggressively partitioned; `EFLAGS` and 256-bit YMM ops are verbose in C. |

**Chosen direction ([D6](decisions.md)):** Build **`ds2-recomp`** (`recomp/`, C++20 + Zydis) using **Option A (Direct x86-64 → ARM64 AOT assembly lifting)** consuming `DCPBOOT1` (`boot.bin`) directly and emitting sharded ARM64 `.s` units + O(1) indirect-branch dispatch table + universal HLE trampoline glue, while keeping the runtime boundary (`src/guest_exec.h`) backend-agnostic.

Android uses the [in-process encoder](decisions.md#d10--zero-game-code-apk-via-in-process-aarch64-encoder-ds2aot01--on-device-android-builder-accepted-2026-12-29) to build `game_aot.bin` on the device. Assembly output remains available for diagnostics.

### Pinned ARM64 Guest Execution ABI (`D6`)
* **GPRs:** `X0..X15` hold `RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8..R15` (guest stack lives in `X4`, decoupled from native `SP` so guest red-zones and unaligned pushes never touch the host stack). `X18` is never touched (Apple Silicon / Android safe). `X16, X17, X24, X25` are scratch; `X26` = guest `image_base` (PIE-safe); `X27` = guest TLS base (`gs:[0]` lowers to 1 `mov`); `X28` = `GuestContext*`.
* **SIMD & 256-bit AVX1 (`YMM0`–`YMM15`):** `V0..V15` hold `XMM0..XMM15` directly (covering 99.0% of DS2's 681k AVX1 instructions with zero spills); `V16..V23` are NEON scratch; `GuestContext.ymm_hi[16]` stores upper 128-bit lanes for the 6,768 256-bit AVX1 instructions, zeroed only in functions that touch 256-bit `YMM`.
* **Flags & Memory Ordering:** `NZCV` holds `SF/ZF/CF/OF` directly with compile-time intra-block carry-polarity tracking (`SubBorrow` vs `Direct`) and dead-flag elimination; `PF` and `DF` live in `GuestContext`. `LOCK`-prefixed atomics (1,636 sites) and fences lower to ARM64 `ldaxr`/`stlxr` (and `ldaxp`/`stlxp` for `cmpxchg16b`) + `dmb ish`.
* **Calls, Returns & HLE Bridge:** Direct calls push the guest return VA to `[x4]` and execute native `bl`; non-leaf prologues save `{x30, expected_guest_ret}` (`stp x30, x16, [sp, #-16]!`) so `ret` takes the native hardware-predicted `ret` path on match and falls back to indirect dispatch on mismatch. Host HLE calls go through one universal SysV-AMD64 ↔ AAPCS64 trampoline (0 variadic host imports).

---

## 4. Platform Abstraction Layer (PAL) for First-Class Targets

### Memory Model (`src/runtime_memory.c`)
PS4 GCN GPU descriptors encode **40-bit guest addresses (< 1 TiB)**, and the direct-memory pool uses physical-offset aliasing + write-protection fault traps (`Rasterizer::OnWriteFault`).

| Target | Page Size | User VA Space | Backing / Aliasing Strategy | Fault Tracking |
|---|---|---|---|---|
| **Windows x64** (Phase 0) | 4 KB (64 KB alloc) | 47-bit | Pagefile section + `VirtualAlloc2` / `MapViewOfFile3` | Vectored Exception Handler (`AddVectoredExceptionHandler`) |
| **Linux x86-64 / Steam Deck** | 4 KB | 47-bit | `memfd_create` + `mmap(MAP_FIXED)` below 1 TiB | `SIGSEGV` (`sigaction`) |
| **Android ARM64** (First-class) | 4 KB / 16 KB | **39-bit (512 GB)** on many kernels | `memfd_create` / `ashmem`; shrink `USER_MIN..USER_MAX` (e.g. `0x0800000000`–`0x4000000000`, 224 GB) to fit 39-bit VA safely | `SIGSEGV` (`sigaction`) |
| **macOS Apple Silicon** (First-class) | **16 KB** (matches PS4 `PAGE=16384`!) | 47-bit | `mach_make_memory_entry_64` + `vm_remap` into `< 1 TiB` range (`0x8000000000`–`0xfc00000000`) via `orbis-common/pal` | `SIGSEGV` + `SIGBUS` (`sigaction`) with 16 KiB `PageManager` (`TRACKER_PAGE_BITS=14`) |
| **iOS ARM64** (Follow-up) | **16 KB** | Restricted (~4–6 GB jetsam cap) | Reduced direct-memory pool (`DCP_DMEM_MB` tuned to DS2's actual peak ~2–3 GB) + `vm_remap` + aggressive texture GC | Mach exception handler / reduced write-tracking |

### Graphics (`gpu/` / `dcpgpu`)
* **Vulkan 1.3 (Linux/Steam Deck/Windows):** Works out of the box via `dcpgpu`.
* **Android ARM64:** Targets **Vulkan 1.3 via Mesa Turnip (Qualcomm Adreno)** as the primary first-class GPU path (same strategy proven by `ds3-recomp`). Shader pipeline caching and pre-warming recipes are prioritized to eliminate mobile stutter.
* **macOS Apple Silicon:** Runs `dcpgpu` natively on `arm64` over **MoltenVK 1.4.2** (`VK_KHR_portability_subset`, `SDL_Metal_CreateView`, `MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS=1`, `MVK_CONFIG_FAST_MATH_ENABLED=1`) with 64 MiB dense `DeviceLocal` buffer-cache arenas (`dense_arenas = !IsSparseBindingSupported()`), dummy null-buffer/1×1 null-image fallback when `nullDescriptor` is absent, 16 KiB `PageManager` tracking, and scissor-clamped attachment-less render passes (avoiding 32Kx32K Metal TBDR tile binning). *iOS* remains a future follow-up.

### Audio, Video & Input
* **Audio:** `src/runtime_audio.c` (SDL3 audio) + `src/runtime_ajm.c` (LibAtrac9) are already portable C across Windows, Linux, macOS, Android, and iOS.
* **Video (`libSceAvPlayer`)** decodes the H.264/AAC prologue through Android MediaCodec or FFmpeg on Linux, Steam Deck, and macOS Apple Silicon. Windows uses FFmpeg when available and falls back to the stub. VideoToolbox remains an optional future optimization for Apple platforms.
* **Input & Android Shell:** SDL3 gamepad (`src/runtime_pad.c`) natively covers DualSense/Xbox/MFi/Steam Deck; on Android (`Ds2Activity.java`), the shared `third_party/orbis-common/android-ui/` (`org.ps4recomps.androidui`) shell layers a PlayStation `TouchControllerOverlay` (wired into `runtime_pad.c` via `nativeSetTouchPadState`) and a native sliding `NativeDrawerLayout` (live `ds2.ini` reload via `nativeReloadSettings`, Turnip downloader, save backup) directly over `SDLActivity`'s Vulkan surface.

## 5. Virtual Online and native encounters

At startup, the desktop loader (`src/loader.c`) and Android APK (`src/loader_aot.c`) select either the offline stubs or the local FRPG2 services in `src/runtime_vonline.c`. Each Virtual Online instance binds strictly to `127.0.0.1` on its own ephemeral loopback login port; standalone Android CPU/GPU diagnostic binaries stay offline.

- **Asynchronous FRPG2 services (`src/vonline_server.c`, `src/vonline_messages.c`, `src/vonline_ghosts.c`, `src/vonline_world.c`):** Serves 1,061 curated soapstone messages across 27 areas (with persisted `VOM2` rating bonuses, cross-character player messages, and periodic simulated message appraisals via `0x03B0`), procedural White-Phantom player ghosts (`0x03B1`/`0x03B2`), Bloodstain death replays (`0x0391`/`0x0392`/`0x0400`/`0x0393`) synthesized from 64 archetype-tagged Fashion Souls loadouts (`src/vonline_fashion.h`), and live world services backed by `vonline_world.bin` (`0x03B8` player status telemetry with partial-delta preservation, `0x03FA` dynamic Bonfire Travel orange borders using protobuf `START_GROUP`/`END_GROUP`, `0x03F0`–`0x03F2` Majula Worldwide Deaths counter, and `0x03F3`–`0x03F8` Majula Victors' Stone leaderboard).
- **Native encounter virtual file layer (`src/vonline_invaders.cpp`, `src/vonline_signs.inc`, `src/runtime_file.c`):** When Virtual Invaders, Virtual Blue Sentinels, Virtual Summon Signs, Virtual Duel Signs, or Virtual Covenants are enabled, `vonline_invaders.cpp` validates the expected regulation and map assets and serves patched in-memory snapshots through `src/runtime_file.c` (each open file handle holds a stable snapshot across seeks/reads and releases it on close, leaving on-disk game files untouched).
  - **Virtual Invaders & Covenant Factions:** Clone private generator `9998`, location `9998`, and registration `99999998` across 15 maps, leaving vanilla Forlorn generators, registrations, and defeat trackers intact. Opening a map's registration picks a fresh archetype loadout (melee, bow, pyromancy, sorcery, hex, or miracle) with verified spells/arrows; opening its event script rolls the configured invasion chance and picks one native trigger zone. When **Virtual Covenants** is enabled, the same 15 maps also roll **Blue Sentinel Arbiters** (`role 6`, reg `99999996`, weighted dynamically from live `0x03B8` Sin level) and **Brotherhood of Blood Aura** invaders (`role 10`, reg `99999997`), while **Bell Keepers** (`role 11`, gen `9994` / reg `99999994`) and **Rat King Guardians** (`role 12`, gen `9995` / reg `99999995`) guard Belfry Luna/Sol and Doors of Pharros / Grave of Saints with native `ItemLotParam2_Chr` covenant reward drops.
  - **Virtual Blue Sentinels, Summon Signs & Duel Signs:** Share a lightweight cross-platform role hook (`src/sentinel_runtime.h`) wired at `0x4ac040` / `0x4ac0b0` / `0x296420` on x86-64 (`src/loader.c`) and via the existing `DS2AOT01` v2 bridge hook on Android ARM64 (`src/loader_aot.c`, requiring no AOT bundle rebuild). Defenders use unused co-op `role 4` (copied from `ChrNetworkPhantomParam` row `3` with Blue Sentinel color `3`) and intervene only against red invaders (`role 8`/`10`), leaving native Gold Heir of the Sun `role 3` untouched for Virtual Summon Signs (108 bonfire/boss-gate placements across 19 maps) and routing bonfire **Red Sign Soapstone** (`role 7`, reg `99999200+2i`) and **Dragon Eye** (`role 13`, reg `99999201+2i`) duelists across 20 maps including Undead Purgatory (`m10_29`, 64 personas in four area-scaled tiers).

See the [Virtual Online guide](virtual-online.md), [D12–D16](decisions.md), and [map inventory and verification](01-research.md#virtual-invaders).
