// SPDX-License-Identifier: GPL-2.0-or-later
// dcp: PS4 ZPASS_DONE visibility test counter format (adapted from Bloodborne-Android).
#pragma once

#include <array>
#include <cstdint>

namespace Visibility {

/// Bit 63 marks a completed PS4 ZPASS_DONE counter pair.
inline constexpr std::uint64_t Ready = 1ull << 63;
inline constexpr std::uint32_t MaxBlocks = 16;
inline constexpr std::uint32_t MaxWords = MaxBlocks * 2;
/// Sample count reported per depth block when any draw in the test passed depth.
inline constexpr std::uint64_t SeenPerBlock = 0x2FFFFFF;

using Words = std::array<std::uint64_t, MaxWords>;

inline void Answer(Words& words, std::uint32_t blocks, bool seen) {
    for (std::uint32_t i = 0; i < blocks; ++i) {
        words[i * 2] = Ready;
        words[i * 2 + 1] = Ready | (seen ? SeenPerBlock : 0);
    }
}

/// Sentinel stored while a test is in flight (bit 63 clear so the game keeps polling,
/// unique per serial so a late GPU result never overwrites freed or reused guest memory).
inline void Mark(Words& words, std::uint32_t blocks, std::uint64_t serial) {
    for (std::uint32_t i = 0; i < blocks * 2; ++i) {
        words[i] = 0x2DC0'0000'0000'0000ull | ((serial & 0xFF'FFFF'FFFFull) << 8) | i;
    }
}

} // namespace Visibility
