// The supported game builds. scripts/game_profiles.py mirrors the identity fields; tests/launcher_tests.cpp checks they agree.
#pragma once

#include <cstddef>
#include <span>
#include <string>

#include "dcp_resolution.h"

namespace dcp {

inline constexpr char kGameTitle[] = "Dark Souls II: Scholar of the First Sin";
inline constexpr char kPortRepository[] = "(not published yet)";

// A package of a build, by its param.sfo APP_VER and VERSION. An update (CATEGORY gp) is applied over the packages
// before it.
struct PackageLayer {
    const char* app_ver;
    const char* sfo_version;
    bool update;
};

struct GameBuild {
    const char* title_id;
    const char* content_id;
    const char* version;          // the profile version: the preparation marker's "version"
    const char* folder;           // under game\prepared and build\image; distinct for each build
    const char* eboot_sha256;     // lower-case hex of the finished game's eboot.bin
    const char* regional_archive; // nullptr when the build has none
    std::span<const char* const> extra_files; // the other files of the build's update, required like the archive
    const char* label;            // the name the log, the launcher and the loader show
    const char* region;
    std::span<const PackageLayer> layers; // base package first; the last layer is the finished game
    std::span<const DcpResolutionSite> resolution_sites;
};

// The supported builds.
std::span<const GameBuild> SupportedBuilds();

// The finished game's layer: its param.sfo is the one of the installed game.
const PackageLayer& FinishedLayer(const GameBuild& build);

// The build whose base package a build's update is laid over, or nullptr when the build has no update.
const GameBuild* BaseBuildOf(const GameBuild& build, std::span<const GameBuild> builds = SupportedBuilds());

std::string SupportedBuildsText();

// Files every complete game folder has, whatever the build.
inline constexpr const char* kSharedGameFiles[] = {
    "eboot.bin",
    "sce_discmap.plt",
    "shader/flvershader_sm5.bnd",
    "sce_module/libc.prx",
    "sce_module/libSceFios2.prx",
    "sce_sys/param.sfo",
};

// Linked after the eboot in this order: libc.prx needs libSceFios2.prx.
inline constexpr const char* kBundledModules[] = {"libc.prx", "libSceFios2.prx"};

// Written last into a prepared game folder (scripts/game_view.py writes the same one).
inline constexpr char kPreparedMarker[] = ".dcp_view.json";

} // namespace dcp
