// SPDX-License-Identifier: GPL-2.0-or-later
// dcp: 3-tier mobile CPU core placement (adapted from Bloodborne-Android / Metaphor port).
//
// On big.LITTLE/tri-cluster mobile SoCs (e.g. Snapdragon 8 Gen 2: 3x A510 small, 4x A715 middle,
// 1x X3 fast), leaving dcp:DrawRec unconstrained lets it bounce across middle cores and drag the
// entire cluster's clock up. Here dcp:DrawRec gets fast (+ middle fallback when the system needs
// the fast core), GPU command/recording and DS2 frame threads get middle cores, and background
// audio/IO/Virtual Online threads stay on small+middle cores.
//
// DCP_CPU_PLACE: on (default on Android), off (default on desktop/Deck), jobs_wide, helpers_small,
// no_fast, fast_only.
#pragma once

#include <atomic>
#include <cstdint>
#include <ctime>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace DcpPlace {

using Mask = std::uint64_t; ///< bit n: core n

struct Groups {
    Mask small = 0, middle = 0, fast = 0;
    [[nodiscard]] bool Three() const {
        return small && middle && fast;
    }
};

/// Partitions cores by max clock: fast = top clock, middle >= 75% of top, small = rest.
inline Groups GroupsOf(const std::vector<std::uint64_t>& clocks) {
    Groups g;
    std::uint64_t top = 0;
    for (const auto c : clocks) {
        if (c == 0) return {};
        top = c > top ? c : top;
    }
    for (std::size_t i = 0; i < clocks.size() && i < 64; ++i) {
        (clocks[i] == top ? g.fast : clocks[i] * 4 >= top * 3 ? g.middle : g.small) |= Mask{1} << i;
    }
    return g;
}

enum class Mode : int { Off, On, JobsWide, HelpersSmall, NoFast, FastOnly };

inline int ModeOf(std::string_view name) {
    constexpr std::string_view names[] = {"off", "on", "jobs_wide", "helpers_small", "no_fast", "fast_only"};
    for (int i = 0; i < 6; ++i) {
        if (name == names[i]) return i;
    }
    return -1;
}

enum Role : int { Other, Draw, Game, Job, Prepare, Light, NumRoles };

/// Maps a Linux 15-char thread name to its placement role for DS2 / ScholarRecomp.
inline Role RoleOf(std::string_view name, bool is_main_process) {
    const auto starts = [&](std::string_view with) { return name.substr(0, with.size()) == with; };
    if (name == "dcp:DrawRec") return Draw;
    if (is_main_process || starts("shadPS4:GpuComm") || starts("dcp:VkRecorder") ||
        starts("DrawCommandThre") || starts("MainThread")) {
        return Game;
    }
    if (starts("Havok") || starts("MtTaskWorker") || starts("FaceGenManager") ||
        starts("dcp:DrawPrep") || starts("dcp:Copy") || starts("FD4JobWorker")) {
        return Job;
    }
    constexpr std::string_view light[] = {
        "FMOD", "Bnd4FSAsync", "dcp:Present", "shadPS4:Present", "dcp:VkSemWatch",
        "dcp:Place", "vonline", "SDL", "AudioTrack", "AAudio", "Core.Logging"
    };
    for (const auto& l : light) {
        if (starts(l)) return Light;
    }
    return Other;
}

inline Mask CoresOf(Role role, Mode mode, const Groups& g, Mask allowed) {
    if (mode == Mode::Off || !g.Three()) return allowed;
    const Mask small = g.small & allowed, middle = g.middle & allowed, fast = g.fast & allowed;
    const auto first = [](Mask a, Mask b, Mask c) { return a ? a : b ? b : c; };
    switch (role) {
    case Draw:
        if (mode == Mode::NoFast) return first(middle, allowed, 0);
        return mode == Mode::FastOnly ? first(fast, middle, allowed) : first(fast | middle, allowed, 0);
    case Game:
        return first(middle, allowed, 0);
    case Job:
        return mode == Mode::JobsWide ? first(small | middle, allowed, 0) : first(middle, allowed, 0);
    case Prepare:
        return mode == Mode::HelpersSmall ? first(small, middle, allowed) : first(middle, allowed, 0);
    case Light:
        if (mode == Mode::HelpersSmall) return first(small, middle, allowed);
        [[fallthrough]];
    default:
        return first(small | middle, allowed, 0);
    }
}

struct System {
    Mask (*read)(int tid);
    bool (*write)(int tid, Mask cores);
    std::string (*name)(int tid);
    std::vector<int> (*threads)();
    int process;
};

class Placement {
public:
    System system{};
    Groups groups;
    Mask allowed = 0;
    Mode mode = Mode::Off;
    std::atomic<Mask> wanted[NumRoles]{};
    std::atomic<unsigned> put_back[NumRoles]{};
    std::map<int, Mask> placed;

    void Choose() {
        for (int r = 0; r < NumRoles; ++r) {
            wanted[r].store(CoresOf(Role(r), mode, groups, allowed), std::memory_order_relaxed);
        }
        placed.clear();
    }

    [[nodiscard]] int RoleOfThread(int tid, const std::string& name) const {
        const Role role = RoleOf(name, tid == system.process);
        return role == Other && name == system.name(system.process) ? Game : role;
    }

    void One(int tid, const std::string& name) {
        const int role = RoleOfThread(tid, name);
        if (role < 0) return;
        const Mask want = wanted[role].load(std::memory_order_relaxed), has = system.read(tid);
        if (has == 0 || want == 0) return;
        const auto it = placed.find(tid);
        if (has == want) {
            placed[tid] = has;
            return;
        }
        if (it != placed.end() && has != it->second) put_back[role].fetch_add(1, std::memory_order_relaxed);
        if (system.write(tid, want)) placed[tid] = system.read(tid);
    }

    void All() {
        for (const int tid : system.threads()) {
            const std::string n = system.name(tid);
            if (!n.empty()) One(tid, n);
        }
    }

    void Self(int role) {
        const Mask want = wanted[role].load(std::memory_order_relaxed);
        if (!want) return;
        const Mask has = system.read(0);
        if (has != 0 && has != want) {
            if (system.write(0, want)) put_back[role].fetch_add(1, std::memory_order_relaxed);
        }
    }
};

inline std::atomic<bool> holding{false};
void NoteThreadName(const char* name);
void KeepNow();

inline void Keep() {
#ifdef __linux__
    if (!holding.load(std::memory_order_relaxed)) return;
    thread_local std::uint64_t next_ms = 0;
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const std::uint64_t now = static_cast<std::uint64_t>(ts.tv_sec) * 1000u +
                              static_cast<std::uint64_t>(ts.tv_nsec) / 1000000u;
    if (now < next_ms) return;
    next_ms = now + 200;
    KeepNow();
#endif
}

} // namespace DcpPlace
