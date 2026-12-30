# FSR-Vulkan in this port

AMD FSR 3.1 temporal upscaling as native Vulkan compute, for temporal anti-aliasing
(`gpu/shadps4/video_core/renderer_vulkan/vk_temporal.h`).

* Source: [FireBurn/FSR-Vulkan](https://github.com/FireBurn/FSR-Vulkan) at `c64f093` ("Validate finite FSR3 frame
  generation inputs"), the commit Supermedo's bloodborne_pc pins as its `gpu/third_party/fsr-vulkan` submodule.
  MIT (`LICENSE.txt`); the FidelityFX SDK subsets under `upstream/` keep AMD's MIT notices (`NOTICE.md`,
  `UPSTREAM.md`).
* Vendored: `CMakeLists.txt`, `cmake/`, `include/`, `src/`, `generated/`, `upstream/` and the notices. Left out:
  `tests/`, `tools/`, `examples/` and the device profile JSON. The FSR 4 provider is not built
  (`FFX_VK_PORTABLE_BUILD_FSR4_V07_VULKAN=OFF`); this tree has no FSR 4 model data either way.
* Local change: `upstream/ffx-1.1.4/sdk/src/backends/vk/ffx_vk.cpp` includes `<mutex>` (libc++ does not include it
  transitively; Supermedo's patch `0002`). The MSVC-only CRT names the SDK uses come from
  `gpu/shim/ffx_mingw_compat.h`, force-included by `gpu/CMakeLists.txt`.
