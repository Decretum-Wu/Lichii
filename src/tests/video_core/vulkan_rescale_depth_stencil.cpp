// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <bit>
#include <cstring>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/settings.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "tests/video_core/vulkan_test_device.h"

namespace {

struct ResolutionGuard {
    explicit ResolutionGuard(Settings::ResolutionSetup setup)
        : previous{Settings::values.resolution_setup.GetValue()} {
        Settings::values.resolution_setup.SetValue(setup);
        Settings::values.UpdateRescalingInfo(0);
    }
    ~ResolutionGuard() {
        Settings::values.resolution_setup.SetValue(previous);
        Settings::values.UpdateRescalingInfo(0);
    }
    Settings::ResolutionSetup previous;
};

} // namespace

// Metroid Prime 4's scan visor reads its D24S8 pick target back while it renders at a higher
// resolution, so the scaled-down copy must hold what was drawn at the scaled size. AMD's driver
// has no blit destination for D32_SFLOAT_S8_UINT, which takes the shader path (#3222).
TEST_CASE("A rescaled D24S8 image reads back what was drawn at the scaled size",
          "[video_core][vulkan][rescale]") {
    const ResolutionGuard resolution{Settings::ResolutionSetup::Res2X};
    VideoCore::Tests::VulkanTestDevice test;
    const Vulkan::Device& device = *test.device;
    UNSCOPED_INFO("D24S8 attachments " << device.SupportsD24DepthBuffer() << ", D32S8 blits "
                                       << device.IsBlitDepth32Stencil8Supported()
                                       << ", stencil export "
                                       << device.IsExtShaderStencilExportSupported());

    Vulkan::MemoryAllocator allocator(device);
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler(device, tracker);
    Vulkan::StagingBufferPool staging(device, allocator, scheduler, nullptr, 8);
    Vulkan::DescriptorPool descriptors(device, scheduler);
    Vulkan::BlitImageHelper blit(device, scheduler, tracker, descriptors);
    Vulkan::RenderPassCache render_passes(device);
    Vulkan::UpdateDescriptorQueue queue(device,
                                        Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE);
    Vulkan::TextureCacheRuntime runtime(device, scheduler, allocator, staging, blit, render_passes,
                                        descriptors, queue);

    constexpr u32 width = 64;
    constexpr u32 height = 32;
    VideoCommon::ImageInfo info;
    info.format = VideoCore::Surface::PixelFormat::S8_UINT_D24_UNORM;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {width, height, 1};
    info.resources = {1, 1};
    Vulkan::Image image(runtime, info, 0x10000000, 0);
    runtime.TransitionImageLayout(image);
    REQUIRE(image.ScaleUp(true));

    // The guest draws into the scaled image, after ScaleUp filled it: depth 0.75 (0xBFFFFF in
    // D24) and stencil 0x5A.
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([target = image.Handle()](Vulkan::vk::CommandBuffer cmdbuf) {
        const VkImageSubresourceRange range{
            .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        };
        VkImageMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = target,
            .subresourceRange = range,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, barrier);
        cmdbuf.ClearDepthStencilImage(target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                      VkClearDepthStencilValue{0.75f, 0x5a}, range);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, barrier);
    });

    constexpr size_t bytes = size_t{width} * height * 4;
    auto download = Vulkan::CreateWrappedBuffer(allocator, bytes, Vulkan::MemoryUsage::Download);
    REQUIRE(download.Mapped().size() >= bytes);
    std::ranges::fill(download.Mapped().first(bytes), u8{0});
    download.Flush();
    const VideoCommon::BufferImageCopy copy{
        .buffer_offset = 0,
        .buffer_size = bytes,
        .buffer_row_length = width,
        .buffer_image_height = height,
        .image_subresource = {0, 0, 1},
        .image_offset = {0, 0, 0},
        .image_extent = {width, height, 1},
    };
    image.DownloadMemory(*download, 0, std::span{&copy, 1});
    scheduler.Finish();
    download.Invalidate();

    std::vector<u32> words(size_t{width} * height);
    std::memcpy(words.data(), download.Mapped().data(), bytes);
    constexpr u32 expected = (0xbfffffU << 8) | 0x5aU;
    const auto wrong = std::ranges::count_if(words, [](u32 word) { return word != expected; });
    UNSCOPED_INFO("first word " << std::hex << words.front());
    CHECK(wrong == 0);
}

// Multisampled images take the shader path on every device, so this one fails without the fix on
// any driver.
TEST_CASE("Scaling an image up and down carries its contents both ways",
          "[video_core][vulkan][rescale]") {
    using VideoCore::Surface::PixelFormat;
    const auto format = GENERATE(PixelFormat::A8B8G8R8_UNORM, PixelFormat::D32_FLOAT,
                                 PixelFormat::S8_UINT_D24_UNORM);
    const u32 samples = GENERATE(1U, 4U);
    const auto setup = GENERATE(Settings::ResolutionSetup::Res3_2X,
                                Settings::ResolutionSetup::Res2X, Settings::ResolutionSetup::Res3X);
    const bool is_color = format == PixelFormat::A8B8G8R8_UNORM;
    if (is_color && samples == 1) {
        return; // Scaled with a linear filter, which doesn't return the same texels.
    }
    CAPTURE(static_cast<int>(format), samples, static_cast<int>(setup));
    const ResolutionGuard resolution{setup};
    VideoCore::Tests::VulkanTestDevice test;
    const Vulkan::Device& device = *test.device;
    if (samples == 1 && format == PixelFormat::S8_UINT_D24_UNORM && device.SupportsD24DepthBuffer()) {
        return; // The driver's own blit, which may round a D24 depth.
    }
    Vulkan::MemoryAllocator allocator(device);
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler(device, tracker);
    Vulkan::StagingBufferPool staging(device, allocator, scheduler, nullptr, 8);
    Vulkan::DescriptorPool descriptors(device, scheduler);
    Vulkan::BlitImageHelper blit(device, scheduler, tracker, descriptors);
    Vulkan::RenderPassCache render_passes(device);
    Vulkan::UpdateDescriptorQueue queue(device,
                                        Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE);
    Vulkan::TextureCacheRuntime runtime(device, scheduler, allocator, staging, blit, render_passes,
                                        descriptors, queue);

    constexpr u32 width = 64;
    constexpr u32 height = 32;
    constexpr size_t bytes = size_t{width} * height * 4;
    VideoCommon::ImageInfo info;
    info.format = format;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {width, height, 1};
    info.resources = {1, 1};
    info.num_samples = samples;
    Vulkan::Image image(runtime, info, 0x10000000, 0);
    runtime.TransitionImageLayout(image);
    const VideoCommon::BufferImageCopy copy{
        .buffer_offset = 0,
        .buffer_size = bytes,
        .buffer_row_length = width,
        .buffer_image_height = height,
        .image_subresource = {0, 0, 1},
        .image_offset = {0, 0, 0},
        .image_extent = {width, height, 1},
    };
    std::vector<u32> pattern(size_t{width} * height);
    for (u32 i = 0; i < pattern.size(); ++i) {
        const u32 value = 0x010203 * (i % 61 + 1); // Low enough for D24 to survive float32
        pattern[i] = format == PixelFormat::D32_FLOAT
                         ? std::bit_cast<u32>(static_cast<f32>(i + 1) / 4096.0f)
                     : is_color ? value | 0xff000000
                                : (value << 8) | (i % 249 + 1);
    }
    const Vulkan::StagingBufferRef upload = staging.Request(bytes, Vulkan::MemoryUsage::Upload);
    std::memcpy(upload.mapped_span.data(), pattern.data(), bytes);
    image.UploadMemory(upload, std::span{&copy, 1});

    const auto read = [&] {
        auto download =
            Vulkan::CreateWrappedBuffer(allocator, bytes, Vulkan::MemoryUsage::Download);
        std::ranges::fill(download.Mapped().first(bytes), u8{0});
        download.Flush();
        image.DownloadMemory(*download, 0, std::span{&copy, 1});
        scheduler.Finish();
        download.Invalidate();
        std::vector<u32> result(pattern.size());
        std::memcpy(result.data(), download.Mapped().data(), bytes);
        return result;
    };
    const std::vector<u32> before = read();
    REQUIRE(std::ranges::count(before, before.front()) < std::ssize(before));

    const VkImage original = image.Handle();
    REQUIRE(image.ScaleUp());
    REQUIRE(image.Handle() != original);
    // What is left in the original must not be what comes back.
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([original, is_color, format](Vulkan::vk::CommandBuffer cmdbuf) {
        const VkImageAspectFlags aspect =
            is_color ? VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}
                     : VK_IMAGE_ASPECT_DEPTH_BIT |
                           (format == PixelFormat::S8_UINT_D24_UNORM ? VK_IMAGE_ASPECT_STENCIL_BIT
                                                                     : VkImageAspectFlags{});
        const VkImageSubresourceRange range{aspect, 0, 1, 0, 1};
        const VkMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, barrier);
        if (is_color) {
            cmdbuf.ClearColorImage(original, VK_IMAGE_LAYOUT_GENERAL, VkClearColorValue{}, range);
        } else {
            cmdbuf.ClearDepthStencilImage(original, VK_IMAGE_LAYOUT_GENERAL,
                                          VkClearDepthStencilValue{}, range);
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, barrier);
    });

    const std::vector<u32> words = read();
    size_t wrong = 0;
    for (size_t i = 0; i < words.size(); ++i) {
        wrong += words[i] != before[i];
    }
    UNSCOPED_INFO("first word " << std::hex << words.front() << ", expected " << before.front());
    CHECK(wrong == 0);
}
