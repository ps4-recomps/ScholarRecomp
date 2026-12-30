// SPDX-License-Identifier: GPL-2.0-or-later
// Graphics options as d3.ini stores them, shared by the in-game menu, the window and the renderer.
#pragma once

#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace DcpGraphics {

enum DisplayMode : int { Windowed = 0, Borderless = 1, DisplayModeCount };
inline constexpr std::array<std::string_view, DisplayModeCount> DisplayModeKeys = {"windowed", "borderless"};
inline constexpr std::array<const char*, DisplayModeCount> DisplayModeNames = {"Windowed", "Borderless Fullscreen"};

enum SceneResolutionPreset : int {
    Scene1080p = 0,
    Scene900p = 1,
    Scene720p = 2,
    Scene600p = 3,
    Scene540p = 4,
    SceneResolutionCount,
};
inline constexpr std::array<std::string_view, SceneResolutionCount> SceneResolutionKeys = {
    "1080p", "900p", "720p", "600p", "540p",
};
inline constexpr std::array<const char*, SceneResolutionCount> SceneResolutionNames = {
    "1080p (Native)", "900p (83%)", "720p (67%)", "600p (56%)", "540p (50%)",
};

enum ButtonPrompts : int {
    PromptsPlayStation = 0,
    PromptsXbox = 1,
    PromptsNintendo = 2,
    ButtonPromptsCount,
};
inline constexpr std::array<std::string_view, ButtonPromptsCount> ButtonPromptsKeys = {
    "playstation", "xbox", "nintendo",
};
inline constexpr std::array<const char*, ButtonPromptsCount> ButtonPromptsNames = {
    "PlayStation", "Xbox (A/B/X/Y)", "Nintendo (B/A/Y/X)",
};

enum Upscaler : int {
    UpscalerOff = 0,
    UpscalerFsr1 = 1,
    UpscalerGsr2 = 2,
    UpscalerFsr3 = 3,
    UpscalerCount,
};
inline constexpr std::array<std::string_view, UpscalerCount> UpscalerKeys = {
    "off", "fsr1", "gsr2", "fsr3",
};
inline constexpr std::array<const char*, UpscalerCount> UpscalerNames = {
    "Bilinear", "AMD FSR 1.0 (Spatial)", "Snapdragon GSR 2 (Temporal)", "AMD FSR 3.1 (Temporal)",
};

template <typename T, std::size_t N>
constexpr int IndexOf(const std::array<T, N>& values, const T& value, int fallback) {
    for (std::size_t i = 0; i < N; ++i) {
        if (values[i] == value) return int(i);
    }
    return fallback;
}

inline int ParseDisplayMode(std::string_view text) {
    return IndexOf(DisplayModeKeys, text, Windowed);
}
inline int ParseSceneResolution(std::string_view text) {
    const int by_name = IndexOf(SceneResolutionKeys, text, -1);
    if (by_name >= 0) return by_name;
    if (text.size() == 1 && text[0] >= '0' && text[0] <= '4') return text[0] - '0';
    return Scene1080p;
}
inline int ParseButtonPrompts(std::string_view text) {
    const int by_name = IndexOf(ButtonPromptsKeys, text, -1);
    if (by_name >= 0) return by_name;
    if (text.size() == 1 && text[0] >= '0' && text[0] <= '2') return text[0] - '0';
    return PromptsPlayStation;
}
inline int ParseUpscaler(std::string_view text) {
    const int by_name = IndexOf(UpscalerKeys, text, -1);
    if (by_name >= 0) return by_name;
    if (text.size() == 1 && text[0] >= '0' && text[0] <= '3') return text[0] - '0';
    return UpscalerOff;
}
/// RCAS strength in percent; invalid values fall back to 75.
inline int ParseRcasStrength(int value) {
    return value >= 0 && value <= 100 ? value : 75;
}
/// Forced anisotropic filtering: 0 is the game's own, else 2, 4, 8 or 16 times.
inline constexpr std::array<int, 5> Anisotropy = {0, 2, 4, 8, 16};
inline int ParseAnisotropy(int value) {
    return IndexOf(Anisotropy, value, -1) >= 0 ? value : 0;
}
/// Index of the device named `request` among `names` (an unusable device has an empty name); -1 for
/// Automatic, an empty request or a name that is not there.
inline int FindGpuByName(const std::vector<std::string>& names, std::string_view request) {
    if (request.empty() || request == "automatic") return -1;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (!names[i].empty() && names[i] == request) return int(i);
    }
    return -1;
}
/// FSR RCAS attenuation for a strength: 0 is the sharpest, 2 the softest.
inline float RcasAttenuation(int strength) {
    return 2.0f * (1.0f - float(ParseRcasStrength(strength)) / 100.0f);
}
/// Whether the FSR/RCAS pass runs: FSR 1 EASU or single-pass Linear+RCAS when upscaling,
/// and RCAS sharpening alone when the image and output are the same size.
inline bool FsrPassRuns(bool fsr1, bool rcas, int in_w, int in_h, int out_w, int out_h) {
    const bool upscale = in_w < out_w && in_h < out_h;
    const bool same = in_w == out_w && in_h == out_h;
    return (upscale && (fsr1 || rcas)) || (same && rcas);
}

} // namespace DcpGraphics
