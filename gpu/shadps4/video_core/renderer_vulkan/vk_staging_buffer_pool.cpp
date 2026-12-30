// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "dcp_toggles.h"
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/types.h"
#include "core/devtools/widget/gpu_memory.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"

namespace Vulkan {

using VideoCore::MemoryType;

namespace {

// dcp: staging memory is populated by the kernel on first CPU access (~2 ms per 16 MiB block), so
// blocks live 30 s idle and the upload ring is populated at startup: streaming bursts would
// otherwise re-create trimmed blocks and copy into them slowly (stutter). Requests take the first
// block with room (as Supermedo/bloodborne_pc 859f9e4 and gow3_pc 812190a): going round all blocks
// kept every block in use, so none was ever idle. DCP_STAGING_KEEP_MB (default 128: the prewarmed
// blocks) is never trimmed; DCP_STAGING_ROUND_ROBIN=1 searches from the last block used, as before.
constexpr u64 RING_IDLE_FRAMES = 3000;
// dcp: while a zone load streams (a large non-deferred upload in the last LOAD_FRAMES frames),
// trim idle ring blocks after LOAD_IDLE_FRAMES (~2 s) down to each ring's keep count, and release
// idle large/dedicated buffers after LARGE_IDLE_FRAMES (~10 s) instead of 3000 to bound mobile RAM.
constexpr u64 LOAD_FRAMES = 300;
constexpr u64 LOAD_IDLE_FRAMES = 60;
constexpr u64 LARGE_IDLE_FRAMES = 300;
constexpr u64 PREWARM_BLOCKS = 8;
constexpr u64 LARGE_MIN_GRANULARITY = 64_KB;
constexpr u64 BLOCK_SIZE = 16_MB;

u64 RoundAllocationSize(u64 size) {
    const u64 step = std::max(std::bit_floor(size) / 4, LARGE_MIN_GRANULARITY);
    return Common::AlignUp(size, step);
}

} // Anonymous namespace

StagingBufferPool::StagingBufferPool(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_} {
    const char* keep_mb = std::getenv("DCP_STAGING_KEEP_MB");
    keep_blocks = (keep_mb ? std::strtoull(keep_mb, nullptr, 10) : 128) * 1_MB / BLOCK_SIZE;
    const char* other_mb = std::getenv("DCP_STAGING_KEEP_OTHER_MB");
    other_keep_blocks = std::min<u64>(
        (other_mb && *other_mb ? std::strtoull(other_mb, nullptr, 10) : 32) * 1_MB / BLOCK_SIZE,
        keep_blocks);
    const char* round_robin = std::getenv("DCP_STAGING_ROUND_ROBIN");
    first_fit = !(round_robin && round_robin[0] == '1');
    Ring& ring = rings[u32(MemoryType::HostUncached)];
    for (u64 i = 0; i < PREWARM_BLOCKS; ++i) {
        auto& block = ring.blocks.emplace_back(Block{
            .buffer = std::make_unique<VideoCore::StreamBuffer>(
                instance, scheduler, MemoryType::HostUncached, BLOCK_SIZE),
            .last_used_frame = frame,
        });
        if (!block.buffer->mapped_data.empty()) {
            std::memset(block.buffer->mapped_data.data(), 0, block.buffer->mapped_data.size());
        }
    }
}

StagingBufferPool::~StagingBufferPool() = default;

StagingBufferRef StagingBufferPool::Request(u64 size, MemoryType type, u64 alignment,
                                            bool deferred) {
    Ring& ring = rings[u32(type)];
    if (deferred || size > BLOCK_SIZE) {
        return RequestLarge(size, type, deferred);
    }
    return RequestFromRing(ring, size, alignment, type);
}

StagingBufferRef StagingBufferPool::RequestFromRing(Ring& ring, u64 size, u64 alignment,
                                                    MemoryType type) {
    Block* best{};
    u64 best_offset{};
    for (size_t i = 0; i < ring.blocks.size(); ++i) {
        const size_t index = first_fit ? i : (ring.current + i) % ring.blocks.size();
        Block* block = &ring.blocks[index];
        if (const auto offset = block->buffer->Reserve(size, alignment, false)) {
            ring.current = index;
            best = block;
            best_offset = *offset;
            break;
        }
    }

    if (!best) {
        best = &ring.blocks.emplace_back(Block{
            .buffer =
                std::make_unique<VideoCore::StreamBuffer>(instance, scheduler, type, BLOCK_SIZE),
            .last_used_frame = frame,
        });
        ring.current = ring.blocks.size() - 1;
        best_offset = *best->buffer->Reserve(size, alignment, false);
    }

    auto& buffer = *best->buffer;
    best->last_used_frame = frame;

    StagingBufferRef ref{
        .buffer = &buffer,
        .offset = best_offset,
        .size = size,
        .type = type,
    };
    if (!buffer.mapped_data.empty()) {
        ref.mapped = buffer.mapped_data.data() + best_offset;
    }
    return ref;
}

StagingBufferRef StagingBufferPool::RequestLarge(u64 size, MemoryType type, bool deferred) {
    auto& cache = large_caches[u32(type)];
    if (!deferred) {
        last_load_frame = frame;
    }
    const u64 max_size = std::max(size + size / 4, RoundAllocationSize(size));

    LargeBuffer* best{};
    for (LargeBuffer& entry : cache) {
        const u64 entry_size = entry.buffer->SizeBytes();
        if (entry.held || entry_size < size || entry_size > max_size ||
            !scheduler.IsFree(entry.tick)) {
            continue;
        }
        if (!best || entry_size < best->buffer->SizeBytes()) {
            best = &entry;
        }
    }

    if (!best) {
        best = &cache.emplace_back(LargeBuffer{
            .buffer = std::make_unique<VideoCore::Buffer>(instance, 0, RoundAllocationSize(size),
                                                          type, "StagingBufferPool:Dedicated"),
            .tick = 0,
            .last_used_frame = frame,
            .held = false,
        });
    }

    best->tick = scheduler.CurrentTick();
    best->last_used_frame = frame;
    best->held = deferred;

    VideoCore::Buffer& buffer = *best->buffer;
    StagingBufferRef ref{
        .buffer = &buffer,
        .offset = 0,
        .size = size,
        .type = type,
    };
    if (!buffer.mapped_data.empty()) {
        ref.mapped = buffer.mapped_data.data();
    }
    return ref;
}

void StagingBufferPool::FreeDeferred(const StagingBufferRef& ref) {
    auto& cache = large_caches[u32(ref.type)];
    const auto it = std::ranges::find_if(
        cache, [&](const LargeBuffer& entry) { return entry.buffer.get() == ref.buffer; });
    ASSERT_MSG(it != cache.end() && it->held, "FreeDeferred on an allocation that is not held");
    it->held = false;
    it->tick = scheduler.CurrentTick();
    it->last_used_frame = frame;
}

void StagingBufferPool::TickFrame() {
    ++frame;
    const bool loading = last_load_frame != 0 && frame - last_load_frame < LOAD_FRAMES;
    const u64 idle_frames = loading ? LOAD_IDLE_FRAMES : RING_IDLE_FRAMES;
    for (size_t i = 0; i < NUM_TYPES; ++i) {
        const u64 keep = i == u32(MemoryType::HostUncached) ? keep_blocks : other_keep_blocks;
        const u64 freed = TrimRing(rings[i], keep, idle_frames);
        ring_blocks_freed += freed;
        ring_blocks_freed_loading += loading ? freed : 0;
    }
    for (auto& cache : large_caches) {
        TrimLarge(cache);
    }
    u64 ring_bytes = 0, large_bytes = 0;
    for (const Ring& ring : rings) {
        ring_bytes += ring.blocks.size() * BLOCK_SIZE;
    }
    for (const auto& cache : large_caches) {
        for (const LargeBuffer& entry : cache) {
            large_bytes += entry.buffer->SizeBytes();
        }
    }
    DcpStats::staging_ring_bytes.store(ring_bytes, std::memory_order_relaxed);
    DcpStats::staging_large_bytes.store(large_bytes, std::memory_order_relaxed);
    PublishStats();
}

u64 StagingBufferPool::TrimRing(Ring& ring, u64 keep, u64 idle_frames) {
    auto& blocks = ring.blocks;
    u64 freed = 0;
    for (size_t i = blocks.size(); i-- > 0;) {
        const Block& block = blocks[i];
        if (blocks.size() <= keep || frame - block.last_used_frame < idle_frames ||
            !scheduler.IsFree(block.buffer->LastTick())) {
            continue;
        }
        blocks.erase(blocks.begin() + i);
        ++freed;
        if (i < ring.current) {
            --ring.current;
        } else if (i == ring.current) {
            ring.current = 0;
        }
    }
    if (ring.current >= blocks.size()) {
        ring.current = 0;
    }
    return freed;
}

void StagingBufferPool::TrimLarge(std::vector<LargeBuffer>& cache) {
    std::erase_if(cache, [this](const LargeBuffer& entry) {
        return !entry.held && frame - entry.last_used_frame >= LARGE_IDLE_FRAMES &&
               scheduler.IsFree(entry.tick);
    });
}

void StagingBufferPool::PublishStats() const {
    using namespace Core::Devtools::Widget;
    if (!GpuMemoryViewer::IsEnabled()) {
        return;
    }
    static constexpr std::array<const char*, NUM_TYPES> names = {"DeviceLocal", "HostUncached",
                                                                 "HostCached"};
    GpuMemoryGroup group{.name = "Staging"};
    for (size_t i = 0; i < NUM_TYPES; ++i) {
        u64 bytes = 0;
        for (const Block& block : rings[i].blocks) {
            bytes += block.buffer->SizeBytes();
        }
        for (const LargeBuffer& entry : large_caches[i]) {
            bytes += entry.buffer->SizeBytes();
        }
        if (bytes != 0) {
            group.rows.push_back({.name = names[i], .bytes = bytes});
        }
    }
    GpuMemoryViewer::Publish(std::move(group));
}

} // namespace Vulkan
