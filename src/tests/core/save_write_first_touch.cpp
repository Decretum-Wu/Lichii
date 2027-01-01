// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/device_memory.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/hle/service/filesystem/fsp/fs_i_file.h"
#include "core/hle/service/filesystem/save_writes.h"
#include "core/hle/service/server_manager.h"
#include "tests/audio_core/sysmix_test_context.h"
#include "tests/common/temp_dir.h"

TEST_CASE("A save is written from memory the game has not used yet",
          "[core][fs][save][ipc][save_writes][host_memory_first_touch]") {
    using Service::FileSystem::SaveWrites;
    SysmixTests::Context context;
    auto& kernel = context.system.Kernel();
    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(context.system, &client, &*context.process)
                .IsSuccess());
    SCOPE_EXIT {
        context.process->UnregisterThread(kernel, &client);
        context.process->Close(kernel);
        kernel.UnregisterKernelObject(&client);
    };
    std::optional<std::jthread> server_thread;
    Service::ServerManager server{context.system};
    server_thread.emplace(
        kernel.RunOnHostCoreProcess("save-write-test", [&] { server.LoopProcess(); }));
    auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);

    // The process's pages are free ones of the game's memory.
    constexpr u64 Base = SysmixTests::Context::Base;
    constexpr u32 Size = static_cast<u32>(SysmixTests::Context::Size);
    constexpr size_t Offset = size_t{1} << 30;
    auto& memory = context.system.DeviceMemory().buffer;
    u8* const host = memory.BackingBasePointer() + Offset;
    auto& entries = context.process->GetPageTable().GetImpl().entries;
    for (u64 at = 0; at < Size; at += 0x1000) {
        entries.GetAndFault((Base + at) >> 12)
            .Store(false, Common::PageType::Memory, 1,
                   reinterpret_cast<uintptr_t>(host + at) - (Base + at));
    }
    [[maybe_unused]] const u64 committed = memory.CommittedBytes();

    const Tests::TempDir directory{"lichii-save-write"};
    const std::filesystem::path path = directory / "save.bin";
    std::ofstream{path, std::ios::binary} << std::string(Size, 'x');
    const auto contents = [&] {
        std::ifstream stream{path, std::ios::binary};
        return std::vector<char>(std::istreambuf_iterator<char>{stream}, {});
    };
    auto filesystem = std::make_shared<FileSys::RealVfsFilesystem>();
    auto save = std::make_shared<SaveWrites>();
    const auto write = [&] {
        Service::FileSystem::IFile file{
            context.system,
            filesystem->OpenFile(path.string(), FileSys::OpenMode::ReadWrite), save};
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.num_buf_a_descriptors.Assign(1);
        // A descriptor at words 2-4, three padding words, CMIF at word 8, raw data at word 12.
        header.data_size.Assign(3 + 4 + 6);
        std::memcpy(words.data(), &header, sizeof(header));
        IPC::BufferDescriptorABW buffer{};
        buffer.size_bits_0_31 = Size;
        buffer.address_bits_0_31 = static_cast<u32>(Base);
        std::memcpy(words.data() + 2, &buffer, sizeof(buffer));
        words[8] = 0x49434653; // SFCI
        words[10] = 1;         // IFile::Write
        words[12] = 0;         // WriteOption
        words[14] = 0;         // offset
        words[16] = Size;
        Service::HLERequestContext request{kernel, context.Memory(), nullptr, &client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        file.InvokeRequest(request);
        REQUIRE(request.CommandBuffer()[4] == 0x4f434653); // SFCO
        return Result{request.CommandBuffer()[6]};
    };

    SECTION("The save gets the zeros") {
        CHECK(write() == ResultSuccess);
        const std::vector<char> saved = contents();
        CHECK(saved.size() == Size);
        CHECK(std::ranges::all_of(saved, [](char value) { return value == 0; }));
#ifdef _WIN32
        if (committed != 0) {
            CHECK(memory.CommittedBytes() == committed + 0x10000);
        }
#endif
    }
    SECTION("Nothing of it changes once the game is being ended") {
        SCOPE_EXIT {
            SaveWrites::Reopen();
        };
        REQUIRE(SaveWrites::CloseWhenDone(std::chrono::seconds{1}, {}));
        CHECK(write().IsError());
        const std::vector<char> saved = contents();
        CHECK(saved.size() == Size);
        CHECK(std::ranges::all_of(saved, [](char value) { return value == 'x'; }));
    }
}
