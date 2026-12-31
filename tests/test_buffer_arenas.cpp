// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <cstdio>
#include <memory>
#include <vector>
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

#define EXPORTED_STUB extern "C" __attribute__((used, visibility("default")))

static u32 WordDerivedFromAddress(u64 address) {
    return static_cast<u32>(address >> 2) * 2654435761u;
}

EXPORTED_STUB void runtime_memory_gpu_protect(uintptr_t, uint64_t, int, int) {}

EXPORTED_STUB void runtime_memory_read_backing(uintptr_t address, void* data, uint64_t size) {
    auto* words = static_cast<u32*>(data);
    for (u64 i = 0; i < size / sizeof(u32); ++i) {
        words[i] = WordDerivedFromAddress(address + i * sizeof(u32));
    }
}

// Page tracking asks the rasterizer whether a range is mapped. That lookup only needs these two
// members, so the test builds them alone instead of a full rasterizer (which needs a guest).
template <auto Ranges, auto Mutex>
struct RasterizerMembers {
    friend void ConstructMappedRanges(Vulkan::Rasterizer* rasterizer) {
        std::construct_at(&(rasterizer->*Ranges));
        std::construct_at(&(rasterizer->*Mutex));
    }
};
void ConstructMappedRanges(Vulkan::Rasterizer* rasterizer);
template struct RasterizerMembers<&Vulkan::Rasterizer::mapped_ranges,
                                  &Vulkan::Rasterizer::mapped_ranges_mutex>;

static Vulkan::Rasterizer* MappedRangesOnlyRasterizer() {
    alignas(Vulkan::Rasterizer) static std::byte storage[sizeof(Vulkan::Rasterizer)];
    static auto* rasterizer = [] {
        auto* result = reinterpret_cast<Vulkan::Rasterizer*>(storage);
        ConstructMappedRanges(result);
        return result;
    }();
    return rasterizer;
}

namespace VideoCore {

class ArenaScenario {
    static constexpr u64 ArenaSize = 128_MB;
    static constexpr u32 BlockSize = 64_KB;
    static constexpr VAddr Boundary = 0x80B8000000;
    static constexpr VAddr LastBlockOfLeftArena = Boundary - BlockSize;
    static constexpr VAddr FirstBlockOfRightArena = Boundary;
    static constexpr u32 StraddlingSize = 2 * BlockSize;
    static constexpr u32 GpuWord = 0x5AFE1234;
    static_assert(Boundary % ArenaSize == 0);

public:
    ArenaScenario(Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_)
        : instance{instance_}, scheduler{scheduler_}, runtime{instance, scheduler},
          tracker{MappedRangesOnlyRasterizer()},
          cache{instance, scheduler, runtime, nullptr, textures, tracker},
          textures{instance, scheduler, runtime, nullptr, cache, tracker} {}

    void GivenLeftArenaIsAllocated() {
        (void)cache.ObtainBuffer(Boundary - 1_MB, BlockSize, false);
    }

    void GivenRightArenaIsAllocated() {
        (void)cache.ObtainBuffer(Boundary + 1_MB, BlockSize, false);
    }

    void GivenGpuWroteLastBlockOfLeftArena() {
        const auto [arena, offset] = cache.ObtainBuffer(LastBlockOfLeftArena, BlockSize, true);
        runtime.FillBuffer(arena, offset, BlockSize, GpuWord);
    }

    void WhenReadingAcrossTheBoundary() {
        const auto [buffer, offset] =
            cache.ObtainBuffer(LastBlockOfLeftArena, StraddlingSize, false);
        words_read = Download<u32>(buffer, offset, StraddlingSize / sizeof(u32));
    }

    void WhenResolvingAPageFaultAcrossTheBoundary() {
        cache.MakeRangeResident(LastBlockOfLeftArena, StraddlingSize);
        const u64 first_entry = LastBlockOfLeftArena >> cache.GetSparsePageShift();
        published_addresses = Download<vk::DeviceAddress>(
            cache.GetBdaPageTableBuffer(), first_entry * sizeof(vk::DeviceAddress), 2);
    }

    void ThenLeftBlockHoldsGuestData() const {
        AssertGuestData(0, LastBlockOfLeftArena);
    }

    void ThenLeftBlockHoldsGpuData() const {
        for (u32 i = 0; i < WordsPerBlock; ++i) {
            assert(words_read[i] == GpuWord);
        }
    }

    void ThenRightBlockHoldsGuestData() const {
        AssertGuestData(WordsPerBlock, FirstBlockOfRightArena);
    }

    void ThenBothArenasPublishTheirAddress() {
        assert(published_addresses[0] == ArenaAddressOf(LastBlockOfLeftArena));
        assert(published_addresses[1] == ArenaAddressOf(FirstBlockOfRightArena));
    }

private:
    static constexpr u32 WordsPerBlock = BlockSize / sizeof(u32);

    template <typename T>
    std::vector<T> Download(const Buffer* source, u64 offset, u64 count) {
        const u64 size = count * sizeof(T);
        Buffer readback{instance, 0, size, MemoryType::HostCached};
        const vk::BufferCopy copy{offset, 0, size};
        runtime.CopyBuffer(source, &readback, std::span{&copy, 1});
        runtime.FlushBarriers();
        scheduler.Finish();
        readback.Invalidate(0, size);
        const auto* data = reinterpret_cast<const T*>(readback.mapped_data.data());
        return {data, data + count};
    }

    void AssertGuestData(u32 first_word, VAddr address) const {
        for (u32 i = 0; i < WordsPerBlock; ++i) {
            assert(words_read[first_word + i] == WordDerivedFromAddress(address + i * sizeof(u32)));
        }
    }

    vk::DeviceAddress ArenaAddressOf(VAddr block) {
        const auto [arena, offset] = cache.ObtainBuffer(block, BlockSize, false);
        return arena->BufferDeviceAddress() + offset;
    }

    Vulkan::Instance& instance;
    Vulkan::Scheduler& scheduler;
    Vulkan::Runtime runtime;
    PageManager tracker;
    BufferCache cache;
    TextureCache textures;
    std::vector<u32> words_read;
    std::vector<vk::DeviceAddress> published_addresses;
};

static void ReadsGuestDataWhenOnlyLeftArenaExists(ArenaScenario& scenario) {
    scenario.GivenLeftArenaIsAllocated();

    scenario.WhenReadingAcrossTheBoundary();

    scenario.ThenLeftBlockHoldsGuestData();
    scenario.ThenRightBlockHoldsGuestData();
}

static void ReadsGuestDataWhenOnlyRightArenaExists(ArenaScenario& scenario) {
    scenario.GivenRightArenaIsAllocated();

    scenario.WhenReadingAcrossTheBoundary();

    scenario.ThenLeftBlockHoldsGuestData();
    scenario.ThenRightBlockHoldsGuestData();
}

static void ReadsGuestDataWhenBothArenasExist(ArenaScenario& scenario) {
    scenario.GivenLeftArenaIsAllocated();
    scenario.GivenRightArenaIsAllocated();

    scenario.WhenReadingAcrossTheBoundary();

    scenario.ThenLeftBlockHoldsGuestData();
    scenario.ThenRightBlockHoldsGuestData();
}

static void ReadsGpuDataWrittenInOneArena(ArenaScenario& scenario) {
    scenario.GivenGpuWroteLastBlockOfLeftArena();

    scenario.WhenReadingAcrossTheBoundary();

    scenario.ThenLeftBlockHoldsGpuData();
    scenario.ThenRightBlockHoldsGuestData();
}

static void ResolvesPageFaultInBothArenas(ArenaScenario& scenario) {
    scenario.GivenLeftArenaIsAllocated();

    scenario.WhenResolvingAPageFaultAcrossTheBoundary();

    scenario.ThenBothArenasPublishTheirAddress();
}

} // namespace VideoCore

int main() {
    using namespace VideoCore;
    Vulkan::Instance instance(0, false);
    if (instance.IsSparseBufferSupported()) {
        std::puts("SKIP: arenas can be merged on this device");
        return 0;
    }
    Vulkan::Scheduler scheduler(instance);
    const auto run = [&](const char* name, void (*test)(ArenaScenario&)) {
        const auto scenario = std::make_unique<ArenaScenario>(instance, scheduler);
        test(*scenario);
        std::printf("PASS: %s\n", name);
    };
    run("reads guest data when only the left arena exists", ReadsGuestDataWhenOnlyLeftArenaExists);
    run("reads guest data when only the right arena exists", ReadsGuestDataWhenOnlyRightArenaExists);
    run("reads guest data when both arenas exist", ReadsGuestDataWhenBothArenasExist);
    run("reads GPU data written in one arena", ReadsGpuDataWrittenInOneArena);
    run("resolves a page fault in both arenas", ResolvesPageFaultInBothArenas);
}
