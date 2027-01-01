// SPDX-License-Identifier: GPL-2.0-or-later
// Sets the application window icon on desktop SDL3 windows (launcher and game windows).

#pragma once

struct SDL_Window;

namespace dcp {

/// Applies the embedded application icon to a desktop SDL window (no-op on Android).
void ApplyWindowIcon(SDL_Window* window);

} // namespace dcp
