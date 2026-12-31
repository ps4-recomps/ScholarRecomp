#include "dcp_launcher.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <cfloat>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <imgui.h>

#include "trg/headers.h"
#include "trg/launcher.h"
#include "trg/platform.h"

#include "aot_builder.h"
#include "controllers.h"
#include "dcp_accent.h"
#include "dcp_displays.h"
#include "dcp_resolution.h"
#include "game_files.h"
#include "game_install.h"
#include "host.h"
#include "options.h"
#include "package_browser.h"
#include "placement.h"
#include "play_gate.h"
#include "problem_dialog.h"
#include "settings.h"
#include "shift_key.h"
#ifndef __ANDROID__
#include "trophy_page.h"
#endif
#include "utf8.h"

#ifndef DCP_PORT_VERSION
#define DCP_PORT_VERSION "unknown"
#endif
#define DCP_TRG_LAUNCHER_VERSION "1.1.0"

namespace dcp {
namespace {

const ImVec4 kAccent = ImVec4(kAccentRed / 255.0f, kAccentGreen / 255.0f, kAccentBlue / 255.0f, 1.0f);
constexpr double kPlayFeedbackSeconds = 0.4;
constexpr char kPortTitle[] = "Dark Souls II: SotFS Recomp";
constexpr char kAnyController[] = "Next new controller";
constexpr char kPlayerControllerHelp[] =
    "Controller assignment. A controller used for the first time takes the first free slot and keeps it. Press a "
    "button on a controller to find it in the lists.";
std::string GameFilesHelp() {
    return "Select your own legally obtained Dark Souls II: Scholar of the First Sin PS4 package (.pkg). Supported: " +
           SupportedBuildsText() +
           ". The game is unpacked into the game folder next to the program (about 12 GB). No game files are included. "
           "Reinstalling keeps your saves and settings.";
}
#ifdef _WIN32
constexpr char kShowLauncherHelp[] = "Off starts the game directly. Hold Shift while starting to bring it back.";
#else
constexpr char kShowLauncherHelp[] =
    "Off starts the game directly. Hold Shift while starting, or start the program with --launcher, to bring it back.";
#endif
constexpr char kWindowSizeHelp[] =
    "The game window's size in pixels in Windowed mode. The picture keeps its shape: other window shapes get black bars.";
constexpr char kGraphicsCardHelp[] =
    "The graphics card the game runs on. Automatic prefers a discrete card. A card that is no longer there falls back "
    "to Automatic.";
constexpr char kMonitorHelp[] = "The display the game opens on.";
constexpr char kVSyncHelp[] = "On prevents tearing. Off allows it, for the lowest latency and G-Sync/FreeSync.";
constexpr char kUpscalerHelp[] =
    "Bilinear stretches directly; AMD FSR 1.0 sharpens spatially; Snapdragon GSR 2 uses temporal "
    "reprojection (keeping HUD at native 1080p).";
constexpr char kSceneResolutionHelp[] =
    "Internal 3D scene resolution (HUD always renders at crisp 1080p). 720p or 540p + FSR 1 / GSR 2 greatly boosts "
    "handheld performance.";
constexpr char kButtonPromptsHelp[] =
    "Controller button glyph style shown in menus and HUD (requires user/prompts/<layout>/ packs for Xbox/Nintendo).";
constexpr char kSharpenHelp[] = "Sharpens the final picture (AMD RCAS).";
constexpr char kAspectRatioHelp[] = "Sets the game's target rendering format and the Window size choices.";
constexpr char kAntiAliasingHelp[] =
    "SMAA smooths jagged edges on the finished picture, at a small cost in performance.";
constexpr char kAnisotropyHelp[] =
    "Sharper textures on floors and walls seen at an angle. Game uses the game's own filtering.";
constexpr char kFrameRateCapHelp[] =
    "30 FPS or 40 FPS (120 Hz displays) gives steady handheld pacing and thermals. 60 FPS is native. "
    "Change live any time via the in-game menu (Insert, or hold Select for 2s).";
constexpr char kTextLanguageHelp[] =
    "Language of the game's text and speech. Only the languages your package has are available; others show the "
    "game's own fallback.";
constexpr char kShowFpsTitleHelp[] = "Shows the frame rate in the window title: Dark Souls II | FPS: 60.00";
constexpr char kShowResolutionTitleHelp[] =
    "Shows the game's render resolution in the window title: Dark Souls II | 1920x1080";
constexpr char kFrameCounterHelp[] = "Shows the frame rate and frame time in a corner of the game.";
constexpr char kVirtualOnlineHelp[] =
    "Virtual Online runs a local in-process server (127.0.0.1 only, no internet) that populates the world with "
    "soapstone messages, player ghosts, and bloodstains. Choose Offline to start strictly offline as before.";

std::vector<std::string> ListGpuNames() {
#ifdef __ANDROID__
    return {};
#else
    char names[16][256] = {};
    const int count = dcp_gpu_names(names, 16);
    return {names, names + count};
#endif
}

trg::Fonts LoadLauncherFonts(float size) {
#ifdef __ANDROID__
    trg::Fonts f;
    f.size = size;
    auto try_font = [&](const char* path) -> ImFont* {
        FILE* fp = std::fopen(path, "rb");
        if (!fp) return nullptr;
        std::fclose(fp);
        return ImGui::GetIO().Fonts->AddFontFromFileTTF(path, size);
    };
    f.regular = try_font("/system/fonts/Roboto-Regular.ttf");
    f.semibold = try_font("/system/fonts/Roboto-Medium.ttf");
    f.bold = try_font("/system/fonts/Roboto-Bold.ttf");
    if (!f.regular) f.regular = try_font("/system/fonts/NotoSans-Regular.ttf");
    if (!f.regular) f.regular = ImGui::GetIO().Fonts->AddFontDefault();
    if (!f.bold) f.bold = f.regular;
    if (!f.semibold) f.semibold = f.bold;
    ImGui::GetIO().FontDefault = f.regular;
    return f;
#else
    return trg::LoadSystemFonts(size);
#endif
}

trg::Theme LauncherTheme() {
    trg::Theme theme = trg::Theme::Ember().WithAccent(kAccent);
    theme.warn = ImVec4(0.47f, 0.18f, 0.10f, 1.0f);
    theme.warn_dot = ImVec4(1.0f, 0.45f, 0.30f, 1.0f);
    return theme;
}

trg::HeaderPainter LauncherHeader() {
    return trg::headers::Gradient(IM_COL32(22, 16, 12, 255), IM_COL32(72, 46, 14, 255), IM_COL32(26, 16, 12, 255),
                                  IM_COL32(14, 12, 13, 255));
}

__attribute__((format(printf, 1, 2))) void Log(const char* format, ...) {
    std::printf("Launcher: ");
    va_list args;
    va_start(args, format);
    std::vprintf(format, args);
    va_end(args);
    std::printf("\n");
}

const char* StatusTitle(GameFileState state) {
    switch (state) {
    case GameFileState::kValid: return "Ready to play";
    case GameFileState::kMissing: return "Game files needed";
    case GameFileState::kDifferentVersion: return "Different version of Dark Souls II";
    case GameFileState::kReadError: return "Could not read the game files";
    }
    return "";
}

std::string StatusDetail(GameFileState state) {
    switch (state) {
    case GameFileState::kValid: return "";
    case GameFileState::kMissing: return "Install the game from your own .pkg file.";
    case GameFileState::kDifferentVersion: return "Install a supported build from your own .pkg file.";
    case GameFileState::kReadError: return "Check that the game folder can be read, then install again.";
    }
    return "";
}

GameCheck CheckAndLog(const GamePaths& paths) {
    const GameCheck check = CheckGameFiles(paths);
    Log("game files in %s: %s%s%s%s", Utf8(paths.app0).c_str(), StateName(check.state), check.detail.empty() ? "" : " (",
        check.detail.c_str(), check.detail.empty() ? "" : ")");
    if (check.build) {
        Log("build %s, regional archive %s", check.build->label,
            check.build->regional_archive ? check.build->regional_archive : "none");
    }
    if (!check.eboot_sha256.empty()) {
        Log("eboot.bin SHA-256 %s", check.eboot_sha256.c_str());
    }
    return check;
}

std::filesystem::path SettingsPath(const DcpLauncherConfig& config) {
    if (config.settings_file && *config.settings_file) {
        return PathFromUtf8(config.settings_file);
    }
    return PathFromUtf8(config.user_dir ? config.user_dir : "user") / "ds2.ini";
}

enum class Outcome { kRunning, kPlay, kQuit };

// The controllers connected while the launcher is open, for the Players rows: their keys (dcp_controller_key), names
// and when a button was last pressed on each, so a player can find theirs.
class ConnectedControllers {
public:
    struct Controller {
        SDL_JoystickID id = 0;
        SDL_Gamepad* gamepad = nullptr;
        std::string key;
        std::string name;
        int alike = 1;  // controllers with this key (two of a model without serials)
        double pressed = -1.0;
    };

    ~ConnectedControllers() { Close(); }

    void Refresh(double now) {
        int count = 0;
        SDL_JoystickID* ids = SDL_GetGamepads(&count);
        std::vector<Controller> kept;
        for (int i = 0; ids && i < count; ++i) {
            auto it = std::find_if(list_.begin(), list_.end(), [&](const Controller& c) { return c.id == ids[i]; });
            if (it != list_.end()) {
                kept.push_back(*it);
                it->gamepad = nullptr;
                continue;
            }
            Controller c;
            c.id = ids[i];
            c.gamepad = SDL_OpenGamepad(ids[i]);
            if (!c.gamepad) {
                continue;
            }
            char key[64];
            dcp_controller_key(c.gamepad, key, sizeof(key));
            c.key = key;
            c.name = SDL_GetGamepadName(c.gamepad) ? SDL_GetGamepadName(c.gamepad) : "Controller";
            kept.push_back(std::move(c));
        }
        SDL_free(ids);
        Close();  // the ones that went away
        list_ = std::move(kept);
        for (Controller& c : list_) {
            c.alike = static_cast<int>(
                std::count_if(list_.begin(), list_.end(), [&](const Controller& other) { return other.key == c.key; }));
            if (AnyInput(c.gamepad)) {
                c.pressed = now;
            }
        }
    }

    void Close() {
        for (Controller& c : list_) {
            if (c.gamepad) {
                SDL_CloseGamepad(c.gamepad);
            }
        }
        list_.clear();
    }

    const std::vector<Controller>& list() const { return list_; }

    const Controller* Find(std::string_view key) const {
        for (const Controller& c : list_) {
            if (!key.empty() && c.key == key) {
                return &c;
            }
        }
        return nullptr;
    }

private:
    static bool AnyInput(SDL_Gamepad* gamepad) {
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) {
            if (SDL_GetGamepadButton(gamepad, static_cast<SDL_GamepadButton>(b))) {
                return true;
            }
        }
        return SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000 ||
               SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000;
    }

    std::vector<Controller> list_;
};

class LauncherApp {
public:
    LauncherApp(const DcpLauncherConfig& config, LauncherSettings& settings, GamePaths paths, GameCheck check,
                AotCheck aot)
        : config_(config), settings_(settings), paths_(std::move(paths)), files_(check.state), build_(check.build),
          aot_(std::move(aot)) {}

    bool IsGameReady() const {
#ifdef DCP_AOT_DYNAMIC
        return aot_.state == AotState::kReady;
#else
        return files_ == GameFileState::kValid;
#endif
    }

    // Runs the launcher window until Play or Quit. False when no window could be opened.
    bool Run(Outcome& outcome) {
        HostOptions options;
        options.title = kGameTitle;
#ifndef __ANDROID__
        const WindowPlacement saved = ReadPlacement(settings_);
        if (PlacementIsSet(saved)) {
            options.restore = saved;
        }
#endif
        // DCP_LAUNCHER_SHOTS=<folder> (tests/launcher_shots.cpp): every page into the folder, hidden, then quit.
        const char* shots = std::getenv("DCP_LAUNCHER_SHOTS");
        options.hidden = shots != nullptr;
        if (!host_.Open(options)) {
            return false;
        }
        displays_ = ListDisplays();
        gpu_names_ = ListGpuNames();
        placement_ = PlacementTracker(host_.Restored());
        fonts_ = LoadLauncherFonts(18.0f);
#ifndef __ANDROID__
        trophy_page_ = std::make_unique<TrophyPage>(host_, UserDir());
#endif
        launcher_ = std::make_unique<trg::Launcher>(MakeConfig());
        Log("shown");

#ifdef DCP_AOT_DYNAMIC
        if (const char* ab = std::getenv("DCP_AUTO_BUILD"); ab && ab[0] == '1' && aot_.state == AotState::kNeedBuild) {
            StartAotBuild(/*auto_play=*/true);
        }
#endif

        outcome = Outcome::kRunning;
        while (outcome == Outcome::kRunning) {
            if (!host_.PumpEvents()) {
                outcome = Outcome::kQuit;
                break;
            }
            if (host_.Minimized()) {
                SDL_Delay(30);
                continue;
            }
            host_.BeginFrame();
            outcome = Frame();
            std::string shot;
            if (shots) {
                constexpr int kFramesPerPage = 8;
                const int page = frames_ / kFramesPerPage;
                if (page >= static_cast<int>(launcher_->config().pages.size())) {
                    outcome = Outcome::kQuit;
                } else if (frames_ % kFramesPerPage == 0) {
                    launcher_->GoToPage(page);
                } else if (frames_ % kFramesPerPage == kFramesPerPage - 1) {
                    shot = std::string(shots) + "/page_" + std::to_string(page) + "_" +
                           launcher_->config().pages[static_cast<size_t>(page)].name + ".png";
                }
                ++frames_;
            }
            host_.EndFrame(LauncherTheme().bg, shot.empty() ? nullptr : shot.c_str());
        }
#ifndef __ANDROID__
        SavePlacement(placement_.Flush());
#endif
        launcher_.reset();
#ifndef __ANDROID__
        trophy_page_.reset();
#endif
        controllers_.Close();
        host_.Close();
        Log(outcome == Outcome::kPlay ? "closed, starting the game" : "closed");
        return true;
    }

private:
    Outcome Frame() {
#ifndef __ANDROID__
        TrackPlacement();
#endif
        PollInstall();
        PollAotAndAndroid();
        if (play_.starting() && ImGui::GetTime() - play_started_ >= kPlayFeedbackSeconds) {
            return Outcome::kPlay;
        }
        ImGuiIO& io = ImGui::GetIO();
        if (play_.starting()) {
            io.ClearInputKeys();
            io.ClearInputMouse();
        }
        ImGui::BeginDisabled(play_.starting());
        const trg::Result result = launcher_->Frame();
        ImGui::EndDisabled();
        if (const std::optional<std::filesystem::path> picked = browser_.Draw(fonts_.regular, fonts_.size, LauncherTheme())) {
            StartInstall(Utf8(*picked));
        }
        if (play_.starting()) {
            DrawStartingMessage();
        }
        problem_.Draw(fonts_, LauncherTheme());
        switch (result) {
        case trg::Result::kPlay:
            RequestPlay();
            break;
        case trg::Result::kQuit:
            if (!play_.starting()) {
                return Outcome::kQuit;
            }
            break;
        case trg::Result::kNone:
            break;
        }
        return Outcome::kRunning;
    }

    bool Busy() const { return install_.running() || aot_task_.running(); }

    // PLAY saves the settings once here, then starts the transition. A failed save keeps the launcher open.
    void RequestPlay() {
        if (play_.starting()) {
            return;
        }
        Recheck();
#ifdef DCP_AOT_DYNAMIC
        if (aot_.state == AotState::kNeedBuild && !Busy()) {
            StartAotBuild(/*auto_play=*/true);
            return;
        }
#endif
        const bool ready = IsGameReady();
        if (ready && !GraphicsUsable()) {
            return;
        }
        switch (play_.Request(Busy(), ready, [this] { return launcher_->Save(); })) {
        case PlayRequest::kStarting:
            play_started_ = ImGui::GetTime();
            launcher_->SetStatus("", 0.0);
            Log("settings saved, starting the game");
            break;
        case PlayRequest::kFilesNotReady:
            launcher_->SetStatus("Game files are not ready. Install your PS4 .pkg first.", 6.0);
            break;
        case PlayRequest::kBusy:
            launcher_->SetStatus("Wait for the current task to finish.", 6.0);
            break;
        case PlayRequest::kSaveFailed:
            Log("could not save the settings");
            break;
        }
    }

    bool GraphicsUsable() {
        if (!config_.check_graphics) {
            return true;
        }
        char cause[320] = "", advice[320] = "";
        if (config_.check_graphics(cause, sizeof(cause), advice, sizeof(advice))) {
            return true;
        }
        problem_.Show(cause, advice);
        Log("graphics unavailable, staying open");
        return false;
    }

    std::filesystem::path DriverDir() const { return paths_.image_dir / "driver"; }

    void Recheck() {
#ifdef DCP_AOT_DYNAMIC
        aot_ = CheckAotInstall(paths_.app0, paths_.image_dir, DriverDir());
        files_ = (aot_.state == AotState::kReady) ? GameFileState::kValid : GameFileState::kMissing;
#else
        const GameCheck check = CheckAndLog(paths_);
        files_ = check.state;
        build_ = check.build;
#endif
    }

    void TrackPlacement() {
        const auto state = host_.State();
        if (!state) {
            return;
        }
        placement_.Observe(*state, host_.Fullscreen(), ImGui::GetTime());
        SavePlacement(placement_.TakeSettled(ImGui::GetTime()));
    }

    void SavePlacement(const std::optional<WindowPlacement>& placement) {
        if (placement && !settings_.SaveNow(PlacementValues(*placement))) {
            Log("could not save the launcher window placement");
        }
    }

    void DrawStartingMessage() {
        constexpr const char* kText = "Settings saved. Starting game...";
        ImGui::PushFont(fonts_.semibold, fonts_.size * 1.25f);
        const float size = ImGui::GetFontSize();
        const ImVec2 text_size = ImGui::CalcTextSize(kText);
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        const ImVec2 pos(viewport->Pos.x + (viewport->Size.x - text_size.x) * 0.5f,
                         viewport->Pos.y + (viewport->Size.y - text_size.y) * 0.5f);
        ImGui::GetForegroundDrawList()->AddText(ImGui::GetFont(), size, pos, ImGui::GetColorU32(kAccent), kText);
        ImGui::PopFont();
    }

    trg::LauncherConfig MakeConfig() {
        trg::LauncherConfig c;
        c.settings = &settings_;
        c.save_on_play = false;
        c.theme = LauncherTheme();
        c.fonts = fonts_;
        c.branding.title = "DARK SOULS II";
        c.branding.subtitle = "SCHOLAR OF THE FIRST SIN  \xC2\xB7  LAUNCHER";
        c.branding.subtitle_color = kAccent;
        c.branding.background = LauncherHeader();
        c.note = "Play applies the changes. Save keeps them without starting.";
#ifdef __ANDROID__
        c.hints = "A / Tap  Select        B / Back  Cancel        PLAY  Launch";
#endif
        for (const PageId page : kPageOrder) {
#ifdef __ANDROID__
            if (page == PageId::kDisplay || page == PageId::kTrophies) {
                continue;
            }
#endif
            c.pages.push_back(MakePage(page));
        }
        c.can_play = [this] {
            if (Busy()) {
                return trg::PlayCheck{false, "Wait for the current task to finish.", 0};
            }
#ifdef DCP_AOT_DYNAMIC
            if (aot_.state == AotState::kReady || aot_.state == AotState::kNeedBuild) {
                return trg::PlayCheck{};
            }
            return trg::PlayCheck{false, "Install your PS4 .pkg game files first on the Play page.", 0};
#else
            if (files_ == GameFileState::kValid) {
                return trg::PlayCheck{};
            }
            return trg::PlayCheck{false, "The game files are not ready: see the Play page.", 0};
#endif
        };
        return c;
    }

    trg::Page MakePage(PageId page) {
        const std::string name(PageName(page));
        switch (page) {
        case PageId::kPlay:
            return {name, "Install game files, build ARM64 code, and start playing.",
                    [this](trg::Ui& ui) { PagePlay(ui); }, [this] { return !IsGameReady(); }};
        case PageId::kDisplay:
            return {name, "Window, monitor, and desktop presentation.", [this](trg::Ui& ui) { PageDisplay(ui); },
                    nullptr};
        case PageId::kGraphics:
            return {name, "Resolution, upscaler (FSR 1 / GSR 2), sharpening, and frame cap.",
                    [this](trg::Ui& ui) { PageGraphics(ui); }, nullptr};
        case PageId::kGameplay:
            return {name, "Button prompts, game language, and frame counter.", [this](trg::Ui& ui) { PageGameplay(ui); },
                    nullptr};
        case PageId::kControls:
            return {name, "Controller and input layout.", [this](trg::Ui& ui) { PageControls(ui); }, nullptr};
        case PageId::kTrophies:
            return {name, "Your trophies on this device.", [this](trg::Ui& ui) { PageTrophies(ui); }, nullptr};
        case PageId::kAbout:
            return {name, "This port, and where your files and settings live.", [this](trg::Ui& ui) { PageAbout(ui); },
                    nullptr};
        }
        return {};
    }

    void StartAotBuild(bool auto_play) {
#ifdef DCP_AOT_DYNAMIC
        if (Busy()) return;
        install_failure_.clear();
        install_failure_text_.clear();
        aot_auto_play_ = auto_play;
        aot_task_err_ = std::make_shared<std::string>();
        aot_task_.Start("Preparing boot image...", [err_out = aot_task_err_, app0 = paths_.app0,
                                                    image_dir = paths_.image_dir](trg::Task& task) {
            *err_out = BuildAotBundle(app0, image_dir, [&](const std::string& stage, int64_t done, int64_t total) {
                task.SetLabel(stage);
                task.Progress(static_cast<long long>(done), static_cast<long long>(total));
                return !task.cancelled();
            });
            return *err_out;
        });
#else
        (void)auto_play;
#endif
    }

    void PollAotAndAndroid() {
#ifdef __ANDROID__
        if (!Busy()) {
            const int fd = AndroidPollPickedPkgFd();
            if (fd >= 0) {
                install_failure_.clear();
                install_failure_text_.clear();
                aot_auto_play_ = false;
                aot_task_err_ = std::make_shared<std::string>();
                aot_task_.Start("Opening PS4 package...", [err_out = aot_task_err_, fd, app0 = paths_.app0](trg::Task& task) {
                    *err_out = ExtractPkgFromFd(fd, app0, [&](const std::string& stage, int64_t done, int64_t total) {
                        task.SetLabel(stage);
                        task.Progress(static_cast<long long>(done), static_cast<long long>(total));
                        return !task.cancelled();
                    });
                    return *err_out;
                });
            }
            std::string drv_name, drv_err;
            if (AndroidPollPickedDriver(drv_name, drv_err)) {
                if (!drv_err.empty()) {
                    launcher_->SetStatus("Driver install failed: " + drv_err, 6.0);
                } else if (!drv_name.empty()) {
                    AndroidRefreshVulkanDriver();
                    Recheck();
                    launcher_->SetStatus("Installed Vulkan driver: " + drv_name, 5.0);
                }
            }
        }
#endif
        if (aot_task_.Finish() != trg::Task::State::kIdle) {
            const std::string err = aot_task_err_ ? *aot_task_err_ : std::string();
            const bool want_play = aot_auto_play_;
            aot_auto_play_ = false;
            Recheck();
            if (err.empty()) {
                launcher_->SetStatus("Done.", 4.0);
                if (want_play && IsGameReady()) {
                    RequestPlay();
                }
            } else {
                install_failure_ = "On-device operation failed";
                install_failure_text_ = err;
                launcher_->SetStatus(err, 8.0);
            }
        }
    }

    void PagePlay(trg::Ui& ui) {
#ifdef DCP_AOT_DYNAMIC
        const bool ready = aot_.state == AotState::kReady;
        const bool has_app0 = aot_.state != AotState::kNeedGameFiles;
        std::string title, detail;
        if (ready) {
            title = "Ready to play";
            if (!aot_.title_id.empty()) {
                title += " \xC2\xB7 " + aot_.title_id + (aot_.app_ver.empty() ? "" : (" v" + aot_.app_ver));
            }
            char buf[160];
            std::snprintf(buf, sizeof(buf), "Boot image %.1f MiB  \xC2\xB7  ARM64 bundle %.1f MiB  \xC2\xB7  %s",
                          double(aot_.boot_bytes) / 1048576.0, double(aot_.aot_bytes) / 1048576.0,
                          aot_.driver_name.empty() ? "System Adreno" : aot_.driver_name.c_str());
            detail = buf;
        } else if (has_app0) {
            title = "ARM64 build required";
            if (!aot_.title_id.empty()) {
                title += " \xC2\xB7 " + aot_.title_id + (aot_.app_ver.empty() ? "" : (" v" + aot_.app_ver));
            }
            detail = "Game data detected. Press Build ARM64 Game Code (or PLAY) to compile on-device (~5 s).";
        } else {
            title = "Game files needed";
            detail = "Install your own PS4 Dark Souls II .pkg (base 1.00 + update 1.02) or copy app0/.";
        }
        ui.StatusCard(ready ? trg::Status::kReady : trg::Status::kAttention, title.c_str(), detail.c_str());
#else
        const bool ready = files_ == GameFileState::kValid;
        const std::string dir = Utf8(paths_.app0);
        const std::string title = ready && build_ ? std::string(StatusTitle(files_)) + " \xC2\xB7 " + build_->label
                                                  : StatusTitle(files_);
        const std::string detail = ready ? dir : StatusDetail(files_);
        ui.StatusCard(ready ? trg::Status::kReady : trg::Status::kAttention, title.c_str(), detail.c_str());
#endif
        if (!install_failure_.empty()) {
            ui.Spacer(4);
            ImGui::PushStyleColor(ImGuiCol_Text, ui.theme().warn_dot);
            ImGui::TextUnformatted(install_failure_.c_str());
            ImGui::PopStyleColor();
            ui.Help(install_failure_text_.c_str());
            ui.Spacer(4);
        }

        if (aot_task_.running()) {
            ui.Row("Progress", "Working on-device; please wait.");
            ui.TaskProgress(aot_task_);
        } else {
            const std::string files_help = GameFilesHelp();
            ui.Row("PS4 package (.pkg)", files_help.c_str());
            if (!ui.TaskProgress(install_)) {
#ifdef __ANDROID__
                const bool clicked = ready ? ImGui::Button("Install / Update .PKG...", ImVec2(-FLT_MIN, 0))
                                           : ui.AccentButton("Install PS4 .PKG (Base / Patch)...");
                if (clicked) {
                    AndroidRequestPickPkg();
                }
#else
                const bool clicked = ready ? ImGui::Button("Reinstall game...", ImVec2(-FLT_MIN, 0))
                                           : ui.AccentButton("Install game...");
                if (clicked) {
                    BrowseAndInstall();
                }
#endif
            }
#ifdef DCP_AOT_DYNAMIC
            ui.Row("ARM64 code bundle", "Compiles eboot.bin + PRXs directly into game_aot.bin on this device (~5 s).");
            ImGui::BeginDisabled(aot_.state == AotState::kNeedGameFiles);
            const bool build_clicked = (aot_.state == AotState::kNeedBuild)
                                           ? ui.AccentButton("Build ARM64 Game Code")
                                           : ImGui::Button("Rebuild ARM64 Game Code", ImVec2(-FLT_MIN, 0));
            ImGui::EndDisabled();
            if (build_clicked) {
                StartAotBuild(/*auto_play=*/false);
            }
#endif
#ifdef __ANDROID__
            const std::string drv_help =
                "Optional custom Mesa Turnip driver (.zip or .so). Active: " +
                (aot_.driver_name.empty() ? std::string("System Adreno") : aot_.driver_name);
            ui.Row("Vulkan driver", drv_help.c_str());
            if (ImGui::Button("Install Turnip Driver (.zip / .so)...", ImVec2(-FLT_MIN, 0))) {
                AndroidRequestPickDriver();
            }
#endif
        }
#ifdef __ANDROID__
        ui.Toggle("Show launcher on startup",
                  "Off boots straight into Dark Souls II once built. Turn On to open this launcher every time.",
                  kShowLauncherKey, false, "Off", "On");
#else
        ui.Toggle("Show this launcher", kShowLauncherHelp, kShowLauncherKey, true, "Off", "On");
        ui.Toggle("Online mode", kVirtualOnlineHelp, kVirtualOnlineKey, true, "Offline", "Virtual Online");
#endif
        ui.EndRows();
    }

    // The desktop's chooser (Windows' own, zenity or kdialog) unless there is none or DCP_FILE_CHOOSER=builtin.
    static bool UseBuiltInChooser() {
#ifdef _WIN32
        return false;
#else
        const std::string_view preference = FileChooserPreference();
        if (preference != "") {
            return preference == "builtin";
        }
        return std::system("command -v zenity >/dev/null 2>&1 || command -v kdialog >/dev/null 2>&1") != 0;
#endif
    }

    void BrowseAndInstall() {
        if (install_.running() || browser_.active()) {
            return;
        }
        if (UseBuiltInChooser()) {
            browser_.Open(paths_.app0.parent_path().parent_path().parent_path());
            return;
        }
        StartInstall(trg::BrowseForFile("Select your Dark Souls II: SotFS PS4 package", {{"PS4 packages (*.pkg)", "*.pkg"}}));
    }

    void StartInstall(const std::string& picked) {
        if (picked.empty()) {
            return;
        }
        install_failure_.clear();
        install_failure_text_.clear();
        outcome_ = std::make_shared<InstallResult>();
        const bool started = install_.Start(
            "Checking the package...",
            [outcome = outcome_, source = PathFromUtf8(picked), roots = RootsOf(paths_),
             replace = files_ == GameFileState::kValid](trg::Task& task) {
                InstallHooks hooks;
                hooks.replace_active = replace;
                hooks.phase = [&task](const char* text) {
                    task.SetLabel(text);
                    task.Progress(0, 0);
                };
                hooks.progress = [&task](uint64_t done, uint64_t total) {
                    task.Progress(static_cast<long long>(done), static_cast<long long>(total));
                    return !task.cancelled();
                };
                *outcome = InstallGame(source, roots, hooks);
                return outcome->ok() ? std::string() : std::string(DescribeInstall(outcome->status).title);
            });
        if (started) {
            Log("installing the game from %s", picked.c_str());
        }
    }

    // Runs every frame so a finished install is picked up whichever page is open.
    void PollInstall() {
        if (install_.Finish() == trg::Task::State::kIdle) {
            return;
        }
        const std::shared_ptr<InstallResult> outcome = std::move(outcome_);
        if (!outcome) {
            return;
        }
        const InstallMessage message = DescribeInstall(outcome->status);
        if (outcome->ok()) {
            if (outcome->status == InstallStatus::kUpToDate) {
                Log("game already up to date: %s", outcome->detail.c_str());
            } else if (outcome->status == InstallStatus::kActivated) {
                Log("game activated: %s", outcome->build->label);
            } else {
                Log("game installed: %zu files (%zu linked), %llu bytes", outcome->files, outcome->linked,
                    static_cast<unsigned long long>(outcome->bytes));
            }
            paths_ = ActiveBuildPaths(RootsOf(paths_));
            Recheck();
#ifndef __ANDROID__
            if (trophy_page_) {
                trophy_page_->Invalidate();
            }
#endif
            launcher_->SetStatus(std::string(message.title) + ". " + message.text, 6.0);
            return;
        }
        if (outcome->status == InstallStatus::kCancelled) {
            Log("game install cancelled");
            launcher_->SetStatus(std::string(message.title) + ". " + message.text, 6.0);
            return;
        }
        Log("game install failed: %s (%s)", message.title.c_str(), outcome->detail.c_str());
        install_failure_ = message.title;
        install_failure_text_ = message.text;
        launcher_->SetStatus(std::string("Install failed: ") + install_failure_, 8.0);
    }

    const Display* SelectedDisplay() const { return DisplayForSetting(displays_, settings_.GetInt(kMonitorKey, 1)); }

    void PageDisplay(trg::Ui& ui) {
        ui.Choice("Display mode", "Borderless Fullscreen fills the monitor. F11 switches while playing.", kDisplayModeKey,
                  "windowed", {{"windowed", "Windowed"}, {"borderless", "Borderless Fullscreen"}}, 2);
        const DcpAspectRatio& previous_aspect = SavedAspectRatio();
        ui.Row("Window size", kWindowSizeHelp);
        WindowSizeCombo();
        ui.Row("Monitor", kMonitorHelp);
        MonitorCombo();
        std::vector<trg::Option> aspects;
        for (const DcpAspectRatio& aspect : dcp_aspect_ratios) {
            aspects.push_back({aspect.key, aspect.name});
        }
        ui.Combo("Aspect Ratio", kAspectRatioHelp, kAspectRatioKey, kDefaultAspectRatio, aspects);
        if (&SavedAspectRatio() != &previous_aspect) {
            const int height = settings_.GetInt(kWindowHeightKey, kDefaultWindowHeight);
            settings_.SetInt(kWindowWidthKey, WindowSizeOf(height, SavedAspectRatio()).width);
        }
        ui.Row("Graphics card", kGraphicsCardHelp);
        GraphicsCardCombo();
        ui.Toggle("VSync", kVSyncHelp, kVSyncKey, true, "Off", "On");
        ui.EndRows();
    }

    const DcpAspectRatio& SavedAspectRatio() const {
        return dcp_aspect_ratios[dcp_aspect_index(settings_.Get(kAspectRatioKey, kDefaultAspectRatio).c_str())];
    }

    void WindowSizeCombo() {
        int width = settings_.GetInt(kWindowWidthKey, kDefaultWindowWidth);
        int height = settings_.GetInt(kWindowHeightKey, kDefaultWindowHeight);
        if (width <= 0 || height <= 0) {
            width = kDefaultWindowWidth;
            height = kDefaultWindowHeight;
        }
        const WindowSize current{width, height};
        const Display* display = SelectedDisplay();
        if (ImGui::BeginCombo("##window_size", WindowSizeLabel(current).c_str())) {
            for (const WindowSize size : WindowSizesFor(SavedAspectRatio())) {
                const bool selected = size == current;
                if (!selected && display && !WindowSizeFits(size, *display)) {
                    continue;
                }
                if (ImGui::Selectable(WindowSizeLabel(size).c_str(), selected) && !selected) {
                    settings_.SetInt(kWindowWidthKey, size.width);
                    settings_.SetInt(kWindowHeightKey, size.height);
                }
            }
            ImGui::EndCombo();
        }
    }

    void GraphicsCardCombo() {
        const std::string current = settings_.Get(kGraphicsCardKey, kAutomaticGpu);
        const bool listed = current == kAutomaticGpu ||
                            std::find(gpu_names_.begin(), gpu_names_.end(), current) != gpu_names_.end();
        const std::string shown = current == kAutomaticGpu ? "Automatic" : listed ? current : current + " (not available)";
        if (ImGui::BeginCombo("##graphics_card", shown.c_str())) {
            if (ImGui::Selectable("Automatic", current == kAutomaticGpu) && current != kAutomaticGpu) {
                settings_.Set(kGraphicsCardKey, kAutomaticGpu);
            }
            for (const std::string& name : gpu_names_) {
                if (ImGui::Selectable(name.c_str(), name == current) && name != current) {
                    settings_.Set(kGraphicsCardKey, name);
                }
            }
            ImGui::EndCombo();
        }
    }

    void MonitorCombo() {
        const int current = settings_.GetInt(kMonitorKey, 1);
        if (ImGui::BeginCombo("##monitor", MonitorLabel(current, displays_).c_str())) {
            for (int i = 1; i <= static_cast<int>(displays_.size()); ++i) {
                if (ImGui::Selectable(MonitorLabel(i, displays_).c_str(), i == current) && i != current) {
                    settings_.SetInt(kMonitorKey, i);
                }
            }
            ImGui::EndCombo();
        }
    }

    void PageGraphics(trg::Ui& ui) {
        ui.Combo("Scene resolution", kSceneResolutionHelp, kSceneResolutionKey, "1080p",
                 {{"1080p", "1080p (1920 \xC3\x97 1080)"},
                  {"900p", "900p (1600 \xC3\x97 900)"},
                  {"720p", "720p (1280 \xC3\x97 720)"},
                  {"600p", "600p (1068 \xC3\x97 600)"},
                  {"540p", "540p (960 \xC3\x97 540)"}});
        // Keep legacy fsr1 key in sync with the 3-way upscaler setting.
        if (settings_.Get(kUpscalerKey, "off") == "off" && settings_.GetBool(kUpscaleKey, false)) {
            settings_.Set(kUpscalerKey, "fsr1");
        }
        if (ui.Choice("Upscaler", kUpscalerHelp, kUpscalerKey, "off",
                      {{"off", "Bilinear"}, {"fsr1", "FSR 1.0"}, {"gsr2", "GSR 2"}, {"fsr3", "FSR 3.1"}}, 4)) {
            settings_.Set(kUpscaleKey, settings_.Get(kUpscalerKey, "off") == "fsr1" ? "1" : "0");
        }
        ui.Toggle("Sharpening (RCAS)", kSharpenHelp, kSharpenKey, true, "Off", "On");
        ImGui::BeginDisabled(!settings_.GetBool(kSharpenKey, true));
        ui.SliderInt("Sharpening strength", "How strong the sharpening is.", kSharpenStrengthKey, 75, 0, 100, "%d%%", 5);
        ImGui::EndDisabled();
        ui.Choice("Frame rate cap", kFrameRateCapHelp, kFrameRateCapKey, "0",
                  {{"30", "30"}, {"40", "40"}, {"0", "60"}, {"120", "120"}}, 4);
#ifdef __ANDROID__
        ui.Toggle("VSync", kVSyncHelp, kVSyncKey, true, "Off", "On");
#endif
        ui.Combo("Texture filtering", kAnisotropyHelp, kAnisotropyKey, "0",
                 {{"0", "Game"}, {"2", "2x"}, {"4", "4x"}, {"8", "8x"}, {"16", "16x"}});
#ifndef __ANDROID__
        ui.Toggle("Anti-aliasing", kAntiAliasingHelp, kAntiAliasingKey, false, "Off", "SMAA");
#endif
        ui.EndRows();
    }

    void PageGameplay(trg::Ui& ui) {
        ui.Choice("Button prompts", kButtonPromptsHelp, kButtonPromptsKey, "ps4",
                  {{"ps4", "PlayStation"}, {"xbox", "Xbox"}, {"nintendo", "Nintendo"}}, 3);
        std::vector<trg::Option> languages;
        const bool known = IsGameReady();
        for (const TextLanguage& language : kTextLanguages) {
            std::string name(language.name);
            if (known && !LanguageInstalled(paths_.app0, language)) {
                name += " (not in this package)";
            }
            languages.push_back({std::string(language.key), name});
        }
        ui.Combo("Menu & Subtitles", kTextLanguageHelp, kTextLanguageKey, kTextLanguages[0].key.data(), languages);
        ui.Toggle("Frame counter", kFrameCounterHelp, kShowFrameCounterKey, false, "Hidden", "Shown");
        ui.Toggle("Online mode", kVirtualOnlineHelp, kVirtualOnlineKey, true, "Offline", "Virtual Online");
        ui.Toggle("Soapstone messages", "Populate areas with curated and player-written soapstone messages.",
                  kVirtualOnlineMessagesKey, true, "Off", "On");
        ui.Toggle("Player ghosts", "Populate areas with ambient white-phantom player ghosts.",
                  kVirtualOnlineGhostsKey, true, "Off", "On");
        ui.Toggle("Bloodstains", "Populate areas with bloodstains and red death-replay phantoms.",
                  kVirtualOnlineBloodstainsKey, true, "Off", "On");
        ui.Choice("Virtual Invaders", "Requires Virtual Online. Chance to arm a private red invader per supported map load. "
                  "Enter the selected zone to trigger it. Leaves stock Forlorn progression untouched. Off disables virtual invaders.",
                  kInvaderChanceKey, "0", {{"0", "Off"}, {"25", "25%"}, {"50", "50%"}, {"75", "75%"}, {"100", "100%"}}, 5);
        ui.Choice("Virtual Summon Signs", "Adds friendly summon signs in human form. Requires Virtual Online and a restart.",
                  kSignModeKey, "0", {{"0", "Off"}, {"1", "Bonfires"}, {"2", "Boss gates"}, {"3", "Both"}}, 4);
        ui.Choice("Gold phantom chance", "Other virtual signs summon white phantoms. Restart to apply.",
                  kSignGoldKey, "50", {{"0", "0%"}, {"25", "25%"}, {"50", "50%"}, {"75", "75%"}, {"100", "100%"}}, 5);
        ui.Choice("Virtual Blue Sentinels", "Requires Virtual Invaders. Summon a defender for any covenant or only while in Way of Blue.",
                  kSentinelModeKey, "0", {{"0", "Off"}, {"1", "Always"}, {"2", "Way of Blue"}}, 3);
        ui.Choice("Sentinel summon chance", "Chance for a defender to assist during an eligible invasion.",
                  kSentinelChanceKey, "100", {{"25", "25%"}, {"50", "50%"}, {"75", "75%"}, {"100", "100%"}}, 4);
        ui.Choice("Virtual Duel Signs", "Adds hostile Red Sign Soapstone and Dragon Eye duel signs near bonfires for 1v1 duels and covenant rewards (Token of Spite / Dragon Scale). Requires Virtual Online.",
                  kDuelSignModeKey, "0", {{"0", "Off"}, {"1", "Red Signs"}, {"2", "Dragon Eyes"}, {"3", "Both"}}, 4);
        ui.Toggle("Virtual Covenant Encounters", "Adds Blue Sentinel Arbiters and Brotherhood of Blood aura invaders to Virtual Invaders, plus Bell Keepers (Belfry Luna/Sol) and Rat King guardians (Doors of Pharros/Grave of Saints) with covenant reward drops. Requires Virtual Online.",
                  kCovenantsKey, false, "Off", "On");
#ifndef __ANDROID__
        ui.Toggle("Frame rate in title", kShowFpsTitleHelp, kShowFpsTitleKey, false, "Off", "On");
        ui.Toggle("Render resolution in title", kShowResolutionTitleHelp, kShowResolutionTitleKey, false, "Off", "On");
#endif
        ui.EndRows();
    }

    // The Players rows: which controller is which player. Changing one swaps with the player that had that
    // controller (AssignController).
    void PlayerRows(trg::Ui& ui) {
        const double now = ImGui::GetTime();
        controllers_.Refresh(now);
        PlayerControllers players;
        for (int i = 0; i < kMaxPlayers; ++i) {
            players[i] = settings_.Get(kPlayerControllerKeys[i]);
        }
        const auto label = [&](const ConnectedControllers::Controller& c) {
            std::string text = c.name;
            if (c.alike > 1) {
                text += " (" + std::to_string(c.alike) + " alike)";
            }
            if (c.pressed >= 0.0 && now - c.pressed < 1.0) {
                text += "  \xE2\x97\x8F pressed";
            }
            return text;
        };
        for (int i = 0; i < kMaxPlayers; ++i) {
            const std::string row = "Player " + std::to_string(i + 1);
            ui.Row(row.c_str());
            const std::string_view key = ControllerKey(players[i]);
            const ConnectedControllers::Controller* current = controllers_.Find(key);
            std::string preview = kAnyController;
            if (current) {
                preview = label(*current);
            } else if (!key.empty()) {
                preview = std::string(ControllerName(players[i])) + " (not connected)";
            }
            std::optional<std::string> chosen;
            ImGui::PushID(i);
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##controller", preview.c_str(), ImGuiComboFlags_HeightLarge)) {
                if (ImGui::Selectable(kAnyController, key.empty()) && !key.empty()) {
                    chosen = std::string();
                }
                std::vector<std::string> shown;
                for (const ConnectedControllers::Controller& c : controllers_.list()) {
                    if (std::find(shown.begin(), shown.end(), c.key) != shown.end()) {
                        continue;
                    }
                    shown.push_back(c.key);
                    std::string text = label(c);
                    for (int other = 0; other < kMaxPlayers; ++other) {
                        if (other != i && ControllerKey(players[other]) == c.key) {
                            text += "  (now player " + std::to_string(other + 1) + ")";
                        }
                    }
                    const bool on = c.key == key;
                    ImGui::PushID(c.key.c_str());
                    if (ImGui::Selectable(text.c_str(), on) && !on) {
                        chosen = c.key + " " + c.name;
                    }
                    ImGui::PopID();
                }
                if (!key.empty() && !current) {
                    ImGui::Selectable(preview.c_str(), true);
                }
                ImGui::EndCombo();
            }
            ImGui::PopID();
            if (chosen) {
                AssignController(players, i, *chosen);
                for (int p = 0; p < kMaxPlayers; ++p) {
                    if (settings_.Get(kPlayerControllerKeys[p]) != players[p]) {  // only the players that changed
                        settings_.Set(kPlayerControllerKeys[p], players[p]);
                    }
                }
            }
        }
        std::string waiting;
        for (const ConnectedControllers::Controller& c : controllers_.list()) {
            const bool assigned = std::any_of(players.begin(), players.end(),
                                              [&](const std::string& p) { return ControllerKey(p) == c.key; });
            if (!assigned && waiting.find(c.name) == std::string::npos) {
                waiting += (waiting.empty() ? "" : ", ") + label(c);
            }
        }
        if (!waiting.empty()) {
            ui.Info("Not assigned", (waiting + ": takes the first free player when the game starts").c_str());
        }
        if (controllers_.list().empty()) {
            ui.Info("Connected", "No controller found. Turn one on to assign it here.");
        }
    }

    void PageControls(trg::Ui& ui) {
        ui.Info("Controller", "Automatic: built-in handheld, Xbox, Nintendo, and PlayStation controllers work directly.");
        ui.Info("In-game menu", "Hold Select for 2s (or press Insert on keyboard) during gameplay to tweak resolution, upscaler, and FPS live.");
#ifndef __ANDROID__
        ui.Info("Window mode", "F11 switches Windowed and Borderless Fullscreen.");
        ui.Heading("Players");
        ui.Paragraph(kPlayerControllerHelp);
        PlayerRows(ui);
        if (ui.Section("Keyboard keys", false)) {
            for (const KeyBinding& binding : KeyboardBindings()) {
                ui.Info(binding.action, binding.keys);
            }
        }
#endif
    }

    std::filesystem::path UserDir() const { return PathFromUtf8(config_.user_dir ? config_.user_dir : "user"); }

    void PageTrophies(trg::Ui& ui) {
#ifndef __ANDROID__
        trophy_page_->SetGame(files_ == GameFileState::kValid ? paths_.app0 : std::filesystem::path());
        trophy_page_->Draw(ui);
#else
        (void)ui;
#endif
    }

    void PageAbout(trg::Ui& ui) {
        ui.Paragraph("Dark Souls II: Scholar of the First Sin (PS4 edition) static recompilation & native port. "
                     "No game files are included; the game builds and runs locally from the user's own copy.");
        ui.Spacer(4);
        std::error_code ec;
#ifndef __ANDROID__
        if (std::filesystem::is_directory(paths_.app0, ec)) {
            ui.FolderRow("Game files", "Where the prepared game is read from.", "Open game folder", Utf8(paths_.app0));
        }
        const std::filesystem::path user = PathFromUtf8(config_.user_dir ? config_.user_dir : "user");
        std::filesystem::create_directories(user, ec);
        ui.FolderRow("Saves and settings", "Settings, saves and caches.", "Open user folder", Utf8(user));
        if (config_.logs_dir && *config_.logs_dir && std::filesystem::is_directory(PathFromUtf8(config_.logs_dir), ec)) {
            ui.FolderRow("Logs", "One numbered log per run.", "Open logs folder", config_.logs_dir);
        }
        if (ui.ButtonRow("Settings file", "Launcher choices stored as plain text.", "Show settings file") &&
            launcher_->Save()) {
            trg::OpenInFileManager(Utf8(std::filesystem::exists(settings_.file(), ec) ? settings_.file() : user));
        }
#else
        ui.Info("Storage folder", Utf8(paths_.image_dir).c_str());
#endif
        if (ui.ConfirmRow("Reset settings", "Put all launcher and graphics settings back to their defaults.",
                          "Reset all settings", "Put every setting back to its default?", "Reset")) {
            settings_.ResetToDefaults();
            launcher_->SetStatus("Settings reset to defaults. Save or press Play to keep them.", 6.0);
            Log("settings reset to defaults (pending)");
        }
        ui.Info("Port version", DCP_PORT_VERSION);
#ifdef DCP_AOT_DYNAMIC
        const std::string game = aot_.title_id.empty()
                                     ? std::string("Not installed")
                                     : (aot_.title_id + (aot_.app_ver.empty() ? "" : (" v" + aot_.app_ver)));
#else
        const std::string game = InstalledGameName(files_, build_);
#endif
        ui.Info("Game", game.c_str());
        ui.Info("Renderer", "Vulkan");
#if defined(__ANDROID__)
        ui.Info("Platform", "Android ARM64 (AOT)");
#elif defined(__APPLE__)
        ui.Info("Platform", "macOS Apple Silicon (AOT)");
#elif defined(_WIN32)
        ui.Info("Platform", "Windows x64");
#else
        ui.Info("Platform", "Linux x86-64");
#endif
        char libraries[96];
        std::snprintf(libraries, sizeof(libraries), "SDL %d.%d.%d  \xC2\xB7  Dear ImGui %s  \xC2\xB7  TRG Launcher %s",
                      SDL_VERSIONNUM_MAJOR(SDL_GetVersion()), SDL_VERSIONNUM_MINOR(SDL_GetVersion()),
                      SDL_VERSIONNUM_MICRO(SDL_GetVersion()), IMGUI_VERSION, DCP_TRG_LAUNCHER_VERSION);
        ui.Info("Libraries", libraries);
    }

    const DcpLauncherConfig& config_;
    LauncherSettings& settings_;
    GamePaths paths_;
    GameFileState files_;
    const GameBuild* build_ = nullptr;
    AotCheck aot_;
    LauncherHost host_;
    ConnectedControllers controllers_;
    std::vector<Display> displays_;
    std::vector<std::string> gpu_names_;
    trg::Fonts fonts_;
    std::unique_ptr<trg::Launcher> launcher_;
#ifndef __ANDROID__
    std::unique_ptr<TrophyPage> trophy_page_;
#endif
    PlayGate play_;
    ProblemDialog problem_;
    PlacementTracker placement_;
    int frames_ = 0;
    double play_started_ = 0.0;
    std::shared_ptr<InstallResult> outcome_;
    trg::Task install_;
    trg::Task aot_task_;
    std::shared_ptr<std::string> aot_task_err_;
    bool aot_auto_play_ = false;
    PackageBrowser browser_;
    std::string install_failure_;
    std::string install_failure_text_;
};

// Play without the launcher on screen: the same check, explained in a window of its own.
DcpLauncherResult PlayOrExplain(const DcpLauncherConfig& config) {
    char cause[320] = "", advice[320] = "";
    if (!config.check_graphics || config.check_graphics(cause, sizeof(cause), advice, sizeof(advice))) {
        return DCP_LAUNCHER_PLAY;
    }
    LauncherHost host;
    HostOptions options;
    options.title = kPortTitle;
    options.width = 640;
    options.height = 300;
    options.min_width = 360;
    options.min_height = 220;
    if (!host.Open(options)) {
        std::fprintf(stderr, "Graphics: %s %s\n", cause, advice);
        return DCP_LAUNCHER_BLOCKED;
    }
    const trg::Fonts fonts = LoadLauncherFonts(18.0f);
    const trg::Theme theme = LauncherTheme();
    ProblemDialog dialog;
    dialog.Show(cause, advice);
    while (dialog.open() && host.PumpEvents()) {
        if (host.Minimized()) {
            SDL_Delay(30);
            continue;
        }
        host.BeginFrame();
        dialog.Draw(fonts, theme);
        host.EndFrame(theme.bg);
    }
    return DCP_LAUNCHER_BLOCKED;
}

} // namespace
} // namespace dcp

extern "C" DcpLauncherResult dcp_launcher_run(const DcpLauncherConfig* config) {
    using namespace dcp;
    const GamePaths paths{PathFromUtf8(config->app0 ? config->app0 : ""), PathFromUtf8(config->image_dir ? config->image_dir : "")};
    LauncherSettings settings(SettingsPath(*config));
#ifdef DCP_AOT_DYNAMIC
    const AotCheck aot = CheckAotInstall(paths.app0, paths.image_dir, paths.image_dir / "driver");
    GameCheck check;
    check.state = (aot.state == AotState::kReady) ? GameFileState::kValid : GameFileState::kMissing;
    const bool ready = (aot.state == AotState::kReady);
    const bool show_setting = settings.GetBool(kShowLauncherKey, false);
#else
    const AotCheck aot{};
    const GameCheck check = CheckAndLog(paths);
    const bool ready = check.state == GameFileState::kValid;
    const bool show_setting = settings.GetBool(kShowLauncherKey, true);
#endif
    const bool shift = ShiftHeldAtStart() || config->force_show != 0;
    if (!LauncherWanted(ready, show_setting, shift, config->skip_once != 0)) {
        Log("skipped (show_launcher %s%s)", show_setting ? "on" : "off", config->skip_once ? ", skip requested" : "");
        return PlayOrExplain(*config);
    }
    Log("settings file %s", Utf8(settings.file()).c_str());
    Log("opening: %s%s%s", ready ? "game ready" : "game files not ready", show_setting ? ", show_launcher on" : "",
        shift ? ", Shift held or --launcher" : "");

    LauncherApp app(*config, settings, paths, check, aot);
    Outcome outcome = Outcome::kRunning;
    if (!app.Run(outcome)) {
        std::fprintf(stderr, "Launcher: could not open its window; %s\n", ready ? "starting the game" : "game files are not ready");
        return ready ? PlayOrExplain(*config) : DCP_LAUNCHER_QUIT;
    }
    return outcome == Outcome::kPlay ? DCP_LAUNCHER_PLAY : DCP_LAUNCHER_QUIT;
}
