// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

// Before the Vulkan headers: Xlib defines Success, which NvResult (nvdata.h) declares.
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/common_types.h"
#include "queries_prefix_scan_sum_checked_spv.h"
#include "queries_prefix_scan_sum_nosubgroups_checked_spv.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_instance.h"
#include "video_core/vulkan_common/vulkan_library.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace {

constexpr size_t DISPATCH_SIZE = 2048;
constexpr size_t CANARY_SLOTS = 2048;
constexpr u64 CANARY = 0xDEADBEEFCAFEF00DULL;
constexpr u64 INITIAL_ACCUMULATION = 0x00000001FFFFFF00ULL;

// A device on any Vulkan driver (lavapipe in CI); the test skips without one.
struct TestDevice {
    TestDevice() {
        library = Vulkan::OpenLibrary();
        if (!library) {
            SKIP("No Vulkan library");
        }
        try {
            instance.emplace(Vulkan::CreateInstance(*library, dld, VK_API_VERSION_1_1));
        } catch (const Vulkan::vk::Exception&) {
            SKIP("No Vulkan instance");
        }
        for (const VkPhysicalDevice physical : instance->EnumeratePhysicalDevices()) {
            try {
                device.emplace(**instance, Vulkan::vk::PhysicalDevice(physical, dld),
                               VK_NULL_HANDLE, dld);
                break;
            } catch (const Vulkan::vk::Exception&) {
                continue;
            }
        }
        if (!device) {
            SKIP("No Vulkan device");
        }
        UNSCOPED_INFO(device->GetDriverName() << " " << device->GetModelName());
    }

    std::shared_ptr<Common::DynamicLibrary> library;
    Vulkan::vk::InstanceDispatch dld;
    std::optional<Vulkan::vk::Instance> instance;
    std::optional<Vulkan::Device> device;
};

struct Harness {
    explicit Harness(const Vulkan::Device& device_)
        : device{device_}, allocator{device}, scheduler{device, state_tracker},
          descriptor_pool{device, scheduler},
          queue{device, Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE} {}

    const Vulkan::Device& device;
    Vulkan::MemoryAllocator allocator;
    Vulkan::StateTracker state_tracker;
    Vulkan::Scheduler scheduler;
    Vulkan::DescriptorPool descriptor_pool;
    Vulkan::ComputePassDescriptorQueue queue;
};

Vulkan::vk::Buffer HostBuffer(const Vulkan::MemoryAllocator& allocator, size_t size) {
    return allocator.CreateBuffer(
        VkBufferCreateInfo{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .size = size,
            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
        },
        Vulkan::MemoryUsage::Download);
}

void Write(Vulkan::vk::Buffer& buffer, std::span<const u64> values) {
    std::memcpy(buffer.Mapped().data(), values.data(), values.size_bytes());
    buffer.Flush();
}

std::vector<u64> Read(Vulkan::vk::Buffer& buffer, size_t count) {
    buffer.Invalidate();
    std::vector<u64> values(count);
    std::memcpy(values.data(), buffer.Mapped().data(), count * sizeof(u64));
    return values;
}

void WaitForHost(Vulkan::Scheduler& scheduler) {
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([](Vulkan::vk::CommandBuffer cmdbuf) {
        static constexpr VkMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                               barrier);
    });
    scheduler.Finish();
}

/// Samples near 2^32, so the 64-bit sums carry out of the low word.
std::vector<u64> Samples(size_t count) {
    std::vector<u64> samples(count + CANARY_SLOTS, CANARY);
    for (size_t slot = 0; slot < count; ++slot) {
        samples[slot] = 0xFFFFFFF0ULL + slot * 7919;
    }
    return samples;
}

struct Expected {
    std::vector<u64> prefixes;
    u64 accumulation;
};

/// The scan's contract: slots before the first reset (min_accumulation_base) carry the
/// accumulation from the previous scan, and the accumulation left for the next one is the total,
/// or after a reset what was counted from the last reset (max_accumulation_base) on.
Expected Reference(std::span<const u64> samples, size_t count, size_t first_reset,
                   size_t last_reset) {
    Expected expected{std::vector<u64>(count), 0};
    u64 sum = 0;
    for (size_t slot = 0; slot < count; ++slot) {
        sum += samples[slot];
        expected.prefixes[slot] = sum + (slot < first_reset ? INITIAL_ACCUMULATION : 0);
    }
    expected.accumulation = count <= first_reset
                                ? expected.prefixes[count - 1]
                                : expected.prefixes[count - 1] - expected.prefixes[last_reset - 1];
    return expected;
}

struct PushConstants {
    u32 min_accumulation_base;
    u32 max_accumulation_base;
    u32 accumulation_limit;
    u32 buffer_offset;
};

constexpr std::array<VkDescriptorSetLayoutBinding, 4> CHECKED_BINDINGS{{
    {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
}};
constexpr VkDescriptorUpdateTemplateEntry CHECKED_TEMPLATE{
    .dstBinding = 0,
    .dstArrayElement = 0,
    .descriptorCount = 4,
    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    .offset = 0,
    .stride = sizeof(Vulkan::DescriptorUpdateEntry),
};
constexpr Vulkan::DescriptorBankInfo CHECKED_BANK_INFO{
    .uniform_buffers = 0,
    .storage_buffers = 4,
    .texture_buffers = 0,
    .image_buffers = 0,
    .textures = 0,
    .images = 0,
    .score = 4,
};
constexpr VkPushConstantRange CHECKED_PUSH_CONSTANTS{
    .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    .offset = 0,
    .size = sizeof(PushConstants),
};

/// The scan shaders built with QUERY_SCAN_CHECK_BOUNDS, which count every index outside the
/// bound input and output ranges and the shared arrays before using it. Dispatched as
/// QueriesPrefixScanPass::Run dispatches them: 2,048 slots at a time over ranges of exactly the
/// scanned slots.
class CheckedScan : public Vulkan::ComputePass {
public:
    explicit CheckedScan(Harness& harness_, std::span<const u32> code)
        : ComputePass(harness_.device, harness_.scheduler, harness_.descriptor_pool,
                      CHECKED_BINDINGS, CHECKED_TEMPLATE, CHECKED_BANK_INFO, CHECKED_PUSH_CONSTANTS,
                      code),
          harness{harness_} {}

    void Run(VkBuffer accumulation, VkBuffer dst, VkBuffer src, VkBuffer out_of_range, size_t count,
             size_t first_reset, size_t last_reset) {
        auto& scheduler = harness.scheduler;
        for (size_t offset = 0; offset < count; offset += DISPATCH_SIZE) {
            const size_t runs = (std::min)(count - offset, DISPATCH_SIZE);
            harness.queue.Acquire(scheduler, 4);
            harness.queue.AddBuffer(src, 0, count * sizeof(u64));
            harness.queue.AddBuffer(dst, 0, count * sizeof(u64));
            harness.queue.AddBuffer(accumulation, 0, sizeof(u64));
            harness.queue.AddBuffer(out_of_range, 0, sizeof(u32));
            const void* const descriptor_data{harness.queue.UpdateData()};
            const PushConstants constants{
                .min_accumulation_base = static_cast<u32>(first_reset),
                .max_accumulation_base = static_cast<u32>(last_reset),
                .accumulation_limit = static_cast<u32>(runs - 1),
                .buffer_offset = static_cast<u32>(offset),
            };
            scheduler.RequestOutsideRenderPassOperationContext();
            scheduler.Record([this, descriptor_data, constants](Vulkan::vk::CommandBuffer cmdbuf) {
                static constexpr VkMemoryBarrier barrier{
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                };
                const VkDescriptorSet set = descriptor_allocator.Commit();
                device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptor_data);
                cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
                cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
                cmdbuf.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, constants);
                cmdbuf.Dispatch(1, 1, 1);
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, barrier);
            });
        }
    }

private:
    Harness& harness;
};

struct ScanBuffers {
    ScanBuffers(const Vulkan::MemoryAllocator& allocator, std::span<const u64> samples)
        : src{HostBuffer(allocator, samples.size_bytes())},
          dst{HostBuffer(allocator, samples.size_bytes())},
          accumulation{HostBuffer(allocator, sizeof(u64))},
          out_of_range{HostBuffer(allocator, sizeof(u32))} {
        Write(src, samples);
        const std::vector<u64> canaries(samples.size(), CANARY);
        Write(dst, canaries);
        const std::array<u64, 1> initial{INITIAL_ACCUMULATION};
        Write(accumulation, initial);
        std::memset(out_of_range.Mapped().data(), 0, sizeof(u32));
        out_of_range.Flush();
    }

    void Check(Vulkan::Scheduler& scheduler, std::span<const u64> samples, size_t count,
               size_t first_reset, size_t last_reset) {
        WaitForHost(scheduler);
        const Expected expected = Reference(samples, count, first_reset, last_reset);
        const std::vector<u64> written = Read(dst, samples.size());
        size_t wrong = 0;
        size_t first_wrong = count;
        for (size_t slot = 0; slot < count; ++slot) {
            if (written[slot] != expected.prefixes[slot]) {
                ++wrong;
                first_wrong = (std::min)(first_wrong, slot);
            }
        }
        CAPTURE(first_wrong);
        CHECK(wrong == 0);
        CHECK(Read(accumulation, 1)[0] == expected.accumulation);
        size_t written_past_range = 0;
        for (size_t slot = count; slot < written.size(); ++slot) {
            written_past_range += written[slot] != CANARY ? 1 : 0;
        }
        CHECK(written_past_range == 0);
        CHECK(Read(src, samples.size()) == std::vector<u64>(samples.begin(), samples.end()));
    }

    Vulkan::vk::Buffer src;
    Vulkan::vk::Buffer dst;
    Vulkan::vk::Buffer accumulation;
    Vulkan::vk::Buffer out_of_range;
};

bool HasSubgroupScan(const Vulkan::Device& device) {
    return device.IsSubgroupFeatureSupported(VK_SUBGROUP_FEATURE_BASIC_BIT) &&
           device.IsSubgroupFeatureSupported(VK_SUBGROUP_FEATURE_SHUFFLE_BIT) &&
           device.IsSubgroupFeatureSupported(VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT);
}

bool SupportsScanWorkgroup(const VkPhysicalDeviceLimits& limits, bool subgroups) {
    const u32 lanes = subgroups ? 256 : 512;
    return lanes <= limits.maxComputeWorkGroupInvocations &&
           lanes <= limits.maxComputeWorkGroupSize[0];
}

enum class ScanVariant { Production, CheckedSubgroups, CheckedNoSubgroups };

} // namespace

TEMPLATE_TEST_CASE_SIG("Query prefix scans stay in the scanned slots and match a reference sum",
                       "[video_core][query_cache][vulkan]", ((ScanVariant Variant), Variant),
                       ScanVariant::Production, ScanVariant::CheckedSubgroups,
                       ScanVariant::CheckedNoSubgroups) {
    const size_t count =
        GENERATE(size_t{1}, size_t{257}, size_t{2048}, size_t{2049}, size_t{4096}, size_t{5000});
    const bool reset = GENERATE(false, true);
    const size_t first_reset = reset ? count / 3 : count;
    const size_t last_reset = count;
    CAPTURE(count, first_reset, last_reset);
    TestDevice test_device;
    Harness harness{*test_device.device};
    const std::vector<u64> samples = Samples(count);
    const auto limits = harness.device.GetPhysical().GetProperties().limits;

    if constexpr (Variant == ScanVariant::Production) {
        const bool subgroups =
            HasSubgroupScan(harness.device) &&
            harness.device.IsSubgroupFeatureSupported(VK_SUBGROUP_FEATURE_ARITHMETIC_BIT);
        if (!SupportsScanWorkgroup(limits, subgroups)) {
            SKIP("Unsupported query scan workgroup size");
        }
        Vulkan::QueriesPrefixScanPass pass{harness.device, harness.scheduler,
                                           harness.descriptor_pool, harness.queue};
        ScanBuffers buffers{harness.allocator, samples};
        pass.Run(*buffers.accumulation, *buffers.dst, *buffers.src, count, first_reset, last_reset);
        buffers.Check(harness.scheduler, samples, count, first_reset, last_reset);
    } else {
        constexpr bool subgroups = Variant == ScanVariant::CheckedSubgroups;
        if (subgroups && !HasSubgroupScan(harness.device)) {
            SKIP("No subgroup shuffles");
        }
        if (!SupportsScanWorkgroup(limits, subgroups)) {
            SKIP("Unsupported query scan workgroup size");
        }
        const std::span<const u32> code =
            subgroups ? std::span<const u32>(QUERIES_PREFIX_SCAN_SUM_CHECKED_SPV)
                      : std::span<const u32>(QUERIES_PREFIX_SCAN_SUM_NOSUBGROUPS_CHECKED_SPV);
        CheckedScan pass{harness, code};
        ScanBuffers buffers{harness.allocator, samples};
        pass.Run(*buffers.accumulation, *buffers.dst, *buffers.src, *buffers.out_of_range, count,
                 first_reset, last_reset);
        buffers.Check(harness.scheduler, samples, count, first_reset, last_reset);
        buffers.out_of_range.Invalidate();
        u32 out_of_range = 0;
        std::memcpy(&out_of_range, buffers.out_of_range.Mapped().data(), sizeof(u32));
        CHECK(out_of_range == 0);
    }
}
