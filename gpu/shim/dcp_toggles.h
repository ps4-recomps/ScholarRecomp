// Video core optimizations that can be switched off at run time for diagnosis: a debugger sets bits of
// runtime_disabled_optimizations (runtime_memory.c), which stays 0 otherwise. Also the counters behind
// DCP_FRAME_STATS.
#pragma once
#include <atomic>
#include <csetjmp>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#ifdef _WIN32
// Windows: no signals. The loader's exception handler resumes the faulting thread
// in dcp_longjmp (src/compat_win.c: no unwinding through the faulting frames).
typedef unsigned long long sigjmp_buf[32];
extern "C" __attribute__((returns_twice)) int dcp_setjmp(sigjmp_buf buffer);
#define sigsetjmp(buffer, save) dcp_setjmp(buffer)
#endif

extern "C" std::uint64_t runtime_disabled_optimizations;
/// Recovery point for speculative guest memory reads on this thread (runtime_memory.c).
extern "C" __thread sigjmp_buf* runtime_fault_recover;

namespace DcpToggle {
enum : std::uint64_t {
    RegionCache = 1,
    FetchShaderCache = 2,
    PageTrackingEarlyExit = 4,
    PendingPollLimit = 8,
    ThreadedRecording = 16,
    ImageDescCache = 32,
    LockFreeUploadCheck = 64,
    FindImageCache = 128,
    DeferredUploads = 256,
    AccessMemo = 512,
    TextureBindingMemo = 1024,
    CoarseReadTracking = 2048,
    PreparedResources = 4096,
    DrawPreparation = 8192,
    DeferredStreamCopies = 16384,
    FaultWindow = 65536,
    ParallelCopies = 131072,
    PoolSmallCopies = 524288,
    RecordPrefetch = 1ull << 32,
    TextureViewMemo = 1ull << 33,
    TextureBindHelper = 1ull << 34,
    EarlyDrawInputs = 1ull << 35,
    ConstantRing = 1ull << 36,
    DrawPipeline = 1ull << 37,
    PipelinedTasks = 1ull << 38,
    PendingFenceWaits = 1ull << 39,
    PipelinedDispatch = 1ull << 40,
    RecorderFences = 1ull << 41,
    PipelinedMemoryWrites = 1ull << 42,
    MultiCopyShader = 1ull << 43,
    RenderStateMemo = 1ull << 44,
    TextureSetMemo = 1ull << 45,
    PipelinedIndirectDraws = 1ull << 46,
    SceneAttachmentsOnly = 1ull << 47,
    SampleSceneProxies = 1ull << 48,
    OrderedGuestWrites = 1ull << 49,
    SceneHalfRes = 1ull << 50, ///< scene scaling also reduces the 960x540 post targets
    NoStaleFlips = 1ull << 51, ///< a flip of a buffer older than the picture shown repeats the newest one
    ParallelPipelineBuilds = 1ull << 52, ///< new graphics pipelines' driver builds on the compiler threads
    ZpassInOrder = 1ull << 53, ///< occlusion counter dumps in order with the guest's own writes
    HotPages = 1ull << 54, ///< hot-page write promotion (RegionManager)
    UpdateImageFastPath = 1u << 30,
};
inline bool Disabled(std::uint64_t bit) {
    return (__atomic_load_n(&runtime_disabled_optimizations, __ATOMIC_RELAXED) & bit) != 0;
}
/// Experiment, off unless DCP_GPU_LABELS is 1 (read once: the bookkeeping can't change its mind
/// during a run): end-of-pipe labels written when the GPU has run the work before them, as on the
/// PS4. See 01-research, "Labels at GPU time".
inline bool GpuTimeLabelsOn() {
    static const bool on = [] {
        const char* v = std::getenv("DCP_GPU_LABELS");
        return v && *v == '1';
    }();
    return on;
}
} // namespace DcpToggle

namespace DcpStats {
/// Guest writes caught by page protection.
inline std::atomic<std::uint64_t> tracker_faults{0};
/// Stall diagnostics (DCP_FRAME_STATS): per-frame deltas printed for frames over 40 ms.
inline std::atomic<std::uint64_t> images_registered{0};
inline std::atomic<std::uint64_t> image_upload_bytes{0};
inline std::atomic<std::uint64_t> buffer_upload_bytes{0};
/// Memory held (DCP_FRAME_STATS "Memory:" line): the buffer cache's resident arena blocks (copies of guest memory
/// the GPU used; never released), registered images (their guest sizes), the staging pool's ring blocks and large
/// buffers.
inline std::atomic<std::uint64_t> arena_bytes{0}, image_bytes{0}, staging_ring_bytes{0}, staging_large_bytes{0};
inline std::atomic<int> gpu_thread_clock{-1}; ///< clockid_t of the GPU command thread
inline std::atomic<unsigned long> gpu_thread_id{0}; ///< Windows thread id of the GPU command thread
inline std::atomic<std::uint64_t> draws{0}, dispatches{0}, submissions{0};
/// Draws dropped: no pipeline (shader not compiled), resources not bound (DCP_FRAME_DUMP index).
inline std::atomic<std::uint64_t> draws_no_pipeline{0}, draws_unbound{0};
/// Display buffers: the draw count when each was last drawn into (keyed by address bits 16-23),
/// for flips of a buffer older than the one shown before (stale flips: the loading flash).
inline std::atomic<std::uint64_t> display_drawn[256]{};
inline std::atomic<std::uint64_t> stale_flips{0};
/// Late draws (the rare UI flicker left after the flip window): the display buffer the last CPU flip captured,
/// when (steady clock, µs), and why that flip ran then. A draw into that buffer soon after missed the picture.
enum FlipDue : int { DueWindow, DueVblank, DueHeld };
inline std::atomic<std::uint64_t> flipped_address{0}, flipped_at_us{0}, flip_wait_us{0}, late_draws{0};
/// Flips that waited once more for work submitted while they waited for the GPU (Liverpool::ProcessCommands).
inline std::atomic<std::uint64_t> flip_extensions{0};
inline std::atomic<int> flip_due{DueWindow};
inline std::uint64_t NowUs() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
/// A draw into display buffer `address`: logs the first one per flip within 1 ms of capturing it (later ones are
/// mostly the next use of the buffer, harmless: the picture was copied before them).
inline void NoteDisplayDraw(std::uint64_t address) {
    if (address != flipped_address.load(std::memory_order_relaxed)) {
        return;
    }
    const std::uint64_t after = NowUs() - flipped_at_us.load(std::memory_order_relaxed);
    if (after >= 1000 || flipped_address.exchange(0) != address) {
        return;
    }
    const std::uint64_t n = late_draws.fetch_add(1) + 1;
    static const char* const due[] = {"the window", "a vblank", "250 ms held"};
    if (n <= 200) {
        std::printf("VideoOut: late draw %llu into buffer %#llx, %llu us after its flip captured it (due by %s, "
                    "%llu us after the request; %llu flips extended so far)\n",
                    static_cast<unsigned long long>(n), static_cast<unsigned long long>(address),
                    static_cast<unsigned long long>(after), due[flip_due.load(std::memory_order_relaxed)],
                    static_cast<unsigned long long>(flip_wait_us.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(flip_extensions.load(std::memory_order_relaxed)));
    }
}
/// Wall time spent in operations suspected of stalls (ns, all threads).
inline std::atomic<std::uint64_t> t_resident{0}, t_protect{0}, t_image_create{0}, t_refresh{0},
    t_staging{0}, t_host_wait{0}, t_copy{0}, copy_bytes{0}, t_read_faults{0}, read_faults{0},
    t_write_faults{0}, t_copy_cpu{0}, copy_sys_us{0}, copy_minflt{0}, t_gc{0}, t_readback_wait{0};
/// Diagnostics are collected only with DCP_FRAME_STATS=1.
inline bool enabled = [] {
    const char* env = std::getenv("DCP_FRAME_STATS");
    return env && env[0] == '1';
}();
inline void Refresh() {
    const char* env = std::getenv("DCP_FRAME_STATS");
    enabled = env && env[0] == '1';
}
struct Timer {
    std::atomic<std::uint64_t>& total;
    std::chrono::steady_clock::time_point start =
        enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    ~Timer() {
        if (!enabled) {
            return;
        }
        total.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - start)
                            .count(),
                        std::memory_order_relaxed);
    }
};
/// Wall time the GPU command thread waited for guest submissions (ns).
inline std::atomic<std::uint64_t> gpu_idle_ns{0};
/// Draws recorded into the reduced scene targets, and draws after the scene started.
inline std::atomic<std::uint64_t> reduced_draws{0}, scene_draws{0};
/// Why scene draws kept native-size targets (DCP_SCENE_PRESET): see Rasterizer::BeginRenderingFull.
enum SceneReject { RejectMsaa, RejectColorSize, RejectColorBound, RejectColorRebind, RejectColorLayer,
                   RejectColorMixed, RejectDepth, RejectDepthMixed, NumSceneRejects };
inline std::array<std::atomic<std::uint64_t>, NumSceneRejects> scene_rejects{};
inline constexpr const char* scene_reject_names[NumSceneRejects] = {
    "MSAA", "colour target not eligible (size or format)", "colour target bound as a texture",
    "colour target needs rebind", "colour target layer or mip", "colour targets of mixed sizes",
    "depth not eligible (size or format)", "depth of another size than the colour"};
/// Wall time spent blocked in the scheduler (ns): waiting for the recording thread to drain,
/// for host copies before a submission or fence, and for GPU ticks.
inline std::atomic<std::uint64_t> sync_recording_ns{0}, host_copies_wait_ns{0}, tick_wait_ns{0},
    copy_threads_wait_ns{0}, host_copy_waits{0};
struct WaitTimer {
    std::atomic<std::uint64_t>& total;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~WaitTimer() {
        total.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - start).count(),
                        std::memory_order_relaxed);
    }
};
/// GPU thread rusage, refreshed after each graphics submission.
inline std::atomic<std::uint64_t> gpu_sys_us{0}, gpu_user_us{0}, gpu_invol_switches{0},
    gpu_vol_switches{0}, gpu_minor_faults{0};
/// Protection faults (signals) taken by the GPU thread itself.
inline std::atomic<std::uint64_t> gpu_signal_faults{0};
/// Protection changes: calls and pages, those removing write access (TLB shootdowns) apart.
inline std::atomic<std::uint64_t> protect_calls{0}, protect_pages{0}, protect_revoke_calls{0},
    protect_revoke_pages{0};
/// Hot pages (RegionManager): frame counter, epoch bumped on submissions/flips/waits, active pages.
inline std::atomic<std::uint32_t> frame_number{0}, hot_epoch{0};
inline std::atomic<std::int64_t> hot_pages{0};
inline std::atomic<std::uint64_t> hot_promoted{0}, hot_expired{0}, hot_refused{0};
} // namespace DcpStats
