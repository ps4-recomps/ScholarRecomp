// SPDX-License-Identifier: GPL-2.0-or-later
// Embedded desktop window icon (256x256 primary + 64x64 alternate) applied via SDL_SetWindowIcon.

#include "dcp_app_icon.h"

#ifndef __ANDROID__
#include <SDL3/SDL.h>
#include "dcp_png.h"

#if defined(DCP_APP_ICON_256_PATH) && defined(DCP_APP_ICON_64_PATH)
#ifdef _WIN32
asm(".section .rdata,\"dr\"\n"
    ".balign 16\n"
    ".global dcp_app_icon_256_png\n"
    "dcp_app_icon_256_png:\n"
    ".incbin \"" DCP_APP_ICON_256_PATH "\"\n"
    ".global dcp_app_icon_256_png_end\n"
    "dcp_app_icon_256_png_end:\n"
    ".balign 16\n"
    ".global dcp_app_icon_64_png\n"
    "dcp_app_icon_64_png:\n"
    ".incbin \"" DCP_APP_ICON_64_PATH "\"\n"
    ".global dcp_app_icon_64_png_end\n"
    "dcp_app_icon_64_png_end:\n"
    ".text\n");
#elif defined(__APPLE__)
asm(".section __TEXT,__const\n"
    ".balign 16\n"
    ".private_extern _dcp_app_icon_256_png\n"
    ".globl _dcp_app_icon_256_png\n"
    "_dcp_app_icon_256_png:\n"
    ".incbin \"" DCP_APP_ICON_256_PATH "\"\n"
    ".private_extern _dcp_app_icon_256_png_end\n"
    ".globl _dcp_app_icon_256_png_end\n"
    "_dcp_app_icon_256_png_end:\n"
    ".balign 16\n"
    ".private_extern _dcp_app_icon_64_png\n"
    ".globl _dcp_app_icon_64_png\n"
    "_dcp_app_icon_64_png:\n"
    ".incbin \"" DCP_APP_ICON_64_PATH "\"\n"
    ".private_extern _dcp_app_icon_64_png_end\n"
    ".globl _dcp_app_icon_64_png_end\n"
    "_dcp_app_icon_64_png_end:\n"
    ".text\n");
#else
asm(".section .rodata\n"
    ".balign 16\n"
    ".hidden dcp_app_icon_256_png\n"
    ".global dcp_app_icon_256_png\n"
    "dcp_app_icon_256_png:\n"
    ".incbin \"" DCP_APP_ICON_256_PATH "\"\n"
    ".hidden dcp_app_icon_256_png_end\n"
    ".global dcp_app_icon_256_png_end\n"
    "dcp_app_icon_256_png_end:\n"
    ".balign 16\n"
    ".hidden dcp_app_icon_64_png\n"
    ".global dcp_app_icon_64_png\n"
    "dcp_app_icon_64_png:\n"
    ".incbin \"" DCP_APP_ICON_64_PATH "\"\n"
    ".hidden dcp_app_icon_64_png_end\n"
    ".global dcp_app_icon_64_png_end\n"
    "dcp_app_icon_64_png_end:\n"
    ".previous\n");
#endif
extern "C" const unsigned char dcp_app_icon_256_png[];
extern "C" const unsigned char dcp_app_icon_256_png_end[];
extern "C" const unsigned char dcp_app_icon_64_png[];
extern "C" const unsigned char dcp_app_icon_64_png_end[];
#endif

namespace dcp {

void ApplyWindowIcon(SDL_Window* window) {
    if (!window) {
        return;
    }
#if defined(DCP_APP_ICON_256_PATH) && defined(DCP_APP_ICON_64_PATH)
    DcpPng::Image img256;
    const size_t size256 = static_cast<size_t>(dcp_app_icon_256_png_end - dcp_app_icon_256_png);
    if (!DcpPng::DecodeRgba(dcp_app_icon_256_png, size256, img256)) {
        return;
    }
    SDL_Surface* primary = SDL_CreateSurfaceFrom(
        img256.width, img256.height, SDL_PIXELFORMAT_RGBA32, img256.rgba.data(), img256.width * 4);
    if (!primary) {
        return;
    }
    DcpPng::Image img64;
    const size_t size64 = static_cast<size_t>(dcp_app_icon_64_png_end - dcp_app_icon_64_png);
    if (DcpPng::DecodeRgba(dcp_app_icon_64_png, size64, img64)) {
        if (SDL_Surface* alt = SDL_CreateSurfaceFrom(
                img64.width, img64.height, SDL_PIXELFORMAT_RGBA32, img64.rgba.data(), img64.width * 4)) {
            SDL_AddSurfaceAlternateImage(primary, alt);
            SDL_DestroySurface(alt);
        }
    }
    SDL_SetWindowIcon(window, primary);
    SDL_DestroySurface(primary);
#endif
}

} // namespace dcp

#else

namespace dcp {

void ApplyWindowIcon(SDL_Window*) {}

} // namespace dcp

#endif
