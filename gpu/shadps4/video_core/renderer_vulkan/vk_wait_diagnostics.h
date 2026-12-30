// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string_view>

namespace Vulkan {

/// dcp: what the barrier flushes that ended a render pass were made of (DCP_PERF_DIAG): flushes with only a memory
/// barrier (buffers), and the image barriers by old -> new layout. Layouts are passed as their Vulkan enum values.
class BarrierKinds {
public:
    static constexpr int NumLayouts = 14;
    static int LayoutIndex(int layout) {
        switch (layout) {
        case 0: return 0;          // undefined
        case 1: return 1;          // general
        case 2: return 2;          // color attachment
        case 3: return 3;          // depth-stencil attachment
        case 4: return 4;          // depth-stencil read-only
        case 5: return 5;          // shader read-only
        case 6: return 6;          // transfer src
        case 7: return 7;          // transfer dst
        case 1000001002: return 8; // present src
        case 1000117000: return 9; // depth read-only, stencil attachment
        case 1000117001: return 10; // depth attachment, stencil read-only
        case 1000241000: return 11; // depth attachment
        case 1000241001: return 12; // depth read-only
        default: return 13;
        }
    }
    static constexpr const char* names[NumLayouts] = {"undefined", "general", "color", "depth-stencil",
                                                      "depth-stencil read-only", "shader read", "transfer src",
                                                      "transfer dst", "present", "depth ro/stencil", "depth/stencil ro",
                                                      "depth", "depth read-only", "other"};
    void Note(bool memory, const int* old_layouts, const int* new_layouts, size_t count) {
        std::scoped_lock lock{mutex};
        ++flushes;
        if (memory) ++with_memory;
        if (memory && !count) ++memory_only;
        for (size_t i = 0; i < count; ++i) ++pairs[LayoutIndex(old_layouts[i])][LayoutIndex(new_layouts[i])];
    }
    static BarrierKinds& Get() {
        static BarrierKinds kinds;
        return kinds;
    }
    static void Report() {
        auto& k = Get();
        std::scoped_lock lock{k.mutex};
        if (!k.flushes) return;
        std::printf("Pass-ending barriers: %llu flushes, %llu with a memory barrier, %llu memory only\n",
                    (unsigned long long)k.flushes, (unsigned long long)k.with_memory,
                    (unsigned long long)k.memory_only);
        struct Row { int from, to; unsigned long long n; };
        std::array<Row, NumLayouts * NumLayouts> rows{};
        int count = 0;
        for (int a = 0; a < NumLayouts; ++a)
            for (int b = 0; b < NumLayouts; ++b)
                if (k.pairs[a][b]) rows[count++] = {a, b, (unsigned long long)k.pairs[a][b]};
        std::sort(rows.begin(), rows.begin() + count, [](const Row& x, const Row& y) { return x.n > y.n; });
        for (int i = 0; i < count && i < 12; ++i)
            std::printf("  %s -> %s: %llu image barriers\n", names[rows[i].from], names[rows[i].to], rows[i].n);
        k.flushes = k.with_memory = k.memory_only = 0;
        for (auto& row : k.pairs) row.fill(0);
    }

private:
    std::mutex mutex;
    uint64_t flushes = 0, with_memory = 0, memory_only = 0;
    std::array<std::array<uint64_t, NumLayouts>, NumLayouts> pairs{};
};
class WaitDiagnostics {
public:
    struct Entry {
        std::string_view file{};
        unsigned line{}, calls{};
        uint64_t submit_ns{}, wait_ns{}, max_wait_ns{};
    };
    void Add(std::string_view file, unsigned line, uint64_t submit, uint64_t wait) {
        std::scoped_lock lock{mutex};
        auto* entry = &entries.back();
        for (unsigned i = 0; i + 1 < entries.size(); ++i) {
            if (!entries[i].calls || (entries[i].file == file && entries[i].line == line)) {
                entry = &entries[i];
                entry->file = file;
                entry->line = line;
                break;
            }
        }
        if (entry == &entries.back()) entry->file = "other wait sites";
        ++entry->calls;
        entry->submit_ns += submit;
        entry->wait_ns += wait;
        entry->max_wait_ns = std::max(entry->max_wait_ns, wait);
    }
    std::array<Entry, 64> Take() {
        std::scoped_lock lock{mutex};
        const auto result = entries;
        entries = {};
        return result;
    }
    static bool Enabled() {
        static const bool enabled = [] {
            const char* value = std::getenv("DCP_PERF_DIAG");
            return value && value[0] == '1';
        }();
        return enabled;
    }
    static WaitDiagnostics& Get() {
        static WaitDiagnostics stats;
        return stats;
    }
    // dcp: three more tables (the idea and their call sites from BevelTipDrip/medievil_2019_pc_port's
    // vk_wait_diagnostics.h): Scheduler::WaitHostCopies calls that had to wait (wait_ns: for the copy threads),
    // Scheduler::EndRendering calls that ended an open render pass, and Runtime::FlushBarriers calls that recorded
    // a barrier (submit_ns 1 when a render pass was open and ended for it).
    static WaitDiagnostics& HostCopies() {
        static WaitDiagnostics stats;
        return stats;
    }
    static WaitDiagnostics& RenderPassEnds() {
        static WaitDiagnostics stats;
        return stats;
    }
    static WaitDiagnostics& BarrierFlushes() {
        static WaitDiagnostics stats;
        return stats;
    }
    static void Report() {
        if (!Enabled()) return;
        ReportCounts(HostCopies(), "Host copy waits", "waited");
        ReportCounts(RenderPassEnds(), "Render pass ends", nullptr);
        ReportCounts(BarrierFlushes(), "Barrier flushes", "ended a pass");
        BarrierKinds::Report();
        auto rows = Get().Take();
        std::sort(rows.begin(), rows.end(), [](const Entry& a, const Entry& b) {
            return a.submit_ns + a.wait_ns > b.submit_ns + b.wait_ns;
        });
        for (const auto& row : rows) {
            if (!row.calls) continue;
            const auto filename = row.file.substr(row.file.find_last_of("/\\") + 1);
            std::printf("Wait profile: %.*s:%u; %u calls, CPU submit %.3f ms, semaphore wait %.3f ms, max wait %.3f ms\n",
                        int(filename.size()), filename.data(), row.line, row.calls,
                        row.submit_ns / 1e6, row.wait_ns / 1e6, row.max_wait_ns / 1e6);
        }
    }
    /// Per site: calls, and (`what`) the summed second value (wait milliseconds, or a count), the busiest first.
    static void ReportCounts(WaitDiagnostics& table, const char* title, const char* what) {
        auto rows = table.Take();
        std::sort(rows.begin(), rows.end(), [](const Entry& a, const Entry& b) { return a.calls > b.calls; });
        unsigned total = 0;
        for (const auto& row : rows) total += row.calls;
        if (!total) return;
        std::printf("%s: %u in 5 s\n", title, total);
        for (const auto& row : rows) {
            if (!row.calls) continue;
            const auto filename = row.file.substr(row.file.find_last_of("/\\") + 1);
            if (what && std::string_view{what} == "waited") {
                std::printf("  %.*s:%u: %u, waited %.2f ms\n", int(filename.size()), filename.data(), row.line, row.calls,
                            row.wait_ns / 1e6);
            } else if (what) {
                std::printf("  %.*s:%u: %u, %llu %s\n", int(filename.size()), filename.data(), row.line, row.calls,
                            static_cast<unsigned long long>(row.submit_ns), what);
            } else {
                std::printf("  %.*s:%u: %u\n", int(filename.size()), filename.data(), row.line, row.calls);
            }
        }
    }
private:
    std::mutex mutex;
    std::array<Entry, 64> entries{};
};
}
