// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <cstdlib>

#include <condition_variable>
#include <deque>
#include <coroutine>
#include <exception>
#include <mutex>
#include <semaphore>
#include <span>
#include <thread>
#include <vector>
#include <queue>

#include "common/assert.h"
#include "common/slot_vector.h"
#include "common/types.h"
#include "common/unique_function.h"
#include "video_core/amdgpu/cb_db_extent.h"
#include "video_core/amdgpu/regs.h"

namespace Vulkan {
class Rasterizer;
}

namespace Libraries::VideoOut {
struct VideoOutPort;
}

namespace AmdGpu {

union PM4Header;

struct Liverpool {
    static constexpr u32 GfxQueueId = 0u;
    static constexpr u32 NumGfxRings = 1u;     // actually 2, but HP is reserved by system software
    static constexpr u32 NumComputePipes = 7u; // actually 8, but #7 is reserved by system software
    static constexpr u32 NumQueuesPerPipe = 8u;
    static constexpr u32 NumComputeRings = NumComputePipes * NumQueuesPerPipe;
    static constexpr u32 NumTotalQueues = NumGfxRings + NumComputeRings;
    static_assert(NumTotalQueues < 64u); // need to fit into u64 bitmap for ffs

    enum ContextRegs : u32 {
        DbZInfo = 0xA010,
        CbColor0Base = 0xA318,
        CbColor1Base = 0xA327,
        CbColor2Base = 0xA336,
        CbColor3Base = 0xA345,
        CbColor4Base = 0xA354,
        CbColor5Base = 0xA363,
        CbColor6Base = 0xA372,
        CbColor7Base = 0xA381,
        CbColor0Cmask = 0xA31F,
        CbColor1Cmask = 0xA32E,
        CbColor2Cmask = 0xA33D,
        CbColor3Cmask = 0xA34C,
        CbColor4Cmask = 0xA35B,
        CbColor5Cmask = 0xA36A,
        CbColor6Cmask = 0xA379,
        CbColor7Cmask = 0xA388,
    };

    Regs regs{};
    std::array<CbDbExtent, NUM_COLOR_BUFFERS> last_cb_extent{};
    CbDbExtent last_db_extent{};
    /// dcp: register blocks written since the last draw handed to the draw recording thread
    /// (Rasterizer::PostDraw sends them along).
    RegDirty pipe_dirty;
    /// dcp: fence writes handed to the draw recording thread and not yet done there: a
    /// WaitRegMem on one of them is met in stream order without waiting for that thread.
    struct PendingFence {
        VAddr address;
        u64 data;
        u32 num_bytes;
        u64 position;
        u64 label = 0; ///< DCP_GPU_LABELS: written once the label thread wrote this many
    };
    std::deque<PendingFence> pending_fences;
    bool FenceWritten(const PendingFence& fence) const;
    /// DCP_GPU_LABELS: end-of-pipe labels seen by the GPU command thread, and how many of them
    /// went into a Vulkan submission (FlushLabels).
    u64 labels_noted = 0;
    u64 labels_flushed = 0;
    /// Submits the command buffer when a label waits for it: else the label is written only
    /// at the next submission, which may be a frame later.
    void FlushLabels();
    void HandOverEnd();
    void SignalGpuIdle(u64 generation);
    void NotePendingFences(const auto& event, bool pipelined);
    bool PendingFenceValue(VAddr address, u32& value);
    void NotePendingWrite(const struct PM4CmdWriteData& write_data, u32 num_bytes);
    /// dcp: running checksum of graphics-register packets (see ApplyGraphicsRegisterPacket).
    u64 gfx_reg_checksum{};
    /// Top-level graphics submissions, numbered for the draw preparation workers.
    static constexpr u64 NoSeq = ~0ull;
    u64 gfx_submit_seq{};
    static u64 HashRegisterPacket(u64 checksum, const u32* words, u32 count);
    /// `dirty` (draw-preparation scanner) records the register blocks written.
    static void ApplyGraphicsRegisterPacket(Regs& regs, const PM4Header* header, u64& checksum,
                                            RegDirty* dirty = nullptr);

public:
    explicit Liverpool();
    ~Liverpool();

    void SubmitGfx(std::span<const u32> dcb, std::span<const u32> ccb);
    void SubmitAsc(u32 gnm_vqid, std::span<const u32> acb);

    void SubmitDone() noexcept {
        std::scoped_lock lk{submit_mutex};
        mapped_queues[GfxQueueId].ccb_buffer_offset = 0;
        mapped_queues[GfxQueueId].dcb_buffer_offset = 0;
        submit_done = true;
        submit_cv.notify_one();
    }

    void WaitGpuIdle() noexcept {
        std::unique_lock lk{submit_mutex};
        submit_cv.wait(lk, [this] { return num_submits == 0; });
    }

    /// dcp: also the draw recording thread and the fences it deferred are done (see
    /// work_retired). sceGnmSubmitDone does not block the guest when this is true.
    /// DCP_GPU_LABELS: also the labels and GPU idle signals on the label thread.
    bool IsGpuIdle() const;

    /// dcp: submissions so far; sceGnmSubmitDone records it with its submission lock.
    u64 SubmissionsTotal() {
        std::scoped_lock lk{submit_mutex};
        return submissions_total;
    }

    /// dcp: the submission count the last GPU idle signal covered, so the idle handler can
    /// ignore an idle that predates the submission lock it would clear.
    u64 IdleGeneration() const {
        return idle_generation.load(std::memory_order_acquire);
    }

    void SetVoPort(Libraries::VideoOut::VideoOutPort* port) {
        vo_port = port;
    }

    void BindRasterizer(Vulkan::Rasterizer* rasterizer_) {
        rasterizer = rasterizer_;
    }

    template <bool wait_done = false>
    void SendCommand(auto&& func) {
        if constexpr (wait_done) {
            std::binary_semaphore sem{0};
            {
                std::scoped_lock lk{submit_mutex};
                command_queue.emplace([&sem, &func] {
                    func();
                    sem.release();
                });
                ++num_commands;
                submit_cv.notify_one();
            }
            sem.acquire();
        } else {
            std::scoped_lock lk{submit_mutex};
            command_queue.emplace(std::move(func));
            ++num_commands;
            submit_cv.notify_one();
        }
    }

    /// dcp: a flip the guest asked for from the CPU (sceVideoOutSubmitFlip). The PS4 shows the
    /// buffer at the next vblank, with the GPU work submitted until then; Diablo III submits a
    /// frame as several buffers from more than one thread (the 2D UI last, sometimes after the
    /// flip call). Run at once, as the other commands are, the flip captured frames part of the
    /// way through their draws: the UI flickered, more the slower the presentation (RDP). Now a
    /// flip is due 2 ms after the request (DCP_FLIP_WINDOW_US), or at the present thread's
    /// vblank if that comes first (PublishVblank); the GPU thread runs it once the graphics
    /// submissions made until then are done (ProcessCommands), and the present thread shows it
    /// on its next vblank, waiting briefly for due flips (WaitDueFlips). The window catches the
    /// UI's buffers without the next frame's. Flips that completed later than the PS4's (a
    /// fixed margin before the next vblank, or waiting for all work until the vblank) cost
    /// frame rate, and the game's renderer, which draws into a buffer once its flip completed,
    /// left a stale buffer in the rotation while it was rebuilt (the loading flash).
    /// DCP_FLIP_UNORDERED=1: the earlier behaviour, for comparison.
    void SendFlipCommand(auto&& func) {
        static const bool unordered = std::getenv("DCP_FLIP_UNORDERED") != nullptr;
        if (unordered) {
            SendCommand(std::move(func));
            return;
        }
        std::scoped_lock lk{submit_mutex};
        flip_queue.push_back(
            {0, false, std::chrono::steady_clock::now(), Common::UniqueFunction<void>{std::move(func)}});
        ++num_flips;
    }

    /// dcp: present thread, at a vblank: the CPU flips asked for before `vblank` are due.
    void PublishVblank(std::chrono::steady_clock::time_point vblank) {
        std::scoped_lock lk{submit_mutex};
        flip_deadline = vblank;
        if (num_flips) {
            submit_cv.notify_one();
        }
    }

    /// dcp: present thread: waits up to `limit` until the flips due at `vblank` have run.
    void WaitDueFlips(std::chrono::steady_clock::time_point vblank, std::chrono::microseconds limit) {
        const auto until = std::chrono::steady_clock::now() + limit;
        while (num_flips) {
            {
                std::scoped_lock lk{submit_mutex};
                if (flip_queue.empty() || flip_queue.front().requested >= vblank) {
                    return;
                }
            }
            if (std::chrono::steady_clock::now() >= until) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    }

    void ReserveCopyBufferSpace() {
        GpuQueue& gfx_queue = mapped_queues[GfxQueueId];
        std::scoped_lock lk(gfx_queue.m_access);
        constexpr size_t GfxReservedSize = 2_MB >> 2;
        gfx_queue.ccb_buffer.reserve(GfxReservedSize);
        gfx_queue.dcb_buffer.reserve(GfxReservedSize);
    }

    inline ComputeProgram& GetCsRegs() {
        return mapped_queues[curr_qid].cs_state;
    }

    struct AscQueueInfo {
        static constexpr size_t Pm4BufferSize = 1024;
        VAddr map_addr;
        u32* read_addr;
        u32 ring_size_dw;
        u32 pipe_id;
        std::array<u32, Pm4BufferSize> tmp_packet;
        u32 tmp_dwords;
    };
    Common::SlotVector<AscQueueInfo> asc_queues{};

    std::thread::id GetGpuCommandProcessorThread() {
        return gpu_id;
    }

    u32 GetGpuCommandProcessorThreadId() {
#if defined(__linux__) || defined(_WIN32)
        return gpu_tid;
#else
        return 0;
#endif
    }

private:
    struct Task {
        struct promise_type {
            auto get_return_object() {
                Task task{};
                task.handle = std::coroutine_handle<promise_type>::from_promise(*this);
                return task;
            }
            static constexpr std::suspend_always initial_suspend() noexcept {
                // We want the task to be suspended at start
                return {};
            }
            static constexpr std::suspend_always final_suspend() noexcept {
                return {};
            }
            void unhandled_exception() {
                try {
                    std::rethrow_exception(std::current_exception());
                } catch (const std::exception& e) {
                    UNREACHABLE_MSG("Unhandled exception: {}", e.what());
                }
            }
            void return_void() {}
            struct empty {};
            std::suspend_always yield_value(empty&&) {
                return {};
            }
        };

        using Handle = std::coroutine_handle<promise_type>;
        Handle handle;
    };

    using CmdBuffer = std::pair<std::span<const u32>, std::span<const u32>>;
    CmdBuffer CopyCmdBuffers(std::span<const u32> dcb, std::span<const u32> ccb);
    Task ProcessGraphics(std::span<const u32> dcb, std::span<const u32> ccb, u64 seq = NoSeq);
    Task ProcessCeUpdate(std::span<const u32> ccb);
    template <bool is_indirect = false>
    Task ProcessCompute(std::span<const u32> acb, u32 vqid);

    void ProcessCommands();
    void Process(std::stop_token stoken);

    struct GpuQueue {
        std::mutex m_access{};
        std::atomic<u32> dcb_buffer_offset;
        std::atomic<u32> ccb_buffer_offset;
        std::vector<u32> dcb_buffer;
        std::vector<u32> ccb_buffer;
        std::queue<Task::Handle> submits{};
        ComputeProgram cs_state{};
    };
    std::array<GpuQueue, NumTotalQueues> mapped_queues{};
    u32 num_mapped_queues{1u}; // GFX is always available

    VAddr indirect_args_addr{};
    u32 num_counter_pairs{};
    u64 pixel_counter{};

    struct ConstantEngine {
        void Reset() {
            ce_count = 0;
            de_count = 0;
            ce_compare_count = 0;
        }

        [[nodiscard]] u32 Diff() const {
            ASSERT_MSG(ce_count >= de_count, "DE counter is ahead of CE");
            return ce_count - de_count;
        }

        u32 ce_compare_count{};
        u32 ce_count{};
        u32 de_count{};
        static std::array<u8, 48_KB> constants_heap;
    } cblock{};

    Vulkan::Rasterizer* rasterizer{};
    Libraries::VideoOut::VideoOutPort* vo_port{};
    const bool guest_markers_enabled;
    std::jthread process_thread{};
    std::atomic<u32> num_submits{};
    /// dcp: false from a submission until its draws and deferred fences are done (stage A
    /// decrements num_submits once it has decoded a submission, before that). Under
    /// submit_mutex with num_submits.
    std::atomic<bool> work_retired{true};
    /// dcp: submissions published so far, and the count covered by the last GPU idle signal.
    std::atomic<u64> submissions_total{};
    std::atomic<u64> idle_generation{};
    std::atomic<u32> num_commands{};
    std::atomic<bool> submit_done{};
    std::mutex submit_mutex;
    std::condition_variable_any submit_cv;
    std::queue<Common::UniqueFunction<void>> command_queue{};
    /// dcp: CPU flips waiting for the graphics submissions before them (SendFlipCommand).
    struct PendingFlip {
        u64 after;    ///< gfx_submitted when the flip became due
        bool sampled; ///< `after` is set
        std::chrono::steady_clock::time_point requested;
        Common::UniqueFunction<void> run;
        bool waited = false;   ///< it waited for the GPU once `after` was set
        bool extended = false; ///< `after` was moved to the work submitted while it waited
    };
    std::chrono::steady_clock::time_point flip_deadline{}; ///< the present thread's last vblank
    std::deque<PendingFlip> flip_queue{};
    std::atomic<u32> num_flips{};
    std::atomic<u64> gfx_submitted{}, gfx_completed{};

    std::thread::id gpu_id;
#if defined(__linux__) || defined(_WIN32)
    u32 gpu_tid{};
#endif
    s32 curr_qid{-1};
};

} // namespace AmdGpu
