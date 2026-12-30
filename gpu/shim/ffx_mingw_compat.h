// SPDX-License-Identifier: GPL-2.0-or-later
// dcp: force-included into the FidelityFX SDK 1.1.4 sources of gpu/third_party/fsr-vulkan for the MSYS2 CLANG64 build.
// They were written against MSVC's CRT and headers; the vendored portability header covers only non-Windows
// builds, and MinGW declares the secure CRT functions only with MINGW_HAS_SECURE_API (set by gpu/CMakeLists.txt).
#pragma once

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <new>
