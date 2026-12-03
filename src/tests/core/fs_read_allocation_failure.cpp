// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <memory>
#include <new>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/page_table.h"
#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/filesystem/fsp/fs_i_storage.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/server_manager.h"
#include "tests/core/system_test_context.h"

namespace {

class FailingReadFile final : public FileSys::ArrayVfsFile<1> {
public:
    FailingReadFile() : ArrayVfsFile(std::array<u8, 1>{0x5a}) {}

    std::size_t Read(u8* data, std::size_t length, std::size_t offset) const override {
        const auto read = ArrayVfsFile::Read(data, length, offset);
        if (fail) {
            throw std::bad_alloc{};
        }
        return read;
    }

    bool fail = true;
};

} // namespace

TEST_CASE("FS storage allocation failure replies without publishing a partial read",
          "[filesystem][ipc]") {
    const bool domain = GENERATE(false, true);
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    REQUIRE(kernel.Initialize().IsSuccess());
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    Kernel::KProcess process{kernel};
    Kernel::KAutoObject::Create(&process);
    SCOPE_EXIT {
        kernel.UnregisterKernelObject(&process);
    };
    auto& memory = process.GetMemory();
    auto& page_table = process.GetPageTable();
    constexpr auto flags = Kernel::Svc::CreateProcessFlag::AddressSpace64Bit;
    REQUIRE(page_table.Initialize(flags, false, false, false, Kernel::KMemoryManager::Pool::Application,
                                  0x8000000, 0x1000, &kernel.GetSystemSystemResource(),
                                  kernel.GetSystemResourceLimit(), memory, 0)
                .IsSuccess());
    SCOPE_EXIT {
        page_table.Finalize();
    };
    Kernel::Svc::CreateProcessParameter parameters{};
    parameters.flags = flags;
    REQUIRE(
        process.Initialize(kernel, parameters, kernel.GetSystemResourceLimit(), false).IsSuccess());
    SCOPE_EXIT {
        process.GetResourceLimit()->Close(kernel);
    };
    memory.SetCurrentPageTable(process);
    alignas(0x1000) std::array<u8, 0x1000> page{};
    auto& entry = page_table.GetImpl().entries.GetAndFault(0);
    entry.Store(false, Common::PageType::Memory, 1, reinterpret_cast<uintptr_t>(page.data()));
    SCOPE_EXIT {
        entry.Store(false, Common::PageType::Unmapped, 1, 0);
    };

    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &client, &process).IsSuccess());
    kernel.SetCurrentEmuThread(&client);
    SCOPE_EXIT {
        process.UnregisterThread(kernel, &client);
        process.Close(kernel);
        kernel.SetCurrentEmuThread(&bootstrap);
        kernel.UnregisterKernelObject(&client);
    };

    Service::ServerManager server{system};
    server.SkipLoop();
    auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);
    auto file = std::make_shared<FailingReadFile>();
    auto storage = std::make_shared<Service::FileSystem::IStorage>(system, file);
    manager->SetSessionHandler(storage);
    if (domain) {
        manager->ConvertToDomain();
    }

    constexpr u32 output_address = 0x100;
    page[output_address] = 0xcc;
    const auto read = [&] {
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.num_buf_b_descriptors.Assign(1);
        header.data_size.Assign(domain ? 16 : 12);
        std::memcpy(words.data(), &header, sizeof(header));
        IPC::BufferDescriptorABW buffer{};
        buffer.size_bits_0_31 = 1;
        buffer.address_bits_0_31 = output_address;
        std::memcpy(words.data() + 2, &buffer, sizeof(buffer));
        const u32 payload = domain ? 12 : 8;
        if (domain) {
            IPC::DomainMessageHeader msg{};
            msg.command.Assign(IPC::DomainMessageHeader::CommandType::SendMessage);
            msg.size.Assign(8 * sizeof(u32));
            msg.object_id = 1;
            std::memcpy(words.data() + 8, &msg, sizeof(msg));
        }
        words[payload] = 0x49434653;
        words[payload + 6] = 1;
        Service::HLERequestContext request{kernel, memory, nullptr, &client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        storage->InvokeRequest(request);
        const auto* reply = request.CommandBuffer();
        const u32 response_payload = domain ? 8 : 4;
        REQUIRE(reply[response_payload] == 0x4f434653);
        return Result{reply[response_payload + 2]};
    };

    CHECK(read() == FileSys::ResultAllocationMemoryFailedInFileSystemBuddyHeapA);
    CHECK(page[output_address] == 0xcc);

    file->fail = false;
    CHECK(read().IsSuccess());
    CHECK(page[output_address] == 0x5a);
}
