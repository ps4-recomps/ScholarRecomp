// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>

#include "dcp_toggles.h"
#include "common/div_ceil.h"
#include "common/logging/log.h"
#include "core/emulator_settings.h"

#ifdef __unix__
#include "common/adaptive_mutex.h"
#endif
#include "common/spin_lock.h"
#include "common/debug.h"
#include "common/types.h"
#include "video_core/buffer_cache/region_definitions.h"
#include "video_core/page_manager.h"

namespace VideoCore {

#ifdef PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP
using LockType = Common::AdaptiveMutex;
#else
using LockType = Common::SpinLock;
#endif

/**
 * Allows tracking CPU and GPU modification of pages in a contigious 16MB virtual address region.
 * Information is stored in bitsets for spacial locality and fast update of single pages.
 */
class RegionManager {
public:
    explicit RegionManager(PageManager* tracker_, VAddr cpu_addr_)
        : tracker{tracker_}, cpu_addr{cpu_addr_} {
        cpu.Fill();
        gpu.Clear();
        writeable.Fill();
        readable.Fill();
    }
    explicit RegionManager() = default;

    void SetCpuAddress(VAddr new_cpu_addr) {
        cpu_addr = new_cpu_addr;
    }

    VAddr GetCpuAddr() const {
        return cpu_addr;
    }

    static constexpr size_t SanitizeAddress(size_t address) {
        return static_cast<size_t>(std::max<s64>(static_cast<s64>(address), 0LL));
    }

    template <Type type>
    RegionBits& GetRegionBits() noexcept {
        if constexpr (type == Type::CPU) {
            return cpu;
        } else if constexpr (type == Type::GPU) {
            return gpu;
        }
    }

    template <Type type>
    const RegionBits& GetRegionBits() const noexcept {
        if constexpr (type == Type::CPU) {
            return cpu;
        } else if constexpr (type == Type::GPU) {
            return gpu;
        }
    }

    /**
     * Change the state of a range of pages
     *
     * @param dirty_addr    Base address to mark or unmark as modified
     * @param size          Size in bytes to mark or unmark as modified
     */
    template <Type type, bool enable>
    void ChangeRegionState(u64 dirty_addr, u64 size, bool protect_read = true) noexcept(type == Type::GPU) {
        RENDERER_TRACE;
        const size_t offset = dirty_addr - cpu_addr;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page =
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE);
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return;
        }

        RegionBits& bits = GetRegionBits<type>();
        if constexpr (type == Type::CPU && enable) {
            CountWriteFaults(start_page, end_page);
        }
        [[maybe_unused]] bool hot_dropped = false;
        if constexpr (type == Type::GPU && enable) {
            hot_dropped = DropHotPages(start_page, end_page);
        }
        if constexpr (enable) {
            bits.SetRange(start_page, end_page);
        } else {
            bits.UnsetRange(start_page, end_page);
        }
        if constexpr (type == Type::CPU) {
            UpdateProtection<!enable, false>();
        } else {
            if (hot_dropped) {
                UpdateProtection<true, false>();
            }
            if constexpr (enable) {
                if (protect_read &&
                    EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Precise) {
                    ProtectReadRange(start_page, end_page);
                }
            } else {
                UnprotectReadRange(start_page, end_page);
            }
        }
    }

    /// dcp: after a guest write fault, also unprotects the other pages of the window that
    /// are protected for CPU writes and hold no GPU-modified data (see MarkFaultWindow).
    void ExtendWriteFault(VAddr window_addr, u64 size) {
        const size_t offset = window_addr - cpu_addr;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page =
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE);
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return;
        }
        RegionBits add(~(gpu | writeable), start_page, end_page);
        if (add.None()) {
            return;
        }
        cpu |= add;
        UpdateProtection<false, false>();
    }

    /**
     * Loop over each page in the given range, turn off those bits and notify the tracker if
     * needed. Call the given function on each turned off range.
     *
     * @param query_cpu_range Base CPU address to loop over
     * @param size            Size in bytes of the CPU range to loop over
     * @param func            Function to call for each turned off region
     */
    template <Type type, bool clear>
    void ForEachModifiedRange(VAddr query_cpu_range, s64 size, auto&& func) {
        RENDERER_TRACE;
        if constexpr (type == Type::CPU) {
            RefreshHot();
        }
        const size_t offset = query_cpu_range - cpu_addr;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page =
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE);
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return;
        }

        RegionBits& bits = GetRegionBits<type>();
        // dcp: nothing modified in the range means nothing to clear or re-protect (CPU bits
        // always match `writeable` after a change); this runs for every buffer binding, so
        // it is checked before building the range mask.
        if (type == Type::CPU && !bits.AnyInRange(start_page, end_page) &&
            !DcpToggle::Disabled(DcpToggle::PageTrackingEarlyExit)) {
            return;
        }
        RegionBits mask(bits, start_page, end_page);

        if constexpr (clear) {
            bits.UnsetRange(start_page, end_page);
            if constexpr (type == Type::CPU) {
                UpdateProtection<true, false>();
            } else {
                UnprotectReadRange(start_page, end_page);
            }
        }

        for (const auto& [start, end] : mask) {
            func(cpu_addr + start * TRACKER_BYTES_PER_PAGE, (end - start) * TRACKER_BYTES_PER_PAGE);
        }
    }

    /**
     * Returns true when a region has been modified
     *
     * @param offset Offset in bytes from the start of the buffer
     * @param size   Size in bytes of the region to query for modifications
     */
    template <Type type>
    [[nodiscard]] bool IsRegionModified(u64 offset, u64 size) noexcept {
        RENDERER_TRACE;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page =
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE);
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return false;
        }

        const RegionBits& bits = GetRegionBits<type>();
        if constexpr (type == Type::CPU) {
            if (HotRefreshDue()) {
                if ((hot & ~gpu).AnyInRange(start_page, end_page)) {
                    return true;
                }
                std::atomic_thread_fence(std::memory_order_acquire);
            }
        }
        return bits.AnyInRange(start_page, end_page);
    }

    LockType lock;

private:
    /**
     * Notify tracker about changes in the CPU tracking state of a word in the buffer
     */
    template <bool track, bool is_read>
    void UpdateProtection() {
        RENDERER_TRACE;
        static_assert(!is_read, "Use ProtectReadRange / UnprotectReadRange for read protection");
        RegionBits mask = (cpu | hot) ^ writeable;
        if (mask.None()) {
            return;
        }
        writeable = cpu | hot;
        tracker->UpdatePageWatchersForRegion<track, false>(cpu_addr, mask);
    }

    // Track read watchers strictly against `readable` per range so GPU writes that intentionally
    // skip PROT_NONE (e.g. ExecuteCopyShaderHLE) never desync `readable` from `~gpu` and cause
    // PageState::AddDelta<-1, true> ("Not enough watchers") when another range in the region clears.
    void ProtectReadRange(size_t start_page, size_t end_page) {
        RENDERER_TRACE;
        RegionBits mask(readable, start_page, end_page);
        if (mask.None()) {
            return;
        }
        readable.UnsetRange(start_page, end_page);
        tracker->UpdatePageWatchersForRegion<true, true>(cpu_addr, mask);
    }

    void UnprotectReadRange(size_t start_page, size_t end_page) {
        RENDERER_TRACE;
        RegionBits mask(~readable, start_page, end_page);
        if (mask.None()) {
            return;
        }
        readable.SetRange(start_page, end_page);
        tracker->UpdatePageWatchersForRegion<false, true>(cpu_addr, mask);
    }

    // Hot pages (adapted from Bloodborne-Android): windows written repeatedly across frames
    // stay writable (capped at 8 MiB globally) and are re-uploaded once per epoch, avoiding
    // per-frame write faults and mprotect TLB shootdowns.
    static bool HotPagesEnabled() {
        static const bool enabled = [] {
            const char* env = std::getenv("DCP_HOT_PAGES");
            return !(env && env[0] == '0');
        }();
        return enabled && !DcpToggle::Disabled(DcpToggle::HotPages);
    }
    static u64 EnvValue(const char* name, u64 fallback) {
        const char* env = std::getenv(name);
        char* end = nullptr;
        const u64 value = env ? std::strtoull(env, &end, 10) : 0;
        return env && end != env ? value : fallback;
    }
    static u8 HotStreak() {
        static const u8 streak = static_cast<u8>(std::clamp<u64>(EnvValue("DCP_HOT_STREAK", 3), 1, 255));
        return streak;
    }
    static u32 HotGap() {
        static const u32 gap = static_cast<u32>(std::clamp<u64>(EnvValue("DCP_HOT_GAP", 4), 1, 60));
        return gap;
    }
    static s64 HotCapPages() {
#ifdef __ANDROID__
        constexpr u64 default_mb = 12;
#else
        constexpr u64 default_mb = 16;
#endif
        static const s64 cap =
            static_cast<s64>(std::min<u64>(EnvValue("DCP_HOT_PAGES_MB", default_mb), 1 << 20) *
                             ((1ULL << 20) / TRACKER_BYTES_PER_PAGE));
        return cap;
    }
    static std::chrono::seconds HotPeriod() {
        static const std::chrono::seconds period(std::min<u64>(EnvValue("DCP_HOT_PERIOD_S", 6), 86400));
        return period;
    }
    static constexpr size_t HotWindowPages() {
        return (256ULL << 10) / TRACKER_BYTES_PER_PAGE; // 256 KiB window (64 * 4 KiB or 16 * 16 KiB)
    }
    static size_t CountPages(const RegionBits& bits) {
        size_t count = 0;
        for (const auto& [start, end] : bits) {
            count += end - start;
        }
        return count;
    }

    bool HotRefreshDue() const noexcept {
        if (num_hot.load(std::memory_order_acquire) == 0) {
            return false;
        }
        return hot_epoch_seen.load(std::memory_order_acquire) !=
                   DcpStats::hot_epoch.load(std::memory_order_relaxed) ||
               !HotPagesEnabled();
    }

    void RefreshHot() {
        if (num_hot.load(std::memory_order_relaxed) == 0) {
            return;
        }
        const u32 epoch = DcpStats::hot_epoch.load(std::memory_order_relaxed);
        const bool enabled = HotPagesEnabled();
        if (enabled && hot_epoch_seen.load(std::memory_order_relaxed) == epoch) {
            return;
        }
        if (!enabled || std::chrono::steady_clock::now() - hot_since > HotPeriod()) {
            ExpireHot();
            return;
        }
        cpu |= hot & ~gpu;
        hot_epoch_seen.store(epoch, std::memory_order_release);
    }

    void ExpireHot() {
        cpu |= hot;
        std::atomic_thread_fence(std::memory_order_release);
        DcpStats::hot_pages.fetch_sub(static_cast<s64>(num_hot.load(std::memory_order_relaxed)),
                                      std::memory_order_relaxed);
        DcpStats::hot_expired.fetch_add(hot_windows, std::memory_order_relaxed);
        hot.Clear();
        hot_since = {};
        hot_windows = 0;
        hot_window_state.reset();
        num_hot.store(0, std::memory_order_release);
        UpdateProtection<true, false>();
    }

    bool DropHotPages(size_t start_page, size_t end_page) {
        const u32 count = num_hot.load(std::memory_order_relaxed);
        if (count == 0) {
            return false;
        }
        const RegionBits dropped(hot, start_page, end_page);
        const size_t n = CountPages(dropped);
        if (n == 0) {
            return false;
        }
        hot &= ~dropped;
        DcpStats::hot_pages.fetch_sub(static_cast<s64>(n), std::memory_order_relaxed);
        if (n == count) {
            hot_windows = 0;
            hot_window_state.reset();
        }
        num_hot.store(count - static_cast<u32>(n), std::memory_order_release);
        return true;
    }

    void CountWriteFaults(size_t start_page, size_t end_page) {
        const bool hot_enabled = HotPagesEnabled();
        constexpr size_t window_pages = HotWindowPages();
        const u32 frame = DcpStats::frame_number.load(std::memory_order_relaxed);
        size_t last_window = ~size_t{0};
        for (size_t page = start_page; page < end_page; ++page) {
            if (writeable.Get(page)) {
                continue;
            }
            DcpStats::tracker_faults.fetch_add(1, std::memory_order_relaxed);
            if (!hot_enabled || page / window_pages == last_window) {
                continue;
            }
            last_window = page / window_pages;
            NoteWindowFault(last_window, frame);
        }
    }

    void NoteWindowFault(size_t window, u32 frame) {
        constexpr size_t window_pages = HotWindowPages();
        if (!hot_window_state) {
            hot_window_state = std::make_unique<HotWindow[]>(NUM_PAGES_PER_REGION / window_pages);
        }
        HotWindow& state = hot_window_state[window];
        if (state.streak != 0 && state.last_frame == frame) {
            return;
        }
        state.streak = state.streak != 0 && frame - state.last_frame <= HotGap()
                           ? static_cast<u8>(std::min<u32>(state.streak + 1u, 255u))
                           : u8{1};
        state.last_frame = frame;
        if (state.streak < HotStreak()) {
            return;
        }
        state.streak = 0;
        const size_t begin = window * window_pages;
        const RegionBits added(~(gpu | hot), begin,
                               std::min<size_t>(begin + window_pages, NUM_PAGES_PER_REGION));
        const size_t n = CountPages(added);
        if (n == 0) {
            return;
        }
        s64 total = DcpStats::hot_pages.load(std::memory_order_relaxed);
        do {
            if (total + static_cast<s64>(n) > HotCapPages()) {
                DcpStats::hot_refused.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        } while (!DcpStats::hot_pages.compare_exchange_weak(total, total + static_cast<s64>(n),
                                                            std::memory_order_relaxed));
        const u32 count = num_hot.load(std::memory_order_relaxed);
        if (count == 0) {
            hot_since = std::chrono::steady_clock::now();
            hot_epoch_seen.store(DcpStats::hot_epoch.load(std::memory_order_relaxed),
                                 std::memory_order_relaxed);
        }
        hot |= added;
        cpu |= added;
        ++hot_windows;
        DcpStats::hot_promoted.fetch_add(1, std::memory_order_relaxed);
        num_hot.store(count + static_cast<u32>(n), std::memory_order_release);
        UpdateProtection<false, false>();
    }

    struct HotWindow {
        u32 last_frame = 0;
        u8 streak = 0;
    };
    std::unique_ptr<HotWindow[]> hot_window_state;
    RegionBits hot{};
    std::atomic<u32> num_hot{0};
    std::atomic<u32> hot_epoch_seen{0};
    u32 hot_windows = 0;
    std::chrono::steady_clock::time_point hot_since{};

    PageManager* tracker;
    VAddr cpu_addr = 0;
    RegionBits cpu;
    RegionBits gpu;
    RegionBits writeable;
    RegionBits readable;
};

} // namespace VideoCore
