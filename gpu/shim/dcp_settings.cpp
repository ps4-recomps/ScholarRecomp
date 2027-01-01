// SPDX-License-Identifier: GPL-2.0-or-later
#include "dcp_settings.h"
#include "dcp_graphics.h"

#include <algorithm>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace DcpSettings {

namespace {

std::filesystem::path file_path;
std::mutex file_mutex; // the menu (present thread) and F11 (window thread) both write
std::mutex pause_mutex;
std::condition_variable pause_cv;
std::atomic<bool> game_paused{false};

constexpr const char* FileHeader[] = {
    "# Dark Souls II: Scholar of the First Sin user settings (the launcher and the in-game menu write this file).",
    "# Remove a line to use the default.",
};

std::filesystem::path PathFromUtf8(const std::string& text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

std::string Utf8(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return {text.begin(), text.end()};
}

std::string Trim(const std::string& text) {
    const size_t first = text.find_first_not_of(" \t\r\n");
    return first == std::string::npos ? std::string{}
                                      : text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

int ParseInt(const std::string& value, int fallback) {
    char* end = nullptr;
    const long number = std::strtol(value.c_str(), &end, 10);
    return end == value.c_str() ? fallback : int(std::clamp<long>(number, INT_MIN, INT_MAX));
}

void Set(Values& v, const std::string& key, const std::string& value) {
    if (key == "show_fps") {
        v.show_fps = ParseBool(value, v.show_fps);
    } else if (key == "overlay_scale") {
        v.overlay_scale = std::clamp(ParseInt(value, 100), 50, 300);
    } else if (key == "overlay_corner") {
        const int corner = ParseInt(value, 1);
        v.overlay_corner = corner >= 0 && corner <= 3 ? corner : 1;
    } else if (key == "menu_tab") {
        const int tab = ParseInt(value, 0);
        v.menu_tab = tab >= 0 && tab <= 1 ? tab : 0;
    } else if (key == "display_mode") {
        v.display_mode = DcpGraphics::ParseDisplayMode(value);
    } else if (key == "vsync") {
        v.vsync = ParseBool(value, v.vsync);
    } else if (key == "fsr1") {
        v.fsr1 = ParseBool(value, v.fsr1);
        if (v.upscaler == DcpGraphics::UpscalerOff && v.fsr1) {
            v.upscaler = DcpGraphics::UpscalerFsr1;
        }
    } else if (key == "upscaler") {
        v.upscaler = DcpGraphics::ParseUpscaler(value);
        v.fsr1 = (v.upscaler == DcpGraphics::UpscalerFsr1);
    } else if (key == "rcas") {
        v.rcas = ParseBool(value, v.rcas);
    } else if (key == "rcas_strength") {
        v.rcas_strength = DcpGraphics::ParseRcasStrength(ParseInt(value, -1));
    } else if (key == "scene_resolution") {
        v.scene_resolution = DcpGraphics::ParseSceneResolution(value);
    } else if (key == "smaa") {
        v.smaa = ParseBool(value, v.smaa);
    } else if (key == "graphics_card") {
        v.graphics_card = value == "automatic" ? std::string() : value;
    } else if (key == "anisotropy") {
        v.anisotropy = DcpGraphics::ParseAnisotropy(ParseInt(value, 0));
    } else if (key == "frame_rate_cap") {
        const int cap = ParseInt(value, 0);
        v.frame_rate_cap = (cap == 30 || cap == 40 || cap == 120) ? cap : 0;
    } else if (key == "button_prompts") {
        v.button_prompts = DcpGraphics::ParseButtonPrompts(value);
    } else if (key == "mouse_move") {
        v.mouse_move = ParseBool(value, v.mouse_move);
    } else if (key == "virtual_online") {
        v.virtual_online = ParseBool(value, v.virtual_online);
    } else if (key == "virtual_online_messages") {
        v.virtual_online_messages = ParseBool(value, v.virtual_online_messages);
    } else if (key == "virtual_online_ghosts") {
        v.virtual_online_ghosts = ParseBool(value, v.virtual_online_ghosts);
    } else if (key == "virtual_online_bloodstains") {
        v.virtual_online_bloodstains = ParseBool(value, v.virtual_online_bloodstains);
    } else if (key == "virtual_invaders_percent") {
        const int percent = ParseInt(value, 0);
        v.virtual_invaders_percent = percent >= 0 && percent <= 100 && percent % 25 == 0 ? percent : 0;
    } else if (key == "virtual_summon_signs") {
        const int mode = ParseInt(value, 0);
        v.sign_mode = mode >= 0 && mode <= 3 ? mode : 0;
    } else if (key == "virtual_summon_gold_percent") {
        const int chance = ParseInt(value, 50);
        v.sign_gold = chance >= 0 && chance <= 100 && chance % 25 == 0 ? chance : 50;
    } else if (key == "virtual_blue_sentinels") {
        const int mode = ParseInt(value, 0);
        v.sentinel_mode = mode == 1 || mode == 2 ? mode : 0;
    } else if (key == "virtual_blue_sentinels_percent") {
        const int chance = ParseInt(value, 100);
        v.sentinel_percent = chance >= 25 && chance <= 100 && chance % 25 == 0 ? chance : 100;
    } else if (key == "virtual_duel_signs") {
        const int mode = ParseInt(value, 0);
        v.duel_sign_mode = mode >= 0 && mode <= 3 ? mode : 0;
    } else if (key == "virtual_covenants") {
        v.virtual_covenants = ParseBool(value, v.virtual_covenants);
    } else if (key == "window_width") {
        v.requested_width = std::clamp(ParseInt(value, 0), 0, 16384);
    } else if (key == "window_height") {
        v.requested_height = std::clamp(ParseInt(value, 0), 0, 16384);
    } else if (key == "monitor") {
        v.monitor = std::max(ParseInt(value, 1), 1);
    } else if (key == "show_fps_title") {
        v.show_fps_title = ParseBool(value, v.show_fps_title);
    } else if (key == "show_resolution_title") {
        v.show_resolution_title = ParseBool(value, v.show_resolution_title);
    }
}

using Entries = std::vector<std::pair<std::string, std::string>>;

// Every line holding one of `entries` is rewritten in place and missing ones are appended; all other lines stay.
bool WriteEntries(const Entries& entries) {
    std::scoped_lock lock{file_mutex};
    if (file_path.empty()) {
        return false;
    }
    std::vector<std::string> lines;
    if (std::ifstream in{file_path}) {
        for (std::string line; std::getline(in, line);) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            lines.push_back(std::move(line));
        }
    } else {
        lines.assign(std::begin(FileHeader), std::end(FileHeader));
    }
    std::vector<bool> written(entries.size(), false);
    for (std::string& line : lines) {
        std::string key, value;
        if (!ParseLine(line, key, value)) {
            continue;
        }
        for (size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].first == key) {
                line = key + " = " + entries[i].second;
                written[i] = true;
            }
        }
    }
    bool header = false;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (written[i]) {
            continue;
        }
        if (!header) {
            if (!lines.empty() && !Trim(lines.back()).empty()) {
                lines.emplace_back();
            }
            lines.emplace_back("# Set from the in-game menu");
            header = true;
        }
        lines.push_back(entries[i].first + " = " + entries[i].second);
    }
    std::error_code ec;
    if (file_path.has_parent_path()) {
        std::filesystem::create_directories(file_path.parent_path(), ec);
    }
    std::filesystem::path temporary = file_path;
    temporary += ".tmp";
    {
        std::ofstream out{temporary, std::ios::binary | std::ios::trunc};
        for (const std::string& line : lines) {
            out << line << '\n';
        }
        if (!out.flush()) {
            std::printf("Settings: cannot write %s\n", Utf8(file_path).c_str());
            return false;
        }
    }
    std::filesystem::rename(temporary, file_path, ec);
    if (ec) {
        std::printf("Settings: cannot replace %s: %s\n", Utf8(file_path).c_str(), ec.message().c_str());
        std::filesystem::remove(temporary, ec);
        return false;
    }
    return true;
}

std::string DisplayModeKey() {
    return std::string(DcpGraphics::DisplayModeKeys[std::clamp(Get().display_mode.load(), 0,
                                                               int(DcpGraphics::DisplayModeCount) - 1)]);
}

std::string SceneResolutionKey() {
    return std::string(DcpGraphics::SceneResolutionKeys[std::clamp(
        Get().scene_resolution.load(), 0, int(DcpGraphics::SceneResolutionCount) - 1)]);
}

std::string ButtonPromptsKey() {
    return std::string(DcpGraphics::ButtonPromptsKeys[std::clamp(
        Get().button_prompts.load(), 0, int(DcpGraphics::ButtonPromptsCount) - 1)]);
}

std::string UpscalerKey() {
    return std::string(DcpGraphics::UpscalerKeys[std::clamp(
        Get().upscaler.load(), 0, int(DcpGraphics::UpscalerCount) - 1)]);
}

} // namespace

bool ParseLine(const std::string& line, std::string& key, std::string& value) {
    const std::string text = Trim(line);
    const size_t eq = text.find('=');
    if (text.empty() || text[0] == '#' || eq == std::string::npos) {
        return false;
    }
    key = Trim(text.substr(0, eq));
    if (key.empty() || key.find_first_of(" \t") != std::string::npos) {
        return false;
    }
    value = Trim(text.substr(eq + 1));
    if (const size_t comment = value.find(" #"); comment != std::string::npos) {
        value = Trim(value.substr(0, comment));
    }
    return true;
}

bool ParseBool(const std::string& value, bool fallback) {
    if (value == "1" || value == "on" || value == "yes" || value == "true") {
        return true;
    }
    if (value == "0" || value == "off" || value == "no" || value == "false") {
        return false;
    }
    return fallback;
}

Values& Get() {
    static Values values;
    return values;
}

bool Read(const std::string& path, Values& values) {
    std::ifstream in{PathFromUtf8(path)};
    if (!in) {
        return false;
    }
    for (std::string line; std::getline(in, line);) {
        std::string key, value;
        if (ParseLine(line, key, value)) {
            Set(values, key, value);
        }
    }
    return true;
}

void Load(const std::string& path) {
    auto& v = Get();
    {
        std::scoped_lock lock{file_mutex};
        file_path = PathFromUtf8(path);
    }
    if (!Read(path, v)) {
        std::printf("Settings: %s not found, using the defaults\n", path.c_str());
    } else {
        std::printf("Settings: %s\n", path.c_str());
    }
    if (const char* env = std::getenv("DCP_FPS_CAP"); env && *env) {
        const int cap = ParseInt(env, 0);
        v.frame_rate_cap = (cap == 30 || cap == 40 || cap == 120) ? cap : 0;
    }
    if (const char* env = std::getenv("DCP_FSR1"); env && *env) {
        v.fsr1 = ParseBool(env, v.fsr1);
        v.upscaler = v.fsr1 ? DcpGraphics::UpscalerFsr1 : DcpGraphics::UpscalerOff;
    }
    if (const char* env = std::getenv("DCP_UPSCALER"); env && *env) {
        v.upscaler = DcpGraphics::ParseUpscaler(env);
        v.fsr1 = (v.upscaler == DcpGraphics::UpscalerFsr1);
    }
    if (const char* env = std::getenv("DCP_GSR2"); env && *env) {
        if (ParseBool(env, false)) {
            v.upscaler = DcpGraphics::UpscalerGsr2;
            v.fsr1 = false;
        } else if (v.upscaler == DcpGraphics::UpscalerGsr2) {
            v.upscaler = DcpGraphics::UpscalerOff;
        }
    }
    if (const char* env = std::getenv("DCP_FSR3"); env && *env) {
        if (ParseBool(env, false)) {
            v.upscaler = DcpGraphics::UpscalerFsr3;
            v.fsr1 = false;
        } else if (v.upscaler == DcpGraphics::UpscalerFsr3) {
            v.upscaler = DcpGraphics::UpscalerOff;
        }
    }
    if (const char* env = std::getenv("DCP_RCAS"); env && *env) {
        v.rcas = ParseBool(env, v.rcas);
    }
    if (const char* env = std::getenv("DCP_BUTTON_PROMPTS"); env && *env) {
        v.button_prompts = DcpGraphics::ParseButtonPrompts(env);
    }
    if (const char* env = std::getenv("DCP_VIRTUAL_ONLINE"); env && *env) {
        v.virtual_online = ParseBool(env, v.virtual_online);
    }
    if (const char* env = std::getenv("DCP_VIRTUAL_DUEL_SIGNS"); env && *env) {
        const int mode = ParseInt(env, 0);
        v.duel_sign_mode = mode >= 0 && mode <= 3 ? mode : 0;
    }
    if (const char* env = std::getenv("DCP_VIRTUAL_COVENANTS"); env && *env) {
        v.virtual_covenants = ParseBool(env, v.virtual_covenants);
    }
    if (v.smaa) {
        std::printf("GPU: anti-aliasing SMAA\n");
    }
    if (v.anisotropy) {
        std::printf("GPU: texture filtering %dx\n", v.anisotropy.load());
    }
    if (v.scene_resolution) {
        std::printf("Settings: scene resolution %s\n", SceneResolutionKey().c_str());
    }
    if (v.frame_rate_cap) {
        std::printf("Settings: frame rate cap %d FPS\n", v.frame_rate_cap.load());
    }
    if (v.button_prompts) {
        std::printf("Settings: button prompts %s\n", ButtonPromptsKey().c_str());
    }
}

bool Save() {
    const auto& v = Get();
    const auto flag = [](bool value) { return std::string(value ? "1" : "0"); };
    return WriteEntries({
        {"display_mode", DisplayModeKey()},
        {"vsync", flag(v.vsync)},
        {"scene_resolution", SceneResolutionKey()},
        {"upscaler", UpscalerKey()},
        {"fsr1", flag(v.upscaler == DcpGraphics::UpscalerFsr1)},
        {"rcas", flag(v.rcas)},
        {"rcas_strength", std::to_string(v.rcas_strength.load())},
        {"frame_rate_cap", std::to_string(v.frame_rate_cap.load())},
        {"button_prompts", ButtonPromptsKey()},
        {"mouse_move", flag(v.mouse_move)},
        {"virtual_online", flag(v.virtual_online)},
        {"virtual_online_messages", flag(v.virtual_online_messages)},
        {"virtual_online_ghosts", flag(v.virtual_online_ghosts)},
        {"virtual_online_bloodstains", flag(v.virtual_online_bloodstains)},
        {"virtual_invaders_percent", std::to_string(v.virtual_invaders_percent.load())},
        {"virtual_summon_signs", std::to_string(v.sign_mode.load())},
        {"virtual_summon_gold_percent", std::to_string(v.sign_gold.load())},
        {"virtual_blue_sentinels", std::to_string(v.sentinel_mode.load())},
        {"virtual_blue_sentinels_percent", std::to_string(v.sentinel_percent.load())},
        {"virtual_duel_signs", std::to_string(v.duel_sign_mode.load())},
        {"virtual_covenants", flag(v.virtual_covenants)},
        {"show_fps", flag(v.show_fps)},
        {"overlay_scale", std::to_string(v.overlay_scale.load())},
        {"overlay_corner", std::to_string(v.overlay_corner.load())},
        {"menu_tab", std::to_string(v.menu_tab.load())},
    });
}

bool SaveDisplayMode() {
    return WriteEntries({{"display_mode", DisplayModeKey()}});
}

void Reload() {
    std::string path;
    {
        std::scoped_lock lock{file_mutex};
        if (file_path.empty()) return;
        path = Utf8(file_path);
    }
    Read(path, Get());
}

void SetPaused(bool paused) {
    {
        std::scoped_lock lock{pause_mutex};
        game_paused.store(paused, std::memory_order_release);
    }
    if (!paused) pause_cv.notify_all();
}

bool IsPaused() {
    return game_paused.load(std::memory_order_acquire);
}

} // namespace DcpSettings

void DcpWaitWhilePaused() {
    if (!DcpSettings::IsPaused()) return;
    std::unique_lock lock{DcpSettings::pause_mutex};
    DcpSettings::pause_cv.wait(lock, []() { return !DcpSettings::game_paused.load(std::memory_order_acquire); });
}

unsigned DcpVblankFrequency() { // declared in core/emulator_settings.h (the tests build this file without it)
    const int cap = DcpSettings::Get().frame_rate_cap.load(std::memory_order_relaxed);
    return (cap == 30 || cap == 40 || cap == 120) ? unsigned(cap) : 60u;
}
