// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <random>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/settings.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/util.h"

// Last: on Linux the Vulkan headers bring Xlib's macros, which break enumerators in the others.
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {

// The device under test refuses memory, or loses itself when it makes a buffer. The memory
// allocator reports any failed vkAllocateMemory as a lack of memory, so the other error comes from
// the buffer.
std::atomic<bool> no_memory{};
std::atomic<bool> lost_device{};
std::atomic<u32> refusals{};
// Buffers over this size find no memory.
std::atomic<VkDeviceSize> largest_buffer{VK_WHOLE_SIZE};
PFN_vkGetDeviceProcAddr get_device_proc_addr{};
PFN_vkAllocateMemory allocate_memory{};
PFN_vkCreateBuffer create_buffer{};
PFN_vkCmdPipelineBarrier pipeline_barrier{};
PFN_vkGetPhysicalDeviceFeatures2 get_features{};

// The layout each level and layer of one image is in, from the barriers recorded for it.
struct LayoutWatch {
    VkImage image{};
    u32 levels{};
    u32 layers{};
    std::vector<VkImageLayout> layouts;
    u32 barriers{};
    u32 wrong{};
};
LayoutWatch watch;

VKAPI_ATTR VkResult VKAPI_CALL AllocateMemory(VkDevice device, const VkMemoryAllocateInfo* info,
                                              const VkAllocationCallbacks* callbacks,
                                              VkDeviceMemory* memory) {
    if (no_memory) {
        ++refusals;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return allocate_memory(device, info, callbacks, memory);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateBuffer(VkDevice device, const VkBufferCreateInfo* info,
                                            const VkAllocationCallbacks* callbacks,
                                            VkBuffer* buffer) {
    if (lost_device) {
        ++refusals;
        return VK_ERROR_DEVICE_LOST;
    }
    if (info->size > largest_buffer) {
        ++refusals;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return create_buffer(device, info, callbacks, buffer);
}

VKAPI_ATTR void VKAPI_CALL CmdPipelineBarrier(
    VkCommandBuffer cmdbuf, VkPipelineStageFlags src_stages, VkPipelineStageFlags dst_stages,
    VkDependencyFlags flags, u32 num_memory, const VkMemoryBarrier* memory, u32 num_buffers,
    const VkBufferMemoryBarrier* buffers, u32 num_images, const VkImageMemoryBarrier* images) {
    for (u32 i = 0; i < num_images; ++i) {
        const VkImageMemoryBarrier& barrier = images[i];
        if (watch.image == VK_NULL_HANDLE || barrier.image != watch.image) {
            continue;
        }
        ++watch.barriers;
        const VkImageSubresourceRange& range = barrier.subresourceRange;
        for (u32 level = range.baseMipLevel;
             level < watch.levels && level - range.baseMipLevel < range.levelCount; ++level) {
            for (u32 layer = range.baseArrayLayer;
                 layer < watch.layers && layer - range.baseArrayLayer < range.layerCount; ++layer) {
                VkImageLayout& layout = watch.layouts[level * watch.layers + layer];
                if (barrier.oldLayout != VK_IMAGE_LAYOUT_UNDEFINED && barrier.oldLayout != layout) {
                    ++watch.wrong;
                }
                layout = barrier.newLayout;
            }
        }
    }
    pipeline_barrier(cmdbuf, src_stages, dst_stages, flags, num_memory, memory, num_buffers,
                     buffers, num_images, images);
}

// A device that can't sample ASTC, like most desktop ones.
VKAPI_ATTR void VKAPI_CALL GetFeaturesWithoutAstc(VkPhysicalDevice physical,
                                                  VkPhysicalDeviceFeatures2* features) {
    get_features(physical, features);
    features->features.textureCompressionASTC_LDR = VK_FALSE;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char* name) {
    // Without these every barrier goes through vkCmdPipelineBarrier.
    if (std::strcmp(name, "vkCmdPipelineBarrier2") == 0 ||
        std::strcmp(name, "vkCmdPipelineBarrier2KHR") == 0) {
        return nullptr;
    }
    const PFN_vkVoidFunction function = get_device_proc_addr(device, name);
    if (std::strcmp(name, "vkAllocateMemory") == 0) {
        allocate_memory = reinterpret_cast<PFN_vkAllocateMemory>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(&AllocateMemory);
    }
    if (std::strcmp(name, "vkCreateBuffer") == 0) {
        create_buffer = reinterpret_cast<PFN_vkCreateBuffer>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(&CreateBuffer);
    }
    if (std::strcmp(name, "vkCmdPipelineBarrier") == 0) {
        pipeline_barrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(&CmdPipelineBarrier);
    }
    return function;
}

// Made on the heap: Windows' main stack is 1 MiB. Its device is a second one, because the memory
// allocator takes the device's functions when the device is made.
struct Harness {
    explicit Harness(bool samples_astc = true) {
        if (!samples_astc) {
            get_features = dld.vkGetPhysicalDeviceFeatures2;
            dld.vkGetPhysicalDeviceFeatures2 = &GetFeaturesWithoutAstc;
        }
        get_device_proc_addr = dld.vkGetDeviceProcAddr;
        dld.vkGetDeviceProcAddr = &GetDeviceProcAddr;
        device.emplace(**test.instance,
                       Vulkan::vk::PhysicalDevice(test.device->GetPhysical(), dld),
                       VK_NULL_HANDLE, dld);
        allocator.emplace(*device);
        scheduler.emplace(*device, tracker);
        staging.emplace(*device, *allocator, *scheduler, nullptr, 8);
        descriptors.emplace(*device, *scheduler);
        blit.emplace(*device, *scheduler, tracker, *descriptors);
        render_passes.emplace(*device);
        queue.emplace(*device, Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE);
        runtime.emplace(*device, *scheduler, *allocator, *staging, *blit, *render_passes,
                        *descriptors, *queue);
    }
    ~Harness() {
        no_memory = false;
        lost_device = false;
        largest_buffer = VK_WHOLE_SIZE;
        watch = {};
    }

    VideoCore::Tests::VulkanTestDevice test;
    Vulkan::vk::InstanceDispatch dld{test.dld};
    std::optional<Vulkan::Device> device;
    std::optional<Vulkan::MemoryAllocator> allocator;
    Vulkan::StateTracker tracker;
    std::optional<Vulkan::Scheduler> scheduler;
    std::optional<Vulkan::StagingBufferPool> staging;
    std::optional<Vulkan::DescriptorPool> descriptors;
    std::optional<Vulkan::BlitImageHelper> blit;
    std::optional<Vulkan::RenderPassCache> render_passes;
    std::optional<Vulkan::UpdateDescriptorQueue> queue;
    std::optional<Vulkan::TextureCacheRuntime> runtime;
};

// ASTC is decoded on the GPU and stored as BC3.
struct AstcToBc3 {
    AstcToBc3() {
        Settings::values.accelerate_astc.SetValue(Settings::AstcDecodeMode::Gpu);
        Settings::values.astc_recompression.SetValue(Settings::AstcRecompression::Bc3);
    }
    ~AstcToBc3() {
        Settings::values.accelerate_astc.SetValue(decode);
        Settings::values.astc_recompression.SetValue(recompression);
    }
    const Settings::AstcDecodeMode decode = Settings::values.accelerate_astc.GetValue();
    const Settings::AstcRecompression recompression =
        Settings::values.astc_recompression.GetValue();
};

// Uploads an ASTC array to images of a device that can't sample it. Made on the heap, as Harness.
struct AstcArray {
    AstcArray(VideoCore::Surface::PixelFormat format, u32 size, u32 levels_, u32 layers_)
        : levels{levels_}, layers{layers_} {
        info.format = format;
        info.type = VideoCommon::ImageType::e2D;
        info.size = {size, size, 1};
        info.block = {0, 4, 0};
        info.resources.levels = static_cast<s32>(levels);
        info.resources.layers = static_cast<s32>(layers);
        info.layer_stride = VideoCommon::CalculateLayerStride(info);
        info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(info);
        blocks = Vulkan::MakeBcBlockPlan(info, levels, 16, 0, layers);
        // Blocks of one random color each.
        guest.resize(VideoCommon::CalculateGuestSizeInBytes(info));
        std::mt19937 rng{3369};
        for (size_t i = 0; i < guest.size(); ++i) {
            guest[i] = i % 16 == 0   ? 0xFC
                       : i % 16 == 1 ? 0xFD
                       : i % 16 < 8  ? 0xFF
                                     : static_cast<u8>(rng());
        }
    }

    /// Uploads to `image` with no memory for buffers of more than `largest` bytes.
    void Upload(Vulkan::Image& image, VkDeviceSize largest) {
        auto map = h.runtime->UploadStagingBuffer(guest.size());
        std::memcpy(map.mapped_span.data(), guest.data(), guest.size());
        // Or an earlier upload's buffer would do.
        h.staging->ReleaseMemory();
        image.flags &= ~VideoCommon::ImageFlagBits::CpuModified;
        refusals = 0;
        largest_buffer = largest;
        h.runtime->AccelerateImageUpload(image, map, VideoCommon::FullUploadSwizzles(info), 0, 0);
        largest_buffer = VK_WHOLE_SIZE;
    }

    std::vector<u8> Download(Vulkan::Image& image) {
        auto map = h.runtime->DownloadStagingBuffer(blocks.total, true);
        image.DownloadMemory(map.buffer, map.offset, blocks.copies);
        h.scheduler->Finish();
        const std::vector<u8> bytes(map.mapped_span.begin(),
                                    map.mapped_span.begin() + blocks.total);
        h.runtime->FreeDeferredStagingBuffer(map);
        return bytes;
    }

    void Watch(const Vulkan::Image& image) {
        h.scheduler->Finish();
        watch = {.image = image.Handle(),
                 .levels = levels,
                 .layers = layers,
                 .layouts = std::vector<VkImageLayout>(levels * layers, VK_IMAGE_LAYOUT_UNDEFINED)};
    }

    const AstcToBc3 settings;
    const u32 levels;
    const u32 layers;
    VideoCommon::ImageInfo info;
    Vulkan::BcBlockPlan blocks;
    std::vector<u8> guest;
    Harness h{false};
};

} // Anonymous namespace

TEST_CASE("An upload buffer the device has no memory for is a std::bad_alloc",
          "[video_core][vulkan][upload_staging_memory]") {
    // More than the stream buffer holds (at most 16 MiB with the harness's divisor of 8), or it
    // would stand in for the buffer.
    constexpr size_t Size = 24 << 20;
    const auto h = std::make_unique<Harness>();
    const bool deferred = GENERATE(false, true);
    CAPTURE(deferred);
    refusals = 0;

    SECTION("no device memory") {
        no_memory = true;
        CHECK_THROWS_AS(h->runtime->UploadStagingBuffer(Size, deferred), std::bad_alloc);
        CHECK(refusals != 0);
        // With memory again, the next try gets it.
        no_memory = false;
        auto buffer = h->runtime->UploadStagingBuffer(Size, deferred);
        CHECK(buffer.mapped_span.size() >= Size);
        if (deferred) {
            h->runtime->FreeDeferredStagingBuffer(buffer);
        }
    }
    SECTION("another failure") {
        lost_device = true;
        try {
            static_cast<void>(h->runtime->UploadStagingBuffer(Size, deferred));
            FAIL("The buffer was made");
        } catch (const Vulkan::vk::Exception& exception) {
            CHECK(exception.GetResult() == VK_ERROR_DEVICE_LOST);
        }
        CHECK(refusals != 0);
    }
}

TEST_CASE("An ASTC array is transcoded in the batches the device has memory for",
          "[video_core][vulkan][upload_staging_memory]") {
    const auto array =
        std::make_unique<AstcArray>(VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM, 256, 9, 7);
    REQUIRE_FALSE(array->h.device->IsOptimalAstcSupported());

    Vulkan::Image whole(*array->h.runtime, array->info, 0x100000, 0);
    array->Watch(whole);
    array->Upload(whole, VK_WHOLE_SIZE);
    const std::vector<u8> expected = array->Download(whole);
    CHECK(refusals == 0);
    CHECK(watch.barriers != 0);
    CHECK(watch.wrong == 0);

    // A layer's blocks take 87 KiB, in a buffer of 128 KiB.
    Vulkan::Image image(*array->h.runtime, array->info, 0x900000, 0);
    array->Watch(image);
    SECTION("two layers at a time") {
        array->Upload(image, 256 << 10);
        CHECK(refusals != 0);
        CHECK(False(image.flags & VideoCommon::ImageFlagBits::CpuModified));
    }
    SECTION("one layer at a time") {
        array->Upload(image, 128 << 10);
        CHECK(refusals != 0);
        CHECK(False(image.flags & VideoCommon::ImageFlagBits::CpuModified));
    }
    SECTION("not even one, until a later try") {
        array->Upload(image, 64 << 10);
        CHECK(refusals != 0);
        CHECK(True(image.flags & VideoCommon::ImageFlagBits::CpuModified));
        array->Upload(image, VK_WHOLE_SIZE);
        CHECK(False(image.flags & VideoCommon::ImageFlagBits::CpuModified));
    }
    CHECK(array->Download(image) == expected);
    CHECK(watch.wrong == 0);
}

TEST_CASE("An ASTC array decoded a layer at a time asks for one layer's blocks",
          "[video_core][vulkan][upload_staging_memory]") {
    // A layer's decode takes 85 MiB of the 128 MiB a batch may, and its blocks 16 MiB.
    const auto array =
        std::make_unique<AstcArray>(VideoCore::Surface::PixelFormat::ASTC_2D_8X8_UNORM, 4096, 1, 2);
    REQUIRE_FALSE(array->h.device->IsOptimalAstcSupported());
    Vulkan::Image image(*array->h.runtime, array->info, 0x100000, 0);
    array->Watch(image);
    array->Upload(image, 16 << 20);
    CHECK(refusals == 0);
    CHECK(False(image.flags & VideoCommon::ImageFlagBits::CpuModified));
    const std::vector<u8> bytes = array->Download(image);
    CHECK(watch.wrong == 0);
    // Both layers have their own blocks.
    const auto half = bytes.begin() + bytes.size() / 2;
    CHECK_FALSE(std::equal(bytes.begin(), half, half));
}
