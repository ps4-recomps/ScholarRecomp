# Virtual Online

Virtual Online recreates Dark Souls II: Scholar of the First Sin's online ecosystem **100% locally on your device** across Windows x64, Steam Deck / Linux x86-64, and Android ARM64.

The game stays single-player: all network traffic is confined to `127.0.0.1` via an embedded local FRPG2 server (`src/vonline_server.c`) and in-memory game file overlays (`src/vonline_invaders.cpp`, `src/vonline_signs.inc`). No internet connection, PSN account, or other players are required, and original game files remain untouched on disk.

> **Protocol credit:** ScholarRecomp's clean-room C11 local FRPG2 server builds on the Dark Souls II / FRPG2 wire protocol, protobuf schemas, RSA / AES-CWC-128 transport crypto, and UDP framing reverse-engineered by **[TLeonardUK/ds3os](https://github.com/TLeonardUK/ds3os)** (Dark Souls - Open Server, MIT), verified against PS4 `CUSA01589` v1.02 `eboot.bin`.

> **Getting started:** Choose **Gameplay → Online mode** in the launcher, or open the in-game settings overlay at any time with **Insert** (keyboard) or **Hold Select (2s)** (controller).

## Contents

- [Settings Reference](#settings-reference)
- [Messages, Ghosts, Bloodstains & World Services](#messages-ghosts-bloodstains--world-services)
- [Virtual Invaders](#virtual-invaders)
- [Virtual Summon Signs](#virtual-summon-signs)
- [Virtual Blue Sentinels](#virtual-blue-sentinels)
- [Virtual Duel Signs](#virtual-duel-signs)
- [Virtual Covenants](#virtual-covenants)
- [Phantom Roles & Reward Drops](#phantom-roles--reward-drops)
- [Persistence & Data Files](#persistence--data-files)
- [Troubleshooting & Platform Notes](#troubleshooting--platform-notes)

---

## Settings Reference

All settings are configurable from the **Gameplay** tab in the launcher or in-game overlay (`Insert` / `Hold Select 2s`), or directly in `ds2.ini`:

| UI Setting | `ds2.ini` Key | Values | Default | Takes Effect |
|---|---|---|---|---|
| Online mode | `virtual_online` | `0` (Offline), `1` (Virtual Online) | `1` | On restart |
| Soapstone messages | `virtual_online_messages` | `0` / `1` | `1` | Immediately |
| Player ghosts | `virtual_online_ghosts` | `0` / `1` | `1` | Immediately |
| Bloodstains | `virtual_online_bloodstains` | `0` / `1` | `1` | Immediately |
| [Virtual Invaders](#virtual-invaders) | `virtual_invaders_percent` | `0`, `25`, `50`, `75`, `100` | `0` | On restart (requires Virtual Online) |
| [Virtual Blue Sentinels](#virtual-blue-sentinels) | `virtual_blue_sentinels` | `0` (Off), `1` (Always), `2` (Way of Blue) | `0` | On restart (requires Virtual Invaders) |
| Sentinel summon chance | `virtual_blue_sentinels_percent` | `25`, `50`, `75`, `100` | `100` | On restart |
| [Virtual Summon Signs](#virtual-summon-signs) | `virtual_summon_signs` | `0` (Off), `1` (Bonfires), `2` (Boss gates), `3` (Both) | `0` | On restart (requires Virtual Online) |
| Gold phantom chance | `virtual_summon_gold_percent` | `0`, `25`, `50`, `75`, `100` | `50` | On restart (requires Virtual Summon Signs) |
| [Virtual Duel Signs](#virtual-duel-signs) | `virtual_duel_signs` | `0` (Off), `1` (Red Signs), `2` (Dragon Eye), `3` (Both) | `0` | On restart (requires Virtual Online) |
| [Virtual Covenants](#virtual-covenants) | `virtual_covenants` | `0` (Off), `1` (On) | `0` | On restart (requires Virtual Online) |

### Diagnostic Environment Overrides

For testing and deterministic reproduction, the following environment variables override `ds2.ini` or runtime rolls:

- `DCP_VIRTUAL_ONLINE=0|1` — Force Virtual Online off or on.
- `DCP_VIRTUAL_DUEL_SIGNS=0..3` — Override Virtual Duel Signs mode (`0` Off, `1` Red, `2` Dragon, `3` Both).
- `DCP_VIRTUAL_COVENANTS=0|1` — Override Virtual Covenants toggle.
- `DCP_INVADER_SEED=<uint>` — Seed the random generator used for invader/sentinel/sign selection and rolls.
- `DCP_SINNER_LEVEL=0|1|2` — Override live Sin level (`0` Innocent, `1` Sinner, `2` Wretch) when testing Sin-aware Blue Sentinel Arbiter weighting.

---

## Messages, Ghosts, Bloodstains & World Services

Enabled automatically whenever **Online mode** is set to **Virtual Online**:

- **Soapstone Messages:** Each area visit samples from **1,061 curated messages** alongside messages you write yourself. Appraisals and your authored messages persist locally.
- **White Ghosts & Bloodstains:** Ambient white phantoms and interactive bloodstain death replays render using **64 Fashion Souls equipment sets**, blended with your own recorded ghost trails and death replays.
- **Bonfire Travel Orange Borders (`0x03FA`):** The bonfire **Travel** menu highlights up to 5 active Soul Memory hotspots with glowing orange borders matched to your live Soul Memory tier (Early `< 220k`, Mid `220k–850k`, Late `850k–1.8M`, DLC `>= 1.8M`), softly rotating every 10 minutes. When **Virtual Covenants** is enabled, active covenant territories (Belfry Luna, Belfry Sol, Doors of Pharros, Grave of Saints) receive priority highlighting.
- **Majula Worldwide Deaths Monument (`0x03F0`–`0x03F2`):** Inspecting the Far Fire obelisk in Majula displays a live community death tally with slow organic drift plus every death you accumulate locally.
- **Majula Victors' Stone Leaderboard (`0x03F3`–`0x03F8`):** Serves a 50-champion Company of Champions leaderboard with live player registration, paged rankings, and personal rank lookup persisted across restarts.
- **Live Player Telemetry (`0x03B8`):** Tracks your character name, active covenant, Sin level, Soul Level, and Soul Memory from the game's status updates (preserving fields across DS2's partial delta packets) to drive bonfire borders and Sin-aware invasions.

---

## Virtual Invaders

> **Back up your save before trying this experimental feature.** Virtual Invaders spawn through private cloned generators (`9998`) and registrations (`99999998`) so vanilla Forlorn generators, registrations, and defeat trackers stay intact; the game still autosaves normally.

### How to Enable

1. In **Gameplay**, enable **Virtual Online** and set **Virtual Invaders** (`virtual_invaders_percent`) to **25%, 50%, 75%, or 100%**.
2. Restart the game and enter one of the 15 supported areas below.
3. Explore the area. A successful roll arms one native invasion trigger; even at 100%, you must enter that zone and meet DS2's normal invasion conditions.

### Behavior & Roster

- **Rerolls:** The game rolls again whenever the area's event script is reloaded (leaving and re-entering the area). Resting at a bonfire may keep the area loaded.
- **Randomized Opponents:** Each launch draws from **256 names** and **64 archetype-tagged Fashion Souls loadouts** spanning melee, bow (with verified arrows), pyromancy, sorcery, hex, and miracle builds, assigning four distinct opponents per area.
- **Restoring Stock Encounters:** Set **Virtual Invaders** to **Off** (`0`) and restart.

### Supported Invasion Areas (15 Maps, 45 Trigger Zones)

| Trigger Zones | Map IDs |
|---|---|
| 1 | `m10_23` (fixed), `m10_25` |
| 2 | `m10_19` (Iron Keep), `m10_32` (Shaded Woods), `m20_24` (Dragon Aerie) |
| 3 | `m10_16` (The Lost Bastille), `m10_27`, `m20_11` (Undead Crypt), `m20_21` (Drangleic Castle), `m50_36` (Brume Tower), `m50_37` (Frozen Eleum Loyce) |
| 4 | `m10_10` (Forest of Fallen Giants), `m10_14` (Brightstone Cove Tseldora) |
| 5 | `m50_35` (Shulva, Sanctum City) |
| 6 | `m10_17` (Harvest Valley / Earthen Peak) |

*(Live combat verified on Windows, Linux / Steam Deck, and Android in The Lost Bastille and Dragon Aerie; automated checks cover all 45 triggers across all 15 maps.)*

---

## Virtual Summon Signs

Co-op summon signs place randomized White Phantoms and Golden Heir of the Sun allies near bonfires and boss fog gates without modifying stock NPC or quest signs.

### How to Enable

1. In **Gameplay**, enable **Virtual Online** and set **Virtual Summon Signs** (`virtual_summon_signs`) to **Bonfires**, **Boss gates**, or **Both**.
2. Optionally set **Gold phantom chance** (`virtual_summon_gold_percent`, default **50%**; choose **0%** for all white or **100%** for all gold).
3. Restart the game. Virtual Invaders can remain **Off**.

### Behavior & Scaling

- **Human Form Required:** Signs appear while in human form (use a Human Effigy if hollow). Touch a sign to preview the ally's gear and confirm to summon. Native summon restrictions still apply.
- **Gold Heir of the Sun Preservation:** White signs use native `role 1`; Gold signs remain on untouched native Heir of the Sun `role 3` (`ChrNetworkPhantomParam` row `3`, color `7`, 4000 s) even when Virtual Blue Sentinels are enabled, preserving the full phantom banner and native **Sunlight Medal** boss-clear reward (`ItemLot 10040`).
- **Four Progression Tiers:** 60 unique personas (15 per tier) scale HP across Early (`0.78×`), Mid (`1.15×`), Late (`1.75×`), and DLC (`2.15×`) maps using upgraded SotFS co-op human AI (`810024` / `810004`). Names and loadouts reshuffle on map load while existing signs retain their characters.
- **Coverage:** Targets **108 sites** (70 bonfire sites + 38 type-1 fog gates) across **19 maps** (`m10_10`, `m10_14`, `m10_15`, `m10_16`, `m10_17`, `m10_18`, `m10_19`, `m10_23`, `m10_25`, `m10_27`, `m10_31`, `m10_32`, `m20_10`, `m20_11`, `m20_21`, `m20_24`, `m50_35`, `m50_36`, `m50_37`). Placement at untested sites remains a **hypothesis** pending in-zone verification.

---

## Virtual Blue Sentinels

Automatic Blue Sentinel defenders arrive to protect you during hostile invasions across all 15 Virtual Invaders areas.

### How to Enable

1. Enable **Virtual Online** and **Virtual Invaders** (`25%–100%`).
2. Set **Virtual Blue Sentinels** (`virtual_blue_sentinels`):
   - **Always** (`1`) — Defenders can assist regardless of your covenant.
   - **Way of Blue** (`2`) — Requires Way of Blue membership when the invasion begins (matching original DS2).
   - **Off** (`0`) — Disables automatic defenders.
3. Set **Sentinel summon chance** (`virtual_blue_sentinels_percent`) to **25%, 50%, 75%, or 100%** and restart. This roll is independent of invasion frequency (e.g., 50% invaders × 50% sentinels ≈ 25% of map loads pass both).

### Behavior & Rules

- **Arrival & Departure:** If a qualifying red invader is still active after **8 seconds**, a per-area HP-scaled defender spawns via private generator `9999` (`role 4` blue-tinted, leaving `role 3` untouched for Gold Sunbros) with upgraded SotFS co-op human AI (`810024` / `810004`) and a randomized archetype loadout. Once the invader is defeated or leaves, the surviving defender automatically returns home.
- **Faithful Covenant Filtering:** Matching original DS2 rules, Way of Blue defenders respond only to **Dark Spirit** (`role 8`) and **Brotherhood of Blood Aura** (`role 10`) invasions—never to voluntary duelists (`role 7`/`13`), Blue Sentinel Arbiters (`role 6`), Bell Keepers (`role 11`), or Rat King guardians (`role 12`).

---

## Virtual Duel Signs

Place optional hostile PvP summon signs near bonfires for on-demand 1v1 duels with native covenant rewards.

### How to Enable

1. Enable **Virtual Online** in **Gameplay**.
2. Set **Virtual Duel Signs** (`virtual_duel_signs`) to **Red Signs**, **Dragon Eye**, or **Both**, then restart. Virtual Invaders can remain **Off**.

### Behavior & Placement

- **Sign Types:**
  - **Red Sign Soapstone** (`role 7`, `"Touch Summon Sign"`): Summons a crimson Dark Spirit duelist. Defeating them drops **Token of Spite + Cracked Red Eye Orb** (`ItemLot 84700000`).
  - **Dragon Eye** (`role 13`, `"Touch dragon remnants"`): Summons a Dragon Spirit duelist. Defeating them drops a **Dragon Scale** (`ItemLot 99991000`).
- **Placement:** Placed along each bonfire's approach arc at **`+65°` (Red)** and **`-65°` (Dragon)** at **`1.85 m`** across **20 supported maps** (all 19 co-op maps plus **Undead Purgatory** `m10_29`, the Brotherhood of Blood Arena HQ), staying clear of friendly co-op signs (`0°`, `1.7 m`). Placement at untested bonfire sites (including `m10_29`) remains a **hypothesis** pending playtesting.
- **Scaling & Roster:** 64 hostile PvP duelist personas (8 Red + 8 Dragon per tier across 4 progression tiers: `0.85×`, `1.25×`, `1.70×`, `2.15×` HP) running hostile PvP AI (`820024` / `820004`) with full native gear-preview confirmation dialogs.

---

## Virtual Covenants

Enable **Virtual Online** and turn on **Virtual Covenants** (`virtual_covenants = 1`) in **Gameplay**, then restart.

### Territory Guardians (Independent of Virtual Invaders)

Works even when **Virtual Invaders** is **Off**, using private cloned generators (`9994` / `9995`) without modifying stock encounters:

- **Bell Keepers (`role 11`):** Spawns randomized grey Bell Keeper spirits in **Belfry Luna** (`m10_16`) and **Belfry Sol** (`m10_19`). Drops **Titanite Chunk** plus a roll of Twinkling Titanite, Petrified Dragon Bone, or Titanite Slab (`ItemLot 99991002`).
- **Rat King Guardians (`role 12`):** Spawns randomized grey Rat King defenders in **Doors of Pharros** (`m10_33`) and **Grave of Saints** (`m10_34`). Drops **Rat Tail + Pharros' Lockstone** (`ItemLot 99991001`).

*(Territory guardian triggers are structurally verified in `ds2-invader-tests` and remain pending in-zone playtest captures.)*

### Invader Factions & Sin-Aware Arbiters (With Virtual Invaders Enabled)

When both **Virtual Covenants** and **Virtual Invaders** are active, the 15-map Virtual Invaders pool mixes three distinct invader factions whose weights adapt dynamically to your live in-game **Sin** level (`0x03B8` telemetry):

| Player Sin Level | Blue Sentinel Arbiter (`role 6`) | Brotherhood of Blood Aura (`role 10`) | Standard Dark Spirit (`role 8`) |
|---|---|---|---|
| **Innocent** (`sin = 0`) | 15% | 30% | 55% |
| **Sinner** (`sin = 1`) | 40% | 25% | 35% |
| **Wretch** (`sin >= 2`) | 60% | 20% | 20% |

- **Blue Sentinel Arbiters (`role 6`):** Blue invader spirits that do not trigger Way of Blue assistance; drop **Token of Fidelity + Cracked Blue Eye Orb** (`ItemLot 84710000`).
- **Brotherhood of Blood Aura (`role 10`):** Rank-2 neon-red aura invaders that *do* trigger Way of Blue defenders; drop **Token of Spite + Cracked Red Eye Orb** (`ItemLot 84700000`).
- **Standard Dark Spirits (`role 8`):** Drop **Human Effigy + Awestone** (`ItemLot 99991003`) when Virtual Covenants is enabled.

---

## Phantom Roles & Reward Drops

| Encounter | Phantom Role | Private Gen / Reg | Way of Blue Eligible? | Reward Drop (`ItemLotParam2_Chr`) |
|---|---|---|---|---|
| White Co-op Ally | `1` | `9800+` / `99999000+` (even) | — | Standard co-op |
| Gold Heir of the Sun | `3` (untouched) | `9800+` / `99999001+` (odd) | — | **Sunlight Medal** on boss clear (`10040`) |
| Virtual Blue Sentinel | `4` (blue tint) | `9999` / `99999999` | Defender | — |
| Blue Sentinel Arbiter | `6` | `9998` / `99999996` | No | **Token of Fidelity + Cracked Blue Eye Orb** (`84710000`) |
| Red Sign Duelist | `7` | `9850+` / `99999200+` (even) | No | **Token of Spite + Cracked Red Eye Orb** (`84700000`) |
| Standard Dark Spirit | `8` | `9998` / `99999998` | Yes | **Human Effigy + Awestone** (`99991003`, with Covenants) |
| Brotherhood of Blood Aura | `10` | `9998` / `99999997` | Yes | **Token of Spite + Cracked Red Eye Orb** (`84700000`) |
| Bell Keeper Guardian | `11` | `9994` / `99999994` | No | **Titanite Chunk** + rare upgrade stone (`99991002`) |
| Rat King Guardian | `12` | `9995` / `99999995` | No | **Rat Tail + Pharros' Lockstone** (`99991001`) |
| Dragon Eye Duelist | `13` | `9851+` / `99999201+` (odd) | No | **Dragon Scale** (`99991000`) |

---

## Persistence & Data Files

All local Virtual Online state lives in your user directory alongside saves and `ds2.ini`:

- `vonline_messages.bin` — Your written soapstone messages and appraisals.
- `vonline_ghosts.bin` — Recorded player ghost trails.
- `vonline_stains.bin` — Recorded bloodstain death replays.
- `vonline_world.bin` — Live player telemetry (`0x03B8`), local death count for the Majula obelisk, and Victors' Stone leaderboard registration.

---

## Troubleshooting & Platform Notes

- **Android AOT Bundle Upgrade:** Android users upgrading from an early `DS2AOT01` v1 build need to rebuild `game_aot.bin` once in the launcher so the v2 bridge hooks (`0x4ac040` / `0x4ac0b0` / `0x296420`) are present. All Wave 3 and Wave 4 features (Duel Signs, Covenants, World Services) reuse the v2 bridge with **zero rebuild required**.
- **Android Graphics Tip (Lost Bastille):** On Galaxy S23 Ultra (Android 15), the stock Adreno driver failed to create a graphics pipeline in The Lost Bastille, and Turnip T23 / R8 produced a black screen. Select **Turnip T30** in the launcher and restart the app if you encounter this.
- **Technical Deep Dives & References:**
  - FRPG2 multiplayer protocol reverse engineering: **[TLeonardUK/ds3os](https://github.com/TLeonardUK/ds3os)** (*Dark Souls - Open Server*, MIT)
  - Disassembly notes, PS4 FRPG2 wire schemas, and live hardware test logs: [docs/01-research.md](01-research.md#virtual-invaders)
  - Runtime architecture & in-memory overlay hooks: [docs/architecture.md](architecture.md#5-virtual-online-and-native-encounters)
  - Architectural decisions (`D12`–`D16`): [docs/decisions.md](decisions.md)
