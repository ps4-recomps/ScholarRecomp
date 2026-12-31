Dark Souls II: Scholar of the First Sin - Native Port (Linux / Steam Deck)
Version @VERSION@

Dark Souls II: Scholar of the First Sin (PS4 CUSA01589 v1.02), running natively
on Linux x86-64 and Steam Deck: the game's own code runs directly on the host
CPU with an Orbis system-library runtime, Vulkan 1.3 video core, and FFmpeg
cutscene decoder. This is a native build, not Wine or Proton.


NO GAME FILES ARE INCLUDED
--------------------------
You need your own legally obtained copy of Dark Souls II: Scholar of the First
Sin for PS4 (CUSA01589 base 1.00 + update 1.02 decrypted .pkg packages, or a
prepared app0/ folder from your own dump).


REQUIREMENTS
------------
- 64-bit Linux (x86-64) with glibc 2.31 or later and a Vulkan 1.3 loader
  (SteamOS / Steam Deck, Ubuntu 22.04+, Arch, Fedora, etc.)
- A GPU and driver with Vulkan 1.3, VK_EXT_robustness2, VK_KHR_push_descriptor,
  and VK_EXT_vertex_attribute_divisor (AMD RADV on the Steam Deck qualifies)
- FUSE 2 to launch an AppImage (SteamOS includes it). Without FUSE 2:
  ./DarkSouls2SotFS-*.AppImage --appimage-extract-and-run
- About 15 GB of free disk space next to the AppImage for the installed game
- All runtime libraries (SDL3, FFmpeg, FreeType, libpng, OpenSSL, etc.) are
  bundled inside the AppImage. GPU drivers and the Vulkan loader come from your
  system.


INSTALL
-------
1. Put the AppImage in a writable folder (it keeps game/, user/, and logs/ next
   to itself) and make it executable:

     chmod +x DarkSouls2SotFS-v@VERSION@-x86_64.AppImage

2. Run it (double-click, or from a terminal). The launcher opens.
3. On the Play page, click "Install game..." and select your PS4 base .pkg
   (and then the 1.02 update .pkg).
4. Once the Play page says "Ready to play", press PLAY.


STEAM DECK
----------
Desktop Mode: copy the AppImage to a folder such as ~/Games/DS2-SotFS, make it
executable, and run it once to install the game and configure graphics/controls.

Gaming Mode: in Desktop Mode open Steam -> "Add a Game" -> "Add a Non-Steam
Game...", browse to the AppImage ("All Files"), and add it. Launch it from
Gaming Mode (works at native 1280x800, 30 / 40 / 60 FPS with optional FSR 1.0
or Snapdragon GSR 2 upscaling).


PLAYING
-------
- F11 switches between Windowed and Borderless Fullscreen.
- Insert (or hold Select for 2s on a controller) opens the in-game settings overlay
  (resolution scale, FSR 1.0 / GSR 2 upscaling, 30/40/60 FPS cap, button
  prompts, FPS counter).
- Built-in Steam Deck controls and standard SDL gamepads work out of the box.
- Button prompts can be switched between PlayStation, Xbox, and Nintendo
  layouts at any time.
- To reopen the launcher after disabling "Show this launcher", pass --launcher
  (or hold Shift on X11 when starting).

VIRTUAL ONLINE AND VIRTUAL INVADERS
-----------------------------------
The game stays single-player. Virtual Online runs locally by default and
adds messages, ghosts and bloodstains. Choose Offline in Gameplay and
restart to disable these features. No internet connection is required.

Virtual Invaders is experimental and off by default. Back up your save
first. Native encounters can affect Forlorn progression. With Virtual
Online enabled, choose 25%, 50%, 75% or 100% in Gameplay and restart.

Each time a supported area reloads its event script, the game rolls for
one encounter with a randomized name and loadout. There are 15 supported
areas. Even at 100%, you must enter the selected zone and meet the game's
invasion conditions. Choose Off and restart to restore stock encounters.


WHERE THINGS ARE
----------------
- Game files:  the "game" folder next to the AppImage
- Logs:        the "logs" folder next to the AppImage
- Settings (ds2.ini), saves, trophies, and shader cache:
               the "user" folder next to the AppImage

If the AppImage's folder is read-only, files are stored in
$XDG_DATA_HOME/DarkSouls2SotFS (~/.local/share/DarkSouls2SotFS). Setting
DCP_PORTABLE_DIR overrides the storage folder explicitly.


LICENSE
-------
Original project code is licensed under the GNU General Public License v2.0 or
later (GPL-2.0-or-later). Third-party components keep their own licenses; see
usr/share/licenses/DarkSouls2SotFS/ inside the AppImage.

Game files are not included and are not covered by this project's license. This
project is not affiliated with or endorsed by FromSoftware, Bandai Namco, or
Sony Interactive Entertainment.
