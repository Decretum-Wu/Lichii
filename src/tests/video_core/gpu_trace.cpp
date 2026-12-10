// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "tests/common/temp_dir.h"
#include "tests/core/system_test_context.h"
#include "video_core/control/channel_state.h"
#include "video_core/dma_pusher.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/gpu_trace/recorder.h"
#include "video_core/gpu_trace/sample.h"
#include "video_core/gpu_trace/state.h"
#include "video_core/gpu_trace/trace_file.h"
#include "video_core/host1x/syncpoint_manager.h"
#include "video_core/macro.h"
#include "video_core/memory_manager.h"
#include "video_core/native_qmd.h"
#include "video_core/nx2.h"

namespace {
using namespace VideoCommon::GpuTrace;

/// Rewrites the format version in a trace's header.
void SetVersion(const std::filesystem::path& path, u32 version) {
    std::FILE* const file = std::fopen(path.string().c_str(), "r+b");
    REQUIRE(file != nullptr);
    std::fseek(file, offsetof(FileHeader, version), SEEK_SET);
    std::fwrite(&version, sizeof(version), 1, file);
    std::fclose(file);
}

/// A State record: its header, then `bytes`.
Record StateOf(StateKind kind, s32 channel, std::span<const u8> bytes) {
    Record record{RecordType::State, std::vector<u8>(sizeof(StateRecord))};
    const StateRecord header{static_cast<u32>(kind), channel};
    std::memcpy(record.payload.data(), &header, sizeof(header));
    record.payload.insert(record.payload.end(), bytes.begin(), bytes.end());
    return record;
}

template <typename T>
void Append(std::vector<u8>& bytes, const T& value) {
    const auto* const data = reinterpret_cast<const u8*>(&value);
    bytes.insert(bytes.end(), data, data + sizeof(T));
}
} // Anonymous namespace

TEST_CASE("GPU trace records read back in order, blobs stored once", "[video_core][gpu_trace]") {
    const Tests::TempDir directory{"lichii-gpu-trace-roundtrip"};
    const auto path = directory / "trace.lxtrace";
    const std::vector<u8> page(PageSize, 0x5a);
    {
        Writer writer{path};
        REQUIRE(writer.IsOpen());
        writer.WritePod(RecordType::SmmuMap, SmmuMapRecord{0x1000, 0x2000, 0x3000});
        writer.WriteMemory(0x2000, page);
        writer.WriteMemory(0x3000, page);
        writer.Write(RecordType::SnapshotEnd, std::span<const u8>{});
        REQUIRE(writer.Finish());
    }
    {
        Reader reader{path};
        REQUIRE(reader.Error().empty());
        std::vector<RecordType> types;
        while (const auto record = reader.Next()) {
            types.push_back(record->type);
            if (record->type == RecordType::Memory) {
                CHECK(record->As<MemoryRecord>().hash == HashBytes(page));
            }
            if (record->type == RecordType::Blob) {
                CHECK(record->payload.size() == sizeof(BlobRecord) + PageSize);
            }
        }
        CHECK(reader.Error().empty());
        CHECK(types == std::vector{RecordType::SmmuMap, RecordType::Blob, RecordType::Memory,
                                   RecordType::Memory, RecordType::SnapshotEnd, RecordType::End});
    }
}

TEST_CASE("GPU trace reader rejects a truncated file", "[video_core][gpu_trace]") {
    const Tests::TempDir directory{"lichii-gpu-trace-truncated"};
    const auto path = directory / "trace.lxtrace";
    REQUIRE(WriteSampleTrace(path));
    const auto size = std::filesystem::file_size(path);
    std::filesystem::resize_file(path, size / 2);
    {
        Reader reader{path};
        REQUIRE(reader.Error().empty());
        bool ended = false;
        while (const auto record = reader.Next()) {
            ended = record->type == RecordType::End;
        }
        CHECK(!ended);
        CHECK(!reader.Error().empty());
    }
}

TEST_CASE("The sample GPU trace has a snapshot, submits and presents", "[video_core][gpu_trace]") {
    const Tests::TempDir directory{"lichii-gpu-trace-sample"};
    const auto path = directory / "trace.lxtrace";
    REQUIRE(WriteSampleTrace(path));
    {
        Reader reader{path};
        REQUIRE(reader.Error().empty());
        size_t submits = 0;
        size_t presents = 0;
        bool snapshot_end = false;
        bool end = false;
        while (const auto record = reader.Next()) {
            switch (record->type) {
            case RecordType::SnapshotEnd:
                snapshot_end = true;
                break;
            case RecordType::Submit:
                CHECK(snapshot_end);
                ++submits;
                break;
            case RecordType::Present:
                CHECK(snapshot_end);
                ++presents;
                break;
            case RecordType::End:
                end = true;
                break;
            default:
                break;
            }
        }
        CHECK(reader.Error().empty());
        CHECK(end);
        CHECK(submits == 2);
        CHECK(presents == 4);
    }
}

TEST_CASE("The draw sample GPU trace writes its programs and data, then draws",
          "[video_core][gpu_trace]") {
    const Tests::TempDir directory{"lichii-gpu-trace-draw-sample"};
    const auto path = directory / "trace.lxtrace";
    REQUIRE(WriteDrawSampleTrace(path));
    {
        Reader reader{path};
        REQUIRE(reader.Error().empty());
        size_t writes = 0;
        size_t submits = 0;
        size_t presents = 0;
        bool snapshot_end = false;
        bool end = false;
        while (const auto record = reader.Next()) {
            switch (record->type) {
            case RecordType::SnapshotEnd:
                snapshot_end = true;
                break;
            case RecordType::Memory:
                CHECK(snapshot_end);
                ++writes;
                break;
            case RecordType::Submit:
                CHECK(snapshot_end);
                ++submits;
                break;
            case RecordType::Present:
                CHECK(snapshot_end);
                CHECK(submits == presents + 1);
                ++presents;
                break;
            case RecordType::End:
                end = true;
                break;
            default:
                break;
            }
        }
        CHECK(reader.Error().empty());
        CHECK(end);
        // Two programs, the vertices and the indices, then each frame's commands.
        CHECK(writes == 4 + 4);
        CHECK(submits == 4);
        CHECK(presents == 4);
    }
}

TEST_CASE("The upload sample GPU trace writes new buffer data before every part of a frame",
          "[video_core][gpu_trace]") {
    const Tests::TempDir directory{"lichii-gpu-trace-upload-sample"};
    const auto path = directory / "trace.lxtrace";
    REQUIRE(WriteUploadSampleTrace(path));
    Reader reader{path};
    REQUIRE(reader.Error().empty());
    size_t writes = 0;
    size_t submits = 0;
    size_t presents = 0;
    bool snapshot_end = false;
    while (const auto record = reader.Next()) {
        if (record->type == RecordType::SnapshotEnd) {
            snapshot_end = true;
        } else if (record->type == RecordType::Memory && snapshot_end) {
            ++writes;
        } else if (record->type == RecordType::Submit) {
            ++submits;
        } else if (record->type == RecordType::Present) {
            CHECK(submits == (presents + 1) * 8);
            ++presents;
        }
    }
    CHECK(reader.Error().empty());
    // Two programs, then vertices, indices and the commands of each of the 8 parts of 4 frames.
    CHECK(writes == 2 + 4 * 8 * 3);
    CHECK(submits == 4 * 8);
    CHECK(presents == 4);
}

TEST_CASE("GPU trace reader reads format 1 traces, not newer ones than its own",
          "[video_core][gpu_trace]") {
    const Tests::TempDir directory{"lichii-gpu-trace-version"};
    const auto path = directory / "trace.lxtrace";
    {
        Writer writer{path};
        REQUIRE(writer.IsOpen());
        writer.Write(RecordType::SnapshotEnd, std::span<const u8>{});
        REQUIRE(writer.Finish());
    }
    {
        Reader reader{path};
        REQUIRE(reader.Error().empty());
        CHECK(reader.Version() == FormatVersion);
    }
    SetVersion(path, 1);
    {
        Reader reader{path};
        REQUIRE(reader.Error().empty());
        CHECK(reader.Version() == 1);
        const auto record = reader.Next();
        REQUIRE(record.has_value());
        CHECK(record->type == RecordType::SnapshotEnd);
    }
    SetVersion(path, FormatVersion + 1);
    {
        Reader reader{path};
        CHECK_FALSE(reader.Error().empty());
    }
}

TEST_CASE("A format 1 trace's pusher and QMD state records restore",
          "[video_core][gpu_trace]") {
    ScopedSystemTestContext context;
    Core::System system;
    Tegra::MemoryManager memory_manager{system};
    const auto channel = std::make_unique<Tegra::Control::ChannelState>(0);
    channel->memory_manager = &memory_manager;
    channel->Init(system, 0);
    auto& pusher = channel->payload->dma_pusher;
    Tegra::Host1x::SyncpointManager syncpoints;

    // A format 1 pusher record is this build's with the DMA semaphore's three words in place of
    // the copy and inline-to-memory registers.
    const Tests::TempDir directory{"lichii-gpu-trace-v1-state"};
    const auto path = directory / "trace.lxtrace";
    {
        Writer writer{path};
        REQUIRE(writer.IsOpen());
        StateAccess::CaptureChannel(writer, *channel);
        REQUIRE(writer.Finish());
    }
    std::vector<u8> current;
    {
        Reader reader{path};
        while (const auto record = reader.Next()) {
            if (record->type == RecordType::State &&
                record->As<StateRecord>().kind == static_cast<u32>(StateKind::Pusher)) {
                current = record->payload;
            }
        }
    }
    std::filesystem::remove(path);
    constexpr size_t Prefix =
        sizeof(StateRecord) + sizeof(Tegra::DmaPusher::DmaState) + sizeof(u32) * (1 + 8);
    constexpr size_t Registers = sizeof(pusher.dma_registers) +
                                 sizeof(pusher.inline_to_memory_registers);
    REQUIRE(current.size() > Prefix + Registers);
    const std::array<u32, 3> semaphore{0x12, 0x34560010, 7};
    std::vector<u8> old_bytes(current.begin() + sizeof(StateRecord), current.begin() + Prefix);
    Append(old_bytes, semaphore);
    old_bytes.insert(old_bytes.end(), current.begin() + Prefix + Registers, current.end());
    const Record old_pusher = StateOf(StateKind::Pusher, 0, old_bytes);
    pusher.dma_registers.fill(~0U);
    pusher.inline_to_memory_registers.fill(~0U);
    CHECK_FALSE(StateAccess::Restore(old_pusher, FormatVersion, channel.get(), channel.get(),
                                     syncpoints));
    REQUIRE(StateAccess::Restore(old_pusher, 1, channel.get(), channel.get(), syncpoints));
    constexpr u32 Semaphore = Tegra::Engines::MaxwellDMA::SemaphoreMethod;
    for (u32 i = 0; i < pusher.dma_registers.size(); ++i) {
        const u32 expected = i >= Semaphore && i < Semaphore + 3 ? semaphore[i - Semaphore] : 0;
        CHECK(pusher.dma_registers[i] == expected);
    }
    CHECK(std::ranges::all_of(pusher.inline_to_memory_registers,
                              [](u32 word) { return word == 0; }));

    // A format 1 QMD state record holds each QMD's descriptor before its state. The scheduler
    // reads descriptors again: this build keeps and captures the state alone.
    Tegra::NativeQmdScheduler shared;
    Tegra::NativeQmdScheduler kept{Tegra::NativeQmdScheduler::OwnTable{}};
    kept.CopyStates(shared);
    constexpr u64 address = 0x1b19635400;
    // NativeQmdScheduler::State as both formats store it: dependencies 2, deferred 1, loaded,
    // neither scheduled nor completed, a padding byte.
    constexpr std::array<u8, 12> state{2, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    std::array<u8, 256> descriptor{};
    descriptor.fill(0xab);
    std::vector<u8> qmd_bytes;
    Append(qmd_bytes, address);
    Append(qmd_bytes, descriptor);
    Append(qmd_bytes, state);
    const Record old_qmds = StateOf(StateKind::QmdStates, -1, qmd_bytes);
    REQUIRE(StateAccess::Restore(old_qmds, 1, nullptr, channel.get(), syncpoints));
    CHECK(shared.StateCount() == 1);
    {
        Writer writer{path};
        REQUIRE(writer.IsOpen());
        const std::array channels{channel.get()};
        StateAccess::CaptureGlobals(writer, channels, syncpoints);
        REQUIRE(writer.Finish());
    }
    std::vector<u8> captured;
    {
        Reader reader{path};
        while (const auto record = reader.Next()) {
            if (record->type == RecordType::State &&
                record->As<StateRecord>().kind == static_cast<u32>(StateKind::QmdStates)) {
                captured.assign(record->payload.begin() + sizeof(StateRecord),
                                record->payload.end());
            }
        }
    }
    REQUIRE(captured.size() == sizeof(address) + state.size());
    CHECK(std::memcmp(captured.data(), &address, sizeof(address)) == 0);
    // The padding byte is the compiler's.
    CHECK(std::memcmp(captured.data() + sizeof(address), state.data(), state.size() - 1) == 0);
    CHECK_FALSE(StateAccess::Restore(old_qmds, FormatVersion, nullptr, channel.get(), syncpoints));
    shared.CopyStates(kept);
}

TEST_CASE("A GPU trace keeps the macros of each process's channels apart",
          "[video_core][gpu_trace]") {
    ScopedSystemTestContext context;
    Core::System system;
    Tegra::MemoryManager memory_manager{system};
    Tegra::Host1x::SyncpointManager syncpoints;
    const bool ampere = Tegra::g_nx2_ampere.exchange(true);
    SCOPE_EXIT {
        Tegra::g_nx2_ampere = ampere;
    };
    const auto open = [&](s32 bind_id, u64 program_id) {
        auto channel = std::make_unique<Tegra::Control::ChannelState>(bind_id);
        channel->memory_manager = &memory_manager;
        channel->Init(system, program_id);
        return channel;
    };
    // Mario Kart World's channels, then the error applet's.
    const auto game = open(0, 0x0400C3F00006E000ULL);
    const auto game_second = open(1, 0x0400C3F00006E000ULL);
    const auto applet = open(2, 0x0100000000001005ULL);
    auto& game_engine = game->payload->maxwell_3d;
    auto& applet_engine = applet->payload->maxwell_3d;
    game_engine.GetNativeMacroEngine().native_code[0xa8 * 3] = 0x111;
    game_engine.GetNativeMacroPositions()[0] = 0xa8;
    applet_engine.GetNativeMacroEngine().native_code[0xa8 * 3] = 0x222;
    applet_engine.GetNativeMacroPositions()[0] = 0x10;

    const Tests::TempDir directory{"lichii-gpu-trace-macro-contexts"};
    const auto path = directory / "trace.lxtrace";
    {
        Writer writer{path};
        REQUIRE(writer.IsOpen());
        const std::array channels{game.get(), game_second.get(), applet.get()};
        StateAccess::CaptureGlobals(writer, channels, syncpoints);
        REQUIRE(writer.Finish());
    }
    std::vector<Record> contexts;
    {
        Reader reader{path};
        while (auto record = reader.Next()) {
            if (record->type == RecordType::State &&
                record->As<StateRecord>().kind == static_cast<u32>(StateKind::MacroContext)) {
                contexts.push_back(std::move(*record));
            }
        }
    }
    std::filesystem::remove(path);
    REQUIRE(contexts.size() == 2);
    CHECK(contexts[0].As<StateRecord>().channel == 0);
    CHECK(contexts[1].As<StateRecord>().channel == 2);
    CHECK_FALSE(StateAccess::SharedMacroContext(contexts));
    // An earlier build's trace: one context for all its channels, under none.
    const std::array legacy{StateOf(
        StateKind::MacroContext, -1,
        std::span<const u8>{contexts[0].payload}.subspan(sizeof(StateRecord)))};
    CHECK(StateAccess::SharedMacroContext(legacy));

    game_engine.GetNativeMacroEngine().native_code.fill(0);
    applet_engine.GetNativeMacroEngine().native_code.fill(0);
    REQUIRE(StateAccess::Restore(contexts[0], FormatVersion, game.get(), applet.get(), syncpoints));
    REQUIRE(StateAccess::Restore(contexts[1], FormatVersion, applet.get(), game.get(), syncpoints));
    CHECK(game_engine.GetNativeMacroEngine().native_code[0xa8 * 3] == 0x111);
    CHECK(game_engine.GetNativeMacroPositions()[0] == 0xa8);
    CHECK(applet_engine.GetNativeMacroEngine().native_code[0xa8 * 3] == 0x222);
    CHECK(applet_engine.GetNativeMacroPositions()[0] == 0x10);
}

TEST_CASE("The GPU trace file trigger follows a switch set after static initialization",
          "[video_core][gpu_trace]") {
    if (std::getenv("EDEN_NX2_GPU_TRACE") != nullptr) {
        SKIP("EDEN_NX2_GPU_TRACE is set in this environment");
    }
    const auto set_switch = [](const char* value) {
#ifdef _WIN32
        REQUIRE(_putenv_s("EDEN_NX2_GPU_TRACE", value) == 0);
#else
        if (value[0] == '\0') {
            REQUIRE(unsetenv("EDEN_NX2_GPU_TRACE") == 0);
        } else {
            REQUIRE(setenv("EDEN_NX2_GPU_TRACE", value, 1) == 0);
        }
#endif
    };
    // nx2_switches.txt reaches the environment in main(), after static initialization.
    set_switch("trace-dir");
    VideoCommon::GpuTrace::ReadSwitch();
    CHECK(VideoCommon::GpuTrace::g_file_trigger);
    set_switch("");
    VideoCommon::GpuTrace::ReadSwitch();
    CHECK_FALSE(VideoCommon::GpuTrace::g_file_trigger);
}
