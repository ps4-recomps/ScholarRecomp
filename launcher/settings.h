// The launcher's view of user\ds2.ini, the file the video core reads at start and its in-game menu writes.
// The video core reads it the same way (gpu/shim/dcp_settings.cpp); booleans are written as 1/0.
#pragma once

#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <string_view>

#include "dcp_launcher.h"
#include "trg/settings.h"

namespace dcp {

inline constexpr char kShowLauncherKey[] = "show_launcher";
inline constexpr char kDisplayModeKey[] = "display_mode";
inline constexpr char kWindowWidthKey[] = "window_width";
inline constexpr char kWindowHeightKey[] = "window_height";
inline constexpr char kMonitorKey[] = "monitor";
inline constexpr char kVSyncKey[] = "vsync";
inline constexpr char kUpscaleKey[] = "fsr1";
inline constexpr char kUpscalerKey[] = "upscaler";
inline constexpr char kSharpenKey[] = "rcas";
inline constexpr char kSharpenStrengthKey[] = "rcas_strength";
inline constexpr char kSceneResolutionKey[] = "scene_resolution";
inline constexpr char kRenderResolutionKey[] = "render_resolution";
inline constexpr char kNativeResolution[] = "native";
inline constexpr char kAspectRatioKey[] = "aspect_ratio";
inline constexpr char kDefaultAspectRatio[] = "16:9";
inline constexpr char kGraphicsCardKey[] = "graphics_card";
inline constexpr char kAutomaticGpu[] = "automatic";
inline constexpr char kAntiAliasingKey[] = "smaa";
inline constexpr char kAnisotropyKey[] = "anisotropy";
inline constexpr char kFrameRateCapKey[] = "frame_rate_cap";
inline constexpr char kButtonPromptsKey[] = "button_prompts";
inline constexpr char kMouseMoveKey[] = "mouse_move";
inline constexpr char kTextLanguageKey[] = "text_language";
inline constexpr char kShowFpsTitleKey[] = "show_fps_title";
inline constexpr char kShowResolutionTitleKey[] = "show_resolution_title";
inline constexpr char kShowFrameCounterKey[] = "show_fps";
inline constexpr char kVirtualOnlineKey[] = "virtual_online";
inline constexpr char kVirtualOnlineMessagesKey[] = "virtual_online_messages";
inline constexpr char kVirtualOnlineGhostsKey[] = "virtual_online_ghosts";
inline constexpr char kVirtualOnlineBloodstainsKey[] = "virtual_online_bloodstains";
inline constexpr char kInvaderChanceKey[] = "virtual_invaders_percent";
inline constexpr char kSignModeKey[] = "virtual_summon_signs";
inline constexpr char kSignGoldKey[] = "virtual_summon_gold_percent";
inline constexpr char kSentinelModeKey[] = "virtual_blue_sentinels";
inline constexpr char kSentinelChanceKey[] = "virtual_blue_sentinels_percent";
inline constexpr char kDuelSignModeKey[] = "virtual_duel_signs";
inline constexpr char kCovenantsKey[] = "virtual_covenants";
inline constexpr char kLauncherXKey[] = "launcher_x";
inline constexpr char kLauncherYKey[] = "launcher_y";
inline constexpr char kLauncherWidthKey[] = "launcher_width";
inline constexpr char kLauncherHeightKey[] = "launcher_height";
inline constexpr char kLauncherMaximizedKey[] = "launcher_maximized";
inline constexpr char kLauncherFullscreenKey[] = "launcher_fullscreen";

inline constexpr int kDefaultWindowWidth = 1920;
inline constexpr int kDefaultWindowHeight = 1080;

struct TextLanguage {
    std::string_view key;
    std::string_view name;
    int ps4_id;
    std::string_view locale;  // folder under font/<locale>/
};

// The languages Dark Souls II: Scholar of the First Sin carries under font/, in launcher order.
inline constexpr TextLanguage kTextLanguages[] = {
    {"english", "English", 1, "english"},       {"french", "French", 2, "french"},
    {"german", "German", 4, "germany"},         {"italian", "Italian", 5, "italian"},
    {"spanish", "Spanish", 3, "spanish"},       {"polish", "Polish", 16, "polish"},
    {"portuguese", "Portuguese", 17, "portuguese"}, {"russian", "Russian", 8, "russian"},
    {"japanese", "Japanese", 0, "japanese"},    {"korean", "Korean", 9, "korean"},
    {"chinese", "Chinese", 10, "chinese"},
};

// The system language the game is told for a text_language value; English when the value is not listed.
int TextLanguageId(std::string_view key);

// The game folder has the language's archives (CPKs/<locale>_*.cpk).
bool LanguageInstalled(const std::filesystem::path& app0, const TextLanguage& language);

using Values = std::map<std::string, std::string, std::less<>>;

struct ManagedSetting {
    std::string_view key;
    std::string_view default_value;
};

// Every setting the launcher stores, with the value the game uses when the file does not set it.
std::span<const ManagedSetting> ManagedSettings();

// The launcher window's own placement, kept apart from the game's window settings and from Reset.
bool IsLauncherPlacementSetting(std::string_view key);

// False for a value the game would not accept for the key (it uses the default then, and so does the launcher).
bool IsValidSetting(std::string_view key, std::string_view value);

// Pending launcher edits over the saved values. Nothing is written until Save() or SaveNow(); lines of the file
// the launcher does not manage (the in-game menu's keys, comments) are kept as they are.
class LauncherSettings final : public trg::SettingsStore {
public:
    explicit LauncherSettings(std::filesystem::path file);

    std::string Get(std::string_view key, std::string_view def = {}) const override;
    void Set(std::string_view key, std::string value) override;
    bool Save() override;
    void ResetToDefaults() override;

    // Writes some settings now and leaves the other pending edits pending.
    bool SaveNow(const Values& values);

    const std::filesystem::path& file() const { return file_; }

private:
    bool WriteFile(const Values& changes);

    std::filesystem::path file_;
    Values saved_;
    Values pending_;
};

// The launcher opens when the game files are not ready, or when the setting is On or Shift is held, unless it was
// skipped once. A game that is not ready always shows it: it is where the files are installed.
bool LauncherWanted(bool game_ready, bool show_setting, bool shift_held, bool skip_once);

} // namespace dcp
