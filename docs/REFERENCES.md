# References & Upstream Lineage

`ScholarRecomp` (Dark Souls II: Scholar of the First Sin PS4 `CUSA01589` v1.02 static recompilation & native port) is licensed under **GPL-2.0-or-later** (`LICENSE`) and builds on the following open-source projects:

| Project | License | What was used |
|---|---|---|
| **[shadPS4](https://github.com/shadps4-emu/shadPS4)** | GPL-2.0-or-later | Vendored Liverpool/Vulkan video core, GCN → SPIR-V shader recompiler, GnmDriver, VideoOut, and kernel equeue (`gpu/shadps4/`, see `gpu/VENDOR.txt`), plus the PS4 PKG/PFS extractor (`launcher/pkg_extract.cpp`, adapted to Windows CNG / OpenSSL / BoringSSL). |
| **[saulob/dragons-crown-pro-pc](https://github.com/saulob/dragons-crown-pro-pc)** | GPL-2.0-or-later | Native x86-64 PS4 loader (`src/loader.c`), Orbis HLE runtime modules (`src/runtime_*.c`), Vulkan shim & overlay (`gpu/shim/`), SDL3 + ImGui launcher core (`launcher/`), and Linux/Windows packaging layout. |
| **[TLeonardUK/ds3os](https://github.com/TLeonardUK/ds3os)** (*Dark Souls - Open Server*) | MIT | Reverse engineering of FromSoftware's FRPG2 Login/Auth/Game multiplayer protocol, protobuf definitions, RSA / AES-CWC-128 transport crypto, and UDP framing referenced by ScholarRecomp's clean-room C11 local Virtual Online server (`src/vonline_*.c`). |
| **Qualcomm Snapdragon GSR 2** | BSD-3-Clause | Temporal upscaling algorithm and 2-pass shaders adapted to pre-UI MRT fragment output for Adreno UBWC (`gpu/shadps4/video_core/renderer_vulkan/vk_ds2_gsr2.cpp`, `gsr2_*.comp`/`.frag`). |
| **AMD FidelityFX Super Resolution 1 / 3** | MIT | Spatial FSR 1.0 (`fsr.comp`, `fsr.frag`) and vendored FSR 3.1 Vulkan portable backend (`gpu/third_party/fsr-vulkan/`). |
| **FFmpeg** | LGPL-2.1-or-later | Optional native `libSceAvPlayer` MP4 video/audio decoding backend on Linux / Steam Deck and Windows (`src/runtime_avplayer.c`). |
| **Zydis / Zycore** | MIT | x86-64 instruction decoding for `ds2-recomp` static lifter (`recomp/`), in-process on-device Android builder (`launcher/aot_builder.cpp`), and red-zone rewriter. |
| **sirit / SPIRV-Headers / half / SMAA / VMA / magic_enum / miniz / LibAtrac9** | BSD-3 / MIT | SPIR-V emission, math/compression, ATRAC9 audio decoding (`third_party/LibAtrac9/`). |
| **SDL3 / Dear ImGui / FreeType / libpng / OpenSSL / BoringSSL / libadrenotools** | Zlib / MIT / FTL / Apache-2.0 | Cross-platform windowing, input, audio, UI, font rendering, crypto, and Android custom Mesa Turnip driver loading. |
