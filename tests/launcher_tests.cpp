// Focused tests for the launcher's logic: game file validation, the settings file, the Play gate, the window
// placement and the Display options. They use synthetic files in a temporary folder; no window is opened.
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

#include "controllers.h"
#include "d3_publisher_files.h"
#include "dcp_launcher.h"
#include "dcp_graphics.h"
#include "dcp_png.h"
#include "dcp_settings.h"
#include "dcp_title.h"
#include "file_browser.h"
#include "game_files.h"
#include "game_install.h"
#include "options.h"
#include "paths.h"
#include "placement.h"
#include "play_gate.h"
#include "runtime_log.h"
#include "settings.h"
#include "utf8.h"

namespace fs = std::filesystem;
using namespace dcp;

unsigned DcpVblankFrequency(); // gpu/shim/dcp_settings.cpp

namespace {

int g_checks = 0;
int g_failures = 0;

void Check(bool condition, const char* what, int line) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::printf("FAIL line %d: %s\n", line, what);
    }
}
#define CHECK(condition) Check((condition), #condition, __LINE__)

std::string ReadAll(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

void WriteAll(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

// A param.sfo with the given string entries.
std::string MakeSfo(const std::vector<std::pair<std::string, std::string>>& items) {
    std::string keys, values;
    std::string entries;
    auto le16 = [](std::string& out, unsigned v) { out += char(v & 255); out += char(v >> 8 & 255); };
    auto le32 = [](std::string& out, unsigned v) {
        for (int i = 0; i < 4; ++i) out += char(v >> (8 * i) & 255);
    };
    for (const auto& [key, value] : items) {
        le16(entries, unsigned(keys.size()));
        le16(entries, 0x0204);
        le32(entries, unsigned(value.size() + 1));
        le32(entries, unsigned(value.size() + 1));
        le32(entries, unsigned(values.size()));
        keys += key + '\0';
        values += value + '\0';
    }
    while (keys.size() % 4) keys += '\0';
    std::string sfo(1, '\0');
    sfo += "PSF";
    le32(sfo, 0x101);
    le32(sfo, unsigned(20 + entries.size()));
    le32(sfo, unsigned(20 + entries.size() + keys.size()));
    le32(sfo, unsigned(items.size()));
    return sfo + entries + keys + values;
}

const GameBuild& kD3 = SupportedBuilds()[0];

// Render-size patch sites shaped like the ones DCP's builds had (`mov reg, imm32` holding 1920/1080 or 3840/2160):
// the patch mechanism is tested on these (Diablo III has only four sites).
constexpr DcpResolutionSite kSyntheticSites[] = {
    {0x1000, 1, {0xB8}, 1920, 0},       {0x1005, 1, {0xB9}, 1080, 1},       {0x1010, 2, {0x41, 0xB8}, 3840, 0},
    {0x1016, 2, {0x41, 0xB9}, 2160, 1}, {0x1020, 1, {0xBA}, 1920, 0},       {0x1025, 1, {0xBB}, 1080, 1},
    {0x1030, 2, {0x41, 0xBA}, 1920, 0}, {0x1036, 2, {0x41, 0xBB}, 1080, 1}, {0x1040, 1, {0xBE}, 3840, 0},
    {0x1045, 1, {0xBF}, 2160, 1},       {0x1050, 2, {0x41, 0xBE}, 1920, 0}, {0x1056, 2, {0x41, 0xBF}, 1080, 1},
};

// Synthetic builds for the mechanisms the Diablo III profile does not use: a base package with two updates laid over
// it, which need a regional archive and an update file of their own, and a second title with a regional archive.
// Their eboot hashes are placeholders; the fixtures put in the hash of their own synthetic eboot.
constexpr char kPlaceholderSha[] = "0000000000000000000000000000000000000000000000000000000000000000";
constexpr PackageLayer kBaseLayers[] = {{"01.00", "01.00", false}};
constexpr PackageLayer kUpdate102Layers[] = {{"01.00", "01.00", false}, {"01.02", "01.00", true}};
constexpr PackageLayer kUpdate103Layers[] = {{"01.00", "01.00", false}, {"01.03", "01.00", true}};
constexpr PackageLayer kRegionalLayers[] = {{"01.02", "01.00", false}};
constexpr const char* kUpdateFiles[] = {"sce_discmap_patch.plt"};
constexpr GameBuild kSyntheticBuilds[] = {
    {"CUSA99001", "XX0000-CUSA99001_00-SYNTHETICBASE000", "1.00", "CUSA99001-1.00", kPlaceholderSha, nullptr, {},
     "CUSA99001 1.00 Testland", "Testland", kBaseLayers, kSyntheticSites},
    {"CUSA99001", "XX0000-CUSA99001_00-SYNTHETICBASE000", "1.02", "CUSA99001-1.02", kPlaceholderSha, "CPKs/Patch.cpk",
     kUpdateFiles, "CUSA99001 1.02 Testland", "Testland", kUpdate102Layers, kSyntheticSites},
    {"CUSA99001", "XX0000-CUSA99001_00-SYNTHETICBASE000", "1.03", "CUSA99001-1.03", kPlaceholderSha, "CPKs/Patch.cpk",
     kUpdateFiles, "CUSA99001 1.03 Testland", "Testland", kUpdate103Layers, kSyntheticSites},
    {"CUSA99002", "XX0000-CUSA99002_00-SYNTHETICOTHER00", "1.02", "CUSA99002-1.02", kPlaceholderSha, "CPKs/Region.cpk",
     {}, "CUSA99002 1.02 Elsewhere", "Elsewhere", kRegionalLayers, {}},
};
const GameBuild& kBase100 = kSyntheticBuilds[0];
const GameBuild& kUpdate102 = kSyntheticBuilds[1];
const GameBuild& kUpdate103 = kSyntheticBuilds[2];
const GameBuild& kRegional = kSyntheticBuilds[3];

constexpr char kEboot[] = "synthetic eboot bytes";

struct Fixture {
    fs::path root;
    GamePaths paths;
    GameBuild build;
    std::vector<GameBuild> builds;
    std::string eboot_sha;

    explicit Fixture(const fs::path& base, const char* name, const GameBuild& original = kD3)
        : root(base / name), build(original) {
        fs::remove_all(root);
        paths.app0 = root / "app0";
        paths.image_dir = root / "image";
        WriteAll(paths.app0 / "eboot.bin", kEboot);
        eboot_sha = Sha256Hex(paths.app0 / "eboot.bin");
        build.eboot_sha256 = eboot_sha.c_str();
        builds = {build};
        Rebuild();
    }

    // The complete, valid layout of this build.
    void Rebuild() {
        WriteAll(paths.app0 / ".dcp_view.json", "{\n  \"version\": \"" + std::string(build.version) + "\",\n  \"scope\": \"full\"\n}");
        WriteAll(paths.app0 / "sce_sys" / "param.sfo",
                 MakeSfo({{"TITLE", "Diablo III"},
                          {"TITLE_ID", std::string(build.title_id)},
                          {"CONTENT_ID", std::string(build.content_id)},
                          {"APP_VER", std::string(FinishedLayer(build).app_ver)},
                          {"VERSION", std::string(FinishedLayer(build).sfo_version)}}));
        for (const char* name : kSharedGameFiles) {
            if (std::string_view(name) != "eboot.bin" && std::string_view(name) != "sce_sys/param.sfo") {
                WriteAll(paths.app0 / name, "data");
            }
        }
        if (build.regional_archive) {
            WriteAll(paths.app0 / build.regional_archive, "data");
        }
        for (const char* name : build.extra_files) {
            WriteAll(paths.app0 / name, "data");
        }
        WriteAll(paths.image_dir / "boot.bin", "boot");
        WriteAll(paths.image_dir / "content.bin", "content");
        WriteAll(paths.image_dir / "image.json",
                 "{\n  \"title_id\": \"" + std::string(build.title_id) + "\",\n  \"eboot_sha256\": \"" + eboot_sha + "\"\n}");
    }

    GameFileState State() const { return CheckGameFiles(paths, builds).state; }
};

void TestSha256AndJson(const fs::path& base) {
    WriteAll(base / "abc.txt", "abc");
    CHECK(Sha256Hex(base / "abc.txt") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    WriteAll(base / "empty.txt", "");
    CHECK(Sha256Hex(base / "empty.txt") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(Sha256Hex(base / "does-not-exist") .empty());

    const std::string json = "{\n  \"version\": \"1.03\",\n  \"scope\": \"full\",\n  \"layers\": [\"x\"]\n}";
    CHECK(JsonString(json, "version") == "1.03");
    CHECK(JsonString(json, "scope") == "full");
    CHECK(JsonString(json, "layers").empty());
    CHECK(JsonString(json, "missing").empty());
}

void TestGameFiles(const fs::path& base) {
    {
        Fixture f(base, "valid");
        const GameCheck check = CheckGameFiles(f.paths, f.builds);
        CHECK(check.state == GameFileState::kValid);
        CHECK(check.eboot_sha256 == f.eboot_sha);
    }
    {
        Fixture f(base, "no-folder");
        fs::remove_all(f.paths.app0);
        CHECK(f.State() == GameFileState::kMissing);
    }
    {
        Fixture f(base, "no-marker");
        fs::remove(f.paths.app0 / ".dcp_view.json");
        CHECK(f.State() == GameFileState::kMissing);
    }
    {
        Fixture f(base, "unfinished-marker");
        WriteAll(f.paths.app0 / ".dcp_view.json", "{\n  \"description\": \"CUSA00434 1.47\"\n}");
        CHECK(f.State() == GameFileState::kMissing);
    }
    {
        Fixture f(base, "core-scope");
        WriteAll(f.paths.app0 / ".dcp_view.json", "{\"version\": \"1.47\", \"scope\": \"core\"}");
        CHECK(f.State() == GameFileState::kMissing);
    }
    {
        Fixture f(base, "other-version");
        WriteAll(f.paths.app0 / ".dcp_view.json", "{\"version\": \"1.46\", \"scope\": \"full\"}");
        CHECK(f.State() == GameFileState::kDifferentVersion);
    }
    {
        // DCP's v0.5.0 marker version: another version for this build, and the marker is left as it is.
        Fixture f(base, "dcp-marker");
        const std::string marker = "{\n  \"version\": \"1.03\",\n  \"scope\": \"full\"\n}";
        WriteAll(f.paths.app0 / kPreparedMarker, marker);
        CHECK(f.State() == GameFileState::kDifferentVersion && ReadAll(f.paths.app0 / kPreparedMarker) == marker);
    }
    {
        Fixture f(base, "other-title");
        WriteAll(f.paths.app0 / "sce_sys" / "param.sfo",
                 MakeSfo({{"TITLE_ID", "CUSA00000"},
                          {"CONTENT_ID", std::string(kD3.content_id)},
                          {"APP_VER", std::string(FinishedLayer(kD3).app_ver)},
                          {"VERSION", std::string(FinishedLayer(kD3).sfo_version)}}));
        CHECK(f.State() == GameFileState::kDifferentVersion);
    }
    {
        Fixture f(base, "other-sfo-version");
        WriteAll(f.paths.app0 / "sce_sys" / "param.sfo",
                 MakeSfo({{"TITLE_ID", std::string(kD3.title_id)},
                          {"CONTENT_ID", std::string(kD3.content_id)},
                          {"APP_VER", std::string(FinishedLayer(kD3).app_ver)},
                          {"VERSION", "01.00"}}));
        CHECK(f.State() == GameFileState::kDifferentVersion);
    }
    // Every shared file is required, the archives and modules as much as eboot.bin and param.sfo.
    for (const char* name : kSharedGameFiles) {
        Fixture f(base, "no-shared-file");
        fs::remove(f.paths.app0 / name);
        CHECK(f.State() == GameFileState::kMissing);
    }
    {
        Fixture f(base, "empty-archive");
        WriteAll(f.paths.app0 / "CPKs" / "CoreCommon.cpk", "");
        CHECK(f.State() == GameFileState::kMissing);
    }
    {
        Fixture f(base, "other-eboot");
        WriteAll(f.paths.app0 / "eboot.bin", "a different build");
        CHECK(f.State() == GameFileState::kDifferentVersion);
    }
    {
        Fixture f(base, "no-image");
        fs::remove_all(f.paths.image_dir);
        CHECK(f.State() == GameFileState::kMissing);
    }
    {
        Fixture f(base, "stale-image");
        WriteAll(f.paths.image_dir / "image.json",
                 "{\"title_id\": \"" + std::string(kD3.title_id) + "\", \"eboot_sha256\": \"" + std::string(64, '0') + "\"}");
        CHECK(f.State() == GameFileState::kDifferentVersion);
    }
    {
        // The supported builds reject the synthetic eboot.
        Fixture f(base, "supported-builds");
        CHECK(CheckGameFiles(f.paths).state == GameFileState::kDifferentVersion);
    }
}

// The C++ builds must not drift from the profiles the Python tools use.
void TestFingerprintMatchesProfile() {
    const std::string profile = ReadAll(fs::path(DCP_SOURCE_DIR) / "scripts" / "game_profiles.py");
    CHECK(!profile.empty());
    for (const GameBuild& build : SupportedBuilds()) {
        CHECK(profile.find("'" + std::string(build.title_id) + "': {") != std::string::npos);
        CHECK(profile.find("'" + std::string(build.version) + "': {") != std::string::npos);
        CHECK(profile.find("'content_id': '" + std::string(build.content_id) + "'") != std::string::npos);
        CHECK(profile.find("'app_ver': '" + std::string(FinishedLayer(build).app_ver) + "'") != std::string::npos);
        CHECK(profile.find("'sfo_version': '" + std::string(FinishedLayer(build).sfo_version) + "'") != std::string::npos);
        CHECK(profile.find("'eboot_sha256': '" + std::string(build.eboot_sha256) + "'") != std::string::npos);
        CHECK(profile.find("'folder': '" + std::string(build.folder) + "'") != std::string::npos);
        const std::string archive = build.regional_archive ? "'" + std::string(build.regional_archive) + "'" : "None";
        CHECK(profile.find("'regional_archive': " + archive) != std::string::npos);
        std::string extra = "(";
        for (const char* name : build.extra_files) {
            extra += std::string("'") + name + "',";
        }
        CHECK(profile.find("'extra_files': " + extra + ")") != std::string::npos);
        CHECK(std::string(build.eboot_sha256).size() == 64);
        CHECK(profile.find("'region': '" + std::string(build.region) + "'") != std::string::npos);
        CHECK(std::string(build.label) == std::string(build.title_id) + " " + build.version + " " + build.region);
        for (const PackageLayer& layer : build.layers) {
            CHECK(profile.find("'app_ver': '" + std::string(layer.app_ver) + "', 'sfo_version': '" +
                               std::string(layer.sfo_version) + "', 'update': " + (layer.update ? "True" : "False") + "}") !=
                  std::string::npos);
        }
    }
    CHECK(SupportedBuildsText() == "CUSA00434 1.47 Europe");
    std::string modules = "'modules': (";
    for (const char* module : kBundledModules) {
        modules += std::string(module == kBundledModules[0] ? "" : ", ") + "'" + module + "'";
    }
    CHECK(profile.find(modules + ")") != std::string::npos);
}

void TestSettings(const fs::path& base) {
    const fs::path file = base / "settings" / "d3.ini";
    fs::remove_all(file.parent_path());
    {
        LauncherSettings settings(file);
        CHECK(settings.GetBool(kShowLauncherKey, true));
        CHECK(settings.GetBool(kVSyncKey, true));
        CHECK(settings.GetInt(kWindowWidthKey, kDefaultWindowWidth) == kDefaultWindowWidth);
        CHECK(settings.Save()); // nothing pending: no file is needed
    }

    // A file the in-game menu wrote: "key=value" lines, keys the launcher does not manage, a comment.
    WriteAll(file,
             "# video core settings (in-game menu: Insert / R3+L2)\n"
             "upscaler=off\n"
             "show_fps=0\n"
             "vsync=1\n"
             "display_mode=fullscreen\n"
             "overlay_fps=1\n"
             "async_shaders=0\n");
    {
        LauncherSettings settings(file);
        CHECK(settings.GetBool(kVSyncKey, false));
        CHECK(settings.Get(kDisplayModeKey, "windowed") == "windowed"); // not a mode the game accepts: the default

        settings.SetBool(kVSyncKey, false);
        settings.SetInt(kWindowWidthKey, 2560);
        settings.SetInt(kWindowHeightKey, 1440);
        settings.SetInt(kMonitorKey, 2);
        settings.SetBool(kShowFpsTitleKey, true);
        settings.SetBool(kShowResolutionTitleKey, true);
        const std::string before_save = ReadAll(file);
        CHECK(before_save.find("vsync=1") != std::string::npos); // pending until Save
        CHECK(settings.Save());
    }
    {
        const std::string text = ReadAll(file);
        CHECK(text.find("upscaler=off") != std::string::npos);      // unrelated lines survive
        CHECK(text.find("overlay_fps=1") != std::string::npos);
        CHECK(text.find("async_shaders=0") != std::string::npos);
        CHECK(text.find("display_mode=fullscreen") != std::string::npos); // untouched: not changed in the launcher
        CHECK(text.find("# video core settings") != std::string::npos);
        CHECK(text.find("vsync = 0") != std::string::npos || text.find("vsync=0") != std::string::npos);
        LauncherSettings reread(file);
        CHECK(!reread.GetBool(kVSyncKey, true));
        CHECK(reread.GetInt(kWindowWidthKey, 0) == 2560);
        CHECK(reread.GetInt(kWindowHeightKey, 0) == 1440);
        CHECK(reread.GetInt(kMonitorKey, 0) == 2);
        CHECK(reread.GetBool(kShowFpsTitleKey, false));
        CHECK(reread.GetBool(kShowResolutionTitleKey, false));
        CHECK(reread.Get(kDisplayModeKey, "windowed") == "windowed");
    }

    // Booleans are written as 1/0.
    {
        LauncherSettings settings(file);
        settings.SetBool(kSharpenKey, false);
        CHECK(settings.Get(kSharpenKey) == "0");
        settings.SetBool(kSharpenKey, true);
        CHECK(settings.Get(kSharpenKey) == "1");
    }

    // SaveNow (the window placement) leaves other pending edits pending.
    {
        LauncherSettings settings(file);
        settings.SetBool(kUpscaleKey, true);
        WindowPlacement placement;
        placement.normal = {100, 80, 1380, 800};
        placement.maximized = true;
        CHECK(settings.SaveNow(PlacementValues(placement)));
        CHECK(ReadAll(file).find("fsr1") == std::string::npos);
        CHECK(settings.GetBool(kUpscaleKey, false)); // still pending in memory
        LauncherSettings reread(file);
        const WindowPlacement stored = ReadPlacement(reread);
        CHECK(stored == placement);
        CHECK(!reread.GetBool(kUpscaleKey, false));
    }

    // Reset restores the defaults but keeps the launcher's own window placement.
    {
        LauncherSettings settings(file);
        settings.SetBool(kShowLauncherKey, false);
        settings.SetInt(kWindowWidthKey, 3840);
        settings.ResetToDefaults();
        CHECK(settings.GetBool(kShowLauncherKey, false));
        CHECK(settings.GetInt(kWindowWidthKey, 0) == kDefaultWindowWidth);
        CHECK(settings.GetInt(kLauncherWidthKey, 0) == 1280);
        CHECK(settings.Save());
        LauncherSettings reread(file);
        CHECK(reread.GetBool(kShowLauncherKey, false));
        CHECK(reread.GetInt(kLauncherWidthKey, 0) == 1280);
        CHECK(ReadAll(file).find("overlay_fps=1") != std::string::npos);
    }

    // A file that cannot be written reports it and keeps the edits pending.
    {
        LauncherSettings settings(base / "settings" / "d3.ini" / "not-a-folder" / "d3.ini");
        settings.SetBool(kShowLauncherKey, false);
        CHECK(!settings.Save());
        CHECK(!settings.GetBool(kShowLauncherKey, true));
    }
}

void TestPaths() {
    const PathRequest none;
    const fs::path version = kD3.folder;

    const fs::path packaged = "X:/DiabloIII";
    Paths p = ResolvePaths(none, packaged);
    CHECK(p.app0 == packaged / "game" / "prepared" / version);
    CHECK(p.image_dir == packaged / "game" / "image" / version);
    CHECK(p.boot == p.image_dir / "boot.bin");
    CHECK(p.content_profile == p.image_dir / "content.bin");
    CHECK(p.user_dir == packaged / "user");
    CHECK(p.logs_dir == packaged / "logs");

    p = ResolvePaths(none, "S:/repo/build/cmake/clang64/bin");
    CHECK(p.app0 == fs::path("S:/repo/game/prepared") / version);
    CHECK(p.image_dir == fs::path("S:/repo/build/image") / version);
    CHECK(p.user_dir == fs::path("S:/repo/user"));
    CHECK(p.logs_dir == fs::path("S:/repo/build/logs"));

    p = ResolvePaths(none, "X:/Apps/bin"); // a bin folder outside a build tree is just a packaged folder
    CHECK(p.app0 == fs::path("X:/Apps/bin/game/prepared") / version);
    p = ResolvePaths(none, "S:/repo/build/cmake/clang64/other");
    CHECK(p.user_dir == fs::path("S:/repo/build/cmake/clang64/other/user"));

    const PathRequest all{"D:/img/boot.bin", "D:/content/content.bin", "D:/game", "D:/user", "D:/logs"};
    p = ResolvePaths(all, packaged);
    CHECK(p.boot == fs::path("D:/img/boot.bin") && p.image_dir == fs::path("D:/img"));
    CHECK(p.content_profile == fs::path("D:/content/content.bin"));
    CHECK(p.app0 == fs::path("D:/game") && p.user_dir == fs::path("D:/user") && p.logs_dir == fs::path("D:/logs"));

    PathRequest boot_only;
    boot_only.boot = "D:/img/boot.bin";
    p = ResolvePaths(boot_only, packaged);
    CHECK(p.content_profile == fs::path("D:/img/content.bin")); // next to the boot file
    CHECK(p.app0 == packaged / "game" / "prepared" / version);

    PathRequest bare;
    bare.boot = "boot.bin";
    CHECK(ResolvePaths(bare, packaged).image_dir == fs::path("."));

    PathRequest user_only;
    user_only.user_dir = "D:/user";
    p = ResolvePaths(user_only, packaged);
    CHECK(p.user_dir == fs::path("D:/user") && p.logs_dir == packaged / "logs");

    // The C entry point finds this test executable in the build tree: the repository's folders.
    DcpPaths found;
    const DcpPathRequest nothing{};
    CHECK(dcp_resolve_paths(&nothing, &found) == 1);
    const fs::path repository = DCP_SOURCE_DIR;
    CHECK(fs::weakly_canonical(PathFromUtf8(found.user_dir)) == fs::weakly_canonical(repository / "user"));
    const GamePaths active = ActiveBuildPaths({repository / "game" / "prepared", repository / "build" / "image"});
    CHECK(fs::weakly_canonical(PathFromUtf8(found.app0)) == fs::weakly_canonical(active.app0));
    CHECK(fs::weakly_canonical(PathFromUtf8(found.boot)) == fs::weakly_canonical(active.image_dir / "boot.bin"));
    CHECK(fs::weakly_canonical(PathFromUtf8(found.logs_dir)) == fs::weakly_canonical(repository / "build" / "logs"));
    const DcpPathRequest explicit_user{nullptr, nullptr, nullptr, "D:/elsewhere", nullptr};
    CHECK(dcp_resolve_paths(&explicit_user, &found) == 1 && std::string(found.user_dir) == "D:/elsewhere");
}

// Creates a log the way the loader does and writes some text into it; the path, or empty on failure.
std::string CreateLog(const fs::path& dir, const char* file = nullptr, const std::string& text = {}) {
    char path[4096];
    void* handle = nullptr;
    const std::string folder = dir.string();
    if (!runtime_log_create(folder.c_str(), file, path, sizeof(path), &handle)) {
        return {};
    }
#ifdef _WIN32
    DWORD written = 0;
    WriteFile(handle, text.data(), DWORD(text.size()), &written, nullptr);
    CloseHandle(handle);
#else
    const int fd = int(reinterpret_cast<intptr_t>(handle));
    const ssize_t written = write(fd, text.data(), text.size());
    (void)written;
    close(fd);
#endif
    return path;
}

void TestLogNumbering(const fs::path& base) {
    const fs::path dir = base / "numbered" / "logs";
    const std::string first = CreateLog(dir, nullptr, "one");
    CHECK(fs::path(first).filename() == "d3port_001.log");
    const std::string second = CreateLog(dir, nullptr, "two");
    CHECK(fs::path(second).filename() == "d3port_002.log");
    CHECK(ReadAll(first) == "one" && ReadAll(second) == "two"); // an earlier log is never overwritten

    const fs::path busy = base / "busy";
    WriteAll(busy / "d3port_007.log", "seven");
    WriteAll(busy / "d3port_abc.log", "x");
    WriteAll(busy / "d3port_5.log.bak", "x");
    WriteAll(busy / "other_009.log", "x");
    const std::string next = CreateLog(busy, nullptr, "eight");
    CHECK(fs::path(next).filename() == "d3port_008.log");
    CHECK(ReadAll(busy / "d3port_007.log") == "seven");
    CHECK(fs::path(CreateLog(busy)).filename() == "d3port_009.log");
    WriteAll(busy / "d3port_1000.log", "x");
    CHECK(fs::path(CreateLog(busy)).filename() == "d3port_1001.log");

    const fs::path explicit_file = base / "explicit" / "deeper" / "my.log";
    CHECK(CreateLog(base / "ignored", explicit_file.string().c_str(), "mine") == explicit_file.string());
    CHECK(ReadAll(explicit_file) == "mine" && !fs::exists(base / "ignored"));
}

void TestDefaultLogFolders(const fs::path& base) {
    const PathRequest none;
    const fs::path packaged = base / "packaged";
    fs::create_directories(packaged);
    const std::string packaged_log = CreateLog(ResolvePaths(none, packaged).logs_dir);
    CHECK(fs::path(packaged_log) == packaged / "logs" / "d3port_001.log");
    CHECK(fs::path(CreateLog(ResolvePaths(none, packaged).logs_dir)) == packaged / "logs" / "d3port_002.log");

    const fs::path bin = base / "repo" / "build" / "cmake" / "clang64" / "bin";
    fs::create_directories(bin);
    CHECK(fs::path(CreateLog(ResolvePaths(none, bin).logs_dir)) == base / "repo" / "build" / "logs" / "d3port_001.log");

    PathRequest asked;
    asked.logs_dir = (base / "custom").string();
    CHECK(fs::path(CreateLog(ResolvePaths(asked, packaged).logs_dir)) == base / "custom" / "d3port_001.log");
}

// Last: it redirects this process's stdout and stderr.
void TestLogRedirect(const fs::path& base) {
    char path[4096];
    CHECK(runtime_log_start((base / "tee").string().c_str(), nullptr, path, sizeof(path)) == 1);
    std::printf("stdout marker\n");
    std::fflush(stdout);
    std::fprintf(stderr, "stderr marker\n");
    runtime_log_flush();
    const std::string text = ReadAll(path);
    CHECK(fs::path(path).filename() == "d3port_001.log");
    CHECK(text.find("stdout marker\nstderr marker\n") != std::string::npos);
}

// Every environment variable the loader, the runtime, the launcher and the video core read is one of this
// project's DCP_* names, and none of them can bring back an inherited setting that changes the rendering.
void TestEnvironmentVariables() {
    const fs::path source(DCP_SOURCE_DIR);
    // Unix/macOS branches of vendored shadPS4 code, and the Linux AppImage's own path and desktop session.
    const std::vector<std::string> platform = {"HOME", "XDG_DATA_HOME", "VK_DRIVER_FILES", "APPIMAGE", "USER", "DISPLAY"};
    std::vector<std::string> names, inherited;
    int files = 0;
    for (const char* dir : {"src", "launcher", "gpu/shim", "gpu/shadps4"}) {
        for (const auto& entry : fs::recursive_directory_iterator(source / dir)) {
            const std::string ext = entry.path().extension().string();
            if (!entry.is_regular_file() ||
                (ext != ".c" && ext != ".cpp" && ext != ".h" && ext != ".hpp")) {
                continue;
            }
            ++files;
            const std::string text = ReadAll(entry.path());
            if (text.find("GOW3_") != std::string::npos) {
                inherited.push_back(entry.path().string());
            }
            for (const char* call : {"getenv(\"", "Flag(\""}) {
                for (size_t at = text.find(call); at != std::string::npos; at = text.find(call, at + 1)) {
                    const size_t begin = at + std::strlen(call);
                    names.push_back(text.substr(begin, text.find('"', begin) - begin));
                }
            }
        }
    }
    CHECK(files > 400);
    CHECK(std::find(names.begin(), names.end(), "DCP_FRAME_STATS") != names.end()); // the scan sees the reads
    for (const std::string& path : inherited) {
        std::printf("GOW3_ name in %s\n", path.c_str());
    }
    CHECK(inherited.empty());
    std::vector<std::string> unexpected;
    for (const std::string& name : names) {
        bool ok = name.rfind("DCP_", 0) == 0 || std::find(platform.begin(), platform.end(), name) != platform.end();
        for (const char* forbidden : {"ASYNC", "WORKER", "FRAMES", "FPS", "VBLANK", "UPSCAL", "READBACK", "CONFIG",
                                      "GPU_ID", "PRESENT", "RECORD_THREAD", "DRAW_PIPE"}) {
            ok = ok && name.find(forbidden) == std::string::npos;
        }
        if (!ok) {
            std::printf("unexpected environment variable %s\n", name.c_str());
            unexpected.push_back(name);
        }
    }
    CHECK(unexpected.empty());
}

// The fixes that made the game correct are code, not settings.
void TestCorrectnessStaysFixed() {
    const fs::path source(DCP_SOURCE_DIR);
    const fs::path renderer = source / "gpu" / "shadps4" / "video_core" / "renderer_vulkan";
    CHECK(ReadAll(renderer / "vk_pipeline_cache.cpp")
              .find("bool PipelineCache::AsyncCompilation() const {\n    return false;\n}") != std::string::npos);
    CHECK(ReadAll(renderer / "vk_draw_prep.cpp").find("constexpr u32 WorkerCount = 0;") != std::string::npos);
    const std::string presenter = ReadAll(renderer / "vk_presenter.cpp");
    CHECK(presenter.find("draw_scheduler.Wait(previous_frame_tick);") != std::string::npos);
    // The redrawn last frame leaves the free queue while it is shown; the swapchain waits for the device only
    // under the queue submission lock.
    CHECK(presenter.find("free_queue.erase(it);") != std::string::npos);
    const std::string swapchain = ReadAll(renderer / "vk_swapchain.cpp");
    const size_t wait = swapchain.find("waitIdle()");
    CHECK(wait != std::string::npos && swapchain.find("waitIdle()", wait + 1) == std::string::npos);
    CHECK(swapchain.rfind("std::scoped_lock lock{Scheduler::submit_mutex};", wait) != std::string::npos);
    const std::string emulator = ReadAll(source / "gpu" / "shim" / "core" / "emulator_settings.h");
    CHECK(emulator.find("u32 GetFrameLimit() { return 0; }") != std::string::npos);
    CHECK(emulator.find("u32 GetVblankFrequency() { return DcpVblankFrequency(); }") != std::string::npos);
    {
        // The vblank follows the frame rate cap (30, 40, 60 or 120 Hz).
        auto& live_settings = DcpSettings::Get();
        const int saved = live_settings.frame_rate_cap.load();
        for (const auto [cap, hz] : std::array<std::pair<int, unsigned>, 4>{{{0, 60u}, {30, 30u}, {40, 40u}, {120, 120u}}}) {
            live_settings.frame_rate_cap = cap;
            CHECK(DcpVblankFrequency() == hz);
        }
        live_settings.frame_rate_cap = saved;
    }
    CHECK(emulator.find("bool IsReadbackLinearImagesEnabled() { return true; }") != std::string::npos);
    CHECK(emulator.find("s32 GetGpuId() { return -1; }") != std::string::npos);
    const std::string menu = ReadAll(source / "gpu" / "shim" / "dcp_overlay.cpp");
    for (const char* stale : {"Frame rate limit", "Frames queued", "Compile new shaders", "Performance",
                              "Upscaler", "Uncharted", "God of War", "fps_limit", "frames_queued"}) {
        CHECK(menu.find(stale) == std::string::npos);
    }
    const std::string launcher = ReadAll(source / "launcher" / "launcher.cpp");
    for (const char* hidden : {"async", "workers", "frame_limit", "fps_limit", "engine_fps", "frames_queued"}) {
        CHECK(launcher.find(hidden) == std::string::npos);
    }
    // The menu, the F11 save and the launcher only ever write these keys.
    for (const char* key : {"async_shaders", "fps_limit", "frames_queued", "upscaler", "engine_fps"}) {
        CHECK(ReadAll(source / "gpu" / "shim" / "dcp_settings.cpp").find(std::string("\"") + key + "\"") ==
              std::string::npos);
    }
}

// A package header with param.sfo as its only entry, `declared` bytes long by its header.
std::string MakePackage(const std::string& sfo, uint64_t declared = 0) {
    std::string pkg(0x1020, '\0');
    const auto be = [&](size_t at, uint64_t value, int bytes) {
        for (int i = 0; i < bytes; ++i) {
            pkg[at + i] = char(value >> (8 * (bytes - 1 - i)));
        }
    };
    be(0x00, 0x7F434E54, 4);
    be(0x10, 1, 4);      // entries
    be(0x18, 0x1000, 4); // entry table
    be(0x1000, 0x1000, 4);
    be(0x1010, 0x1020, 4);
    be(0x1014, sfo.size(), 4);
    pkg += sfo;
    be(0x430, declared ? declared : pkg.size(), 8);
    return pkg;
}

// The installer refuses packages and folders that are not the supported game and never leaves a half-installed game
// behind: the previous installation stays as it was and no staging folder remains.
void TestInstaller(const fs::path& base) {
    Fixture source(base, "install-source");
    const GameRoots roots{base / "install-target" / "prepared", base / "install-target" / "image"};
    const GamePaths target = BuildPaths(roots, kD3);
    WriteAll(target.app0 / kPreparedMarker, "previous");
    WriteAll(target.image_dir / "boot.bin", "previous boot");
    const std::string staging = std::string(kD3.folder) + ".install-temp";
    const auto unchanged = [&] {
        return ReadAll(target.app0 / kPreparedMarker) == "previous" &&
               ReadAll(target.image_dir / "boot.bin") == "previous boot" &&
               !fs::exists(target.app0.parent_path() / staging) && !fs::exists(target.image_dir.parent_path() / staging);
    };
    const auto install = [&](const fs::path& from, const GameRoots& to, const InstallHooks& hooks = {}) {
        return InstallGame(from, to, hooks, source.builds).status;
    };

    fs::create_directories(base / "install-empty");
    CHECK(install(base / "install-empty", roots) == InstallStatus::kNotGameFolder);
    // The synthetic eboot.bin is copied, then the boot image cannot be built from it.
    CHECK(install(source.paths.app0, roots) == InstallStatus::kPrepareFailed);
    CHECK(unchanged());
    InstallHooks cancel;
    cancel.progress = [](uint64_t, uint64_t) { return false; };
    CHECK(install(source.paths.app0, roots, cancel) == InstallStatus::kCancelled);
    CHECK(unchanged());

    const fs::path inside = target.app0 / "copy";
    WriteAll(inside / "eboot.bin", kEboot);
    WriteAll(inside / "sce_sys" / "param.sfo", ReadAll(source.paths.app0 / "sce_sys" / "param.sfo"));
    CHECK(install(inside, roots) == InstallStatus::kOverlapping);
    fs::remove_all(inside);

    const GameRoots foreign{base / "install-foreign" / "prepared", base / "install-foreign" / "image"};
    WriteAll(BuildPaths(foreign, kD3).app0 / "notes.txt", "mine");
    CHECK(install(source.paths.app0, foreign) == InstallStatus::kForeignFolder);
    CHECK(ReadAll(BuildPaths(foreign, kD3).app0 / "notes.txt") == "mine");

    const auto sfo_with = [](const char* title_id, const char* app_ver) {
        return MakeSfo({{"TITLE_ID", title_id},
                        {"CONTENT_ID", std::string(kD3.content_id)},
                        {"APP_VER", app_ver},
                        {"VERSION", std::string(FinishedLayer(kD3).sfo_version)}});
    };
    WriteAll(source.paths.app0 / "sce_sys" / "param.sfo", sfo_with("CUSA00001", "01.00"));
    CHECK(install(source.paths.app0, roots) == InstallStatus::kWrongGame);
    WriteAll(source.paths.app0 / "sce_sys" / "param.sfo", sfo_with(kD3.title_id, "01.01"));
    CHECK(install(source.paths.app0, roots) == InstallStatus::kWrongVersion);
    source.Rebuild();
    fs::remove(source.paths.app0 / "CPKs" / "CoreCommon.cpk");
    CHECK(install(source.paths.app0, roots) == InstallStatus::kIncomplete);
    CHECK(unchanged());
    CHECK(std::string(DescribeInstall(InstallStatus::kNotGameFolder).text).find("eboot.bin") != std::string::npos);

    const fs::path pkg = base / "install-packages";
    const std::string sfo = ReadAll(source.paths.app0 / "sce_sys" / "param.sfo");
    WriteAll(pkg / "notes.pkg", "not a package");
    CHECK(install(pkg / "notes.pkg", roots) == InstallStatus::kNotPackage);
    CHECK(install(pkg / "missing.pkg", roots) == InstallStatus::kNotPackage);
    WriteAll(pkg / "short.pkg", MakePackage(sfo, 6ull << 30));
    CHECK(install(pkg / "short.pkg", roots) == InstallStatus::kIncomplete);
    WriteAll(pkg / "other.pkg", MakePackage(sfo_with("CUSA00001", "01.00")));
    CHECK(install(pkg / "other.pkg", roots) == InstallStatus::kWrongGame);
    WriteAll(pkg / "patch.pkg", MakePackage(sfo_with(kD3.title_id, "01.03")));
    CHECK(install(pkg / "patch.pkg", roots) == InstallStatus::kWrongVersion);
    // The right game without the fake-package keys, as a package encrypted for a console looks here.
    WriteAll(pkg / "console.pkg", MakePackage(sfo));
    CHECK(install(pkg / "console.pkg", roots) == InstallStatus::kUnsupportedPackage);
    WriteAll(target.app0 / "game.pkg", MakePackage(sfo));
    CHECK(install(target.app0 / "game.pkg", roots) == InstallStatus::kOverlapping);
    fs::remove(target.app0 / "game.pkg");
    CHECK(unchanged());

    // The real package, when the development tree's game folder has one: cancelled during unpacking, nothing changes.
    fs::path real;
    std::error_code ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(fs::path(DCP_SOURCE_DIR) / "game", ec)) {
        if (entry.path().extension() == ".pkg") {
            real = entry.path();
            break;
        }
    }
    if (!real.empty()) {
        InstallHooks cancel_unpacking;
        bool unpacking = false;
        cancel_unpacking.progress = [&](uint64_t done, uint64_t) { return !(unpacking = done > 0); };
        CHECK(InstallGame(real, roots, cancel_unpacking).status == InstallStatus::kCancelled);
        CHECK(unpacking);
        CHECK(unchanged());
    }
}

// The save list's pictures: a PNG decodes to RGBA rows (the icon's accent colour, its transparent corner), anything
// else is refused.
void TestPngDecoder() {
    const fs::path icon = fs::path(DCP_SOURCE_DIR) / "packaging" / "icons" / "app-icon-32.png";
    DcpPng::Image image;
    CHECK(DcpPng::LoadRgba(icon.string().c_str(), image));
    CHECK(image.width == 32 && image.height == 32 && image.rgba.size() == 32u * 32u * 4u);
    bool accent = false;
    for (size_t i = 0; i + 3 < image.rgba.size(); i += 4) {
        accent |= image.rgba[i] == 0xE0 && image.rgba[i + 1] == 0xBB && image.rgba[i + 2] == 0x32 &&
                  image.rgba[i + 3] == 0xFF;
    }
    CHECK(accent);
    CHECK(!image.rgba.empty() && image.rgba[3] == 0);
    const unsigned char truncated[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n', 0, 0, 0, 13};
    CHECK(!DcpPng::DecodeRgba(truncated, sizeof(truncated), image) && image.rgba.empty());
    CHECK(!DcpPng::LoadRgba((icon.string() + ".missing").c_str(), image));
}

// The video core reads d3.ini as the launcher does, falls back to the defaults on values it does not accept and
// writes only the keys the in-game menu changes.
void TestVideoCoreSettings(const fs::path& base) {
    const fs::path file = base / "video-core" / "d3.ini";
    fs::remove_all(file.parent_path());
    {
        DcpSettings::Values v;
        CHECK(!DcpSettings::Read(file.string(), v)); // no file: the defaults stay
        CHECK(v.vsync && !v.fsr1 && v.rcas && v.rcas_strength == 75 && !v.smaa && v.anisotropy == 0);
        CHECK(v.display_mode == DcpGraphics::Windowed && v.graphics_card.empty() && v.monitor == 1);
        CHECK(!v.show_fps && !v.show_fps_title && !v.show_resolution_title && v.requested_width == 0 &&
              v.requested_height == 0);
    }
    WriteAll(file,
             "# Diablo III user settings\n"
             "vsync = 0\n"
             "fsr1=1\n"
             "rcas = off\n"
             "rcas_strength = 40\n"
             "smaa = yes\n"
             "anisotropy = 16\n"
             "display_mode = borderless\n"
             "graphics_card = Intel(R) UHD Graphics 730 # the integrated one\n"
             "monitor = 2\n"
             "window_width = 2560\n"
             "window_height = 1440\n"
             "show_fps = true\n"
             "show_fps_title = 1\n"
             "show_resolution_title = on\n"
             "overlay_scale = 150\n"
             "overlay_corner = 3\n"
             "menu_tab = 1\n"
             "upscaler = fsr3\n"
             "async_shaders = 1\n"
             "fps_limit = 30\n"
             "frames_queued = 0\n");
    {
        DcpSettings::Values v;
        CHECK(DcpSettings::Read(file.string(), v));
        CHECK(!v.vsync && v.fsr1 && !v.rcas && v.rcas_strength == 40 && v.smaa && v.anisotropy == 16);
        CHECK(v.display_mode == DcpGraphics::Borderless);
        CHECK(v.graphics_card == "Intel(R) UHD Graphics 730"); // a trailing " # comment" is not part of the value
        CHECK(v.monitor == 2 && v.requested_width == 2560 && v.requested_height == 1440);
        CHECK(v.show_fps && v.show_fps_title && v.show_resolution_title);
        CHECK(v.overlay_scale == 150 && v.overlay_corner == 3 && v.menu_tab == 1);
    }

    // Values the game does not accept fall back to the defaults; the last of duplicate keys wins (as in the launcher).
    WriteAll(file,
             "vsync = maybe\n"
             "rcas = 2\n"
             "rcas_strength = 150\n"
             "anisotropy = 3\n"
             "display_mode = fullscreen\n"
             "graphics_card = automatic\n"
             "monitor = 0\n"
             "window_width = -5\n"
             "overlay_scale = 9000\n"
             "overlay_corner = 7\n"
             "menu_tab = 2\n"
             "smaa = 1\n"
             "smaa = 0\n"
             "not a setting line\n"
             "= 1\n");
    {
        DcpSettings::Values v;
        CHECK(DcpSettings::Read(file.string(), v));
        CHECK(v.vsync && v.rcas && v.rcas_strength == 75 && v.anisotropy == 0);
        CHECK(v.display_mode == DcpGraphics::Windowed && v.graphics_card.empty() && v.monitor == 1);
        CHECK(v.requested_width == 0 && v.overlay_scale == 300 && v.overlay_corner == 1 && v.menu_tab == 0);
        CHECK(!v.smaa);
    }

    // The launcher and the video core read the same file the same way.
    {
        LauncherSettings settings(file);
        settings.Set(kDisplayModeKey, "borderless");
        settings.SetBool(kVSyncKey, false);
        settings.Set(kAnisotropyKey, "8");
        settings.Set(kFrameRateCapKey, "30");
        settings.SetBool(kMouseMoveKey, false);
        settings.Set(kGraphicsCardKey, "NVIDIA GeForce RTX 4070");
        CHECK(settings.Save());
        DcpSettings::Values v;
        CHECK(DcpSettings::Read(file.string(), v));
        CHECK(v.display_mode == DcpGraphics::Borderless && !v.vsync && v.anisotropy == 8);
        CHECK(v.frame_rate_cap == 30 && !v.mouse_move);
        CHECK(v.graphics_card == "NVIDIA GeForce RTX 4070");
    }

    // The menu's save and the F11 save rewrite their own keys in place and keep every other line.
    WriteAll(file,
             "# header kept\n"
             "show_launcher = 0\n"
             "display_mode = windowed\n"
             "render_resolution = 4K\n"
             "launcher_width = 1280\n");
    DcpSettings::Load(file.string());
    auto& live = DcpSettings::Get();
    live.display_mode = DcpGraphics::Borderless;
    CHECK(DcpSettings::SaveDisplayMode());
    {
        const std::string text = ReadAll(file);
        CHECK(text.find("display_mode = borderless\n") != std::string::npos);
        CHECK(text.find("display_mode = windowed") == std::string::npos);
        CHECK(text.find("# header kept\n") == 0);
        CHECK(text.find("render_resolution = 4K") != std::string::npos);
        CHECK(text.find("vsync") == std::string::npos); // F11 writes the display mode alone
    }
    live.vsync = false;
    live.rcas_strength = 30;
    live.show_fps = true;
    live.frame_rate_cap = 30;
    CHECK(DcpSettings::Save());
    {
        const std::string text = ReadAll(file);
        CHECK(text.find("vsync = 0") != std::string::npos);
        CHECK(text.find("rcas_strength = 30") != std::string::npos);
        CHECK(text.find("show_fps = 1") != std::string::npos);
        CHECK(text.find("frame_rate_cap = 30") != std::string::npos);
        CHECK(text.find("launcher_width = 1280") != std::string::npos && text.find("show_launcher = 0") != std::string::npos);
        for (const char* never : {"smaa", "anisotropy", "graphics_card", "monitor", "window_width", "upscaler",
                                  "async_shaders", "fps_limit", "frames_queued"}) {
            CHECK(text.find(never) == std::string::npos);
        }
        LauncherSettings reread(file);
        CHECK(reread.Get(kDisplayModeKey) == "borderless" && !reread.GetBool(kVSyncKey, true));
        CHECK(reread.GetInt(kSharpenStrengthKey, 0) == 30 && reread.GetBool(kShowFrameCounterKey, false));
        CHECK(reread.GetBool(kShowLauncherKey, true) == false);
        CHECK(reread.Get(kFrameRateCapKey, "0") == "30");
    }
    // A cap the game's frame end does not offer is no cap.
    WriteAll(file, "frame_rate_cap = 45\n");
    {
        DcpSettings::Values v;
        v.frame_rate_cap = 30;
        CHECK(DcpSettings::Read(file.string(), v) && v.frame_rate_cap == 0);
    }
}

// The window title the game composes: the game's title, then the render resolution and the frame rate when shown.
// A text entry takes the place of the frame rate and keeps the resolution.
void TestWindowTitle() {
    const auto compose = [](bool resolution, bool fps) {
        return DcpTitle::Compose({.base = "Diablo III", .show_resolution = resolution, .width = 2560,
                                  .height = 1440, .show_fps = fps, .fps = 60.0});
    };
    CHECK(compose(false, false) == "Diablo III");
    CHECK(compose(true, false) == "Diablo III | 2560x1440");
    CHECK(compose(false, true) == "Diablo III | FPS: 60.00");
    CHECK(compose(true, true) == "Diablo III | 2560x1440 | FPS: 60.00");

    CHECK(DcpTitle::Compose({.base = "G", .show_resolution = true, .show_fps = true}) == "G"); // nothing known yet
    CHECK(DcpTitle::Compose({.base = "G", .show_fps = true, .fps = -1.0}) == "G");
    CHECK(DcpTitle::Compose({.base = "G", .show_fps = true, .fps = 59.999}) == "G | FPS: 60.00");
    CHECK(DcpTitle::Compose({.base = "G", .show_resolution = true, .width = 3840, .height = 2160, .show_fps = true,
                             .fps = 60.0}) == "G | 3840x2160 | FPS: 60.00");
    CHECK(DcpTitle::Compose({.base = "G", .show_resolution = true, .width = 1280, .height = 720, .show_fps = true,
                             .fps = 30.0, .entry = " \u2014 Name: ab_"}) == "G | 1280x720 \u2014 Name: ab_");
}

// One default per setting: what the launcher shows for a missing key is what the game uses.
void TestDefaultsAgree() {
    const DcpSettings::Values game;
    const auto launcher_default = [](std::string_view key) {
        for (const ManagedSetting& setting : ManagedSettings()) {
            if (setting.key == key) {
                return std::string(setting.default_value);
            }
        }
        return std::string("<missing>");
    };
    const auto flag = [](bool value) { return std::string(value ? "1" : "0"); };
    CHECK(launcher_default(kDisplayModeKey) == std::string(DcpGraphics::DisplayModeKeys[game.display_mode]));
    CHECK(launcher_default(kVSyncKey) == flag(game.vsync));
    CHECK(launcher_default(kUpscaleKey) == flag(game.fsr1));
    CHECK(launcher_default(kSharpenKey) == flag(game.rcas));
    CHECK(launcher_default(kSharpenStrengthKey) == std::to_string(game.rcas_strength.load()));
    CHECK(launcher_default(kAntiAliasingKey) == flag(game.smaa));
    CHECK(launcher_default(kAnisotropyKey) == std::to_string(game.anisotropy.load()));
    CHECK(launcher_default(kFrameRateCapKey) == std::to_string(game.frame_rate_cap.load()));
    CHECK(launcher_default(kMouseMoveKey) == flag(game.mouse_move));
    CHECK(launcher_default(kGraphicsCardKey) == "automatic" && game.graphics_card.empty());
    CHECK(launcher_default(kMonitorKey) == std::to_string(game.monitor.load()));
    CHECK(launcher_default(kShowFpsTitleKey) == flag(game.show_fps_title));
    CHECK(launcher_default(kShowResolutionTitleKey) == flag(game.show_resolution_title));
    CHECK(launcher_default(kShowFrameCounterKey) == flag(game.show_fps));
    // 0 is "the loader's size", 1920 x 1080 (src/loader.c), the launcher's default.
    CHECK(game.requested_width == 0 && launcher_default(kWindowWidthKey) == "1920");
    CHECK(game.requested_height == 0 && launcher_default(kWindowHeightKey) == "1080");
    CHECK(ReadAll(fs::path(DCP_SOURCE_DIR) / "src" / "loader.c").find(",1920,1080};") != std::string::npos);

    // The launcher shows the default for values the game would not accept.
    CHECK(!IsValidSetting(kDisplayModeKey, "fullscreen") && IsValidSetting(kDisplayModeKey, "borderless"));
    CHECK(!IsValidSetting(kAnisotropyKey, "3") && IsValidSetting(kAnisotropyKey, "16"));
    CHECK(!IsValidSetting(kFrameRateCapKey, "45") && IsValidSetting(kFrameRateCapKey, "30") &&
          IsValidSetting(kFrameRateCapKey, "120"));
    CHECK(!IsValidSetting(kRenderResolutionKey, "8K") && IsValidSetting(kRenderResolutionKey, "4K"));
}

bool WrittenValue(const std::string& text, const std::string& key, const std::string& value) {
    return text.find(key + "=" + value) != std::string::npos || text.find(key + " = " + value) != std::string::npos;
}

void TestTextLanguage(const fs::path& base) {
    const fs::path file = base / "language" / "d3.ini";
    fs::remove_all(file.parent_path());
    CHECK(dcp_text_language(file.string().c_str()) == 1); // no file: English
    CHECK(dcp_text_language(nullptr) == 1);

    struct Expected { const char* key; int id; const char* locale; };
    const Expected expected[] = {{"english", 1, "enUS"}, {"french", 2, "frFR"},  {"german", 4, "deDE"},
                                 {"italian", 5, "itIT"}, {"spanish", 3, "esES"}, {"polish", 16, "plPL"},
                                 {"portuguese", 17, "ptBR"}, {"russian", 8, "ruRU"}};
    CHECK(std::size(kTextLanguages) == std::size(expected));
    for (size_t i = 0; i < std::size(expected); ++i) {
        CHECK(kTextLanguages[i].key == expected[i].key); // launcher order
        CHECK(kTextLanguages[i].locale == expected[i].locale);
        CHECK(TextLanguageId(expected[i].key) == expected[i].id);
        LauncherSettings settings(file);
        settings.Set(kTextLanguageKey, expected[i].key);
        CHECK(settings.Save());
        CHECK(WrittenValue(ReadAll(file), "text_language", expected[i].key));
        CHECK(dcp_text_language(file.string().c_str()) == expected[i].id);
    }
    CHECK(kTextLanguages[0].name == "English" && kTextLanguages[4].name == "Spanish");
    CHECK(kTextLanguages[6].name == "Portuguese (Brazil)" && kTextLanguages[7].name == "Russian");

    for (const char* unlisted : {"English", "japanese", "fr", "2", "", "plPL"}) {
        CHECK(TextLanguageId(unlisted) == 1);
        WriteAll(file, std::string("text_language=") + unlisted + "\n");
        CHECK(dcp_text_language(file.string().c_str()) == 1);
    }
    WriteAll(file, "show_fps=1\n"); // an existing file without the key
    CHECK(dcp_text_language(file.string().c_str()) == 1);
    CHECK(IsValidSetting(kTextLanguageKey, "german") && !IsValidSetting(kTextLanguageKey, "japanese"));
    CHECK(IsValidSetting(kTextLanguageKey, "polish") && !IsValidSetting(kTextLanguageKey, "ruRU"));

    LauncherSettings settings(file);
    settings.ResetToDefaults();
    CHECK(settings.Save());
    CHECK(WrittenValue(ReadAll(file), "text_language", "english"));
}

// The Seasons & Events page reaches src/runtime_d3.c through dcp_season_settings: everything off by default, the
// season number only with the season on, the buffs by their Config.txt names, and unknown values as the defaults.
void TestSeasonSettings(const fs::path& base) {
    const fs::path file = base / "seasons" / "d3.ini";
    fs::remove_all(file.parent_path());
    DcpSeasonSettings out;
    dcp_season_settings(file.string().c_str(), &out); // no file
    CHECK(out.season == 0 && out.buffs[0] == 0 && std::string(out.challenge_rifts) == "off" && !out.record_rifts);
    dcp_season_settings(nullptr, &out);
    CHECK(out.season == 0 && std::string(out.challenge_rifts) == "off");

    {
        LauncherSettings settings(file);
        settings.Set(kSeasonNumberKey, "31");
        CHECK(settings.Save());
    }
    dcp_season_settings(file.string().c_str(), &out);
    CHECK(out.season == 0); // a number without the season on

    {
        LauncherSettings settings(file);
        settings.SetBool(kSeasonKey, true);
        settings.SetBool("buff_double_goblins", true);
        settings.SetBool("buff_royal_grandeur", true);
        settings.Set(kChallengeRiftsKey, "weekly");
        settings.SetBool(kRecordRiftsKey, true);
        CHECK(settings.Save());
    }
    const std::string text = ReadAll(file);
    CHECK(WrittenValue(text, "season", "1") && WrittenValue(text, "season_number", "31"));
    CHECK(WrittenValue(text, "challenge_rifts", "weekly") && WrittenValue(text, "buff_double_goblins", "1"));
    dcp_season_settings(file.string().c_str(), &out);
    CHECK(out.season == 31);
    CHECK(std::string(out.buffs) == "DoubleGoblins,RoyalGrandeur"); // launcher order
    CHECK(std::string(out.challenge_rifts) == "weekly" && out.record_rifts);

    WriteAll(file, "season=1\nseason_number=0\nchallenge_rifts=always\n");
    dcp_season_settings(file.string().c_str(), &out);
    CHECK(out.season == static_cast<uint32_t>(kDefaultSeasonNumber) && std::string(out.challenge_rifts) == "off");
    WriteAll(file, "season=1\nseason_number=30x\n");
    dcp_season_settings(file.string().c_str(), &out);
    CHECK(out.season == 30);
    CHECK(IsValidSetting(kSeasonNumberKey, "99") && !IsValidSetting(kSeasonNumberKey, "100"));
    CHECK(IsValidSetting(kChallengeRiftsKey, "random") && !IsValidSetting(kChallengeRiftsKey, "Weekly"));

    // Every buff is a stored setting, off by default, with a distinct key and name.
    for (const CommunityBuff& buff : kCommunityBuffs) {
        int found = 0;
        for (const ManagedSetting& setting : ManagedSettings()) {
            found += setting.key == buff.key && setting.default_value == "0";
        }
        CHECK(found == 1);
        CHECK(buff.key.rfind("buff_", 0) == 0 && !buff.name.empty() && !buff.label.empty());
    }

    LauncherSettings settings(file);
    settings.ResetToDefaults();
    CHECK(settings.Save());
    dcp_season_settings(file.string().c_str(), &out);
    CHECK(out.season == 0 && out.buffs[0] == 0 && std::string(out.challenge_rifts) == "off" && !out.record_rifts);
}

// The Multiplayer page reaches src/runtime_net.c through dcp_multiplayer_settings: off by default; the host's address
// only when it is a LAN or virtual-LAN one; a name only when the game can use it as an online id.
void TestMultiplayerSettings(const fs::path& base) {
    const fs::path file = base / "multiplayer" / "d3.ini";
    fs::remove_all(file.parent_path());
    DcpMultiplayerSettings out;
    dcp_multiplayer_settings(file.string().c_str(), &out); // no file
    CHECK(out.mode == 0 && out.host[0] == 0 && out.address[0] == 0 && out.name[0] == 0 && out.id == 0);

    {
        LauncherSettings settings(file);
        settings.Set(kMultiplayerKey, "join");
        settings.Set(kMultiplayerHostKey, "100.101.7.8");
        settings.Set(kMultiplayerAddressKey, "192.168.1.20");
        settings.Set(kMultiplayerNameKey, "Nephalem_7");
        settings.Set(kMultiplayerIdKey, "4000000000");
        CHECK(settings.Save());
    }
    dcp_multiplayer_settings(file.string().c_str(), &out);
    CHECK(out.mode == 2 && std::string(out.host) == "100.101.7.8" && std::string(out.address) == "192.168.1.20");
    CHECK(std::string(out.name) == "Nephalem_7" && out.id == 4000000000ull);

    WriteAll(file, "multiplayer=host\nmultiplayer_host=8.8.8.8\nmultiplayer_address=automatic\n"
                   "multiplayer_name=no spaces\nmultiplayer_id=0\n");
    dcp_multiplayer_settings(file.string().c_str(), &out);
    CHECK(out.mode == 1 && out.host[0] == 0 && out.address[0] == 0 && out.name[0] == 0 && out.id == 0);
    WriteAll(file, "multiplayer=server\nmultiplayer_address=127.0.0.1\n");
    dcp_multiplayer_settings(file.string().c_str(), &out);
    CHECK(out.mode == 0 && out.address[0] == 0);

    CHECK(IsValidPlayerName("abc") && IsValidPlayerName("A-b_c0123456789x") && !IsValidPlayerName("ab"));
    CHECK(!IsValidPlayerName("A-b_c0123456789xy") && !IsValidPlayerName("caf\xC3\xA9") && !IsValidPlayerName("a.b"));
    CHECK(IsValidHostAddress("192.168.0.1") && IsValidHostAddress("10.1.2.3") && IsValidHostAddress("172.31.0.9"));
    CHECK(IsValidHostAddress("100.64.0.1") && IsValidHostAddress("100.127.255.254") && IsValidHostAddress("127.0.0.2"));
    CHECK(!IsValidHostAddress("100.128.0.1") && !IsValidHostAddress("172.32.0.1") && !IsValidHostAddress("8.8.8.8"));
    CHECK(!IsValidHostAddress("192.168.1") && !IsValidHostAddress("192.168.1.256") && !IsValidHostAddress("192.168.1.2 "));
    CHECK(!IsValidHostAddress("") && !IsValidHostAddress("lan-host") && !IsValidHostAddress("192.168.01.1x"));
    CHECK(IsValidSetting(kMultiplayerKey, "join") && !IsValidSetting(kMultiplayerKey, "Join"));
    CHECK(IsValidSetting(kMultiplayerIdKey, "4294967295") && !IsValidSetting(kMultiplayerIdKey, "4294967296"));

    // The publisher files the lobby and the game's hooks hand out (lobby/d3_publisher_files.h).
    char text[2048];
    CHECK(d3_seasons_text(text, sizeof(text), 30) > 0 && std::string(text).rfind("[Season 30]\n", 0) == 0);
    const int length = d3_config_text(text, sizeof(text), "RoyalGrandeur,,DoubleGoblins");
    CHECK(length == static_cast<int>(std::strlen(text)));
    CHECK(std::string(text).find("CommunityBuffRoyalGrandeur \"1\"\nCommunityBuffDoubleGoblins \"1\"\n") !=
          std::string::npos);
    CHECK(d3_config_text(text, 40, "RoyalGrandeur") == 39); // cut to fit
}

// The Players rows and src/runtime_pad.c share d3.ini's player<N>_controller: the game writes one player's line
// and keeps the rest, the launcher swaps a controller between players, and Reset forgets them all.
void TestControllerBindings(const fs::path& base) {
    const fs::path file = base / "controllers" / "d3.ini";
    fs::remove_all(file.parent_path());
    char players[kMaxPlayers][DCP_CONTROLLER_VALUE_SIZE];
    dcp_controller_bindings(file.string().c_str(), players); // no file
    for (const auto& player : players) {
        CHECK(player[0] == 0);
    }
    CHECK(!dcp_save_controller_binding(nullptr, 0, "guid:1 Pad") && !dcp_save_controller_binding("x", 4, "guid:1 Pad"));

    WriteAll(file, "vsync = 0\nmenu_tab = 2\n");
    CHECK(dcp_save_controller_binding(file.string().c_str(), 1, "guid:0300fa67 Xbox Series X Controller"));
    CHECK(dcp_save_controller_binding(file.string().c_str(), 0, "serial:d0-bc DualSense Wireless Controller"));
    const std::string text = ReadAll(file);
    CHECK(WrittenValue(text, "vsync", "0") && WrittenValue(text, "menu_tab", "2"));
    CHECK(WrittenValue(text, "player2_controller", "guid:0300fa67 Xbox Series X Controller"));
    dcp_controller_bindings(file.string().c_str(), players);
    CHECK(std::string(players[0]) == "serial:d0-bc DualSense Wireless Controller");
    CHECK(std::string(players[1]) == "guid:0300fa67 Xbox Series X Controller" && players[2][0] == 0);
    CHECK(ControllerKey(players[0]) == "serial:d0-bc" && ControllerName(players[0]) == "DualSense Wireless Controller");
    CHECK(ControllerKey("") == "" && ControllerName("guid:1") == "");

    PlayerControllers assigned = {players[0], players[1], "", ""};
    AssignController(assigned, 0, "guid:0300fa67 Xbox Series X Controller"); // swap
    CHECK(ControllerKey(assigned[0]) == "guid:0300fa67" && ControllerKey(assigned[1]) == "serial:d0-bc");
    AssignController(assigned, 2, "serial:d0-bc DualSense Wireless Controller"); // moves; player 2 gets player 3's none
    CHECK(ControllerKey(assigned[2]) == "serial:d0-bc" && assigned[1].empty());
    AssignController(assigned, 0, ""); // none: no one else changes
    CHECK(assigned[0].empty() && ControllerKey(assigned[2]) == "serial:d0-bc");
    AssignController(assigned, 4, "guid:9 Pad");
    CHECK(assigned[3].empty());

    LauncherSettings settings(file);
    settings.ResetToDefaults();
    CHECK(settings.Save());
    dcp_controller_bindings(file.string().c_str(), players);
    CHECK(players[0][0] == 0 && players[1][0] == 0);
    CHECK(WrittenValue(ReadAll(file), "menu_tab", "2"));
}

// A language is installed when the game folder has an archive of its locale (CPKs/<locale>_*.cpk), as the EU package
// has Polish and Russian only.
void TestLanguageInstalled(const fs::path& base) {
    const fs::path app0 = base / "language-files" / "app0";
    fs::remove_all(app0.parent_path());
    const auto installed = [&](std::string_view key) {
        for (const TextLanguage& language : kTextLanguages) {
            if (language.key == key) {
                return LanguageInstalled(app0, language);
            }
        }
        return false;
    };
    CHECK(!installed("polish")); // no game folder
    WriteAll(app0 / "CPKs" / "CoreCommon.cpk", "");
    WriteAll(app0 / "CPKs" / "plPL_Act1.cpk", "");
    WriteAll(app0 / "CPKs" / "ruRU_Text.cpk", "");
    WriteAll(app0 / "CPKs" / "enUS.cpk", "");           // no archive name after the locale
    WriteAll(app0 / "CPKs" / "frFR_Act1.cpk.bak", "");  // not an archive
    WriteAll(app0 / "CPKs" / "itITx_Act1.cpk", "");     // another prefix
    WriteAll(app0 / "deDE_Act1.cpk", "");               // outside CPKs
    CHECK(installed("polish") && installed("russian"));
    for (const char* missing : {"english", "french", "german", "italian", "spanish", "portuguese"}) {
        CHECK(!installed(missing));
    }
}

void TestRenderResolution(const fs::path& base) {
    const fs::path source(DCP_SOURCE_DIR);
    const fs::path file = base / "render" / "d3.ini";
    fs::remove_all(file.parent_path());
    CHECK(dcp_render_resolution(file.string().c_str()) == 0); // no file: native
    CHECK(dcp_render_resolution(nullptr) == 0);

    struct Expected { const char* key; const char* name; int width, height, pro; };
    const Expected expected[] = {{"native", "Native (1080p)", 1920, 1080, 0}, {"480p", "480p", 854, 480, 0},
                                 {"720p", "720p", 1280, 720, 0},              {"1440p", "1440p", 2560, 1440, 1},
                                 {"1800p", "1800p", 3200, 1800, 1},           {"4K", "4K", 3840, 2160, 1}};
    for (int i = 0; i < DCP_RESOLUTION_COUNT; ++i) {
        CHECK(std::string(dcp_resolutions[i].key) == expected[i].key);
        CHECK(std::string(dcp_resolutions[i].name) == expected[i].name);
        CHECK(dcp_resolutions[i].width == expected[i].width && dcp_resolutions[i].height == expected[i].height);
        CHECK(dcp_resolutions[i].pro_memory == expected[i].pro);
        CHECK(ResolutionLabel(dcp_resolutions[i]).find(expected[i].name) == 0);
        {
            LauncherSettings settings(file);
            settings.Set(kRenderResolutionKey, expected[i].key);
            CHECK(settings.Save());
        }
        CHECK(WrittenValue(ReadAll(file), "render_resolution", expected[i].key));
        CHECK(dcp_render_resolution(file.string().c_str()) == i);
    }
    CHECK(ResolutionLabel(dcp_resolutions[0]) == "Native (1080p) \xE2\x80\x94 1920 \xC3\x97 1080");
    {
        LauncherSettings settings(file);
        settings.ResetToDefaults();
        CHECK(settings.Save());
    }
    CHECK(WrittenValue(ReadAll(file), "render_resolution", "native"));
    CHECK(dcp_render_resolution(file.string().c_str()) == 0);
    for (const char* unlisted : {"720P", "900p", "8K", ""}) {
        WriteAll(file, std::string("render_resolution=") + unlisted + "\n");
        CHECK(dcp_render_resolution(file.string().c_str()) == 0);
    }

    bool managed = false;
    for (const ManagedSetting& setting : ManagedSettings()) {
        managed |= setting.key == "render_resolution" && setting.default_value == "native";
    }
    CHECK(managed);

    // Diablo III's display size: two width and two height sites, one 1080p and one PS4 Pro value each. The patch
    // itself is checked on synthetic sites.
    CHECK(kD3.resolution_sites.size() == 4);
    for (const DcpResolutionSite& site : kD3.resolution_sites) {
        CHECK(site.height ? site.value == 1080 || site.value == 2160 : site.value == 1920 || site.value == 3840);
    }
    const DcpResolutionSite* sites = kSyntheticSites;
    const size_t count = std::size(kSyntheticSites);
    uint64_t image_size = 0;
    for (size_t i = 0; i < count; ++i) {
        const uint32_t end = sites[i].offset + sites[i].opcode_length + 4;
        image_size = std::max<uint64_t>(image_size, end);
        const bool width_value = sites[i].value == 1920 || sites[i].value == 3840;
        const bool height_value = sites[i].value == 1080 || sites[i].value == 2160;
        CHECK(sites[i].height ? height_value : width_value); // each site holds the right dimension
        for (size_t j = i + 1; j < count; ++j) {
            const uint32_t other_end = sites[j].offset + sites[j].opcode_length + 4;
            CHECK(end <= sites[j].offset || other_end <= sites[i].offset); // no overlap
        }
    }
    const auto make_image = [&] {
        std::vector<unsigned char> image(image_size + 16, 0x90);
        for (size_t i = 0; i < count; ++i) {
            std::memcpy(&image[sites[i].offset], sites[i].opcode, sites[i].opcode_length);
            std::memcpy(&image[sites[i].offset + sites[i].opcode_length], &sites[i].value, 4);
        }
        return image;
    };
    char error[160];
    for (const DcpResolution& resolution : dcp_resolutions) {
        std::vector<unsigned char> image = make_image();
        CHECK(dcp_apply_resolution(image.data(), image.size(), sites, count, &resolution, error, sizeof(error)));
        for (size_t i = 0; i < count; ++i) {
            uint32_t value = 0;
            std::memcpy(&value, &image[sites[i].offset + sites[i].opcode_length], 4);
            CHECK(value == static_cast<uint32_t>(sites[i].height ? resolution.height : resolution.width));
            CHECK(std::memcmp(&image[sites[i].offset], sites[i].opcode, sites[i].opcode_length) == 0);
        }
    }
    {
        std::vector<unsigned char> image = make_image();
        image[sites[7].offset + sites[7].opcode_length] ^= 1; // one site no longer holds the original value
        const std::vector<unsigned char> before = image;
        CHECK(!dcp_apply_resolution(image.data(), image.size(), sites, count, &dcp_resolutions[3], error, sizeof(error)));
        CHECK(image == before); // nothing written
        CHECK(std::string(error).find("unexpected instruction") != std::string::npos);
        CHECK(!dcp_apply_resolution(image.data(), 0x1000, sites, count, &dcp_resolutions[3], error, sizeof(error)));
    }

    const std::string launcher = ReadAll(source / "launcher" / "launcher.cpp");
    CHECK(launcher.find("PageGraphics(trg::Ui& ui)") != std::string::npos);
    CHECK(std::string(kRenderResolutionKey) != kWindowWidthKey && std::string(kRenderResolutionKey) != kWindowHeightKey);
    CHECK(ReadAll(source / "launcher" / "resolution.c").find("kWindow") == std::string::npos);
    CHECK(ReadAll(source / "src" / "runtime_dcp.c").find("is_neo_mode(void) { return neo_mode; }") != std::string::npos);
}

void TestAspectRatio(const fs::path& base) {
    const fs::path file = base / "aspect" / "d3.ini";
    fs::remove_all(file.parent_path());
    CHECK(dcp_aspect_ratio(file.string().c_str()) == 0 && dcp_aspect_ratio(nullptr) == 0);

    struct Expected { const char* key; const char* name; int width_1080; int width_720; };
    const Expected expected[] = {{"16:9", "16:9 Original", 1920, 1280}, {"16:10", "16:10", 1728, 1152},
                                 {"21:9", "21:9 Ultrawide", 2520, 1680}, {"32:9", "32:9 Super Ultrawide", 3840, 2560},
                                 {"4:3", "4:3", 1440, 960}, {"5:4", "5:4", 1352, 904}};
    for (int i = 0; i < DCP_ASPECT_COUNT; ++i) {
        CHECK(std::string(dcp_aspect_ratios[i].key) == expected[i].key);
        CHECK(std::string(dcp_aspect_ratios[i].name) == expected[i].name);
        CHECK(dcp_aspect_index(expected[i].key) == i);
        {
            LauncherSettings settings(file);
            settings.Set(kAspectRatioKey, expected[i].key);
            CHECK(settings.Save());
        }
        CHECK(WrittenValue(ReadAll(file), "aspect_ratio", expected[i].key));
        CHECK(dcp_aspect_ratio(file.string().c_str()) == i);
        CHECK(IsValidSetting(kAspectRatioKey, expected[i].key));

        const DcpResolution native = dcp_render_target(&dcp_resolutions[0], &dcp_aspect_ratios[i]);
        const DcpResolution p720 = dcp_render_target(&dcp_resolutions[2], &dcp_aspect_ratios[i]);
        CHECK(native.width == expected[i].width_1080 && native.height == 1080);
        CHECK(p720.width == expected[i].width_720 && p720.height == 720);
        CHECK(native.width % 8 == 0 && p720.width % 8 == 0);
    }
    for (const char* invalid : {"", "16:9 Original", "2:1", "21x9", "4:3x", "16:9:"}) {
        WriteAll(file, std::string("aspect_ratio=") + invalid + "\n");
        CHECK(dcp_aspect_ratio(file.string().c_str()) == 0);
        CHECK(!std::string(invalid).empty() ? !IsValidSetting(kAspectRatioKey, invalid) : true);
    }
    CHECK(dcp_aspect_index(nullptr) == 0);
    bool managed = false;
    for (const ManagedSetting& setting : ManagedSettings()) {
        managed |= setting.key == "aspect_ratio" && setting.default_value == "16:9";
    }
    CHECK(managed);

    // 16:9 is the resolution itself, whatever it is.
    for (const DcpResolution& resolution : dcp_resolutions) {
        const DcpResolution same = dcp_render_target(&resolution, &dcp_aspect_ratios[0]);
        CHECK(same.width == resolution.width && same.height == resolution.height && same.pro_memory == resolution.pro_memory);
    }
    // Render resolution sets the height, the ratio the width; a bigger target than 1080p takes the Pro memory path.
    const DcpResolution wide1440 = dcp_render_target(&dcp_resolutions[3], &dcp_aspect_ratios[2]);
    CHECK(wide1440.width == 3360 && wide1440.height == 1440 && wide1440.pro_memory == 1);
    const DcpResolution narrow1440 = dcp_render_target(&dcp_resolutions[3], &dcp_aspect_ratios[4]);
    CHECK(narrow1440.width == 1920 && narrow1440.height == 1440 && narrow1440.pro_memory == 1);
    CHECK(dcp_render_target(&dcp_resolutions[0], &dcp_aspect_ratios[2]).pro_memory == 1);
    CHECK(dcp_render_target(&dcp_resolutions[0], &dcp_aspect_ratios[4]).pro_memory == 0);
    const DcpResolution wide720 = dcp_render_target(&dcp_resolutions[2], &dcp_aspect_ratios[3]);
    CHECK(wide720.width == 2560 && wide720.height == 720 && wide720.pro_memory == 1);
    CHECK(dcp_render_target(&dcp_resolutions[2], &dcp_aspect_ratios[4]).pro_memory == 0);
    for (const DcpResolution& resolution : dcp_resolutions) {
        for (const DcpAspectRatio& aspect : dcp_aspect_ratios) {
            const DcpResolution target = dcp_render_target(&resolution, &aspect);
            CHECK(static_cast<long>(target.width) * target.height <= 3840L * 2160 || &aspect == &dcp_aspect_ratios[0]);
            CHECK(target.height <= resolution.height);
        }
    }
    const DcpResolution capped = dcp_render_target(&dcp_resolutions[5], &dcp_aspect_ratios[3]);
    CHECK(capped.height < 2160 && static_cast<long>(capped.width) * capped.height <= 3840L * 2160);

    // The patch writes the target into the build's sites; a damaged site refuses the whole image.
    for (const GameBuild& build : kSyntheticBuilds) {
        const auto sites = build.resolution_sites;
        if (sites.empty()) {
            continue;
        }
        uint64_t size = 0;
        for (const DcpResolutionSite& site : sites) {
            size = std::max<uint64_t>(size, site.offset + site.opcode_length + 4u);
        }
        std::vector<unsigned char> image(size + 16, 0x90);
        for (const DcpResolutionSite& site : sites) {
            std::memcpy(&image[site.offset], site.opcode, site.opcode_length);
            std::memcpy(&image[site.offset + site.opcode_length], &site.value, 4);
        }
        char error[160];
        const DcpResolution wide = dcp_render_target(&dcp_resolutions[0], &dcp_aspect_ratios[2]);
        std::vector<unsigned char> damaged = image;
        damaged[sites[3].offset + sites[3].opcode_length] ^= 1;
        const std::vector<unsigned char> before = damaged;
        CHECK(!dcp_apply_resolution(damaged.data(), damaged.size(), sites.data(), sites.size(), &wide, error, sizeof(error)));
        CHECK(damaged == before);
        CHECK(dcp_apply_resolution(image.data(), image.size(), sites.data(), sites.size(), &wide, error, sizeof(error)));
        for (const DcpResolutionSite& site : sites) {
            uint32_t value = 0;
            std::memcpy(&value, &image[site.offset + site.opcode_length], 4);
            CHECK(value == static_cast<uint32_t>(site.height ? wide.height : wide.width));
        }
    }

    // Window size choices follow the ratio; 16:9 keeps the list the launcher always had.
    const std::vector<WindowSize> classic = {{1280, 720}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3840, 2160}};
    CHECK(WindowSizesFor(dcp_aspect_ratios[0]) == classic);
    const std::vector<WindowSize> ultrawide = {{1680, 720}, {2100, 900}, {2520, 1080}, {3360, 1440}, {5040, 2160}};
    CHECK(WindowSizesFor(dcp_aspect_ratios[2]) == ultrawide);
    CHECK(WindowSizesFor(dcp_aspect_ratios[4])[2] == WindowSize({1440, 1080}));
    CHECK(WindowSizesFor(dcp_aspect_ratios[5])[2] == WindowSize({1350, 1080}));
    CHECK(WindowSizeOf(1080, dcp_aspect_ratios[1]) == WindowSize({1728, 1080}));
    CHECK(WindowSizeOf(1080, dcp_aspect_ratios[3]) == WindowSize({3840, 1080}));
}

void TestGraphicsQuality(const fs::path& base) {
    const fs::path source(DCP_SOURCE_DIR);
    const fs::path file = base / "quality" / "d3.ini";
    fs::remove_all(file.parent_path());
    bool smaa_default = false, aniso_default = false;
    for (const ManagedSetting& setting : ManagedSettings()) {
        smaa_default |= setting.key == "smaa" && setting.default_value == "0";
        aniso_default |= setting.key == "anisotropy" && setting.default_value == "0";
    }
    CHECK(smaa_default && aniso_default);
    for (const char* level : {"2", "4", "8", "16"}) {
        {
            LauncherSettings settings(file);
            settings.SetBool(kAntiAliasingKey, true);
            settings.Set(kAnisotropyKey, level);
            CHECK(settings.Save());
        }
        const std::string text = ReadAll(file);
        CHECK(WrittenValue(text, "smaa", "1"));
        CHECK(WrittenValue(text, "anisotropy", level));
        LauncherSettings reread(file);
        CHECK(reread.GetBool(kAntiAliasingKey, false));
        CHECK(reread.Get(kAnisotropyKey, "0") == level);
    }
    {
        LauncherSettings settings(file);
        settings.ResetToDefaults();
        CHECK(settings.Save());
    }
    CHECK(WrittenValue(ReadAll(file), "smaa", "0"));
    CHECK(WrittenValue(ReadAll(file), "anisotropy", "0"));

    for (const int level : {0, 2, 4, 8, 16}) {
        CHECK(DcpGraphics::ParseAnisotropy(level) == level);
    }
    for (const int level : {1, 3, 32, -2}) {
        CHECK(DcpGraphics::ParseAnisotropy(level) == 0);
    }
    const std::string launcher = ReadAll(source / "launcher" / "launcher.cpp");
    const size_t resolution = launcher.find("\"Render resolution\"");
    const size_t anti_aliasing = launcher.find("\"Anti-aliasing\"");
    const size_t filtering = launcher.find("\"Texture filtering\"");
    CHECK(resolution != std::string::npos && resolution < anti_aliasing && anti_aliasing < filtering);
    CHECK(launcher.find("MSAA") == std::string::npos && launcher.find("Multisampling") == std::string::npos);
}

void TestGraphicsCard(const fs::path& base) {
    const fs::path source(DCP_SOURCE_DIR);
    const fs::path file = base / "gpu" / "d3.ini";
    fs::remove_all(file.parent_path());
    const std::vector<std::string> names = {"NVIDIA GeForce RTX 4070", "", "Intel(R) UHD Graphics 730"};
    CHECK(DcpGraphics::FindGpuByName(names, "") == -1);
    CHECK(DcpGraphics::FindGpuByName(names, "automatic") == -1);
    CHECK(DcpGraphics::FindGpuByName(names, "NVIDIA GeForce RTX 4070") == 0);
    CHECK(DcpGraphics::FindGpuByName(names, "Intel(R) UHD Graphics 730") == 2);
    CHECK(DcpGraphics::FindGpuByName(names, "Intel(R) UHD Graphics 7") == -1); // exact names only
    CHECK(DcpGraphics::FindGpuByName(names, "AMD Radeon RX 7800 XT") == -1);   // removed card: Automatic
    CHECK(DcpGraphics::FindGpuByName({"", "Intel(R) UHD Graphics 730"}, "") == -1);

    bool managed = false;
    for (const ManagedSetting& setting : ManagedSettings()) {
        managed |= setting.key == "graphics_card" && setting.default_value == "automatic";
    }
    CHECK(managed);
    {
        LauncherSettings settings(file);
        CHECK(settings.Get(kGraphicsCardKey, kAutomaticGpu) == "automatic");
        settings.Set(kGraphicsCardKey, "Intel(R) UHD Graphics 730");
        CHECK(settings.Save());
    }
    CHECK(WrittenValue(ReadAll(file), "graphics_card", "Intel(R) UHD Graphics 730"));
    CHECK(LauncherSettings(file).Get(kGraphicsCardKey, kAutomaticGpu) == "Intel(R) UHD Graphics 730");
    {
        LauncherSettings settings(file);
        settings.ResetToDefaults();
        CHECK(settings.Save());
    }
    CHECK(WrittenValue(ReadAll(file), "graphics_card", "automatic"));

    const std::string instance = ReadAll(source / "gpu" / "shadps4" / "video_core" / "renderer_vulkan" / "vk_instance.cpp");
    CHECK(instance.find("FindGpuByName(names, requested)") != std::string::npos);
    CHECK(instance.find("IsDeviceUsable(physical) ? ") != std::string::npos);
    CHECK(instance.find("const bool left_is_discrete") != std::string::npos); // the Automatic ranking is intact
    CHECK(instance.find("IsDeviceUsable(physical));") != std::string::npos); // usable devices rank first
    const std::string launcher = ReadAll(source / "launcher" / "launcher.cpp");
    const size_t monitor = launcher.find("ui.Row(\"Monitor\"");
    const size_t card = launcher.find("ui.Row(\"Graphics card\"");
    const size_t vsync = launcher.find("ui.Toggle(\"VSync\"");
    CHECK(monitor != std::string::npos && monitor < card && card < vsync);
}

void TestLauncherWanted() {
    CHECK(LauncherWanted(false, false, false, false));  // not ready: always
    CHECK(LauncherWanted(false, false, false, true));   // even when skipped once
    CHECK(LauncherWanted(true, true, false, false));    // ready, setting on
    CHECK(!LauncherWanted(true, false, false, false));  // ready, setting off
    CHECK(LauncherWanted(true, false, true, false));    // Shift forces it
    CHECK(!LauncherWanted(true, true, true, true));     // skipped once
}

void TestPlayGate() {
    {
        PlayGate gate;
        int saves = 0;
        const auto save = [&] { ++saves; return true; };
        CHECK(gate.Request(false, true, save) == PlayRequest::kStarting);
        CHECK(gate.starting());
        CHECK(gate.Request(false, true, save) == PlayRequest::kBusy); // no double trigger
        CHECK(saves == 1);
    }
    {
        PlayGate gate;
        int saves = 0;
        CHECK(gate.Request(false, false, [&] { ++saves; return true; }) == PlayRequest::kFilesNotReady);
        CHECK(saves == 0 && !gate.starting());
        CHECK(gate.Request(true, true, [&] { ++saves; return true; }) == PlayRequest::kBusy);
        CHECK(saves == 0);
    }
    {
        PlayGate gate;
        CHECK(gate.Request(false, true, [] { return false; }) == PlayRequest::kSaveFailed);
        CHECK(!gate.starting());
    }
}

void TestPlacement() {
    const std::vector<Rect> areas = {{0, 0, 1920, 1080}, {1920, 0, 3840, 1080}};
    WindowPlacement on_second{{2000, 100, 3280, 820}};
    WindowPlacement gone{{5000, 100, 6280, 820}};
    WindowPlacement tiny{{10, 10, 100, 100}};
    CHECK(PlacementIsVisible(on_second, areas));
    CHECK(!PlacementIsVisible(gone, areas));
    CHECK(!PlacementIsVisible(tiny, areas));
    CHECK(!PlacementIsVisible(on_second, std::vector<Rect>{{0, 0, 1920, 1080}})); // that display was unplugged

    PlacementTracker tracker;
    const WindowState first{{100, 100, 1380, 820}};
    tracker.Observe(first, false, 0.0);
    CHECK(!tracker.TakeSettled(10.0)); // the starting window is not news
    const WindowState moved{{200, 150, 1480, 870}};
    tracker.Observe(moved, false, 1.0);
    CHECK(!tracker.TakeSettled(1.2)); // still settling
    const auto settled = tracker.TakeSettled(1.6);
    CHECK(settled && settled->normal == moved.rect);
    CHECK(!tracker.TakeSettled(5.0)); // saved once

    WindowState maximized{{0, 0, 1920, 1040}, true, false};
    tracker.Observe(maximized, false, 6.0);
    const auto kept = tracker.TakeSettled(7.0);
    CHECK(kept && kept->maximized && kept->normal == moved.rect); // the restored rectangle is kept
    tracker.Observe(maximized, true, 8.0);
    const auto fullscreen = tracker.TakeSettled(9.0);
    CHECK(fullscreen && fullscreen->fullscreen && fullscreen->normal == moved.rect);
}

void TestOptions() {
    Display display;
    display.usable = {0, 0, 1920, 1040};
    display.bounds = {0, 0, 1920, 1080};
    display.scale = 1.0f;
    CHECK(WindowSizeFits({1280, 720}, display));
    CHECK(WindowSizeFits({1600, 900}, display));
    CHECK(!WindowSizeFits({1920, 1080}, display)); // the title bar leaves no room on a 1080p desktop
    CHECK(!WindowSizeFits({2560, 1440}, display));
    const WindowSize fitted = FitGameWindow({1920, 1080}, display);
    CHECK(fitted.width <= 1920 && fitted.height <= 1040 - 40);
    CHECK(fitted.width * 9 / 16 >= fitted.height - 1 && fitted.width * 9 / 16 <= fitted.height + 1); // shape kept

    Display large;
    large.usable = {0, 0, 3840, 2100};
    large.bounds = {0, 0, 3840, 2160};
    large.scale = 2.25f;
    CHECK(WindowSizeFits({3840, 2160}, large) == false);
    CHECK(WindowSizeFits({2560, 1440}, large));
    CHECK(FitGameWindow({1920, 1080}, large) == WindowSize({1920, 1080}));

    CHECK(WindowSizeLabel({1280, 720}) == "1280 \xC3\x97 720");
    CHECK(WindowSizeLabel(kGamePictureSize).find("1920 \xC3\x97 1080") == 0);

    std::vector<Display> displays(2);
    displays[0].bounds = {0, 0, 3840, 2160};
    displays[0].primary = true;
    displays[1].bounds = {3840, 0, 1920, 1080};
    CHECK(MonitorLabel(1, displays).find("Display 1 (primary)") == 0);
    CHECK(MonitorLabel(2, displays).find("Display 2") == 0);
    CHECK(MonitorLabel(3, displays).find("not connected") != std::string::npos);
    CHECK(DisplayForSetting(displays, 2) == &displays[1]);
    CHECK(DisplayForSetting(displays, 0) == &displays[0]);
    CHECK(DisplayForSetting(displays, 9) == &displays[0]);
    CHECK(DisplayForSetting({}, 1) == nullptr);

    int count = 0;
    for (const PageId page : kPageOrder) {
        CHECK(std::string(PageName(page)).size() > 0);
        ++count;
    }
    CHECK(count == 9);
    CHECK(std::string(PageName(kPageOrder[0])) == "Play");
    CHECK(std::string(PageName(kPageOrder[2])) == "Graphics");
    CHECK(std::string(PageName(kPageOrder[3])) == "Gameplay");
    CHECK(std::string(PageName(kPageOrder[4])) == "Seasons & Events");
    CHECK(std::string(PageName(kPageOrder[5])) == "Multiplayer");
    CHECK(std::string(PageName(kPageOrder[6])) == "Controls");
    CHECK(std::string(PageName(kPageOrder[7])) == "Trophies"); // after Controls, before About
    CHECK(std::string(PageName(kPageOrder[8])) == "About");
    CHECK(!KeyboardBindings().empty());
}

} // namespace

void TestFileBrowser(const fs::path& base) {
    const fs::path root = base / "browser";
    fs::create_directories(root / "Zeta");
    fs::create_directories(root / "alpha");
    fs::create_directories(root / ".hidden");
    for (const char* name : {"b.pkg", "A.PKG", "notes.txt", ".secret.pkg"}) {
        std::ofstream(root / name) << "data";
    }

    FolderListing listing = ListFolder(root, ".pkg", false);
    CHECK(listing.readable);
    CHECK(listing.entries.size() == 4);
    CHECK(listing.entries[0].directory && listing.entries[0].name == "alpha");  // folders first, without regard to case
    CHECK(listing.entries[1].directory && listing.entries[1].name == "Zeta");
    CHECK(!listing.entries[2].directory && listing.entries[2].name == "A.PKG"); // the extension matches in any case
    CHECK(listing.entries[2].size == 4 && listing.entries[3].name == "b.pkg");
    CHECK(ListFolder(root, "", false).entries.size() == 5);                     // every file with an empty extension
    CHECK(ListFolder(root, ".pkg", true).entries.size() == 6);                  // hidden names on request
    CHECK(!ListFolder(root / "missing", ".pkg", false).readable);
    CHECK(!ListFolder(root / "b.pkg", ".pkg", false).readable);

    fs::create_directories(base / "empty");
    const std::vector<Place> places = {{"Empty", base / "empty"}, {"Packages", root}};
    CHECK(StartingFolder(places, ".pkg") == root);                              // the first place that holds a .pkg
    CHECK(StartingFolder({{"Empty", base / "empty"}}, ".pkg") == base / "empty");
    CHECK(!StartingFolder({}, ".pkg").empty());

    const std::vector<Place> standard = StandardPlaces(root);
    CHECK(!standard.empty() && standard.front().path == root);
    for (const Place& place : StandardPlaces(root / "missing")) {
        CHECK(place.path != root / "missing");                                  // only folders that exist
    }

    CHECK(FormatSize(0) == "0 KB");
    CHECK(FormatSize(512 * 1024) == "512 KB");
    CHECK(FormatSize(5ull << 20) == "5.0 MB");
    CHECK(FormatSize(6ull << 30) == "6.0 GB");
}

// A param.sfo of a build with its identity values, unless one of them is given.
std::string SfoFor(const GameBuild& build, const char* app_ver = nullptr, const char* version = nullptr) {
    return MakeSfo({{"TITLE_ID", build.title_id},
                    {"CONTENT_ID", build.content_id},
                    {"APP_VER", app_ver ? app_ver : FinishedLayer(build).app_ver},
                    {"VERSION", version ? version : FinishedLayer(build).sfo_version}});
}

// A package's param.sfo: the identity of a base package ('gd') or an update ('gp') of a build.
std::string PackageSfo(const GameBuild& build, const char* app_ver, const char* version, const char* category) {
    return MakeSfo({{"TITLE_ID", build.title_id},
                    {"CONTENT_ID", build.content_id},
                    {"APP_VER", app_ver},
                    {"VERSION", version},
                    {"CATEGORY", category}});
}

// Each site is checked before any is written: a damaged site leaves the whole image as it was, and the error names it.
void CheckSites(std::span<const DcpResolutionSite> sites) {
    CHECK(sites.size() == std::size(kSyntheticSites));
    uint64_t size = 0;
    for (const DcpResolutionSite& site : sites) {
        size = std::max<uint64_t>(size, site.offset + site.opcode_length + 4u);
    }
    std::vector<unsigned char> image(size + 16, 0x90);
    for (const DcpResolutionSite& site : sites) {
        std::memcpy(&image[site.offset], site.opcode, site.opcode_length);
        std::memcpy(&image[site.offset + site.opcode_length], &site.value, 4);
    }
    char error[160];
    std::vector<unsigned char> patched = image;
    CHECK(dcp_apply_resolution(patched.data(), patched.size(), sites.data(), sites.size(), &dcp_resolutions[5], error, sizeof(error)));
    for (const DcpResolutionSite& site : sites) {
        uint32_t value = 0;
        std::memcpy(&value, &patched[site.offset + site.opcode_length], 4);
        CHECK(value == uint32_t(site.height ? dcp_resolutions[5].height : dcp_resolutions[5].width));
    }
    std::vector<unsigned char> damaged = image;
    const DcpResolutionSite& bad = sites[11];
    damaged[bad.offset + bad.opcode_length] ^= 1;
    const std::vector<unsigned char> before = damaged;
    CHECK(!dcp_apply_resolution(damaged.data(), damaged.size(), sites.data(), sites.size(), &dcp_resolutions[5], error, sizeof(error)));
    CHECK(damaged == before);
    char at[32];
    snprintf(at, sizeof(at), "0x%x", unsigned(bad.offset));
    CHECK(std::string(error).find(at) != std::string::npos);
}

// A base package and the updates laid over it, on the synthetic builds (Diablo III's dump is one merged package): a
// base alone is not the finished game, the update must match the base, and every other package is refused.
void TestLayers(const fs::path& base) {
    const fs::path root = base / "layers";
    fs::remove_all(root);
    const std::span<const GameBuild> synthetic = kSyntheticBuilds;

    CHECK(kBase100.layers.size() == 1 && !kBase100.layers[0].update);
    CHECK(kUpdate102.layers.size() == 2 && !kUpdate102.layers[0].update && kUpdate102.layers[1].update);
    CHECK(std::string(FinishedLayer(kBase100).app_ver) == "01.00" && std::string(FinishedLayer(kUpdate103).app_ver) == "01.03");
    CheckSites(kUpdate103.resolution_sites);

    // A package names the build whose finished game it is: the base names 1.00, each update names its own version.
    const GameCheck base_package = CheckPackageIdentity(PackageSfo(kBase100, "01.00", "01.00", "gd"), synthetic);
    CHECK(base_package.build == &kBase100 && base_package.layer == 0);
    const GameCheck identity102 = CheckPackageIdentity(PackageSfo(kUpdate102, "01.02", "01.00", "gp"), synthetic);
    CHECK(identity102.build == &kUpdate102 && identity102.layer == 1);
    const GameCheck identity103 = CheckPackageIdentity(PackageSfo(kUpdate103, "01.03", "01.00", "gp"), synthetic);
    CHECK(identity103.build == &kUpdate103 && identity103.layer == 1);
    CHECK(CheckPackageIdentity(PackageSfo(kBase100, "01.03", "01.00", "gd"), synthetic).state == GameFileState::kDifferentVersion);
    CHECK(CheckPackageIdentity(PackageSfo(kBase100, "01.01", "01.00", "gp"), synthetic).state == GameFileState::kDifferentVersion);
    CHECK(CheckPackageIdentity(PackageSfo(kRegional, "01.03", "01.00", "gp"), synthetic).state == GameFileState::kDifferentVersion);
    CHECK(CheckPackageIdentity(MakeSfo({{"TITLE_ID", kBase100.title_id}, {"CONTENT_ID", kRegional.content_id},
                                        {"APP_VER", "01.00"}, {"VERSION", "01.00"}, {"CATEGORY", "gd"}}),
                               synthetic).state == GameFileState::kDifferentVersion);
    CHECK(CheckPackageIdentity(MakeSfo({{"TITLE_ID", "CUSA00000"}, {"CONTENT_ID", kUpdate103.content_id},
                                        {"APP_VER", "01.03"}, {"VERSION", "01.00"}, {"CATEGORY", "gp"}}),
                               synthetic).state == GameFileState::kDifferentVersion);

    // The finished game is identified by its finished layer: each version names its own build.
    CHECK(CheckSfoIdentity(SfoFor(kBase100), synthetic).build == &kBase100);
    CHECK(CheckSfoIdentity(SfoFor(kUpdate102), synthetic).build == &kUpdate102);
    CHECK(CheckSfoIdentity(SfoFor(kUpdate103), synthetic).build == &kUpdate103);
    CHECK(CheckSfoIdentity(SfoFor(kBase100, "01.01"), synthetic).state == GameFileState::kDifferentVersion);
    CHECK(CheckSfoIdentity(SfoFor(kUpdate103, "01.00"), synthetic).build == &kBase100);

    // Packages reach the installer as identities: a base starts an install, an update needs its base build, and an
    // update is never laid over another title's game.
    const fs::path pkg = root / "packages";
    const GameRoots empty{root / "install" / "prepared", root / "install" / "image"};
    WriteAll(pkg / "base.pkg", MakePackage(PackageSfo(kBase100, "01.00", "01.00", "gd")));
    CHECK(InstallGame(pkg / "base.pkg", empty, {}, synthetic).status == InstallStatus::kUnsupportedPackage);
    WriteAll(pkg / "update-102.pkg", MakePackage(PackageSfo(kUpdate102, "01.02", "01.00", "gp")));
    CHECK(InstallGame(pkg / "update-102.pkg", empty, {}, synthetic).status == InstallStatus::kUpdateNeedsBase);
    WriteAll(pkg / "update-103.pkg", MakePackage(PackageSfo(kUpdate103, "01.03", "01.00", "gp")));
    CHECK(InstallGame(pkg / "update-103.pkg", empty, {}, synthetic).status == InstallStatus::kUpdateNeedsBase);
    WriteAll(pkg / "other-update.pkg", MakePackage(PackageSfo(kRegional, "01.03", "01.00", "gp")));
    CHECK(InstallGame(pkg / "other-update.pkg", empty, {}, synthetic).status == InstallStatus::kWrongVersion);
    const GameBuild update_only[] = {kUpdate103}; // an update without its base build has nothing to be laid over
    CHECK(InstallGame(pkg / "update-103.pkg", empty, {}, update_only).status == InstallStatus::kWrongVersion);
    GameBuild other_title = kBase100;
    other_title.title_id = kRegional.title_id;
    const GameBuild mixed[] = {other_title, kUpdate103};
    CHECK(BaseBuildOf(kUpdate102, synthetic) == &kBase100 && BaseBuildOf(kUpdate103, synthetic) == &kBase100);
    CHECK(BaseBuildOf(kBase100, synthetic) == nullptr && BaseBuildOf(kRegional, synthetic) == nullptr);
    CHECK(BaseBuildOf(kUpdate103, update_only) == nullptr && BaseBuildOf(mixed[1], mixed) == nullptr);

    Fixture installed(root, "installed-1.03", kUpdate103);
    const GameRoots present{root / "present" / "prepared", root / "present" / "image"};
    fs::create_directories(BuildPaths(present, kUpdate103).app0.parent_path());
    fs::create_directories(BuildPaths(present, kUpdate103).image_dir.parent_path());
    fs::copy(installed.paths.app0, BuildPaths(present, kUpdate103).app0, fs::copy_options::recursive);
    fs::copy(installed.paths.image_dir, BuildPaths(present, kUpdate103).image_dir, fs::copy_options::recursive);
    CHECK(InstallGame(pkg / "update-103.pkg", present, {}, installed.builds).status == InstallStatus::kUpToDate);
    InstallHooks reinstall;
    reinstall.replace_active = true;
    CHECK(InstallGame(pkg / "update-103.pkg", present, reinstall, installed.builds).status != InstallStatus::kUpToDate);

    // Each version's own files: 1.00 is complete without any update file; 1.02 and 1.03 need theirs.
    {
        Fixture base_game(root, "base100-complete", kBase100);
        CHECK(!fs::exists(base_game.paths.app0 / "CPKs" / "Patch.cpk") &&
              !fs::exists(base_game.paths.app0 / "sce_discmap_patch.plt"));
        CHECK(base_game.State() == GameFileState::kValid);
    }
    for (const GameBuild* build : {&kUpdate102, &kUpdate103}) {
        Fixture update(root, "update-complete", *build);
        CHECK(update.State() == GameFileState::kValid);
        fs::remove(update.paths.app0 / "CPKs" / "Patch.cpk");
        CHECK(update.State() == GameFileState::kMissing);
        WriteAll(update.paths.app0 / "CPKs" / "Patch.cpk", "patch archive");
        fs::remove(update.paths.app0 / "sce_discmap_patch.plt");
        CHECK(update.State() == GameFileState::kMissing);
    }
    for (const GameBuild* build : {&kBase100, &kUpdate102, &kUpdate103}) {
        Fixture other(root, "other-eboot", *build);
        WriteAll(other.paths.app0 / "eboot.bin", "a different eboot");
        CHECK(other.State() == GameFileState::kDifferentVersion);
    }

    // The base 1.00 with an update laid over it: the merged tree is that update's build, the base is not changed, and
    // a 1.02 folder installed earlier survives the 1.03 update.
    Fixture base_game(root, "base-1.00", kBase100);
    const auto write_update = [&](const fs::path& dir, const GameBuild& build, const char* app_ver, const char* tag) {
        WriteAll(dir / "eboot.bin", std::string("eboot ") + tag);
        WriteAll(dir / "CPKs" / "Patch.cpk", std::string("archive ") + tag);
        WriteAll(dir / "sce_discmap_patch.plt", std::string("discmap ") + tag);
        WriteAll(dir / "sce_sys" / "param.sfo", PackageSfo(build, app_ver, "01.00", "gp"));
    };
    const fs::path update102 = root / "update-1.02", update103 = root / "update-1.03";
    write_update(update102, kUpdate102, "01.02", "1.02");
    write_update(update103, kUpdate103, "01.03", "1.03");
    const std::string sha102 = Sha256Hex(update102 / "eboot.bin"), sha103 = Sha256Hex(update103 / "eboot.bin");
    GameBuild with102 = kUpdate102, with103 = kUpdate103;
    with102.eboot_sha256 = sha102.c_str();
    with103.eboot_sha256 = sha103.c_str();
    const std::vector<GameBuild> builds = {base_game.build, with102, with103};

    const fs::path staged102 = root / "staged-1.02";
    CHECK(StageUpdate(base_game.paths.app0, update102, staged102).ok());
    CHECK(CheckGameTree(staged102, builds).build == &builds[1]);
    CHECK(CheckGameTree(staged102, builds).state == GameFileState::kValid);
    CHECK(ReadAll(staged102 / "eboot.bin") == "eboot 1.02" && ReadAll(staged102 / "CPKs" / "CoreCommon.cpk") == "data");
    CHECK(ReadAll(staged102 / "CPKs" / "Patch.cpk") == "archive 1.02");

    const fs::path staged103 = root / "staged-1.03";
    CHECK(StageUpdate(base_game.paths.app0, update103, staged103).ok());
    CHECK(CheckGameTree(staged103, builds).state == GameFileState::kValid && CheckGameTree(staged103, builds).build == &builds[2]);

    // Overlaying moves the update's files into the staged game, so each staging needs its own copy.
    const fs::path installed102 = root / "installed-1.02";
    fs::rename(staged102, installed102);
    const fs::path upgraded103 = root / "upgraded-1.03";
    write_update(update103, kUpdate103, "01.03", "1.03");
    CHECK(StageUpdate(base_game.paths.app0, update103, upgraded103).ok());
    CHECK(CheckGameTree(upgraded103, builds).build == &builds[2]);
    CHECK(CheckGameTree(installed102, builds).build == &builds[1] && ReadAll(installed102 / "eboot.bin") == "eboot 1.02");
    CHECK(CheckGameTree(base_game.paths.app0, builds).build == &builds[0] && ReadAll(base_game.paths.app0 / "eboot.bin") == kEboot);

    {
        Fixture merged(root, "merged", kUpdate103);
        CHECK(merged.State() == GameFileState::kValid);
        WriteAll(merged.paths.app0 / "eboot.bin", "base eboot");
        CHECK(merged.State() == GameFileState::kDifferentVersion);
    }
}

// The supported build, Diablo III CUSA00434 1.47 Europe: its identity, its files and the boot image report that
// names it. Regional archives, which it has none of, and the checks that keep one build's files out of another
// build's folders use the synthetic builds.
void TestBuilds(const fs::path& base) {
    CHECK(SupportedBuilds().size() == 1);
    CHECK(std::string(kD3.title_id) == "CUSA00434" && std::string(kD3.content_id) == "EP0002-CUSA00434_00-D3ULTIMATEEVIL00");
    CHECK(std::string(kD3.version) == "1.47" && std::string(kD3.folder) == "CUSA00434-1.47");
    CHECK(std::string(kD3.eboot_sha256) == "680387c887625dbeaef0c46fac54a893fcb45eac428c85632acb06e6062a3176");
    CHECK(kD3.regional_archive == nullptr && kD3.extra_files.empty() && kD3.resolution_sites.size() == 4);
    CHECK(std::string(kD3.label) == "CUSA00434 1.47 Europe" && std::string(kD3.region) == "Europe");
    // One merged package (base and update 1.47): a single layer, nothing is laid over a base.
    CHECK(kD3.layers.size() == 1 && std::string(FinishedLayer(kD3).app_ver) == "01.00" &&
          std::string(FinishedLayer(kD3).sfo_version) == "01.47" && !FinishedLayer(kD3).update);
    CHECK(BaseBuildOf(kD3) == nullptr);

    CHECK(CheckSfoIdentity(SfoFor(kD3)).build == &kD3);
    CHECK(CheckSfoIdentity(SfoFor(kD3, "01.01")).state == GameFileState::kDifferentVersion);
    CHECK(CheckSfoIdentity(SfoFor(kD3, nullptr, "01.46")).state == GameFileState::kDifferentVersion);
    CHECK(CheckSfoIdentity(MakeSfo({{"TITLE_ID", "CUSA00000"},
                                    {"CONTENT_ID", std::string(kD3.content_id)},
                                    {"APP_VER", std::string(FinishedLayer(kD3).app_ver)},
                                    {"VERSION", std::string(FinishedLayer(kD3).sfo_version)}})).state == GameFileState::kDifferentVersion);
    CHECK(CheckSfoIdentity(MakeSfo({{"TITLE_ID", std::string(kD3.title_id)},
                                    {"CONTENT_ID", "EP0002-CUSA00434_00-OTHERCONTENT0000"},
                                    {"APP_VER", std::string(FinishedLayer(kD3).app_ver)},
                                    {"VERSION", std::string(FinishedLayer(kD3).sfo_version)}})).state == GameFileState::kDifferentVersion);
    const GameCheck package = CheckPackageIdentity(PackageSfo(kD3, "01.00", "01.47", "gd"));
    CHECK(package.build == &kD3 && package.layer == 0);
    // An update package (CATEGORY gp) is not the merged package, even with its versions.
    CHECK(CheckPackageIdentity(PackageSfo(kD3, "01.00", "01.47", "gp")).state == GameFileState::kDifferentVersion);
    CHECK(CheckPackageIdentity(PackageSfo(kD3, "01.01", "01.47", "gd")).state == GameFileState::kDifferentVersion);
    CHECK(InstalledGameName(GameFileState::kValid, &kD3) == "PS4 CUSA00434 1.47 Europe");

    // The boot image report names its build by title and eboot hash, and by APP_VER when it has one.
    const fs::path report_dir = base / "build-report";
    const auto build_label = [&](const char* title, const char* sha, const char* app_ver = nullptr) {
        const std::string app = app_ver ? std::string(",\n  \"app_ver\": \"") + app_ver + "\"" : std::string();
        WriteAll(report_dir / "image.json", std::string("{\n  \"title_id\": \"") + title + "\",\n  \"eboot_sha256\": \"" + sha + "\"" + app + "\n}");
        DcpGameBuild game{};
        return dcp_game_build(report_dir.string().c_str(), &game) ? std::string(game.label) : std::string();
    };
    CHECK(build_label("CUSA00434", kD3.eboot_sha256) == kD3.label);
    CHECK(build_label("CUSA00434", kD3.eboot_sha256, "01.00") == kD3.label);
    CHECK(build_label("CUSA00434", kD3.eboot_sha256, "01.47").empty()); // the report's app_ver is APP_VER, not VERSION
    CHECK(build_label("CUSA00434", kPlaceholderSha).empty());
    CHECK(build_label("CUSA00000", kD3.eboot_sha256).empty());
    WriteAll(report_dir / "image.json", "{\n  \"title_id\": \"CUSA00434\",\n  \"eboot_sha256\": \"" + std::string(kD3.eboot_sha256) + "\"\n}");
    DcpGameBuild d3_game{};
    CHECK(dcp_game_build(report_dir.string().c_str(), &d3_game) == 1);
    CHECK(d3_game.resolution_site_count == 4 && std::string(d3_game.label) == kD3.label);

    {
        Fixture d3(base, "d3-valid");
        CHECK(d3.State() == GameFileState::kValid);
        CHECK(!fs::exists(d3.paths.app0 / kRegional.regional_archive));
    }
    {
        Fixture regional(base, "regional-valid", kRegional);
        CHECK(regional.State() == GameFileState::kValid);
        fs::remove(regional.paths.app0 / kRegional.regional_archive);
        WriteAll(regional.paths.app0 / "CPKs" / "Patch.cpk", "data"); // another build's archive does not stand in for it
        CHECK(regional.State() == GameFileState::kMissing);
    }
    {
        Fixture regional(base, "regional-other-eboot", kRegional);
        WriteAll(regional.paths.app0 / "eboot.bin", "a different build");
        CHECK(regional.State() == GameFileState::kDifferentVersion);
    }

    {
        Fixture source(base, "regional-install-source", kRegional);
        const GameRoots roots{base / "regional-install" / "prepared", base / "regional-install" / "image"};
        const GameBuild both[] = {kD3, source.build};
        WriteAll(BuildPaths(roots, kD3).app0 / kPreparedMarker, "d3 installed");
        CHECK(InstallGame(source.paths.app0, roots, {}, both).status == InstallStatus::kPrepareFailed);
        CHECK(ReadAll(BuildPaths(roots, kD3).app0 / kPreparedMarker) == "d3 installed");
        CHECK(!fs::exists(BuildPaths(roots, kRegional).app0));
    }

    {
        const GameRoots roots{base / "active" / "prepared", base / "active" / "image"};
        const GameBuild both[] = {kD3, kRegional};
        fs::remove_all(base / "active");
        CHECK(ActiveBuildPaths(roots, both).app0 == BuildPaths(roots, kD3).app0);
        CHECK(ActiveBuildPaths(roots).app0 == BuildPaths(roots, kD3).app0);
        const fs::path d3_marker = BuildPaths(roots, kD3).app0 / kPreparedMarker;
        const fs::path regional_marker = BuildPaths(roots, kRegional).app0 / kPreparedMarker;
        WriteAll(d3_marker, "{\"version\": \"1.47\", \"scope\": \"full\"}");
        WriteAll(regional_marker, "{\"version\": \"1.02\", \"scope\": \"full\"}");
        fs::last_write_time(d3_marker, fs::last_write_time(regional_marker) - std::chrono::hours(1));
        CHECK(ActiveBuildPaths(roots, both).app0 == BuildPaths(roots, kRegional).app0);
        CHECK(ActiveBuildPaths(roots, both).image_dir == BuildPaths(roots, kRegional).image_dir);
        CHECK(RootsOf(BuildPaths(roots, kRegional)).prepared == roots.prepared);
        fs::last_write_time(d3_marker, fs::last_write_time(regional_marker) + std::chrono::hours(1));
        CHECK(ActiveBuildPaths(roots, both).app0 == BuildPaths(roots, kD3).app0);
    }
}

// What the About page names the installed game: each complete build by its own label, and nothing when no supported
// build is complete. The active build is the complete game prepared last.
void TestInstalledGameName(const fs::path& base) {
    const fs::path root = base / "installed-name";
    fs::remove_all(root);
    const GameRoots roots{root / "prepared", root / "image"};

    const GameCheck none = CheckGameFiles(ActiveBuildPaths(roots));
    CHECK(none.state == GameFileState::kMissing && none.build == nullptr);
    CHECK(InstalledGameName(none.state, none.build) == "Not installed");

    const auto named = [](const Fixture& fixture) {
        const GameCheck check = CheckGameFiles(fixture.paths, fixture.builds);
        return InstalledGameName(check.state, check.build);
    };
    Fixture d3(root, "d3");
    Fixture base100(root, "base100", kBase100);
    Fixture update102(root, "update102", kUpdate102);
    Fixture regional(root, "regional", kRegional);
    CHECK(named(d3) == "PS4 CUSA00434 1.47 Europe");
    CHECK(named(base100) == "PS4 CUSA99001 1.00 Testland");
    CHECK(named(update102) == "PS4 CUSA99001 1.02 Testland");
    CHECK(named(regional) == "PS4 CUSA99002 1.02 Elsewhere");
    fs::remove(update102.paths.app0 / kUpdate102.regional_archive);
    CHECK(named(update102) == "Not installed");

    const GameRoots active{root / "active" / "prepared", root / "active" / "image"};
    const GamePaths base_paths = BuildPaths(active, kBase100), update_paths = BuildPaths(active, kUpdate103);
    WriteAll(base_paths.app0 / kPreparedMarker, "{\n  \"version\": \"1.00\",\n  \"scope\": \"full\"\n}");
    CHECK(ActiveBuildPaths(active, kSyntheticBuilds).app0 == base_paths.app0);
    CHECK(ActiveBuildPaths(active).app0 == BuildPaths(active, kD3).app0); // other titles' folders are not the game
    WriteAll(update_paths.app0 / kPreparedMarker, "{\n  \"version\": \"1.03\",\n  \"scope\": \"full\"\n}");
    fs::last_write_time(base_paths.app0 / kPreparedMarker,
                        fs::last_write_time(update_paths.app0 / kPreparedMarker) - std::chrono::hours(1));
    CHECK(ActiveBuildPaths(active, kSyntheticBuilds).app0 == update_paths.app0);
}

// Gives an installed fixture its own eboot, so its fingerprint names it among the builds of its title.
void GiveEboot(Fixture& fixture, const char* eboot) {
    WriteAll(fixture.paths.app0 / "eboot.bin", eboot);
    fixture.eboot_sha = Sha256Hex(fixture.paths.app0 / "eboot.bin");
    fixture.build.eboot_sha256 = fixture.eboot_sha.c_str();
    fixture.builds = {fixture.build};
    fixture.Rebuild();
}

// Selecting a package makes the exact build it names the active one, older or newer than the active build. A complete
// prepared folder is activated without copying; a missing one goes through the installation path. Diablo III is one
// build; the switching is tested among it and the synthetic builds.
void TestActivation(const fs::path& base) {
    const fs::path root = base / "activation";
    fs::remove_all(root);
    Fixture d3(root, "d3"), regional(root, "regional", kRegional);
    Fixture base100(root, "base100", kBase100), update102(root, "update102", kUpdate102),
        update103(root, "update103", kUpdate103);
    GiveEboot(base100, "eboot 1.00");
    GiveEboot(update102, "eboot 1.02");
    GiveEboot(update103, "eboot 1.03");
    const std::vector<GameBuild> builds = {d3.build, base100.build, update102.build, update103.build, regional.build};
    // Indexes: 0 Diablo III, 1 base 1.00, 2 update 1.02, 3 update 1.03, 4 the other title. The roots are laid out like
    // the game's folder next to the executable, so ResolvePaths sees the same folders.
    const GameRoots roots{root / "exe" / "game" / "prepared", root / "exe" / "game" / "image"};
    const auto place = [&](const Fixture& fixture) {
        const GamePaths target = BuildPaths(roots, fixture.build);
        fs::create_directories(target.app0.parent_path());
        fs::create_directories(target.image_dir.parent_path());
        const auto copy = fs::copy_options::recursive | fs::copy_options::overwrite_existing;
        fs::copy(fixture.paths.app0, target.app0, copy);
        fs::copy(fixture.paths.image_dir, target.image_dir, copy);
    };
    const auto remove_build = [&](size_t index) {
        fs::remove_all(BuildPaths(roots, builds[index]).app0);
        fs::remove_all(BuildPaths(roots, builds[index]).image_dir);
    };
    for (const Fixture* fixture : {&d3, &base100, &update102, &update103, &regional}) {
        place(*fixture);
    }
    CHECK(LastPreparedBuild(GameRoots{root / "none", root / "none-image"}, builds) == nullptr);

    // Makes builds[active] the newest prepared build; the others are older.
    const auto make_active = [&](size_t active) {
        const auto now = fs::file_time_type::clock::now();
        for (size_t i = 0; i < builds.size(); ++i) {
            fs::last_write_time(BuildPaths(roots, builds[i]).app0 / kPreparedMarker,
                                i == active ? now : now - std::chrono::hours(1));
        }
    };
    const auto active = [&] { return CheckGameFiles(ActiveBuildPaths(roots, builds), builds); };

    const fs::path pkg = root / "packages";
    WriteAll(pkg / "base-100.pkg", MakePackage(PackageSfo(kBase100, "01.00", "01.00", "gd")));
    WriteAll(pkg / "update-102.pkg", MakePackage(PackageSfo(kUpdate102, "01.02", "01.00", "gp")));
    WriteAll(pkg / "update-103.pkg", MakePackage(PackageSfo(kUpdate103, "01.03", "01.00", "gp")));
    WriteAll(pkg / "d3.pkg", MakePackage(PackageSfo(kD3, "01.00", "01.47", "gd")));
    WriteAll(pkg / "regional.pkg", MakePackage(SfoFor(kRegional)));
    const auto select = [&](const char* name) { return InstallGame(pkg / name, roots, {}, builds); };
    // Selects a package while builds[from] is active; true when builds[to] is activated with no game data copied.
    const auto switches = [&](size_t from, const char* name, size_t to) {
        make_active(from);
        const InstallResult result = select(name);
        return result.status == InstallStatus::kActivated && result.build == &builds[to] && result.bytes == 0 &&
               result.files == 0 && active().build == &builds[to];
    };

    CHECK(switches(1, "update-102.pkg", 2));
    CHECK(switches(1, "update-103.pkg", 3));
    CHECK(switches(2, "base-100.pkg", 1));
    CHECK(switches(2, "update-103.pkg", 3));
    CHECK(switches(3, "base-100.pkg", 1));
    CHECK(switches(3, "update-102.pkg", 2));
    // The activated build becomes the newest even when another marker is not older than the clock: the same clock
    // tick (which made this check flaky), or a time ahead of it.
    for (const auto ahead : {std::chrono::hours(0), std::chrono::hours(1)}) {
        make_active(1);
        fs::last_write_time(BuildPaths(roots, builds[1]).app0 / kPreparedMarker,
                            fs::file_time_type::clock::now() + ahead);
        const InstallResult result = select("update-102.pkg");
        CHECK(result.status == InstallStatus::kActivated && active().build == &builds[2]);
    }

    // Only the exact active build is up to date; its game files and the other builds' are left alone.
    make_active(3);
    const fs::path archive_102 = BuildPaths(roots, builds[2]).app0 / "CPKs" / "CoreCommon.cpk";
    const fs::file_time_type archive_time = fs::last_write_time(archive_102);
    CHECK(select("update-103.pkg").status == InstallStatus::kUpToDate && active().build == &builds[3]);
    CHECK(select("update-102.pkg").status == InstallStatus::kActivated && fs::last_write_time(archive_102) == archive_time);
    make_active(1);
    CHECK(select("base-100.pkg").status == InstallStatus::kUpToDate && active().build == &builds[1]);

    // A prepared 1.03 that fails the check is not activated; the active 1.00 stays.
    make_active(1);
    const fs::path eboot_103 = BuildPaths(roots, builds[3]).app0 / "eboot.bin";
    WriteAll(eboot_103, "changed");
    CHECK(!select("update-103.pkg").ok() && active().build == &builds[1]);
    WriteAll(eboot_103, "eboot 1.03");

    // A missing 1.03 goes through the installation path: the base 1.00 is enough, 1.02 is not needed. A missing base
    // is reported as such.
    make_active(1);
    remove_build(2);
    remove_build(3);
    CHECK(select("update-103.pkg").status == InstallStatus::kUnsupportedPackage && active().build == &builds[1]);
    remove_build(1);
    CHECK(select("update-103.pkg").status == InstallStatus::kUpdateNeedsBase);
    place(base100);
    place(update102);
    place(update103);

    // The three versions are prepared side by side; switching between them leaves each one whole.
    make_active(2);
    for (const size_t index : {1, 2, 3}) {
        const GameCheck check = CheckGameFiles(BuildPaths(roots, builds[index]), builds);
        CHECK(check.state == GameFileState::kValid && check.build == &builds[index]);
    }
    CHECK(std::string(active().build->label) == "CUSA99001 1.02 Testland");
    CHECK(InstalledGameName(active().state, active().build) == "PS4 CUSA99001 1.02 Testland");

    // The single-version builds: selecting the active one is up to date. The loader runs the Diablo III folder.
    CHECK(switches(3, "d3.pkg", 0));
    CHECK(select("d3.pkg").status == InstallStatus::kUpToDate && active().build == &builds[0]);
    const Paths loader = ResolvePaths(PathRequest{}, root / "exe");
    CHECK(loader.app0 == BuildPaths(roots, builds[0]).app0 && loader.image_dir == BuildPaths(roots, builds[0]).image_dir);
    CHECK(switches(0, "regional.pkg", 4));
    CHECK(select("regional.pkg").status == InstallStatus::kUpToDate && active().build == &builds[4]);

    CHECK(std::string(DescribeInstall(InstallStatus::kUpToDate).title) == "Already up to date");
    CHECK(std::string(DescribeInstall(InstallStatus::kActivated).title) == "Game activated");
}

int main(int argc, char** argv) {
    // dcp-launcher-tests --check-game <app0> <image dir>: the readiness check on real folders, read-only.
    if (argc == 4 && std::string(argv[1]) == "--check-game") {
        const GameCheck check = CheckGameFiles({PathFromUtf8(argv[2]), PathFromUtf8(argv[3])});
        std::printf("%s%s%s\neboot.bin SHA-256 %s\n", StateName(check.state), check.detail.empty() ? "" : ": ",
                    check.detail.c_str(), check.eboot_sha256.c_str());
        return check.state == GameFileState::kValid ? 0 : 1;
    }
    // dcp-launcher-tests --install <.pkg or game folder> <prepared root> <image root>: the launcher's installer without its
    // window.
    if (argc == 5 && std::string(argv[1]) == "--install") {
        InstallHooks hooks;
        hooks.phase = [](const char* phase) { std::printf("%s\n", phase); };
        hooks.progress = [last = -1](uint64_t done, uint64_t total) mutable {
            const int percent = total ? int(done * 100 / total) : 0;
            if (percent / 10 != last / 10) {
                std::printf("  %d%%\n", percent);
            }
            last = percent;
            return true;
        };
        const InstallResult result =
            InstallGame(PathFromUtf8(argv[2]), {PathFromUtf8(argv[3]), PathFromUtf8(argv[4])}, hooks);
        const InstallMessage message = DescribeInstall(result.status);
        std::printf("%s: %s%s%s (%zu files, %zu linked, %llu bytes)\n", message.title.c_str(), message.text.c_str(),
                    result.detail.empty() ? "" : " - ", result.detail.c_str(), result.files, result.linked,
                    static_cast<unsigned long long>(result.bytes));
        return result.ok() ? 0 : 1;
    }

    const fs::path base = fs::temp_directory_path() / ("dcp_launcher_tests_" + std::to_string(getpid()));
    fs::remove_all(base);
    fs::create_directories(base);

    TestSha256AndJson(base);
    TestGameFiles(base);
    TestFingerprintMatchesProfile();
    TestSettings(base);
    TestPaths();
    TestLogNumbering(base);
    TestDefaultLogFolders(base);
    TestEnvironmentVariables();
    TestCorrectnessStaysFixed();
    TestPngDecoder();
    TestInstaller(base);
    TestVideoCoreSettings(base);
    TestDefaultsAgree();
    TestWindowTitle();
    TestRenderResolution(base);
    TestTextLanguage(base);
    TestSeasonSettings(base);
    TestMultiplayerSettings(base);
    TestControllerBindings(base);
    TestLanguageInstalled(base);
    TestAspectRatio(base);
    TestGraphicsQuality(base);
    TestGraphicsCard(base);
    TestLauncherWanted();
    TestPlayGate();
    TestPlacement();
    TestOptions();
    TestFileBrowser(base);
    TestBuilds(base);
    TestLayers(base);
    TestInstalledGameName(base);
    TestActivation(base);

    std::error_code ec;
    fs::remove_all(base, ec);
    const fs::path redirected = fs::temp_directory_path() / "dcp_launcher_tests_log"; // kept: the log stays open
    fs::remove_all(redirected, ec);
    TestLogRedirect(redirected);
    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    runtime_log_flush();
    return g_failures ? 1 : 0;
}
