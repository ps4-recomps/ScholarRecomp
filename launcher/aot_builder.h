// Cross-platform on-device ARM64 AOT builder & Android SAF file-picker bridge for the unified DS2 launcher.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace dcp {

enum class AotState {
    kReady,         // app0 + boot.bin + matching game_aot.bin all present and valid
    kNeedGameFiles, // app0/eboot.bin or bundled PRXs / param.sfo missing
    kNeedBuild,     // app0 present, but boot.bin or game_aot.bin missing/outdated
};

struct AotCheck {
    AotState state = AotState::kNeedGameFiles;
    std::string title_id;
    std::string app_ver;
    uint64_t boot_bytes = 0;
    uint64_t aot_bytes = 0;
    std::string driver_name; // active custom Vulkan driver in <base>/driver/, empty if system
};

// Returns false to cancel (when supported).
using AotProgressFn = std::function<bool(const std::string& stage, int64_t done, int64_t total)>;

// Inspects `app0` and `image_dir` (which holds boot.bin, content.bin, game_aot.bin) + optional `driver_dir`.
AotCheck CheckAotInstall(const std::filesystem::path& app0,
                         const std::filesystem::path& image_dir,
                         const std::filesystem::path& driver_dir = {});

#ifdef DCP_AOT_DYNAMIC
// Builds boot.bin + content.bin + image.json and compiles all functions in-process into <image_dir>/game_aot.bin.
// Returns empty string on success, else error description.
std::string BuildAotBundle(const std::filesystem::path& app0,
                           const std::filesystem::path& image_dir,
                           const AotProgressFn& progress = {});
#endif

#ifndef _WIN32
// Extracts a PS4 fPKG from an open POSIX fd (e.g. Android SAF ParcelFileDescriptor) into `app0`.
// Closes `fd` when finished. Returns empty string on success, else error description.
std::string ExtractPkgFromFd(int fd,
                             const std::filesystem::path& app0,
                             const AotProgressFn& progress = {});
#endif

#ifdef __ANDROID__
// Triggers Android SAF document picker via Ds2Activity; poll results each frame in the launcher loop.
bool AndroidRequestPickPkg();
bool AndroidRequestPickDriver();
// Returns >= 0 fd when a PKG was picked (caller owns fd via ExtractPkgFromFd); -1 if nothing pending; -2 if cancelled.
int AndroidPollPickedPkgFd();
// Returns true if a driver pick completed (`out_name` = installed filename, or empty on error/cancel, `out_err` on error).
bool AndroidPollPickedDriver(std::string& out_name, std::string& out_err);
// Re-stages <ext>/driver/*.so into filesDir/driver/ and updates DCP_VULKAN_DRIVER env vars immediately.
void AndroidRefreshVulkanDriver();
#endif

} // namespace dcp
