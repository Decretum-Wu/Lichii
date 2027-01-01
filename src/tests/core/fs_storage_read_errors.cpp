// SPDX-FileCopyrightText: Copyright 2027 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/lz4_compression.h"
#include "common/scope_exit.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/fssystem/fssystem_compressed_storage.h"
#include "core/file_sys/fssystem/fssystem_compression_configuration.h"
#include "core/file_sys/vfs/vfs_offset.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/service/filesystem/fsp/fs_i_storage.h"
#include "core/hle/service/server_manager.h"
#include "tests/audio_core/sysmix_test_context.h"

namespace {

using FileSys::CompressedStorage;
using FileSys::CompressionType;

constexpr u32 BlockSize = 0x1000;
constexpr u8 Untouched = 0xa5;

u8 Expected(u64 offset) {
    return static_cast<u8>(offset / 64 + offset / BlockSize);
}

// Two LZ4 blocks and an uncompressed one, as a compressed game section holds them.
FileSys::VirtualFile MakeSection(bool damaged) {
    std::vector<u8> plain(BlockSize * 3);
    for (u64 i = 0; i < plain.size(); ++i) {
        plain[i] = Expected(i);
    }
    std::vector<u8> data;
    std::vector<CompressedStorage::Entry> entries;
    for (u32 block = 0; block < 2; ++block) {
        const auto packed =
            Common::Compression::CompressDataLZ4(plain.data() + block * BlockSize, BlockSize);
        entries.push_back({block * BlockSize, static_cast<s64>(data.size()), CompressionType::Lz4,
                           static_cast<s32>(packed.size())});
        data.insert(data.end(), packed.begin(), packed.end());
        if (block == 1 && damaged) {
            std::fill(data.end() - static_cast<std::ptrdiff_t>(packed.size()), data.end(), u8{0xff});
        }
        data.resize((data.size() + 15) / 16 * 16);
    }
    entries.push_back({BlockSize * 2, static_cast<s64>(data.size()), CompressionType::None,
                       static_cast<s32>(BlockSize)});
    data.insert(data.end(), plain.begin() + BlockSize * 2, plain.end());

    const s32 count = static_cast<s32>(entries.size());
    const s64 end = static_cast<s64>(plain.size());
    std::vector<u8> node(CompressedStorage::QueryNodeStorageSize(count));
    std::vector<u8> table(CompressedStorage::QueryEntryStorageSize(count));
    const FileSys::BucketTree::NodeHeader offset_node{0, 1, end};
    const FileSys::BucketTree::NodeHeader entry_node{0, count, end};
    std::memcpy(node.data(), &offset_node, sizeof(offset_node));
    std::memcpy(table.data(), &entry_node, sizeof(entry_node));
    std::memcpy(table.data() + sizeof(entry_node), entries.data(),
                entries.size() * sizeof(CompressedStorage::Entry));
    auto section = std::make_shared<CompressedStorage>();
    REQUIRE(section
                ->Initialize(std::make_shared<FileSys::VectorVfsFile>(std::move(data)),
                             std::make_shared<FileSys::VectorVfsFile>(std::move(node)),
                             std::make_shared<FileSys::VectorVfsFile>(std::move(table)), count,
                             0x10000, 0xA0000,
                             FileSys::GetNcaCompressionConfiguration().get_decompressor, 0x4000,
                             0x4000, 32)
                .IsSuccess());
    return section;
}

} // Anonymous namespace

TEST_CASE("IStorage reports data it could not read", "[core][fs][ipc]") {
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
        kernel.RunOnHostCoreProcess("fs-storage-errors-test", [&] { server.LoopProcess(); }));
    auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);

    const auto read = [&](const FileSys::VirtualFile& file, s64 offset, u32 length) {
        std::fill_n(context.backing, SysmixTests::Context::Size, Untouched);
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.num_buf_b_descriptors.Assign(1);
        // B descriptor at words 2-4, three padding words, CMIF at word 8, raw data at word 12.
        header.data_size.Assign(3 + 4 + 4);
        std::memcpy(words.data(), &header, sizeof(header));
        IPC::BufferDescriptorABW buffer{};
        buffer.size_bits_0_31 = length;
        buffer.address_bits_0_31 = static_cast<u32>(SysmixTests::Context::Base);
        std::memcpy(words.data() + 2, &buffer, sizeof(buffer));
        words[8] = 0x49434653; // SFCI
        const std::array<s64, 2> arguments{offset, length};
        std::memcpy(words.data() + 12, arguments.data(), sizeof(arguments));

        Service::FileSystem::IStorage storage{context.system, file};
        Service::HLERequestContext request{kernel, context.Memory(), nullptr, &client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        storage.InvokeRequest(request);
        REQUIRE(request.CommandBuffer()[4] == 0x4f434653); // SFCO
        return Result{request.CommandBuffer()[6]};
    };
    const auto delivered = [&](u64 offset, u32 length) {
        for (u32 i = 0; i < length; ++i) {
            if (context.backing[i] != Expected(offset + i)) {
                return false;
            }
        }
        return true;
    };
    const auto untouched = [&](u32 begin, u32 end) {
        return std::all_of(context.backing + begin, context.backing + end,
                           [](u8 value) { return value == Untouched; });
    };

    SECTION("a good compressed section reads as before") {
        const auto section = MakeSection(false);
        for (const u32 length : {1U, 0x40U, BlockSize, BlockSize + 1, BlockSize * 3}) {
            for (u32 offset = 0; offset + length <= BlockSize * 3; offset += 0x7ff) {
                CAPTURE(offset, length);
                REQUIRE(read(section, offset, length) == ResultSuccess);
                REQUIRE(delivered(offset, length));
            }
        }
    }
    SECTION("a damaged block is an error, and the blocks around it still read") {
        const auto section = MakeSection(true);
        CHECK(read(section, BlockSize, BlockSize) == FileSys::ResultDataCorrupted);
        CHECK(read(section, BlockSize + 0x10, 0x20) == FileSys::ResultDataCorrupted);
        CHECK(read(section, 0, BlockSize * 3) == FileSys::ResultDataCorrupted);
        CHECK(read(section, 0, BlockSize) == ResultSuccess);
        CHECK(delivered(0, BlockSize));
        CHECK(read(section, BlockSize * 2, BlockSize) == ResultSuccess);
        CHECK(delivered(BlockSize * 2, BlockSize));
    }
    SECTION("a file that holds less than its storage claims is an error where it is missing") {
        std::vector<u8> bytes(0x80);
        for (u64 i = 0; i < bytes.size(); ++i) {
            bytes[i] = Expected(i);
        }
        const auto file = std::make_shared<FileSys::OffsetVfsFile>(
            std::make_shared<FileSys::VectorVfsFile>(std::move(bytes)), 0x100, 0);
        CHECK(read(file, 0, 0x80) == ResultSuccess);
        CHECK(delivered(0, 0x80));
        CHECK(read(file, 0x40, 0x80) == FileSys::ResultDataCorrupted);
        CHECK(read(file, 0x80, 0x80) == FileSys::ResultDataCorrupted);
    }
    SECTION("a read past the end of a good storage is answered as before") {
        const auto section = MakeSection(false);
        CHECK(read(section, BlockSize * 3 - 0x40, 0x100) == ResultSuccess);
        CHECK(delivered(BlockSize * 3 - 0x40, 0x40));
        CHECK(untouched(0x40, 0x100));
        CHECK(read(section, BlockSize * 3, 0x100) == ResultSuccess);
        CHECK(untouched(0, 0x100));
        CHECK(read(section, BlockSize * 8, 0x100) == ResultSuccess);
        CHECK(untouched(0, 0x100));
    }
    SECTION("an empty read is answered as before") {
        CHECK(read(MakeSection(true), BlockSize, 0) == ResultSuccess);
    }
}
