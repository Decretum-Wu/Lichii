// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

// Before the Vulkan headers: Xlib defines Success, which NvResult (nvdata.h) declares.
#include "video_core/engines/maxwell_3d.h"

#include "common/fs/path_util.h"
#include "common/page_table.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "shader_recompiler/frontend/ampere/instruction.h"
#include "tests/common/committed_guest_memory.h"
#include "tests/common/restore_eden_path.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/rejected_program.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/control/channel_state.h"
#include "video_core/gpu.h"
#include "video_core/gpu_word_reader.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/nx2_fast_draw.h"
#include "video_core/renderer_null/null_rasterizer.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/vk_buffer_cache.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_descriptor_buffer.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/shader_notify.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {
namespace FastDraw = VideoCommon::Nx2FastDraw;
using Shader::Ampere::Instruction;

constexpr u64 TitleId = 0x0400486024DEC000;
constexpr u64 Pages = 64;
constexpr GPUVAddr Base = 0x100000;
constexpr GPUVAddr Code = Base;
constexpr GPUVAddr Constants0 = Base + 0x1000;
constexpr GPUVAddr Constants4 = Base + 0x2000;
constexpr GPUVAddr Tables = Base + 0x3000;
constexpr GPUVAddr Lists = Base + 0x10000;
constexpr GPUVAddr Output = Base + 0x30000;
constexpr u32 FirstSlot = 0x40;
constexpr u32 SlotStride = 0x10;
constexpr u32 SlotCount = 16;
constexpr u32 DirectSlot = 0x10;

// Lane n appends to the list at *c4[0x40 + n * 16], as Ocarina of Time's foliage culling computes
// do, and stores through c0[0x10] when that pointer is set.
const std::array Program{
    Instruction{{0x00007919, 0, 33U << 8, 0}},                      // S2R R0, SR_TID.X
    Instruction{{0x00017819, 4, 0x00000eff, 0}},                    // SHF.L R1, R0, 4
    Instruction{{0x01027b82, (FirstSlot << 6) | (4U << 22), 0xa00, 0}}, // LDC.64 R2, c4[R1+0x40]
    Instruction{{0x02047381, 0, 0x001e8100 | (5U << 9), 0}},        // LDG.64 R4, [R2]
    Instruction{{0x04007386, 0, 0x0010a100 | (4U << 9), 0}},        // STG [R4], R0
    Instruction{{0xff087b82, DirectSlot << 6, 0xa00, 0}},           // LDC.64 R8, c0[0x10]
    Instruction{{0x08007386, 0, 0x0010a100 | (4U << 9), 0}},        // STG [R8], R0
    Instruction{{0x0000794d, 0, 0x03800000, 0}},                    // EXIT
};

// A Guest and a Session are too large for the stack: Windows gives a thread 1 MiB.
struct Guest {
    const bool ampere{Tegra::g_nx2_ampere.exchange(true)};
    ScopedSystemTestContext context;
    Core::System system;
    std::optional<Kernel::KProcess> process;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    std::shared_ptr<Tegra::MemoryManager> memory;
    std::optional<Tegra::GPU> gpu;
    std::optional<Null::RasterizerNull> rasterizer;
    std::optional<Tegra::Control::ChannelState> channel;
    const std::filesystem::path shader_dir{
        Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir)};
    Core::Asid asid{};
    u8* backing{};

    Guest() {
        VideoCore::Tests::RejectProgramByEnvironment();
        const auto shaders = context.Directory() / "shader";
        std::filesystem::create_directories(shaders);
        Common::FS::SetEdenPath(Common::FS::EdenPath::ShaderDir, shaders);
        system.Initialize();
        process.emplace(system.Kernel());
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(20, 12);
        backing = physical.GetPointerFromRaw<u8>(0x10000);
        Tests::CommitFixtureMemory(physical);
        std::memset(backing, 0, Pages * 0x1000);
        for (u64 page = 0; page < Pages; ++page) {
            table.entries.GetAndFault(4 + page)
                .Store(false, Common::PageType::Memory, 1,
                       reinterpret_cast<uintptr_t>(backing) - 0x4000);
        }
        process->GetMemory().SetCurrentPageTable(*process);
        asid = device_memory.RegisterProcess(&process->GetMemory());
        memory = std::make_shared<Tegra::MemoryManager>(system, device_memory, 32, 1ULL << 31);
        gpu.emplace(system, false, false);
        rasterizer.emplace(*gpu);
        device_memory.BindInterface(&*rasterizer);
        device_memory.Map(0x10000, 0x4000, Pages * 0x1000, asid);
        memory->BindRasterizer(&*rasterizer);
        memory->Map(Base, 0x10000, Pages * 0x1000, Tegra::PTEKind::PITCH, false);
        channel.emplace(1);
        channel->memory_manager = memory.get();
        channel->Init(system, TitleId);

        std::memcpy(Host(Code), Program.data(), sizeof(Program));
        for (u32 slot = 0; slot < SlotCount; ++slot) {
            Write(Constants4 + FirstSlot + slot * SlotStride, Tables + slot * 0x100);
        }
        auto& compute = channel->payload->kepler_compute;
        compute.regs.code_loc.address_high = static_cast<u32>(Code >> 32);
        compute.regs.code_loc.address_low = static_cast<u32>(Code);
        auto& launch = compute.launch_description;
        launch.program_start = 0;
        launch.grid_dim_x.Assign(1);
        launch.grid_dim_y.Assign(1);
        launch.grid_dim_z.Assign(1);
        launch.block_dim_x.Assign(16);
        launch.block_dim_y.Assign(1);
        launch.block_dim_z.Assign(1);
        launch.const_buffer_enable_mask.Assign(0x11);
        for (const auto& [index, address] :
             {std::pair{0U, Constants0}, std::pair{4U, Constants4}}) {
            launch.const_buffer_config[index].address_low = static_cast<u32>(address);
            launch.const_buffer_config[index].address_high.Assign(static_cast<u32>(address >> 32));
            launch.const_buffer_config[index].size.Assign(0x400);
        }
    }

    ~Guest() {
        channel.reset();
        device_memory.Unmap(0x10000, Pages * 0x1000);
        device_memory.UnregisterProcess(asid);
        memory.reset();
        rasterizer.reset();
        gpu.reset();
        system.Kernel().UnregisterKernelObject(&*process);
        Tests::RestoreEdenPath(Common::FS::EdenPath::ShaderDir, shader_dir);
        Tegra::g_nx2_ampere.store(ampere);
    }

    u8* Host(GPUVAddr address) const {
        return backing + (address - Base);
    }
    void Write(GPUVAddr address, u64 value) {
        std::memcpy(Host(address), &value, sizeof(value));
    }
    void FillEntry(u32 slot) {
        Write(Tables + slot * 0x100, Lists + slot * 0x1000);
    }
    void ClearEntry(u32 slot) {
        Write(Tables + slot * 0x100, 0);
    }
};

// One run of the emulator: a pipeline cache on the title's shader cache directory.
struct Session {
    Session(Guest& guest, const Vulkan::Device& device, bool disk_cache = false)
        : allocator{device}, scheduler{device, tracker},
          staging{device, allocator, scheduler, nullptr, 8}, descriptors{device, scheduler},
          guest_queue{device, Vulkan::UpdateDescriptorQueue::GUEST_FRAME_PAYLOAD_SIZE, false},
          pass_queue{device, Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE},
          ring{device, allocator}, blit{device, scheduler, tracker, descriptors},
          render_passes{device}, texture_runtime{device,     scheduler, allocator,   staging, blit,
                                                 render_passes, descriptors, pass_queue},
          textures{texture_runtime, guest.device_memory},
          buffer_runtime{device,     allocator,  scheduler, staging, guest_queue,
                         pass_queue, descriptors},
          buffers{guest.device_memory, buffer_runtime},
          pipelines{std::make_unique<Vulkan::PipelineCache>(
              guest.device_memory, device, scheduler, descriptors, guest_queue, ring,
              render_passes, buffers, textures, notify)} {
        pipelines->CreateChannel(*guest.channel);
        pipelines->BindToChannel(guest.channel->bind_id);
        if (disk_cache) {
            pipelines->LoadDiskResources(TitleId, {}, [](auto...) {});
        }
    }

    ~Session() {
        scheduler.Finish();
        pipelines.reset();
        FastDraw::g_dynamic_vertex_input.store(vertex_input);
        FastDraw::g_dynamic_vertex_streams.store(vertex_streams);
        FastDraw::g_dynamic_state_mask.store(state_mask);
    }

    Vulkan::ComputePipeline* Dispatch() {
        u64 native_key{};
        return pipelines->CurrentComputePipeline(native_key);
    }

    static void Wait(const Vulkan::ComputePipeline& pipeline) {
        for (u32 i = 0; i < 2000 && !pipeline.IsBuilt(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        REQUIRE(pipeline.IsBuilt());
        REQUIRE(pipeline.IsBound());
    }

    // Dispatches until a rebuild has replaced `old`, however long it takes to build.
    Vulkan::ComputePipeline* Rebuilt(const Vulkan::ComputePipeline* old) {
        Vulkan::ComputePipeline* pipeline = Dispatch();
        for (u32 i = 0; i < 6000 && pipeline == old; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
            pipeline = Dispatch();
        }
        REQUIRE(pipeline != nullptr);
        REQUIRE(pipeline != old);
        Wait(*pipeline);
        return pipeline;
    }

    // Dispatches until a queued rebuild has had time to replace the pipeline.
    Vulkan::ComputePipeline* Settle(u32 rounds = 60) {
        Vulkan::ComputePipeline* pipeline{};
        for (u32 i = 0; i < rounds; ++i) {
            pipeline = Dispatch();
            REQUIRE(pipeline != nullptr);
            Wait(*pipeline);
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        return pipeline;
    }

    // The pipeline cache sets these for the process.
    const bool vertex_input{FastDraw::g_dynamic_vertex_input.load()};
    const bool vertex_streams{FastDraw::g_dynamic_vertex_streams.load()};
    const u8 state_mask{FastDraw::g_dynamic_state_mask.load()};
    Vulkan::StateTracker tracker;
    Vulkan::MemoryAllocator allocator;
    Vulkan::Scheduler scheduler;
    Vulkan::StagingBufferPool staging;
    Vulkan::DescriptorPool descriptors;
    Vulkan::GuestDescriptorQueue guest_queue;
    Vulkan::ComputePassDescriptorQueue pass_queue;
    Vulkan::DescriptorBufferRing ring;
    Vulkan::BlitImageHelper blit;
    Vulkan::RenderPassCache render_passes;
    Vulkan::TextureCacheRuntime texture_runtime;
    Vulkan::TextureCache textures;
    Vulkan::BufferCacheRuntime buffer_runtime;
    Vulkan::BufferCache buffers;
    VideoCore::ShaderNotify notify;
    std::unique_ptr<Vulkan::PipelineCache> pipelines;
};

// The table slots whose entry the pipeline binds as a written storage buffer
std::vector<u32> BoundEntries(const Vulkan::ComputePipeline& pipeline) {
    std::vector<u32> slots;
    for (const auto& desc : pipeline.ShaderInfo().storage_buffers_descriptors) {
        if (desc.indirect_offset != ~0U && desc.cbuf_index == 4) {
            CHECK(desc.is_written);
            slots.push_back((desc.cbuf_offset - FirstSlot) / SlotStride);
        }
    }
    std::ranges::sort(slots);
    return slots;
}

bool BindsDirect(const Vulkan::ComputePipeline& pipeline) {
    return std::ranges::any_of(
        pipeline.ShaderInfo().storage_buffers_descriptors, [](const auto& desc) {
            return desc.indirect_offset == ~0U && desc.cbuf_index == 0 &&
                   desc.cbuf_offset == DirectSlot;
        });
}
} // Anonymous namespace

TEST_CASE("A dispatch binds the lists its pointer table got after the program was translated",
          "[video_core][vulkan][compute_table_rebuild]") {
    VideoCore::Tests::VulkanTestDevice vulkan;
    const auto guest = std::make_unique<Guest>();
    guest->FillEntry(0);
    guest->FillEntry(5);
    const auto session = std::make_unique<Session>(*guest, *vulkan.device);

    auto* pipeline = session->Settle(1);
    REQUIRE(BoundEntries(*pipeline) == std::vector<u32>{0, 5});

    guest->FillEntry(3);
    pipeline = session->Rebuilt(pipeline);
    CHECK(BoundEntries(*pipeline) == std::vector<u32>{0, 3, 5});

    // Emptied again, the list stays bound: it doesn't alternate between two translations.
    guest->ClearEntry(3);
    auto* const kept = session->Settle();
    CHECK(kept == pipeline);
    guest->FillEntry(3);
    CHECK(session->Settle() == pipeline);
}

TEST_CASE("A carried cache record frozen with empty pointer-table entries is repaired for later boots",
          "[video_core][vulkan][compute_table_rebuild]") {
    VideoCore::Tests::VulkanTestDevice vulkan;
    const auto guest = std::make_unique<Guest>();
    guest->FillEntry(0);
    {
        const auto capture = std::make_unique<Session>(*guest, *vulkan.device, true);
        REQUIRE(BoundEntries(*capture->Settle(1)) == std::vector<u32>{0});
    }
    guest->FillEntry(3);
    guest->FillEntry(7);
    {
        const auto carried = std::make_unique<Session>(*guest, *vulkan.device, true);
        const auto* const frozen = carried->Settle(1);
        REQUIRE(BoundEntries(*frozen) == std::vector<u32>{0});
        CHECK(BoundEntries(*carried->Rebuilt(frozen)) == std::vector<u32>{0, 3, 7});
    }
    // The first dispatch of the next boot, with the lists empty again
    guest->ClearEntry(3);
    guest->ClearEntry(7);
    const auto next = std::make_unique<Session>(*guest, *vulkan.device, true);
    CHECK(BoundEntries(*next->Settle(1)) == std::vector<u32>{0, 3, 7});
}

TEST_CASE("Table entries that fill one at a time are all bound, and so is a direct slot after them",
          "[video_core][vulkan][compute_table_rebuild]") {
    VideoCore::Tests::VulkanTestDevice vulkan;
    const auto guest = std::make_unique<Guest>();
    guest->FillEntry(0);
    const auto session = std::make_unique<Session>(*guest, *vulkan.device);
    const auto* pipeline = session->Settle(1);
    REQUIRE(BoundEntries(*pipeline) == std::vector<u32>{0});

    std::vector<u32> filled{0};
    for (u32 slot = 1; slot <= 6; ++slot) {
        guest->FillEntry(slot);
        filled.push_back(slot);
        pipeline = session->Rebuilt(pipeline);
        CHECK(BoundEntries(*pipeline) == filled);
    }

    guest->Write(Constants0 + DirectSlot, Output);
    pipeline = session->Rebuilt(pipeline);
    CHECK(BindsDirect(*pipeline));
    CHECK(BoundEntries(*pipeline) == filled);
}

TEST_CASE("A word reader follows the pages it read when they are mapped elsewhere",
          "[video_core][compute_table_rebuild]") {
    const auto guest = std::make_unique<Guest>();
    auto& memory = *guest->memory;
    VideoCommon::GpuWordReader words;
    const auto read = [&](GPUVAddr address) {
        words.Begin(memory);
        return words.Read(address);
    };
    guest->Write(Tables + 8, 0x1111);
    guest->Write(Lists + 8, 0x2222);
    REQUIRE(read(Tables + 8) == 0x1111);
    guest->Write(Tables + 8, 0x3333);
    REQUIRE(read(Tables + 8) == 0x3333);
    REQUIRE(read(Tables + 0xffc) == memory.Read<u64>(Tables + 0xffc));

    const auto map = [&](GPUVAddr backed_by) {
        memory.Map(Tables, 0x10000 + (backed_by - Base), 0x1000, Tegra::PTEKind::PITCH, false);
    };
    map(Lists);
    REQUIRE(read(Tables + 8) == 0x2222);

    memory.Unmap(Tables, 0x1000);
    REQUIRE_FALSE(read(Tables + 8));
    REQUIRE_FALSE(read(Tables - 4));
    REQUIRE_FALSE(words.IsMapped(Tables));
    REQUIRE(words.IsMapped(Tables - 1));
    REQUIRE_FALSE(read(~u64{} - 7));
    REQUIRE_FALSE(words.IsMapped(~u64{}));

    map(Tables);
    REQUIRE(read(Tables + 8) == 0x3333);
}
