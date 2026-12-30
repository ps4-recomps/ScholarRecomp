// SPDX-License-Identifier: GPL-2.0-or-later
// dcp: presented frames saved as pictures (dcp_frame_dump.h).

#include "dcp_frame_dump.h"
#include "dcp_toggles.h"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <vk_mem_alloc.h>

#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace DcpFrameDump {
namespace {

struct Picture {
    u32 index, width, height;
    std::vector<u8> rgb;
};

// One host buffer a frame is copied into; read once the GPU has passed its tick.
struct Slot {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    void* mapped = nullptr;
    size_t capacity = 0;
    u64 tick = 0;
    u32 index = 0, width = 0, height = 0;
    bool bgra = false, busy = false;
};

constexpr size_t kSlots = 8; // frames in flight: the present thread waits only when all are

struct State {
    bool enabled = false;
    std::string folder;
    double at_ms = 60000.0;
    u32 count = 120;
    double every_ms = 0.0; // 0: every frame of the window
    double next_ms = 0.0;
    bool started = false;
    std::chrono::steady_clock::time_point first;
    u32 recorded = 0;
    VmaAllocator allocator = VK_NULL_HANDLE;
    std::array<Slot, kSlots> slots;
    size_t next = 0;
    Slot* recording = nullptr; // copied by the command buffer being presented
    std::deque<Slot*> in_flight;
    FILE* index = nullptr;
    // The writer thread: saving a picture takes longer than a frame.
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Picture> queue;
};

State& Get() {
    static State* state = [] {
        auto* s = new State;
        if (const char* folder = std::getenv("DCP_FRAME_DUMP"); folder && *folder) {
            s->enabled = true;
            s->folder = folder;
            if (const char* at = std::getenv("DCP_FRAME_DUMP_AT")) {
                s->at_ms = std::atof(at) * 1000.0;
            }
            if (const char* count = std::getenv("DCP_FRAME_DUMP_COUNT")) {
                s->count = u32(std::strtoul(count, nullptr, 10));
            }
            if (const char* every = std::getenv("DCP_FRAME_DUMP_EVERY")) {
                s->every_ms = std::atof(every);
            }
            s->next_ms = s->at_ms;
            s->index = std::fopen((s->folder + "/frames.txt").c_str(), "w");
            std::printf("GPU: frame dump to %s: %u frames from %.1f s\n", folder, s->count, s->at_ms / 1000.0);
            std::thread([s] {
                for (;;) {
                    Picture picture;
                    {
                        std::unique_lock lock{s->mutex};
                        s->cv.wait(lock, [s] { return !s->queue.empty(); });
                        picture = std::move(s->queue.front());
                        s->queue.pop_front();
                    }
                    char name[64];
                    std::snprintf(name, sizeof(name), "/f%04u.ppm", picture.index);
                    if (FILE* f = std::fopen((s->folder + name).c_str(), "wb")) {
                        std::fprintf(f, "P6\n%u %u\n255\n", picture.width, picture.height);
                        std::fwrite(picture.rgb.data(), 1, picture.rgb.size(), f);
                        std::fclose(f);
                    }
                }
            }).detach();
        }
        return s;
    }();
    return *state;
}

// The slot's picture to the writer thread; the GPU has finished the copy.
void Read(State& s, Slot& slot) {
    vmaInvalidateAllocation(s.allocator, slot.allocation, 0, VK_WHOLE_SIZE);
    Picture picture{slot.index, slot.width, slot.height, std::vector<u8>(size_t(slot.width) * slot.height * 3)};
    const u8* src = static_cast<const u8*>(slot.mapped);
    for (size_t i = 0, n = size_t(slot.width) * slot.height; i < n; ++i) {
        picture.rgb[i * 3 + 0] = src[i * 4 + (slot.bgra ? 2 : 0)];
        picture.rgb[i * 3 + 1] = src[i * 4 + 1];
        picture.rgb[i * 3 + 2] = src[i * 4 + (slot.bgra ? 0 : 2)];
    }
    slot.busy = false;
    {
        std::scoped_lock lock{s.mutex};
        s.queue.push_back(std::move(picture));
    }
    s.cv.notify_one();
    if (slot.index + 1 == s.count) {
        std::printf("GPU: frame dump: %u frames saved\n", s.count);
    }
}

} // namespace

bool Record(const Vulkan::Instance& instance, vk::CommandBuffer cmdbuf, vk::Image image, vk::Format format, u32 width,
            u32 height, bool reused, bool game_frame, u64 draws) {
    State& s = Get();
    if (!s.enabled || s.recorded >= s.count) {
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!s.started) {
        s.started = true;
        s.first = now;
    }
    const double ms = std::chrono::duration<double, std::milli>(now - s.first).count();
    if (ms < s.next_ms) {
        return false;
    }
    if (s.every_ms > 0.0) {
        s.next_ms = ms + s.every_ms;
    }
    const bool bgra = format == vk::Format::eB8G8R8A8Unorm || format == vk::Format::eB8G8R8A8Srgb;
    const bool rgba = format == vk::Format::eR8G8B8A8Unorm || format == vk::Format::eR8G8B8A8Srgb;
    Slot& slot = s.slots[s.next];
    if (slot.busy || (!bgra && !rgba)) {
        // A slot still in flight is not reused (Collect waits first), so this is only the format.
        std::printf("GPU: frame dump: format %s is not saved\n", vk::to_string(format).c_str());
        s.recorded = s.count;
        return false;
    }
    const size_t bytes = size_t(width) * height * 4;
    if (bytes > slot.capacity) {
        s.allocator = instance.GetAllocator();
        if (slot.buffer) {
            vmaDestroyBuffer(s.allocator, slot.buffer, slot.allocation);
        }
        const VkBufferCreateInfo buffer_ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                           .size = bytes,
                                           .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        const VmaAllocationCreateInfo alloc_ci{
            .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(s.allocator, &buffer_ci, &alloc_ci, &slot.buffer, &slot.allocation, &info) != VK_SUCCESS) {
            std::printf("GPU: frame dump: no buffer\n");
            slot = {};
            s.recorded = s.count;
            return false;
        }
        slot.mapped = info.pMappedData;
        slot.capacity = bytes;
    }
    cmdbuf.copyImageToBuffer(image, vk::ImageLayout::eTransferSrcOptimal, vk::Buffer{slot.buffer},
                             vk::BufferImageCopy{
                                 .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
                                 .imageExtent = {width, height, 1},
                             });
    slot.index = s.recorded++;
    slot.width = width;
    slot.height = height;
    slot.bgra = bgra;
    slot.busy = true;
    s.recording = &slot;
    s.next = (s.next + 1) % kSlots;
    if (s.index) {
        std::fprintf(s.index, "%u %.1f %d %d %llu %llu %llu\n", slot.index, ms, reused ? 1 : 0, game_frame ? 1 : 0,
                     static_cast<unsigned long long>(draws),
                     static_cast<unsigned long long>(DcpStats::draws_no_pipeline.load()),
                     static_cast<unsigned long long>(DcpStats::draws_unbound.load()));
        std::fflush(s.index);
    }
    return true;
}

void Collect(Vulkan::Scheduler& scheduler, u64 tick) {
    State& s = Get();
    if (s.recording) {
        s.recording->tick = tick;
        s.in_flight.push_back(s.recording);
        s.recording = nullptr;
    }
    // Finished copies are read; the oldest is waited for only when every slot is in flight, or at the end.
    while (!s.in_flight.empty()) {
        Slot& oldest = *s.in_flight.front();
        const bool must = s.in_flight.size() == kSlots || s.recorded >= s.count;
        if (!scheduler.IsFree(oldest.tick)) {
            if (!must) {
                break;
            }
            scheduler.Wait(oldest.tick);
        }
        s.in_flight.pop_front();
        Read(s, oldest);
    }
}

} // namespace DcpFrameDump
