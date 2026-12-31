# 01 — Research: Dark Souls II: Scholar of the First Sin (PC vs. PS4 Evaluation)

Measured directly on the owner's legally obtained Steam PC installation and PS4 `CUSA01589` (base v1.00 + patch v1.02) packages.

## TL;DR

- **Source binary chosen: PS4 (`CUSA01589` v1.02)** ([D1](decisions.md)).
- **Why PC (`DarkSoulsII.exe`, DX11) was rejected as the static-recomp source:** While its main `.text[0]` (17.45 MB, 95,434 `.pdata` functions, 408 imports, clean 12.7 MB DXBC SM5 shaders) looks attractive on paper, it is heavily protected by **Arxan GuardIT anti-tamper** in addition to SteamStub (`.bind`). A second `.text` section (`0x1aaf000`, 2.70 MB, obfuscated/high-entropy) receives **4,387 `jmp`s and 84 `call`s** from `.text[0]`, paired with dedicated `KERNEL32.DLL` imports for `AddVectoredExceptionHandler`, `RemoveVectoredExceptionHandler`, `GetThreadContext`, `VirtualProtect`, `VirtualQuery`, `HeapLock`, `HeapWalk`, and `HeapUnlock`. Stripping 4,471 inline self-modifying/VEH integrity guards before static lifting is prohibitive.
- **PC remains valuable as an RE reference:** `DarkSoulsII.exe` retains **3,569 C++ RTTI class descriptors (`AV`)** and 76 struct descriptors (`AU`), whereas PS4 `eboot.bin` is stripped (0 mangled names).
- **Why PS4 (`CUSA01589` v1.02) is ideal:** Completely unobfuscated relocatable `ET_SCE_DYNEXEC`, **117,621 `.eh_frame_hdr` FDEs** giving exact function boundaries over a **24.90 MB** `.text` span, no `libSceFiber`/`libSceUlt`/`libSceNgs2`, and near-complete runtime overlap with the forked `d3` Orbis runtime + `dcpgpu` Vulkan core.

---

## Side-by-Side Binary Measurements

| Metric | PC Steam (`DarkSoulsII.exe`) | PS4 (`CUSA01589` v1.02 `eboot.bin`) |
|---|---|---|
| Binary size | 28,200,992 B (28.20 MB) | 37,568,912 B (37.57 MB) |
| Anti-tamper / DRM | SteamStub (`.bind`, 206 KB, entry `0x1d43310`) + **Arxan** (`.text[1]`, 2.70 MB, 4,471 splices) | **None** (`ET_SCE_DYNEXEC`, entry `0x5dc2a0`) |
| True `.text` code span | 17.45 MB (4,611,904 ins in `.text[0]`) | **24.90 MB** (`0xa0`–`0x17bf280`, 6,474,380 ins, 402 unique mnemonics) |
| Function boundary metadata | 95,434 `.pdata` runtime functions | **117,621 `.eh_frame_hdr` FDEs** |
| Bundled modules | `fmodex64.dll`, `fmod_event64.dll`, `fmod_event_net64.dll`, `steam_api64.dll` | `libc.prx` (752 KB code, 2,164 FDEs), `libSceFios2.prx` (310 KB code, 650 FDEs) |
| Static TLS (`PT_TLS`) | Win64 TLS | 1,888 B (`filesz=0`, `align=16`) |
| RTTI / symbols | 3,569 `AV` + 76 `AU` RTTI descriptors | Stripped (0 mangled names) |
| Audio stack | FMOD Ex (`.fev` / `.fsb`) | FMOD + `libSceAjm` (12) + `libSceAudioOut` (6); no `Ngs2` |
| Fibers / Ult | Win32 threads | Standard `scePthread`; no `libSceFiber`, no `libSceUlt` |
| Cutscenes | `movie/prologue.wmv` (516 MB) | `movie/prologue.mp4` (510 MB, via `libSceAvPlayer`) |
| Shaders | 12.7 MB DXBC SM5 (`*_SM5.bnd`) | 11.5 MB PSSL/GCN (`shader/*_sm5.bnd`, `shader/simple_sm5/*.fxo`) |

---

## PS4 `eboot.bin` (v1.02) Instruction Profile (True `.text` Span)

Measured across the `.eh_frame_hdr` code span (`0xa0`–`0x17bf280`, 24.90 MB, 6,474,380 instructions):

| Group | Count | Notes |
|---|---|---|
| VEX / AVX1 (`v*`) | 691,735 | Standard AMD Jaguar AVX1; key lowering target for ARM64 NEON |
| BMI1 (`bextr` / `andn` / `tzcnt`) | 1,537 / 518 / 358 | Cleanly liftable to ARM64 bitfield/CLZ/RBIT ops |
| `lzcnt` / `movbe` / `popcnt` | 320 / 301 / 14 | Standard ARM64 `CLZ` / `REV` / `CNT` |
| `lock`-prefixed atomics | 1,443 | Requires acquire/release barriers on ARM64 |
| `fs:` operands (TLS) | 6,638 | `PT_TLS` 1,888 B BSS; handled by guest TCB slot |
| `x87` FPU | 570 | Small footprint (mostly CRT/math edge cases) |
| `rdtsc` / `rdtscp` / `cpuid` | 1,511 / 1 / 4 | Routed to monotonic host clock / constant Jaguar feature bits |
| SSE4a / BMI2 / TBM / XOP / FMA4 / `syscall` | **0** | None present in `.text` |

---

## PS4 Import Surface vs. Forked `d3` Runtime

Across `eboot.bin` + `libc.prx` + `libSceFios2.prx`: **713 unique imports** across 41 libraries.

- **Bundled (225):** `libc` (189), `libSceFios2` (21), `libSceLibcInternal` (15 of 16; remaining data symbol `ZT4ODD2Ts9o` is in `runtime.c`).
- **Graphics (57, 100% in `dcpgpu`):** `libSceGnmDriver` (50/50), `libSceVideoOut` (7/7).
- **Core OS / Audio / Input / Saves (already in `src/runtime_*.c`):** `libkernel`, `libScePosix`, `libSceAjm` (12), `libSceAudioOut` (6), `libScePad` (9, incl. `ResetOrientation`), `libSceSaveData` (11, incl. `SaveDataMemory`), `libSceRtc` (9), `libSceUserService` (6), `libScePlayGo` (7), `libSceMouse` (4), `libSceDiscMap` (2), `libSceSystemService` (4), `libSceAppContent` (2), `libSceSysmodule` (3), dialogs (`Ime`, `Msg`, `SaveData`, `Common`), `libSceNpTrophy` (7).
- **New functional library (16):** `libSceAvPlayer` — all 16 NIDs resolved (`Init`, `PostInit`, `AddSource`, `StreamCount`, `GetStreamInfo`, `EnableStream`, `Start`, `Stop`, `Pause`, `Resume`, `SetLooping`, `IsActive`, `CurrentTime`, `GetAudioData`, `GetVideoDataEx`, `Close`), used solely for `movie/prologue.mp4`. Stubbed in `src/runtime_avplayer.c` for Phase 0 bring-up.
- **Additional offline-stubbed libraries (12):** `libSceNpSignaling` (7), `libSceAudioIn` (3), `libSceNpCommon` (2) — added to `src/runtime_offline.c`.

---

## Phase 0 x86-64 Bring-up Findings (`CUSA01589` v1.02)

Verified end-to-end boot from logos → title screen → offline PSN dialogs → save creation (`GAME0000`) → main menu → `movie/prologue.mp4` → Things Betwixt (`m10_02_00_00`) waking cutscene (`scn100200`) → live 1080p 60 FPS 3D gameplay with FMOD + ATRAC9 audio (~2.33 GiB live direct memory, 305 files opened, 542k+ draws, 0 missing pipelines):

1. **`sceNpRegisterStateCallback` return value (`src/runtime_services.c`):** DS2's startup (`0x5cbf30 → 0xc9be30 → 0xca49a0`) checks `sceNpRegisterStateCallback(...) == 0` (`SCE_OK`). Returning a non-zero callback ID aborted network/session init before `[0x2193d60]` was populated, causing a null dereference at `0x11ae78`. Fixed by binding `sceNpRegisterStateCallback` to `np_register_ok` returning `0`.
2. **`libSceAvPlayer` event callback delivery (`src/runtime_avplayer.c`):** DS2 registers an event callback in `SceAvPlayerInitData` (`+0x50` `objectPointer`, `+0x58` `eventCallback`) and waits in `0x1674840` for `AVPLAYER_STATE_READY (2) → PLAY (3) → STOP (1)`. Emitting those three events on `sceAvPlayerAddSource` lets DS2 cleanly close `/app0/movie/prologue.mp4` and proceed straight to Things Betwixt without stalling.
3. **`DrawPipeline` / `ThreadedRecording` stall on map load (`src/loader.c`):** With `DrawPipeline` (bit 37) enabled, `GpuCommandProcessor` spun in `WaitRegMem`/`FlushLabels` while `main` waited in `sceKernelWaitEqueue` during `m10_02_00_00` load. Defaulting `runtime_disabled_optimizations` to `0x2000000010` (`DrawPipeline | ThreadedRecording`, overridable via `DCP_DISABLE_OPTIMIZATIONS`) eliminated the stall.
4. **Black 3D scene behind HUD — tiled 64×64 color-grading LUT readback (`gpu/shadps4/video_core/texture_cache/texture_cache.cpp`):** DS2's HDR scene (`1920x1080 R16G16B16A16Sfloat`) rendered cleanly, but Pass `#68` (`ToneMap_TabledToneMap`, `fs_0x000000005fc51ec7`) maps every pixel through a `16×16×16` 3D color-grading LUT (`ToneMap+0x498`). On map load, `0x9a8c68 → 0xddbeb8` dispatches compute shader `cs_0x00000000a040875f` to copy the zone's 64×64 `R8G8B8A8Unorm` LUT into a `Thin1DThin` (tile mode `13`) staging image, waits for `EventWriteEop`, and runs `sce::GpuAddress::detileSurface` (`0x11ccd88`) on the CPU. Because `TextureCache::FindTexture` only queued linear (or `width <= 8`) storage images for readback, the CPU detiled zeros and cross-faded the 3D LUT from `255 → 0`. Queueing small single-mip 32-bpp tiled storage images (`width > 8 && width <= 128 && height <= 128 && guest_size <= 65536`) and re-tiling them on download via `TileManager::TileImage` fixed 3D rendering completely.
5. **FaceGen black/purple face, missing hair, empty Character Creator, and face vertex explosions (`gpu/shim/core/emulator_settings.h`, `src/loader.c`, `src/loader_aot.c`, `gpu/shadps4/video_core/texture_cache/texture_cache.cpp`):** DS2's FaceGen middleware writes morphed head/face/hair vertex buffers and face textures (`256×256 R8G8B8A8Unorm` + `64×64`/`128×128` multi-mip `R16G16B16A16Uint`/`R32G32B32A32Uint` BC bakes) via GPU compute and reads them back on `FaceGenManager::Thread`. With `GetReadbacksMode()` hardcoded to `GpuReadbacksMode::Relaxed`, `RegionManager::Mark` skipped arming read-protection on GPU-modified buffers, so CPU reads returned stale/zeroed data on both the Windows x64 oracle and Android ARM64. Switching the default to `GpuReadbacksMode::Precise` (override: `DCP_READBACKS_RELAXED=1`), disabling `DcpToggle::ParallelCopies` (`0x20000` -> default mask `0x2000020010ULL`) to prevent `dcp:Copy` worker threads from deadlocking on GPU-protected readback pages while `BufferCache` holds its mutex, and extending `RecordImageDownload`/`small_tiled_readback` to multi-mip tiled FaceGen storage images restored full player face skin, hair, and clean geometry with zero vertex explosions.

## Lost Bastille invasion spike

On CUSA01589 1.02, map `m10_16_00_00` includes the pier where the player arrives from No-Man's Wharf. Relocating the first Forlorn trigger and spawn points to the pier produced an immediate return message. The cause of the dismissal is unconfirmed. Moving a disposable character to the original trigger instead produced the native invasion announcement, red effect, pursuit and melee attacks on Windows.

The map's EzState event group 4017000 calls the Forlorn lottery (2147483510). The fixture takes the successful branch and limits the draw to zone one. The native spawn preset (2147483505) still checks the area around point 80000000 and uses generator 932. Defeat tracking is in 4017010. No generator, trigger volume or AI files are replaced. Equipment comes from NpcPlayerStatusParam rows 6940 and 6950 and the English name from the corresponding NPC menu entries.

Two isolated runs produced the named invasion. The longer run showed a named enemy health bar, melee knockdowns, player death and phantom dismissal. Other enemies were also active. Victory rewards, fog barriers and the next natural roll were not tested.

### Reproduce on Windows

Use an English slot-one save already in the Lost Bastille and a **fresh** output name. The tool checks the [stock inputs](hashes.md), copies the profile's savedata and optional caches under `build/`, and changes only the copy. It places the character on the rampart. Keep that profile disposable because the game autosaves and may advance Forlorn progression.

```powershell
python -I tools/bastille_invasion.py game/prepared/CUSA01589-1.02 "path/to/source-user-directory" bastille-test
$env:DCP_BASTILLE_SPIKE = '1'
$env:DCP_VIRTUAL_ONLINE = '1'
build/cmake/clang64/bin/ds2-loader.exe --no-launcher --user build/bastille-test/user
```

Run in a fresh shell and close it after testing. Load slot one and wait on the rampart. The game should announce Onion Knight and spawn a hostile red phantom. The fixture restricts overrides to the three listed inputs. Normal launches ignore them unless both switches are enabled. This test does not establish random encounter rates, repeatability in one playthrough, or progression safety.

## Virtual Invaders

Set `virtual_invaders_percent` in `ds2.ini` to 0 (stock encounters), 25, 50, 75 or 100. Virtual Online and a restart are required. Leave the Bastille spike switch unset. A successful roll arms one native encounter on event script load. To roll again, leave and reload the map. A bonfire rest may keep the same files loaded. There is no timer.

The prepared 1.02 files contain 45 supported trigger choices across these map IDs. The counts come from the Forlorn event groups in [the runtime table](../src/vonline_invaders.cpp).

| Zones | Map IDs |
|---|---|
| 1 | m10_23 (fixed), m10_25 |
| 2 | m10_19, m10_32, m20_24 |
| 3 | m10_16, m10_27, m20_11, m20_21, m50_36, m50_37 |
| 4 | m10_10, m10_14 |
| 5 | m50_35 |
| 6 | m10_17 |

Enemy references alone are insufficient. m10_15 uses related enemies in torch events and m10_18 lacks a matching invasion event for generator 938. Both stay untouched.

The loader supplies in-memory copies of game files. It appends 60 EnemyParam rows starting at 900000, with NPC status and name IDs starting at 8981 (enemy row offsets +16 and +348). Each launch shuffles 256 possible names and 64 archetype-tagged Fashion Souls gear sets (melee, bow with verified ammo `190100130/120/180/210`, and pyromancy/sorcery/hex/miracle casters with verified spells + Clear Bluestone Ring+2 `40330002`, bare-fist `3405000` backup weapon slots, and Estus `60155020` for friendlies). Each map gets four distinct opponents. Consecutive registration opens select different opponents. To avoid touching vanilla Forlorn progression or defeat trackers (such as `4017010`), each invasion map clones Forlorn's generator, location, and registration to private IDs (`9998` / `99999998`), clears offset `+92` only on `9998`, and redirects only the generator argument in the zone helper call while leaving vanilla Forlorn rows untouched. The original files stay intact. The game still autosaves.

For a reproducible Windows check, build the optional `ds2-invader-tests` target and pass the prepared game directory as its only argument. With `DCP_INVADER_SEED=47` the audit exercised 128 reloads per map, every zone, all 12 installed name tables and 512 rolls per intermediate rate. It checks generated inputs without running the game. Windows gameplay on isolated saves showed native announcements and attacks in Lost Bastille and Dragon Aerie. Verify repeat invasions after victory, rewards and progression on disposable saves before relying on them.

### Android verification

On ARM64, Matching2 supplies guest addresses for the context and world-list callbacks. The original direct call faulted at guest offset `0xcaca60` on login. The AOT bridge now passes all six SysV integer arguments, including the response and user pointers in R8 and R9.

On Android 15 (Adreno 740, Turnip T30), the local server handled login and message-list requests and served ghost and bloodstain data. Separate Lost Bastille test launches with `virtual_invaders_percent=100` and seeds 75 and 87 showed RedThorn and DuskDrake respectively, with different gear and visible damage. Seed 47 at 25% skipped the encounter. These are deterministic examples. The ARM64 audit covers the rate distribution separately.

A separate disposable save positioned at the Dragon Aerie trigger produced LostWolf with loadout 17 at 100% and seed 87. The game displayed the invasion banner and the phantom attacked. These tests used copies of saves positioned for the encounters. They do not establish natural traversal or repeated victories on one save.
## Virtual Blue Sentinels

Windows x64, Linux x86-64 / Steam Deck, and Android ARM64, CUSA01589 1.02. With Virtual Online and Virtual Invaders enabled, set `virtual_blue_sentinels` to 0 (off), 1 (any covenant) or 2 (Way of Blue). Set `virtual_blue_sentinels_percent` to 25, 50, 75 or 100. Restart after changes.

Each map gets a private generator (9999), location and registration (99999999) using SotFS co-op human AI (`810024` / `810004`) and per-area HP scaling. Existing signs stay in place. A separate random stream draws four defenders per map from 256 names and 64 archetype equipment sets. It rolls once per armed event load without changing the red phantom roll.

The added event states follow the native invasion request. In covenant mode, function 130361 must return 4 before the eight-second delay. Saulden's dialogue in `talk_m10_04_00_00.esd` passes 4 with the Way of Blue prompts 1333 and 1343. A failed check resumes the original helper. Command 131703 uses the first invader marker where available, then 131741 requests the defender.

Binary inspection of the phantom role descriptor table (`eboot` VA `0x17c36e0`, 16 bytes/role) and slot validator (`0x10bb280`) showed that DS2 rejects native Blue Sentinel role `5` offline whenever no P2P network red player (`role 8`/`10`) occupies the online session table, whereas `0x1bac58` awards Sunlight Medal (`ItemLot 10040`) on boss clear specifically when `table[role][0] == 3 && table[role][1] != 2` (native role `3` Gold Heir of the Sun, excluding role `4` Gold Shade). Therefore, the `0x4ac040` role hook keeps Gold Summon Signs on untouched native role `3` (`ChrNetworkPhantomParam` row `3`, color `7`, 4000 s) and hosts automatic Blue Sentinels on unused co-op role `4` (copying row `3` onto row `4` and applying Blue Sentinel color `3`). A hook at `0x4ac0b0` suppresses a late request if no red slot remains. At `0x296420` the five local phantom slots have stride `0x4c`, role at +8, current and pending states at +0x14 and +0x18, and time remaining at +0x1c. Once role 8 leaves, the hook caps the active role `4` defender timer at one second so the game handles departure.

Android uses version 2 of the AOT lifter. When compiling the supported image, the bundle builder inserts three calls through bridge slot 9. The loader checks the three instruction ranges before enabling the callbacks (covering both Blue Sentinels and Gold Summon Signs without an AOT bundle format change). The helper uses guest RDI (register 7) for generator lookup and R15 for the slot array. A separate result in ARM64 X17 selects an early return without replacing guest RAX unless the helper overrides the role. Existing version 1 bundles require a rebuild.

Live hardware tests on both Steam Deck (Linux AppImage) and Galaxy S23 Ultra (Android ARM64, Turnip T30) confirmed private `gen 9998` red invaders (`DireHound`, `RedWisp`) and `role 4` Blue Sentinels (`DawnShade`, `StarCrow`) spawning and fighting in Lost Bastille, alongside untouched `role 3` Gold Heir of the Sun summon signs (`RuneFang`, showing `"Summoning a phantom..."` and `"Summoned phantom RuneFang."`).

## Friendly summon sign investigation

Two isolated Windows experiments moved Lost Bastille generator 547 to the rampart and pointed its registration at a randomized co-op persona. The hollow test character saw no sign. After using a Human Effigy the game offered **Touch Summon Sign**, previewed LakeSaint with the selected equipment and accepted confirmation. Normal role 1 gave a white sign and white phantom. Overriding the lookup for that registration with role 3 and leaving its stock color 7 produced a gold sign, gold preview and gold phantom. These tests reused a sign on disposable saves. They did not add signs to the shipped runtime.

The lookup at `0x4ac040` indexes the two-byte entries at `0x17c6a30` by generator byte 132. Kinds 1, 2 and 3 resolve to roles 1, 8 and 2. Across 28 generator tables there are 52 kind 1 rows and 15 kind 3 rows. In m10_16 groups 118120–118123 pass generators 547–550 to helper 2147483579, which checks conditions before requesting a sign with command 131741. Lucatiel uses a different helper. Preserve quest and stock signs.

Run `python -I tools/summon_anchors.py <prepared-game-dir> > build/anchors.csv` for a local inventory. The tool joins MSB object instance IDs at +160 to the first field of MapObjectInstanceParam and checks that ID against regulation tables 136 and 148. It found 77 bonfire objects and 143 fog-door objects. These world coordinates are object origins. For placement, subtract the map offset and test nearby walkable ground. The 41 type 1 fog doors are a candidate set for boss gates, pending verification against boss events.

### Virtual Summon Signs (Windows, Linux / Steam Deck, Android)

The cross-platform overlay targets 19 maps with native co-op signs (70 bonfire objects and 38 type 1 fog doors) divided into four progression HP tiers (early `0.78x`, mid `1.15x`, late `1.75x`, DLC `2.15x`, 15 unique personas per tier = 60 total; signs-only mode allocates 60 rows instead of 120). Placement is a **hypothesis** at each untested site. The generator location uses the object heading and a fixed offset (1.7 m from fires, 5 m from doors), with the nearest stock co-op region and SotFS co-op human AI (`810024` / `810004`). A door type alone does not establish boss identity or guarantee walkable ground.

Generator IDs start at 9800. Private registrations start at 99999000 and use the low bit to distinguish gold. A separate random stream assigns colors per session and shuffles each tier's 15 names and archetype equipment sets on map registration reads. A separate top-level group produced no sign requests in Lost Bastille. A short additional state on the first unconditional startup transition requests the generators with command 131741, then resumes the original destination. The original sign and quest events retain their own generator references.

White signs use native role `1`. Gold signs always use untouched native Heir of the Sun role `3` (`ChrNetworkPhantomParam` row `3`, color `7`, 4000 s), even when Virtual Blue Sentinels are enabled (since Sentinels occupy role `4`). Only private gold registrations use the role `3` override. Live testing on Windows, Steam Deck, and Galaxy S23 Ultra confirmed the glowing gold sign, preview hologram, `"Summoning a phantom..."` / `"Summoned phantom <name>."` banner, and full golden Heir of the Sun ally.

The prepared-file tests compare original generator, location and registration payloads byte for byte in signs-only mode. They also check the three placement modes, all-white and all-gold configurations, mixed colors with invasions and defenders, registration reshuffles and independent timer handling.

On a disposable Lost Bastille save the game requested ten new signs and the four original signs. After using a Human Effigy at a bonfire the player could preview and summon RainSaint in gold. The ally stayed when there was no invader and the defender timeout was active. In a separate mixed-color run with both invasion and defender chances set to 100%, StarCrow joined and fought RedWisp. Simultaneous combat with a manually summoned ally and a defender, boss victory and quest progression remain unverified.

The Ruin Sentinels gate produced no visible white sign at 2.4 m from the door. At 5 m with a 0.3 m height offset, the native prompt appeared in both tests. The player summoned FrostWisp with invasions off and BraveWolf with defenders enabled. FrostWisp remained summoned after fog entry and lost health during the fight. The capture did not establish damage dealt by the ally.

## Virtual Duel Signs & Virtual Covenants (Wave 3)

Windows x64, Linux x86-64 / Steam Deck, and Android ARM64 (`CUSA01589` v1.02, zero Android AOT bundle rebuild required — reuses `DS2AOT01` v2 bridge hook at `0x4ac040`).

### Sign ActionButton & Role Pipeline Analysis (`eboot.bin`)

Disassembly of DS2's sign interaction pipeline (`0x255350`, `0x256b70`, `0x256f30`, `0x259010`, `0x258da3..0x258f0d`) verified that offline `NpcSignContainer` natively supports hostile duel signs with zero online session gates:

- `0x255350` (`0x17c4530` table): maps `role 1..4` → `sign_kind 1..4`, `role 7/9` → `sign_kind 5` (Red Sign Soapstone), and `role 13` → `sign_kind 6` (Dragon Eye).
- `0x256b70`: maps `sign_kind 1..5` (`owner=3`) → ActionButton ID `12` (`0xc`, `"Touch Summon Sign"`), and `sign_kind 6` → ActionButton ID `44` (`0x2c`, `"Touch dragon remnants"`).
- `0x256f30` / `NetworkParam` (#158): enforces a `1.00 m` horizontal cylinder radius (`height = 2.20 m`) around each sign.
- `0x258da3..0x258f0d`: opens the native preview confirmation dialog (`0x5b5320`) reading the duelist's name from `EnemyParam+0x15c` (`npcmenu.fmg`) for all six sign kinds.

### Virtual Duel Signs (`virtual_duel_signs = 0..3`)

- Modes: `0` = Off, `1` = Red Signs (`role 7`), `2` = Dragon Eye (`role 13`), `3` = Both.
- Placement: beside bonfires across the 19 supported co-op maps at **`+65°` (Red)** and **`-65°` (Dragon)** at **`1.85 m`** along each bonfire's approach arc, keeping signs clear of tight room corners/props and ~1.9 m away from both the bonfire and the friendly co-op sign (`0°`, `1.7 m`). Placement at untested bonfire sites remains a **hypothesis** pending playtesting.
- Generators & Roster: private generator IDs `9850 + 2*i` (Red) and `9851 + 2*i` (Dragon), private registrations `99999200 + 2*i` (Red) and `99999201 + 2*i` (Dragon), hostile PvP AI (`820024` / `820004`), and 64 area-scaled duelist personas (8 Red + 8 Dragon per tier across 4 tiers: `0.85x`, `1.25x`, `1.70x`, `2.15x` HP).

### Virtual Covenants (`virtual_covenants = 0/1`)

- **Invader Factions (all 15 Virtual Invaders maps when `virtual_invaders_percent > 0`):** Adds **Blue Sentinel Arbiter** (`role 6`, reg `99999996`, 30 personas) and **Brotherhood of Blood Aura** (`role 10`, reg `99999997`, Rank-2 neon-red aura, 30 personas) variants alongside standard Dark Spirits (`role 8`, reg `99999998`). Per original DS2 rules, `sentinel_update()` triggers Way of Blue (`role 4`) defenders only for `role 8` and `role 10` invaders, never for Blue Arbiters (`6`), Bell Keepers (`11`), Rat King guardians (`12`), or voluntary duels (`7`/`13`).
- **Territory Guardians (independent of `virtual_invaders_percent`):** Wires private cloned generators and registrations into four native territory defense maps while preserving stock encounters:
  - **Bell Keepers (`role 11`, gen `9994`, reg `99999994`):** Belfry Luna (`m10_16`, group `111284`, cloned from gen `541`) and Belfry Sol (`m10_19`, group `111284`, cloned from gen `570`).
  - **Rat King Guardians (`role 12`, gen `9995`, reg `99999995`):** Doors of Pharros (`m10_33`, group `118220`, cloned from gen `630`/`631`) and Grave of Saints (`m10_34`, group `118220`, cloned from gen `640`/`641`).
- **Native Covenant Reward Drops (`ItemLotParam2_Chr` #120):**
  - Red Sign duelist (`role 7`) & Brotherhood of Blood Aura (`role 10`): stock lot `84700000` (100% Token of Spite + Cracked Red Eye Orb).
  - Blue Sentinel Arbiter (`role 6`): stock lot `84710000` (100% Token of Fidelity + Cracked Blue Eye Orb).
  - Dragon Eye duelist (`role 13`): appended lot `99991000` (100% Dragon Scale).
  - Rat King guardian (`role 12`): appended lot `99991001` (100% Rat Tail + Pharros' Lockstone).
  - Bell Keeper (`role 11`): appended lot `99991002` (100% Titanite Chunk + Twinkling Titanite / Petrified Dragon Bone / Titanite Slab).
  - Standard Virtual Invader (`role 8`, when covenants enabled): appended lot `99991003` (100% Human Effigy + Awestone).

### Verification

- **Unit tests (Windows x64 & Linux x86-64 `ds2-invader-tests`):** Verified all 320 combined personas (Invaders + Sentinels + Summon Signs + Duel Signs + Arbiters + Blood Aura + Bell Keepers + Rat King), role routing (`vonline_resolve_role`), Way of Blue intervention filtering (`sentinel_update`), regulation `ItemLotParam2_Chr` drop lots, and byte-exact preservation of stock generators/registrations across all maps.
- **Live Hardware Verification (Lost Bastille):**
  - **Windows x64 (`ds2-loader.exe`):** Visually verified end-to-end **Dragon Eye** (`X: Touch dragon remnants` → `WyrmFang` preview dialog → `"Invaded by dragon spirit WyrmFang!"` + live combat) and **Red Sign Soapstone** (`X: Touch Summon Sign` → `DuelRook` crimson preview dialog → `"Summoned dark spirit DuelRook."` + live combat).
  - **Steam Deck (Linux x86-64 AppImage):** Visually verified **Dragon Eye** (`ClawBell` preview & summon), **Red Sign** (`act=12` armed beside bonfire with `Triangle: Toggle`), **Blue Sentinel Arbiter** (`"Invaded by arbiter spirit LawCrow!"` + combat + zero false Way of Blue trigger at 100%), and **Brotherhood of Blood Aura + Blue Sentinel** (`RedThorn` Rank-2 neon-red aura invasion triggering Blue Sentinel `FairSaint` `"Summoning shade..."` banner).
  - **Galaxy S23 Ultra (Android ARM64 APK, existing `game_aot.bin`, Turnip T30):** Visually verified end-to-end **Dragon Eye** (`X: Touch dragon remnants` → `DrakeShade` Smelter Hammer preview → live combat), **Red Sign** (`act=12` armed beside bonfire with `Triangle: Toggle`), and clean runtime initialization of all four Covenant territories, Blue Arbiters, and Blood Aura invaders with zero AOT bundle rebuild. Belfry Luna/Sol and Doors of Pharros / Grave of Saints territory triggers are validated structurally in `ds2-invader-tests` and remain pending in-zone playtest captures.

## Virtual Online World Services & Sin-Aware Covenants (Wave 4)

Windows x64, Linux x86-64 / Steam Deck, and Android ARM64 (`CUSA01589` v1.02, zero Android AOT bundle rebuild required).

### Disassembly-Verified FRPG2 Opcodes & Wire Schemas (`eboot.bin`)

Disassembling `SerializeWithCachedSizes` / `MergePartialFromCodedStream` in PS4 `eboot.bin` (`0x7a8000..0x7d6000` senders, `0xce3670..0xde85a0` protobuf classes) established exact opcodes and wire types:

- **`0x03B8` (`RequestUpdatePlayerStatus`):** Field `1` (`Frpg2PlayerData.AllStatus`) → field `2` (`PlayerStatus`, `0xce3670`): `1=character_name (string)`, `3=covenant (uint32)`, `6=sinner_level (uint32)`, `8=phantom_leave_at (group)`, `15=level (uint32)`, `19=soul_total (uint32)`. Live captures showed DS2 sends partial delta `0x03B8` packets (`44–61 B`) omitting unchanged fields, so `vonline_world_update_player_status()` applies a presence bitmask (`VOW_STATUS_*`) to preserve prior values.
- **`0x03FA` (`1018`, `RequestGetRightMatchingArea`):** Response (`0xde7f10`) encodes `repeated group Area_info = 1` via `WireFormatLite::WriteGroup` (wire types `3` `START_GROUP` / `4` `END_GROUP`, **not** length-delimited submessage), with `1=area_id (uint32, NetworkAreaParam 8-digit map ID)` and `2=count (uint32)`. `vonline_world_matching_areas()` selects 5 areas matched to the player's live Soul Memory tier (Early / Mid / Late / DLC), boosts active Covenant territories (`10160000`, `10190000`, `10330000`, `10340000`) when `virtual_covenants=1`, and rotates softly every 10 minutes.
- **`0x03F0` / `0x03F1` / `0x03F2` (Worldwide Deaths Monument):** `0x03F0` (`RequestGetTotalDeathCount`) returns `1=death_count (uint64)` from a community baseline (`412,847,209`) + slow organic drift + persisted player deaths reported on `0x03F1` (`RequestNotifyDeath`) and `0x03F2` (`RequestNotifyOfflineDeathCount`, `1=uint64`).
- **`0x03F3` / `0x03F4` / `0x03F5` / `0x03F8` (Majula Victors' Stone Leaderboard):** Serves 50 seeded champions plus live player registration (`0x03F3`: `1=character_id`, `2=score`, `3=append_data`), paged ranking queries (`0x03F4` → `repeated PowerStoneRankingData`: `1=player_id, 2=character_id, 3=seq, 4=rank, 5=score, 6=append_data`), personal rank (`0x03F5`), and record count (`0x03F8`). Persisted alongside telemetry and deaths in `<user_dir>/vonline_world.bin` (`VOW1`).

### Sin-Aware Blue Sentinel Arbiters & Undead Purgatory (`m10_29`)

- `pick_invader_reg()` in `src/vonline_invaders.cpp` reads live `vonline_world_sinner_level()` (with `DCP_SINNER_LEVEL` test override) to scale Blue Sentinel Arbiter (`role 6`) raids: `15%` Arbiter / `30%` Blood Aura / `55%` Dark Spirit when innocent (`sin=0`), `40%` / `25%` / `35%` as Sinner (`sin=1`), and `60%` / `20%` / `20%` as Wretch (`sin>=2`).
- Undead Purgatory (`m10_29`, Brotherhood of Blood Arena HQ) shares the standard `0xa141` ESD startup transition and hosts bonfire `o00_0100_0000`, so `vonline_signs.inc` adds duel-only Red Sign (`9850`) and Dragon Eye (`9851`) signs there (`20` duel maps total, keeping friendly co-op signs on the `19` co-op maps). Placement in `m10_29` remains a **hypothesis** pending in-zone playtest capture.

### Verification

- **Unit tests (Windows x64 & Linux x86-64 `ds2-invader-tests`):** Verified `vonline_world.bin` persistence across reload, partial-delta `0x03B8` preservation, Soul Memory & covenant bonfire activity tiers, Worldwide Deaths tallying, 50-champion + player Victors' Stone sorting/ranking, Sin-aware Arbiter distributions (`sin=2` Wretch vs. `sin=0` innocent across 400 rolls each), and `m10_29` Undead Purgatory duel-only sign injection.
- **Live Hardware Verification:**
  - **Windows x64 (`ds2-loader.exe`):** Visually verified glowing **orange bonfire borders** on the Exile Holding Cells Travel menu (The Lost Bastille, Belfry Luna, Sinner's Rise via `0x03FA`), live `0x03B8` decoding (`name='Player' cov=0 sin=0 lv=155 sm=1711397`), partial-delta preservation across `44/61/48 B` updates, `vonline_world.bin` (624 B) persistence, and live warp to Majula (`area=10040000`).
  - **Steam Deck (Linux x86-64 AppImage):** Verified live `0x03B8` decoding, `0x03FA` 5-area bonfire activity + live 10-minute hotspot rotation across the Travel menu, `DCP_SINNER_LEVEL=2` Wretch invader flavor logging, and `vonline_world.bin` (624 B) persistence.
  - **Galaxy S23 Ultra (Android ARM64 APK, existing `game_aot.bin`):** Visually verified glowing **orange bonfire borders** on the Travel menu (`0x03FA`), live `0x03B8` telemetry decoding (`lv=155, sm=1711397`), `Covenants: m10_16 invader flavor Blue Arbiter (sin=2)`, and `vonline_world.bin` (624 B) persistence with zero AOT bundle rebuild. Majula Obelisk (`0x03F0`) and Victors' Stone (`0x03F4`) UI screens remain pending in-world interaction captures.
