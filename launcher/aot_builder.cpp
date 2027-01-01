#include "aot_builder.h"
#include "trophy_content.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <thread>

#include "boot_image.h"
#include "game_files.h"
#include "pkg_extract.h"
#include "recomp/runtime/aot_bundle.h"

#ifdef DCP_AOT_DYNAMIC
#include "recomp/boot_image.h"
#include "recomp/cfg.h"
#include "recomp/eh_frame.h"
#include "recomp/lifter.h"
#endif

#ifndef _WIN32
#include <unistd.h>
#endif

#ifdef __ANDROID__
#include <SDL3/SDL_system.h>
#include <android/log.h>
#include <jni.h>
#define AOT_LOGI(...) __android_log_print(ANDROID_LOG_INFO,  "DS2Launcher", __VA_ARGS__)
#define AOT_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "DS2Launcher", __VA_ARGS__)
#else
#define AOT_LOGI(...) do { std::printf("Launcher: " __VA_ARGS__); std::printf("\n"); } while (0)
#define AOT_LOGE(...) do { std::fprintf(stderr, "Launcher ERROR: " __VA_ARGS__); std::fprintf(stderr, "\n"); } while (0)
#endif

namespace dcp {
namespace {

namespace fs = std::filesystem;

bool ReadU64Le(std::ifstream& in, uint64_t& out) {
    uint8_t b[8];
    if (!in.read(reinterpret_cast<char*>(b), 8)) return false;
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | b[i];
    out = v;
    return true;
}

bool ReadBootSig(const fs::path& boot_path, uint64_t& image_size, uint64_t& entry) {
    std::ifstream in(boot_path, std::ios::binary);
    if (!in) return false;
    char magic[8];
    if (!in.read(magic, 8) || std::memcmp(magic, "DCPBOOT1", 8) != 0) return false;
    return ReadU64Le(in, image_size) && ReadU64Le(in, entry);
}

bool IsAotBundleValid(const fs::path& aot_path, uint64_t boot_size, uint64_t boot_entry, uint64_t& out_size) {
    std::error_code ec;
    const auto fsz = fs::file_size(aot_path, ec);
    if (ec || fsz < sizeof(Ds2AotBundleHeader)) return false;
    std::ifstream in(aot_path, std::ios::binary);
    if (!in) return false;
    Ds2AotBundleHeader hdr{};
    if (!in.read(reinterpret_cast<char*>(&hdr), sizeof(hdr))) return false;
    if (std::memcmp(hdr.magic, DS2_AOT_BUNDLE_MAGIC, 8) != 0) return false;
    if (hdr.version != DS2_AOT_BUNDLE_VERSION || hdr.lifter_version != DS2_AOT_LIFTER_VERSION) return false;
    if (hdr.boot_image_size != boot_size || hdr.boot_entry != boot_entry) return false;
    if (hdr.code_size < DS2_AOT_BRIDGE_SIZE || hdr.code_file_off + hdr.code_size > fsz) return false;
    out_size = fsz;
    return true;
}

} // namespace

AotCheck CheckAotInstall(const fs::path& app0, const fs::path& image_dir, const fs::path& driver_dir) {
    AotCheck res;
    std::error_code ec;

    if (!driver_dir.empty() && fs::is_directory(driver_dir, ec)) {
        for (const auto& e : fs::directory_iterator(driver_dir, ec)) {
            if (e.is_regular_file() && e.path().extension() == ".so") {
                res.driver_name = e.path().filename().string();
                break;
            }
        }
    }

    const bool has_app0 = fs::is_regular_file(app0 / "eboot.bin", ec) &&
                          fs::is_regular_file(app0 / "sce_module" / "libc.prx", ec) &&
                          fs::is_regular_file(app0 / "sce_module" / "libSceFios2.prx", ec) &&
                          fs::is_regular_file(app0 / "sce_sys" / "param.sfo", ec);
    if (!has_app0) {
        res.state = AotState::kNeedGameFiles;
        return res;
    }

    if (std::ifstream sf(app0 / "sce_sys" / "param.sfo", std::ios::binary); sf) {
        std::string sfo((std::istreambuf_iterator<char>(sf)), {});
        res.title_id = SfoString(sfo, "TITLE_ID");
        res.app_ver = SfoString(sfo, "APP_VER");
    }

    uint64_t boot_sz = 0, boot_entry = 0;
    const fs::path boot_path = image_dir / "boot.bin";
    if (!ReadBootSig(boot_path, boot_sz, boot_entry)) {
        res.state = AotState::kNeedBuild;
        return res;
    }
    res.boot_bytes = fs::file_size(boot_path, ec);

    uint64_t aot_sz = 0;
    if (!IsAotBundleValid(image_dir / "game_aot.bin", boot_sz, boot_entry, aot_sz)) {
        res.state = AotState::kNeedBuild;
        return res;
    }
    res.aot_bytes = aot_sz;
    res.state = AotState::kReady;
    return res;
}

#ifdef DCP_AOT_DYNAMIC
std::string BuildAotBundle(const fs::path& app0, const fs::path& image_dir, const AotProgressFn& progress) {
    auto report = [&](const std::string& stage, int64_t done, int64_t total) {
        if (progress) progress(stage, done, total);
    };

    const auto t0 = std::chrono::steady_clock::now();
    report("Preparing boot image (eboot + PRX)...", 5, 100);
    AOT_LOGI("BuildAotBundle: Step 1/3 BuildBootImage");
    std::string boot_err = BuildBootImage(app0, image_dir);
    if (!boot_err.empty()) {
        AOT_LOGE("BuildBootImage failed: %s", boot_err.c_str());
        return "Boot image build failed: " + boot_err;
    }

    report("Analyzing PS4 x86-64 executable...", 15, 100);
    AOT_LOGI("BuildAotBundle: Step 2/3 Static analysis");
    const fs::path boot_path = image_dir / "boot.bin";
    const fs::path aot_path = image_dir / "game_aot.bin";

    ds2recomp::BootImage img;
    std::string err;
    if (!img.load(boot_path.string(), err)) {
        return "Failed to load boot.bin: " + err;
    }
    ds2recomp::EhFrameDiscovery eh;
    if (!ds2recomp::discover_eh_frame(img, eh, err)) {
        return "EH frame discovery failed: " + err;
    }
    ds2recomp::AnalysisReport analysis;
    ds2recomp::run_static_analysis(img, eh, analysis);

    const auto t1 = std::chrono::steady_clock::now();
    AOT_LOGI("Analysis done in %.2fs (%llu funcs)",
             std::chrono::duration<double>(t1 - t0).count(),
             static_cast<unsigned long long>(analysis.functions_analyzed));

    ds2recomp::LiftStats stats;
    std::string lift_err;
    const bool ok = ds2recomp::lift_boot_image_to_bundle(
        img, eh, analysis, aot_path.string(), /*threads=*/0, stats, lift_err,
        [&](uint32_t done, uint32_t total) {
            int64_t pct = total ? (20 + (static_cast<int64_t>(done) * 78) / static_cast<int64_t>(total)) : 20;
            char msg[128];
            std::snprintf(msg, sizeof(msg), "Compiling ARM64 code (%u / %u functions)...", done, total);
            report(msg, pct, 100);
        });
    if (!ok) {
        AOT_LOGE("ARM64 lift failed: %s", lift_err.c_str());
        return "ARM64 compilation failed: " + lift_err;
    }

    const auto t2 = std::chrono::steady_clock::now();
    const double dt = std::chrono::duration<double>(t2 - t0).count();
    AOT_LOGI("On-device build complete in %.2fs (%llu funcs -> game_aot.bin)",
             dt, static_cast<unsigned long long>(stats.functions_lifted));
    char done_msg[128];
    std::snprintf(done_msg, sizeof(done_msg), "Build complete in %.1fs.", dt);
    report(done_msg, 100, 100);
    return {};
}
#endif

#ifndef _WIN32
std::string ExtractPkgFromFd(int fd, const fs::path& app0, const AotProgressFn& progress) {
    struct FdGuard {
        int f;
        ~FdGuard() { if (f >= 0) close(f); }
    } guard{fd};

    if (progress) progress("Opening PS4 package...", 0, 100);
    Package pkg;
    auto res = pkg.OpenFd(fd, "selected.pkg");
    if (!res.ok()) {
        return "Failed to open PKG: " + res.detail;
    }
    res = pkg.LoadFiles();
    if (!res.ok()) {
        return "Unsupported or invalid PKG: " + res.detail;
    }
    std::string title = SfoString(pkg.sfo(), "TITLE_ID");
    std::string ver = SfoString(pkg.sfo(), "APP_VER");
    std::string base_stage = "Extracting " + (title.empty() ? "PKG" : (title + " v" + ver));
    auto last = std::chrono::steady_clock::now();
    res = pkg.Extract(app0, [&](uint64_t done, uint64_t total) -> bool {
        auto now = std::chrono::steady_clock::now();
        if (done == total || std::chrono::duration_cast<std::chrono::milliseconds>(now - last).count() >= 150) {
            last = now;
            if (progress) {
                char label[160];
                std::snprintf(label, sizeof(label), "%s (%.0f / %.0f MiB)...",
                              base_stage.c_str(), double(done) / 1048576.0, double(total) / 1048576.0);
                return progress(label, static_cast<int64_t>(done), static_cast<int64_t>(total));
            }
        }
        return true;
    });
    if (!res.ok()) {
        return res.code == PackageResult::kCancelled ? "Cancelled." : ("Extraction failed: " + res.detail);
    }
    if (progress) progress("Package extracted.", 100, 100);
    return {};
}
#endif

#ifdef __ANDROID__
namespace {
std::mutex g_pick_mu;
int g_picked_pkg_fd = -1; // -1 = none, -2 = cancelled, >=0 = valid dup'd fd
bool g_driver_ready = false;
std::string g_driver_name;
std::string g_driver_err;
} // namespace

bool AndroidRequestPickPkg() {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return false;
    jclass cls = env->GetObjectClass(activity);
    jmethodID mid = env->GetMethodID(cls, "pickPkgFile", "()V");
    bool ok = false;
    if (mid) {
        env->CallVoidMethod(activity, mid);
        ok = !env->ExceptionCheck();
        if (!ok) env->ExceptionClear();
    }
    env->DeleteLocalRef(cls);
    env->DeleteLocalRef(activity);
    return ok;
}

bool AndroidRequestPickDriver() {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return false;
    jclass cls = env->GetObjectClass(activity);
    jmethodID mid = env->GetMethodID(cls, "pickDriverFile", "()V");
    bool ok = false;
    if (mid) {
        env->CallVoidMethod(activity, mid);
        ok = !env->ExceptionCheck();
        if (!ok) env->ExceptionClear();
    }
    env->DeleteLocalRef(cls);
    env->DeleteLocalRef(activity);
    return ok;
}

int AndroidPollPickedPkgFd() {
    std::lock_guard<std::mutex> lk(g_pick_mu);
    int fd = g_picked_pkg_fd;
    g_picked_pkg_fd = -1;
    return fd;
}

bool AndroidPollPickedDriver(std::string& out_name, std::string& out_err) {
    std::lock_guard<std::mutex> lk(g_pick_mu);
    if (!g_driver_ready) return false;
    g_driver_ready = false;
    out_name = std::move(g_driver_name);
    out_err = std::move(g_driver_err);
    g_driver_name.clear();
    g_driver_err.clear();
    return true;
}

void AndroidRefreshVulkanDriver() {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return;
    jclass cls = env->GetObjectClass(activity);
    jmethodID mid = env->GetMethodID(cls, "refreshVulkanDriver", "()V");
    if (mid) {
        env->CallVoidMethod(activity, mid);
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
    env->DeleteLocalRef(cls);
    env->DeleteLocalRef(activity);
}

extern "C" {
JNIEXPORT void JNICALL
Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeOnPkgPicked(JNIEnv*, jobject, jint fd) {
    std::lock_guard<std::mutex> lk(g_pick_mu);
    if (g_picked_pkg_fd >= 0) close(g_picked_pkg_fd);
    g_picked_pkg_fd = (fd >= 0) ? fd : -2;
}

JNIEXPORT void JNICALL
Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeOnDriverPicked(JNIEnv* env, jobject, jstring jname, jstring jerr) {
    std::lock_guard<std::mutex> lk(g_pick_mu);
    auto to_str = [&](jstring s) -> std::string {
        if (!s) return {};
        const char* p = env->GetStringUTFChars(s, nullptr);
        std::string r = p ? p : "";
        if (p) env->ReleaseStringUTFChars(s, p);
        return r;
    };
    g_driver_name = to_str(jname);
    g_driver_err = to_str(jerr);
    g_driver_ready = true;
}

static void AppendJsonEscaped(std::string& out, const std::string& s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
}

static const char* TrophyGradeName(dcp::trophies::Grade g) {
    switch (g) {
    case dcp::trophies::Grade::kPlatinum: return "platinum";
    case dcp::trophies::Grade::kGold:     return "gold";
    case dcp::trophies::Grade::kSilver:   return "silver";
    case dcp::trophies::Grade::kBronze:   return "bronze";
    default:                              return "bronze";
    }
}

JNIEXPORT jstring JNICALL
Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeGetTrophiesJson(
    JNIEnv* env, jobject, jstring japp0, jstring juser) {
    auto to_str = [&](jstring s) -> std::string {
        if (!s) return {};
        const char* p = env->GetStringUTFChars(s, nullptr);
        std::string r = p ? p : "";
        if (p) env->ReleaseStringUTFChars(s, p);
        return r;
    };
    const std::string app0 = to_str(japp0);
    const std::string user = to_str(juser);
    const dcp::TrophyPageContent page = dcp::LoadTrophyPage(app0, user);

    std::string out = "{";
    if (page.state == dcp::TrophyPageState::kList) {
        out += "\"state\":\"list\",\"title\":";
        AppendJsonEscaped(out, page.view.title);
        out += ",\"unlocked\":" + std::to_string(page.view.unlocked);
        out += ",\"total\":" + std::to_string(page.view.total);
        out += ",\"percent\":" + std::to_string(page.view.percent);
        out += ",\"items\":[";
        for (size_t i = 0; i < page.view.rows.size(); ++i) {
            const auto& r = page.view.rows[i];
            if (i) out.push_back(',');
            out += "{\"id\":" + std::to_string(r.id);
            out += ",\"grade\":\"";
            out += TrophyGradeName(r.grade);
            out += "\",\"unlocked\":";
            out += r.unlocked ? "true" : "false";
            out += ",\"masked\":";
            out += r.masked ? "true" : "false";
            out += ",\"unlock_time\":" + std::to_string(r.unlock_time);
            out += ",\"name\":";
            AppendJsonEscaped(out, r.name);
            out += ",\"detail\":";
            AppendJsonEscaped(out, r.detail);
            out.push_back('}');
        }
        out += "]";
    } else {
        out += "\"state\":\"nolist\",\"saved_unlocks\":" + std::to_string(page.saved_unlocks.size());
        out += ",\"note\":";
        const std::string note = page.key_configured
            ? "No trophy pack found in app0/sce_sys/trophy/."
            : "Trophy titles require the optional trophy decryption key (user/trophy_key.txt). Local trophy unlocks are still tracked automatically.";
        AppendJsonEscaped(out, note);
    }
    out.push_back('}');
    return env->NewStringUTF(out.c_str());
}
}
#endif

} // namespace dcp
