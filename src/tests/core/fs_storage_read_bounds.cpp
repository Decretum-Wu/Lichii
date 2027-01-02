// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <thread>
#include <vector>

#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/fs/path_util.h"
#include "common/nx2_activity.h"
#include "common/page_table.h"
#include "common/scope_exit.h"
#include "common/scratch_buffer.h"
#include "common/settings.h"
#include "common/zstd_compression.h"
#include "core/crypto/ncz_cache.h"
#include "core/crypto/ncz_decompressor.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/fssystem/fssystem_aes_ctr_counter_extended_storage.h"
#include "core/file_sys/fssystem/fssystem_aes_ctr_storage.h"
#include "core/file_sys/fssystem/fssystem_aes_xts_storage.h"
#include "core/file_sys/fssystem/fssystem_alignment_matching_storage.h"
#include "core/file_sys/fssystem/fssystem_bucket_tree.h"
#include "core/file_sys/fssystem/fssystem_compressed_storage.h"
#include "core/file_sys/fssystem/fssystem_compression_configuration.h"
#include "core/file_sys/fssystem/fssystem_crypto_configuration.h"
#include "core/file_sys/fssystem/fssystem_indirect_storage.h"
#include "core/file_sys/fssystem/fssystem_integrity_verification_storage.h"
#include "core/file_sys/fssystem/fssystem_nca_file_system_driver.h"
#include "core/file_sys/fssystem/fssystem_nca_header.h"
#include "core/file_sys/fssystem/fssystem_sparse_storage.h"
#include "core/file_sys/fssystem/fssystem_switch_storage.h"
#include "core/file_sys/vfs/vfs_concat.h"
#include "core/file_sys/vfs/vfs_offset.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/filesystem/fsp/fs_i_storage.h"
#include "core/hle/service/server_manager.h"
#include "tests/audio_core/sysmix_test_context.h"

// The length and the output buffer are separate arguments of the request.
TEST_CASE("IStorage reads no more than the output buffer holds", "[core][fs][ipc]") {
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
        kernel.RunOnHostCoreProcess("fs-storage-bounds-test", [&] { server.LoopProcess(); }));
    auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);

    constexpr u32 BufferSize = 64;
    constexpr u64 BufferOffset = 0x100;
    Service::FileSystem::IStorage storage{
        context.system,
        std::make_shared<FileSys::VectorVfsFile>(std::vector<u8>(0x100, 0x11), "romfs.bin")};
    std::fill_n(context.backing, SysmixTests::Context::Size, u8{0xa5});

    const auto read_storage = [&](Service::FileSystem::IStorage& target, s64 length) {
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.num_buf_b_descriptors.Assign(1);
        // B descriptor at words 2-4, three padding words, CMIF at word 8, raw data at word 12.
        header.data_size.Assign(3 + 4 + 4);
        std::memcpy(words.data(), &header, sizeof(header));
        IPC::BufferDescriptorABW buffer{};
        buffer.size_bits_0_31 = BufferSize;
        buffer.address_bits_0_31 =
            static_cast<u32>(SysmixTests::Context::Base + BufferOffset);
        std::memcpy(words.data() + 2, &buffer, sizeof(buffer));
        words[8] = 0x49434653; // SFCI
        words[10] = 0;         // IStorage::Read, from offset 0
        std::memcpy(words.data() + 14, &length, sizeof(length));

        Service::HLERequestContext request{kernel, context.Memory(), nullptr, &client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        target.InvokeRequest(request);
        REQUIRE(request.CommandBuffer()[4] == 0x4f434653); // SFCO
        return Result{request.CommandBuffer()[6]};
    };
    const auto read = [&](s64 length) { return read_storage(storage, length); };
    const u8* const out = context.backing + BufferOffset;
    const auto filled = [&](u32 begin, u32 end, u8 expected) {
        return std::all_of(out + begin, out + end, [=](u8 value) { return value == expected; });
    };

    SECTION("a longer read is refused and writes nothing") {
        CHECK(read(BufferSize + 1) == FileSys::ResultInvalidSize);
        CHECK(filled(0, BufferSize * 2, 0xa5));
    }
    SECTION("a read of the whole buffer works") {
        CHECK(read(BufferSize) == ResultSuccess);
        CHECK(filled(0, BufferSize, 0x11));
        CHECK(filled(BufferSize, BufferSize * 2, 0xa5));
    }
    SECTION("a shorter read leaves the rest of the buffer alone") {
        CHECK(read(BufferSize / 2) == ResultSuccess);
        CHECK(filled(0, BufferSize / 2, 0x11));
        CHECK(filled(BufferSize / 2, BufferSize * 2, 0xa5));
    }
    SECTION("the game gets solid NCZ data or a storage error") {
        constexpr std::size_t Header = 0x4000;
        constexpr auto Size = Header + BufferSize;
        std::vector<u8> bytes(Header + 16 + 64);
        std::memcpy(bytes.data() + Header, "NCZSECTN", 8);
        const std::array<u64_le, 4> section{1, Header, BufferSize, 1};
        std::memcpy(bytes.data() + Header + 8, section.data(), sizeof(section));
        std::array<u8, BufferSize> payload{};
        payload.fill(0x33);
        const auto frame =
            Common::Compression::CompressDataZSTDDefault(payload.data(), payload.size());
        bytes.insert(bytes.end(), frame.begin(), frame.end());

        struct QuotaCache final : Core::Crypto::NczCache {
            using NczCache::NczCache;
            bool small_full = true;
            bool disk_full = false;
            bool Write(std::span<const u8> input, u64 offset) override {
                if (offset && (Folder().filename() == "small" ? small_full : disk_full)) {
                    return false;
                }
                return NczCache::Write(input, offset);
            }
        };
        const bool both_full = GENERATE(false, true);
        CAPTURE(both_full);
        const auto root = Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir) /
                          (both_full ? "both" : "one");
        Core::Crypto::NczCache::SetFreeSpaceProviderForTest(
            [](const std::filesystem::path&) -> std::optional<u64> { return u64{12} << 30; });
        SCOPE_EXIT {
            Core::Crypto::NczCache::SetFreeSpaceProviderForTest(nullptr);
        };
        auto cache = std::make_unique<QuotaCache>(Size, std::vector{root / "small", root / "disk"});
        auto* const disk = cache.get();
        disk->disk_full = both_full;
        REQUIRE(disk->Folder() == root / "small");
        const auto file = Core::Crypto::DecompressNCZ(
            std::make_shared<FileSys::VectorVfsFile>(std::move(bytes)), "synthetic.nca",
            std::move(cache));
        REQUIRE(file);
        REQUIRE(file->GetSize() == Size);
        Service::FileSystem::IStorage compressed{
            context.system, std::make_shared<FileSys::OffsetVfsFile>(file, BufferSize, Header)};
        auto& fs = context.system.GetFileSystemController();
        if (both_full) {
            CHECK(read_storage(compressed, BufferSize) == FileSys::ResultDataCorrupted);
            CHECK_FALSE(disk->IsOpen());
            CHECK(fs.FailedNczCacheSize() == Size);
            CHECK(read(BufferSize) == ResultSuccess);
            disk->small_full = false;
            disk->disk_full = false;
        }
        CHECK(read_storage(compressed, BufferSize) == ResultSuccess);
        CHECK(filled(0, BufferSize, 0x33));
        if (!both_full) {
            CHECK(disk->Folder() == root / "disk");
            CHECK(fs.FailedNczCacheSize() == 0);
        }
        fs.Reset();
        CHECK(fs.FailedNczCacheSize() == 0);
    }
}


namespace {

using namespace FileSys;

constexpr u64 GuestBase = SysmixTests::Context::Base;
constexpr size_t ChunkLimit = 1 << 20;

class RecordingReadFile final : public VfsFile {
public:
    explicit RecordingReadFile(VirtualFile base_) : base(std::move(base_)) {}

    std::string GetName() const override {
        return base->GetName();
    }
    std::size_t GetSize() const override {
        return base->GetSize();
    }
    bool Resize(std::size_t) override {
        return false;
    }
    VirtualDir GetContainingDirectory() const override {
        return base->GetContainingDirectory();
    }
    bool IsWritable() const override {
        return false;
    }
    bool IsReadable() const override {
        return true;
    }
    std::size_t Read(u8* data, std::size_t length, std::size_t offset) const override {
        largest = std::max(largest, length);
        calls++;
        return base->Read(data, length, offset);
    }
    std::size_t Write(const u8*, std::size_t, std::size_t) override {
        return 0;
    }
    bool Rename(std::string_view) override {
        return false;
    }
    ReadPastEnd DescribeReadPastEnd(std::size_t offset, std::size_t length) const override {
        return base->DescribeReadPastEnd(offset, length);
    }
    std::size_t GetHeldSizeInRange(std::size_t offset, std::size_t length) const override {
        return base->GetHeldSizeInRange(offset, length);
    }

    mutable std::size_t largest{};
    mutable std::size_t calls{};

private:
    VirtualFile base;
};

struct PageBuffer {
    explicit PageBuffer(std::size_t bytes, u8 fill)
        : size((bytes + 0xFFF) & ~std::size_t{0xFFF}),
          data(static_cast<u8*>(::operator new(size, std::align_val_t{0x1000}))) {
        REQUIRE(data != nullptr);
        std::fill_n(data, size, fill);
    }
    ~PageBuffer() {
        ::operator delete(data, std::align_val_t{0x1000});
    }
    PageBuffer(const PageBuffer&) = delete;
    PageBuffer& operator=(const PageBuffer&) = delete;

    std::size_t size;
    u8* data;
};

void MapGuestPages(SysmixTests::Context& context, u64 base, PageBuffer& bytes) {
    auto& table = context.process->GetPageTable().GetImpl();
    table.Resize(27, 12);
    for (u64 offset = 0; offset < bytes.size; offset += 0x1000) {
        const u64 address = base + offset;
        table.entries.GetAndFault(address >> 12).Store(
            false, Common::PageType::Memory, 1,
            reinterpret_cast<uintptr_t>(bytes.data + offset) - address);
    }
}

Result ReadThroughService(Service::FileSystem::IStorage& storage,
                          SysmixTests::Context& context, Kernel::KThread& client,
                          const std::shared_ptr<Service::SessionRequestManager>& manager,
                          u64 address, u32 buffer_size, s64 offset, s64 length) {
    auto& kernel = context.system.Kernel();
    std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
    IPC::CommandHeader header{};
    header.type.Assign(IPC::CommandType::Request);
    header.num_buf_b_descriptors.Assign(1);
    header.data_size.Assign(3 + 4 + 4);
    std::memcpy(words.data(), &header, sizeof(header));
    IPC::BufferDescriptorABW buffer{};
    buffer.size_bits_0_31 = buffer_size;
    buffer.address_bits_0_31 = static_cast<u32>(address);
    std::memcpy(words.data() + 2, &buffer, sizeof(buffer));
    words[8] = 0x49434653; // SFCI
    words[10] = 0;         // IStorage::Read
    std::memcpy(words.data() + 12, &offset, sizeof(offset));
    std::memcpy(words.data() + 14, &length, sizeof(length));
    Service::HLERequestContext request{kernel, context.Memory(), nullptr, &client};
    request.SetSessionRequestManager(manager);
    REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
    storage.InvokeRequest(request);
    REQUIRE(request.CommandBuffer()[4] == 0x4f434653); // SFCO
    return Result{request.CommandBuffer()[6]};
}

struct StorageFixture {
    SysmixTests::Context context;
    Kernel::KThread client{context.system.Kernel()};
    bool previous_switch2{Settings::CurrentProgramIsSwitch2()};
    struct Cleanup {
        StorageFixture* self;
        ~Cleanup() {
            auto& kernel = self->context.system.Kernel();
            self->context.process->UnregisterThread(kernel, &self->client);
            self->context.process->Close(kernel);
            kernel.UnregisterKernelObject(&self->client);
            Settings::SetCurrentProgramIsSwitch2(self->previous_switch2);
        }
    } cleanup{this};
    std::optional<std::jthread> server_thread;
    Service::ServerManager server{context.system};
    std::shared_ptr<Service::SessionRequestManager> manager;

    StorageFixture() {
        auto& kernel = context.system.Kernel();
        Kernel::KAutoObject::Create(&client);
        REQUIRE(Kernel::KThread::InitializeDummyThread(context.system, &client, &*context.process)
                    .IsSuccess());
        Settings::SetCurrentProgramIsSwitch2(true);
        server_thread.emplace(kernel.RunOnHostCoreProcess("fs-storage-chunks-test",
                                                         [this] { server.LoopProcess(); }));
        manager = std::make_shared<Service::SessionRequestManager>(kernel, server);
    }
};

// Runs a service read and compares the guest buffer and guest read count with one direct Read.
void CheckServiceRead(StorageFixture& fixture, VirtualFile base, s64 offset, s64 length,
                      u32 extra_buffer, bool expect_chunks = true, bool chunkable = true) {
    INFO("offset " << offset << ", length " << length);
    const u32 buffer_size = static_cast<u32>(length) + extra_buffer;
    PageBuffer backing(buffer_size, 0xA5);
    MapGuestPages(fixture.context, GuestBase, backing);
    std::vector<u8> expected(static_cast<size_t>(length), 0xA5);
    u8 dummy{};
    u8* const expected_ptr = expected.empty() ? &dummy : expected.data();
    const size_t old_count = base->Read(expected_ptr, static_cast<size_t>(length), offset);

    const auto recording = std::make_shared<RecordingReadFile>(base);
    Service::FileSystem::IStorage storage{fixture.context.system, recording};
    const u64 before = Common::Nx2Activity::CurrentMovement().guest_read_bytes;
    const Result result = ReadThroughService(storage, fixture.context, fixture.client,
                                             fixture.manager, GuestBase, buffer_size, offset,
                                             length);
    const u64 after = Common::Nx2Activity::CurrentMovement().guest_read_bytes;
    REQUIRE(result == ResultSuccess);
    if (length != 0) {
        CHECK(std::memcmp(backing.data, expected.data(), static_cast<size_t>(length)) == 0);
    }
    CHECK(std::all_of(backing.data + static_cast<size_t>(length),
                      backing.data + buffer_size, [](u8 value) { return value == 0xA5; }));
    CHECK(after - before == old_count);
    if (chunkable) {
        CHECK(recording->largest <= ChunkLimit);
        if (expect_chunks && old_count > ChunkLimit) {
            CHECK(recording->calls > 1);
        }
    } else {
        CHECK(recording->calls == 1);
    }
}

template <typename T>
void PutBytes(std::vector<u8>& out, size_t offset, const T& value) {
    if (out.size() < offset + sizeof(T)) {
        out.resize(offset + sizeof(T));
    }
    std::memcpy(out.data() + offset, &value, sizeof(T));
}

VirtualFile MakeBytesFile(std::vector<u8> bytes) {
    return std::make_shared<VectorVfsFile>(std::move(bytes), "test.bin");
}

std::vector<u8> Pattern(size_t size, u8 salt = 0) {
    std::vector<u8> data(size);
    for (size_t i = 0; i < size; ++i) {
        data[i] = static_cast<u8>(i * 13 + (i >> 8) + salt);
    }
    return data;
}

struct PlaintextNca {
    NcaHeader header{};
    NcaFsHeader fs{};
    std::vector<u8> section;

    PlaintextNca() {
        header.magic = NcaHeader::Magic3;
        header.content_type = NcaHeader::ContentType::Program;
        header.sdk_addon_version = 0x000C0000;
        header.fs_info[0].start_sector = 6;
        header.fs_info[0].end_sector = 0x26;
        fs.version = 2;
        fs.fs_type = NcaFsHeader::FsType::RomFs;
        fs.encryption_type = NcaFsHeader::EncryptionType::None;
    }

    std::vector<u8> Bytes() const {
        std::vector<u8> bytes(std::max<size_t>(0x4C00, 0xC00 + section.size()));
        std::memcpy(bytes.data(), &header, sizeof(header));
        std::memcpy(bytes.data() + sizeof(header), &fs, sizeof(fs));
        std::copy(section.begin(), section.end(), bytes.begin() + 0xC00);
        return bytes;
    }

    VirtualFile OpenSection(size_t claimed_size = 0) const {
        VirtualFile file = MakeBytesFile(Bytes());
        if (claimed_size > file->GetSize()) {
            file = std::make_shared<OffsetVfsFile>(std::move(file), claimed_size, 0);
        }
        auto reader = std::make_shared<NcaReader>();
        if (R_FAILED(reader->Initialize(std::move(file), GetCryptoConfiguration(),
                                        GetNcaCompressionConfiguration()))) {
            return nullptr;
        }
        NcaFileSystemDriver driver{reader};
        VirtualFile storage;
        NcaFsHeaderReader header_reader;
        if (R_FAILED(driver.OpenStorage(&storage, &header_reader, 0))) {
            return nullptr;
        }
        return storage;
    }
};

PlaintextNca MakeHeldSha256Nca(const std::vector<u8>& data, NcaFsHeader::EncryptionType encryption) {
    PlaintextNca nca;
    nca.fs.hash_type = NcaFsHeader::HashType::HierarchicalSha256Hash;
    nca.fs.encryption_type = encryption;
    auto& sha = nca.fs.hash_data.hierarchical_sha256_data;
    sha.hash_block_size = 0x100000;
    sha.hash_layer_count = 2;
    sha.hash_layer_region[0].offset = 0;
    sha.hash_layer_region[0].size = 0x20;
    sha.hash_layer_region[1].offset = 0x1000;
    sha.hash_layer_region[1].size = static_cast<s64>(data.size());
    nca.section.assign(0x1000, 0);
    nca.section.insert(nca.section.end(), data.begin(), data.end());
    nca.section.resize((nca.section.size() + 0x1FF) & ~size_t{0x1FF});
    nca.header.fs_info[0].end_sector = static_cast<u32>(6 + nca.section.size() / 0x200);
    return nca;
}

constexpr u8 DamagedEntry = 0xEE;

Result FillWithFirstByte(void* dst, size_t dst_size, const void* src, size_t src_size) {
    if (src_size != 0 && *static_cast<const u8*>(src) == DamagedEntry) {
        // As LZ4 does: some output, then the error
        std::memset(dst, DamagedEntry, dst_size / 2);
        return ResultUnexpectedInCompressedStorageC;
    }
    std::memset(dst, src_size != 0 ? *static_cast<const u8*>(src) : 0, dst_size);
    return ResultSuccess;
}

DecompressorFunction GetDecompressor(CompressionType type) {
    return type == CompressionType::Lz4 ? &FillWithFirstByte : nullptr;
}

std::shared_ptr<CompressedStorage> MakeCompressedSection(
    const std::vector<CompressedStorage::Entry>& entries, std::vector<u8> data, s64 end) {
    const s32 count = static_cast<s32>(entries.size());
    std::vector<u8> node(CompressedStorage::QueryNodeStorageSize(count));
    std::vector<u8> table(CompressedStorage::QueryEntryStorageSize(count));
    const BucketTree::NodeHeader offset_node{0, 1, end};
    std::memcpy(node.data(), &offset_node, sizeof(offset_node));
    const s64 first_set = 0;
    std::memcpy(node.data() + sizeof(offset_node), &first_set, sizeof(first_set));
    const BucketTree::NodeHeader entry_node{0, count, end};
    std::memcpy(table.data(), &entry_node, sizeof(entry_node));
    std::memcpy(table.data() + sizeof(entry_node), entries.data(),
                entries.size() * sizeof(CompressedStorage::Entry));
    auto storage = std::make_shared<CompressedStorage>();
    const Result initialized = storage->Initialize(
        MakeBytesFile(std::move(data)), MakeBytesFile(std::move(node)),
        MakeBytesFile(std::move(table)), count, 0x10000, 0xA0000, &GetDecompressor, 0x4000, 0x4000,
        32);
    REQUIRE(initialized.IsSuccess());
    return storage;
}

} // Anonymous namespace

TEST_CASE("IStorage reads a large file in bounded pieces, leaving short reads and errors as before",
          "[core][fs][ipc]") {
    StorageFixture fixture;
    constexpr size_t Size = 3 * 1024 * 1024 + 0x123;
    const auto bytes = Pattern(Size);
    const auto base = MakeBytesFile(bytes);

    SECTION("the whole file and unaligned ranges") {
        CheckServiceRead(fixture, base, 0, static_cast<s64>(Size), 0x100);
        CheckServiceRead(fixture, base, 3, static_cast<s64>(Size - 3), 0x80);
        CheckServiceRead(fixture, base, 0x1003, static_cast<s64>(Size - 0x1003), 0);
    }
    SECTION("a read that runs past the end keeps the bytes it got") {
        CheckServiceRead(fixture, base, static_cast<s64>(Size - 0x80000), 0x180000, 0x40);
        CheckServiceRead(fixture, base, static_cast<s64>(Size + 0x1000), 0x200000, 0x40,
                         false);
    }
    SECTION("a zero length read writes nothing") {
        CheckServiceRead(fixture, base, 0, 0, 0x1000, false);
    }
    SECTION("invalid lengths and offsets are refused without writing") {
        PageBuffer backing(0x2000, 0xA5);
        MapGuestPages(fixture.context, GuestBase, backing);
        const auto recording = std::make_shared<RecordingReadFile>(base);
        Service::FileSystem::IStorage storage{fixture.context.system, recording};
        CHECK(ReadThroughService(storage, fixture.context, fixture.client, fixture.manager,
                                 GuestBase, 0x1000, 0, 0x1001) == FileSys::ResultInvalidSize);
        CHECK(ReadThroughService(storage, fixture.context, fixture.client, fixture.manager,
                                 GuestBase, 0x1000, -1, 0x100) == FileSys::ResultInvalidOffset);
        CHECK(ReadThroughService(storage, fixture.context, fixture.client, fixture.manager,
                                 GuestBase, 0x1000, 0, -1) == FileSys::ResultInvalidSize);
        CHECK(std::all_of(backing.data, backing.data + backing.size,
                          [](u8 value) { return value == 0xA5; }));
        CHECK(recording->calls == 0);
    }
}

TEST_CASE("IStorage reads a large NCA section in bounded pieces as one read did",
          "[core][fs][ipc]") {
    StorageFixture fixture;
    constexpr size_t Size = 3 * 1024 * 1024 + 0x123;
    const auto data = Pattern(Size, 7);
    const std::array cases{
        std::pair{s64{0}, static_cast<s64>(Size)},
        std::pair{s64{3}, static_cast<s64>(Size - 3)},
        std::pair{s64{0x1003}, static_cast<s64>(Size - 0x1003)},
        std::pair{s64{0x200000}, static_cast<s64>(Size - 0x200000)},
        std::pair{s64{0x180000}, s64{0x200000}},
        std::pair{s64{0}, static_cast<s64>(Size) + 0x1000},
    };
    for (const auto encryption : {NcaFsHeader::EncryptionType::None,
                                  NcaFsHeader::EncryptionType::AesCtr,
                                  NcaFsHeader::EncryptionType::AesXts}) {
        for (const size_t claimed : {size_t{0}, size_t{1} << 41}) {
            INFO("encryption " << static_cast<int>(encryption) << ", claimed " << claimed);
            const auto nca = MakeHeldSha256Nca(data, encryption);
            const auto storage = nca.OpenSection(claimed);
            REQUIRE(storage != nullptr);
            REQUIRE(storage->GetSize() == Size);
            for (const auto& [offset, length] : cases) {
                CheckServiceRead(fixture, storage, offset, length, 0x100);
            }
        }
    }
}

TEST_CASE("IStorage reads a large compressed section in bounded pieces as one read did",
          "[core][fs][ipc]") {
    StorageFixture fixture;
    constexpr s64 BlockSize = 0x10000;
    constexpr size_t Blocks = 48;
    std::vector<CompressedStorage::Entry> entries;
    std::vector<u8> data(Blocks * 0x100);
    for (size_t i = 0; i < Blocks; ++i) {
        const s64 phys_offset = static_cast<s64>(i * 0x100);
        entries.push_back({static_cast<s64>(i) * BlockSize, phys_offset, CompressionType::Lz4,
                           0x100});
        data[static_cast<size_t>(phys_offset)] = static_cast<u8>(0x10 + i);
    }
    const auto section =
        MakeCompressedSection(entries, std::move(data), static_cast<s64>(Blocks) * BlockSize);
    REQUIRE(section->GetSize() == static_cast<s64>(Blocks) * BlockSize);
    constexpr s64 Size = static_cast<s64>(Blocks) * BlockSize;
    const std::array cases{
        std::pair{s64{0}, Size},
        std::pair{s64{3}, Size - 3},
        std::pair{s64{0x180000}, s64{0x200000}},
        std::pair{s64{0}, Size + 0x1000},
        std::pair{s64{Size + 0x1000}, s64{0x1000}},
    };
    for (const auto& [offset, length] : cases) {
        CheckServiceRead(fixture, section, offset, length, 0x100);
    }
}

TEST_CASE("IStorage keeps the whole read for a compressed section with a bad trailing entry",
          "[core][fs][ipc]") {
    StorageFixture fixture;
    constexpr s64 BlockSize = 0x10000;
    constexpr size_t Blocks = 48;
    std::vector<CompressedStorage::Entry> entries;
    std::vector<u8> data(Blocks * 0x100);
    for (size_t i = 0; i < Blocks; ++i) {
        const s64 phys_offset = static_cast<s64>(i * 0x100);
        entries.push_back({static_cast<s64>(i) * BlockSize, phys_offset, CompressionType::Lz4,
                           0x100});
        data[static_cast<size_t>(phys_offset)] = static_cast<u8>(0x10 + i);
    }
    entries.back().phys_offset = static_cast<s64>(data.size() + 0x1000);
    const auto section =
        MakeCompressedSection(entries, std::move(data), static_cast<s64>(Blocks) * BlockSize);
    constexpr s64 Size = static_cast<s64>(Blocks) * BlockSize;
    CheckServiceRead(fixture, section, 0, 0x200000, 0x100);
    CheckServiceRead(fixture, section, 0, Size, 0x100, false, false);
}

TEST_CASE("IStorage differs from one read only inside a damaged compressed entry",
          "[core][fs][ipc]") {
    StorageFixture fixture;
    constexpr size_t BlockSize = 0x10000;
    constexpr size_t Blocks = 48;
    constexpr size_t Damaged = 16; // The first 1 MiB piece of a read from offset 3 ends inside it
    constexpr size_t Offset = 3;
    constexpr size_t Length = Blocks * BlockSize - Offset;
    std::vector<CompressedStorage::Entry> entries;
    std::vector<u8> data(Blocks * 0x100);
    for (size_t i = 0; i < Blocks; ++i) {
        entries.push_back({static_cast<s64>(i * BlockSize), static_cast<s64>(i * 0x100),
                           CompressionType::Lz4, 0x100});
        data[i * 0x100] = i == Damaged ? DamagedEntry : static_cast<u8>(0x10 + i);
    }
    const auto section = MakeCompressedSection(entries, std::move(data),
                                               static_cast<s64>(Blocks * BlockSize));
    std::vector<u8> expected(Length, 0xA5);
    REQUIRE(section->Read(expected.data(), Length, Offset) == 0);

    PageBuffer backing(Length, 0xA5);
    MapGuestPages(fixture.context, GuestBase, backing);
    Service::FileSystem::IStorage storage{fixture.context.system, section};
    const u64 before = Common::Nx2Activity::CurrentMovement().guest_read_bytes;
    CHECK(ReadThroughService(storage, fixture.context, fixture.client, fixture.manager, GuestBase,
                             static_cast<u32>(Length), Offset, Length) == ResultSuccess);
    CHECK(Common::Nx2Activity::CurrentMovement().guest_read_bytes == before);

    const size_t begin = Damaged * BlockSize - Offset;
    const size_t end = begin + BlockSize;
    CHECK(std::equal(expected.begin(), expected.begin() + begin, backing.data));
    CHECK(std::equal(expected.begin() + end, expected.end(), backing.data + end));
    // One read leaves the decoder's partial output there, a piece ending inside it nothing
    CHECK(expected[begin] == DamagedEntry);
    CHECK(backing.data[begin] == 0xA5);
}

TEST_CASE("IStorage keeps whole-read failure for a concatenated file over truncated AES",
          "[core][fs][ipc]") {
    StorageFixture fixture;
    const std::array<u8, AesCtrStorage::KeySize> key{};
    const std::array<u8, AesCtrStorage::IvSize> iv{};
    const auto raw = MakeBytesFile(Pattern(0x100000, 29));
    const auto claimed = std::make_shared<OffsetVfsFile>(raw, 0x200000, 0);
    const auto aes =
        std::make_shared<AesCtrStorage>(claimed, key.data(), key.size(), iv.data(), iv.size());
    auto concat = ConcatenatedVfsFile::MakeConcatenatedFile(
        "concat.bin", std::vector<VirtualFile>{MakeBytesFile(Pattern(0x100000, 30)), aes});
    CheckServiceRead(fixture, concat, 0x100000, 0x200000, 0x100, false, false);
}

TEST_CASE("IStorage keeps whole-read failure for integrity storage over truncated AES",
          "[core][fs][ipc]") {
    StorageFixture fixture;
    const std::array<u8, AesCtrStorage::KeySize> key{};
    const std::array<u8, AesCtrStorage::IvSize> iv{};
    const auto raw = MakeBytesFile(Pattern(0x300123, 23));
    const auto claimed = std::make_shared<OffsetVfsFile>(raw, 0x400000, 0);
    const auto aes =
        std::make_shared<AesCtrStorage>(claimed, key.data(), key.size(), iv.data(), iv.size());
    const auto hashes = MakeBytesFile(std::vector<u8>(0x8000, 0));
    const auto integrity = std::make_shared<IntegrityVerificationStorage>();
    integrity->Initialize(hashes, aes, 0x1000, 0x1000, true);
    CheckServiceRead(fixture, integrity, 0, 0x300200, 0x100);
}

TEST_CASE("IStorage reads a large integrity storage in bounded pieces as one read did",
          "[core][fs][ipc]") {
    StorageFixture fixture;
    constexpr size_t Size = 3 * 1024 * 1024 + 0x123;
    constexpr size_t BlockSize = 0x1000;
    const auto data = Pattern(Size, 11);
    const auto data_file = MakeBytesFile(data);
    const auto hashes = MakeBytesFile(std::vector<u8>(0x7000, 0));
    const auto make_base = [&] {
        auto storage = std::make_shared<IntegrityVerificationStorage>();
        storage->Initialize(hashes, data_file, BlockSize, BlockSize, true);
        return storage;
    };
    REQUIRE(make_base()->GetSize() == Size);
    const size_t padding = Common::AlignUp(Size, BlockSize) - Size;
    struct Case {
        s64 offset;
        s64 length;
        bool chunks;
    };
    const std::array<Case, 8> cases{{
        {0, static_cast<s64>(Size), true},
        {3, 0x200000, true},
        {static_cast<s64>(Size - 10), 100, true},
        {static_cast<s64>(Size), static_cast<s64>(padding), false},
        {static_cast<s64>(Size), static_cast<s64>(padding + 1), false},
        {static_cast<s64>(Size + 1), 1, false},
        {0x200000, static_cast<s64>(Size - 0x200000 + padding), true},
        {0, static_cast<s64>(Size + padding + 1), false},
    }};
    for (const auto& [offset, length, chunks] : cases) {
        CheckServiceRead(fixture, make_base(), offset, length, 0x100, chunks);
    }
}

TEST_CASE("IStorage reads a large AES-CTR-EX storage as one read did", "[core][fs][ipc]") {
    StorageFixture fixture;
    constexpr s64 End = 0x400000;
    const BucketTree::NodeHeader node{0, 1, End};
    std::vector<u8> node_storage(AesCtrCounterExtendedStorage::NodeSize);
    PutBytes(node_storage, 0, node);
    PutBytes(node_storage, sizeof(node), s64{0});
    std::vector<u8> entry_storage(AesCtrCounterExtendedStorage::NodeSize);
    PutBytes(entry_storage, 0, node);
    AesCtrCounterExtendedStorage::Entry entry{};
    entry.encryption_value = AesCtrCounterExtendedStorage::Entry::Encryption::NotEncrypted;
    PutBytes(entry_storage, sizeof(node), entry);
    std::unique_ptr<AesCtrCounterExtendedStorage::IDecryptor> decryptor;
    REQUIRE(AesCtrCounterExtendedStorage::CreateSoftwareDecryptor(&decryptor) == ResultSuccess);
    const std::array<u8, AesCtrCounterExtendedStorage::KeySize> key{};
    const auto data = MakeBytesFile(Pattern(0x300123, 17));
    auto base = std::make_shared<AesCtrCounterExtendedStorage>();
    REQUIRE(base->Initialize(key.data(), key.size(), 0, 0, data, MakeBytesFile(node_storage),
                             MakeBytesFile(entry_storage), 1, std::move(decryptor)) ==
            ResultSuccess);
    CheckServiceRead(fixture, base, 0, 0x300123, 0x100);
    CheckServiceRead(fixture, base, 0x100000, 0x300000, 0x100, false);
    CheckServiceRead(fixture, base, 0, 0x400000, 0x100, false);
}

namespace {

// [0, 0x200000) from the base, [0x200000, 0x210000) from the patch data, then the base again.
template <typename T>
std::shared_ptr<T> MakePatchedStorage(VirtualFile base, VirtualFile patch, s64 end) {
    const std::array<std::array<s64, 3>, 3> layout{{
        {0, 0, 0},
        {0x200000, 0, 1},
        {0x210000, 0x210000, 0},
    }};
    std::vector<u8> nodes(IndirectStorage::NodeSize);
    PutBytes(nodes, 0, BucketTree::NodeHeader{0, 1, end});
    PutBytes(nodes, sizeof(BucketTree::NodeHeader), s64{0});
    std::vector<u8> entries(IndirectStorage::NodeSize);
    PutBytes(entries, 0, BucketTree::NodeHeader{0, static_cast<s32>(layout.size()), end});
    for (size_t i = 0; i < layout.size(); ++i) {
        IndirectStorage::Entry entry{};
        entry.SetVirtualOffset(layout[i][0]);
        entry.SetPhysicalOffset(layout[i][1]);
        entry.storage_index = static_cast<s32>(layout[i][2]);
        PutBytes(entries, sizeof(BucketTree::NodeHeader) + i * sizeof(entry), entry);
    }
    auto storage = std::make_shared<T>();
    REQUIRE(storage->Initialize(MakeBytesFile(nodes), MakeBytesFile(entries),
                                static_cast<s32>(layout.size())) == ResultSuccess);
    storage->SetStorage(0, std::move(base));
    storage->SetStorage(1, std::move(patch));
    return storage;
}

} // Anonymous namespace

TEMPLATE_TEST_CASE("IStorage reads a patched storage in one read", "[core][fs][ipc]",
                   IndirectStorage, SparseStorage) {
    StorageFixture fixture;
    constexpr s64 End = 0x300000;
    const size_t base_size = GENERATE(size_t{End}, size_t{0x280000}, size_t{0});
    const size_t patch_size = GENERATE(size_t{0x10000}, size_t{0x8000});
    CAPTURE(base_size, patch_size);
    const auto storage = MakePatchedStorage<TestType>(MakeBytesFile(Pattern(base_size, 3)),
                                                      MakeBytesFile(Pattern(patch_size, 9)), End);
    REQUIRE(storage->GetSize() == End);
    for (const auto& [offset, length] : std::array<std::pair<s64, s64>, 5>{{
             {0, End},
             {3, End - 3},
             {0x1F0001, 0x30000},
             {0x100000, End},
             {End + 1, 0x200000},
         }}) {
        CheckServiceRead(fixture, storage, offset, length, 0x100, false, false);
        const auto plan = storage->DescribeReadPastEnd(static_cast<size_t>(offset),
                                                       static_cast<size_t>(length));
        CHECK_FALSE(plan.chunkable);
        if (offset + length > End) {
            std::vector<u8> buffer(static_cast<size_t>(length), 0xA5);
            CHECK(plan.action == VfsFile::ReadPastEnd::Action::NoWrite);
            CHECK(plan.count == storage->Read(buffer.data(), buffer.size(),
                                              static_cast<size_t>(offset)));
            CHECK(std::all_of(buffer.begin(), buffer.end(),
                              [](u8 value) { return value == 0xA5; }));
        }
    }
}

TEST_CASE("IStorage chunking benchmark", "[.bench]") {
    StorageFixture fixture;
    constexpr size_t Size = 32 << 20;
    constexpr int Iterations = 5;
    const auto measure = [&](const char* name, VirtualFile storage, s64 offset, s64 length,
                             u32 extra_buffer) {
        const u32 buffer_size = static_cast<u32>(length) + extra_buffer;
        PageBuffer backing(buffer_size, 0xA5);
        MapGuestPages(fixture.context, GuestBase, backing);
        const auto recording = std::make_shared<RecordingReadFile>(storage);
        Service::FileSystem::IStorage service{fixture.context.system, recording};
        const auto old_read = [&] {
            auto& kernel = fixture.context.system.Kernel();
            std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
            IPC::CommandHeader header{};
            header.type.Assign(IPC::CommandType::Request);
            header.num_buf_b_descriptors.Assign(1);
            header.data_size.Assign(3 + 4 + 4);
            std::memcpy(words.data(), &header, sizeof(header));
            IPC::BufferDescriptorABW buffer{};
            buffer.size_bits_0_31 = buffer_size;
            buffer.address_bits_0_31 = static_cast<u32>(GuestBase);
            std::memcpy(words.data() + 2, &buffer, sizeof(buffer));
            words[8] = 0x49434653; // SFCI
            words[10] = 0;         // IStorage::Read
            std::memcpy(words.data() + 12, &offset, sizeof(offset));
            std::memcpy(words.data() + 14, &length, sizeof(length));
            Service::HLERequestContext request{kernel, fixture.context.Memory(), nullptr,
                                               &fixture.client};
            request.SetSessionRequestManager(fixture.manager);
            REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
            Service::GuestOutBuffer out{request, 0};
            Common::ScratchBuffer<u8> scratch;
            scratch.resize_destructive(out.size());
            out.Read(0, std::span<u8>{scratch.data(), out.size()});
            recording->Read(scratch.data(), static_cast<size_t>(length),
                            static_cast<size_t>(offset));
            out.Write(0, std::span<const u8>{scratch.data(), out.size()});
        };
        const auto new_read = [&] {
            REQUIRE(ReadThroughService(service, fixture.context, fixture.client, fixture.manager,
                                       GuestBase, buffer_size, offset, length) == ResultSuccess);
        };
        old_read();
        new_read();
        const auto time = [&](auto&& run) {
            const auto start = std::chrono::steady_clock::now();
            for (int i = 0; i < Iterations; ++i) {
                run();
            }
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                            start)
                       .count() /
                   Iterations;
        };
        const double old_ms = time(old_read);
        const double new_ms = time(new_read);
        const double mib = static_cast<double>(length) / (1024.0 * 1024.0);
        std::fprintf(stderr,
                     "BENCH %-24s bytes=%zu old_ms=%.2f new_ms=%.2f speedup=%.2fx "
                     "old_MiB_s=%.0f new_MiB_s=%.0f\n",
                     name, static_cast<size_t>(length), old_ms, new_ms, old_ms / new_ms,
                     mib / (old_ms / 1000.0), mib / (new_ms / 1000.0));
    };
    const auto data = Pattern(Size, 7);
    for (const auto encryption :
         {NcaFsHeader::EncryptionType::None, NcaFsHeader::EncryptionType::AesCtr}) {
        const auto nca = MakeHeldSha256Nca(data, encryption);
        const auto storage = nca.OpenSection();
        REQUIRE(storage != nullptr);
        measure(encryption == NcaFsHeader::EncryptionType::None ? "nca-sha256-none"
                                                                : "nca-sha256-aes-ctr",
                storage, 0, static_cast<s64>(Size), 0x100);
    }
    constexpr s64 BlockSize = 0x10000;
    constexpr size_t Blocks = Size / BlockSize;
    std::vector<CompressedStorage::Entry> entries;
    std::vector<u8> compressed_data(Blocks * 0x100);
    for (size_t i = 0; i < Blocks; ++i) {
        const s64 phys_offset = static_cast<s64>(i * 0x100);
        entries.push_back({static_cast<s64>(i) * BlockSize, phys_offset, CompressionType::Lz4,
                           0x100});
        compressed_data[static_cast<size_t>(phys_offset)] = static_cast<u8>(i % DamagedEntry);
    }
    const auto compressed = MakeCompressedSection(entries, std::move(compressed_data),
                                                  static_cast<s64>(Blocks) * BlockSize);
    measure("compressed-lz4", compressed, 0, static_cast<s64>(Blocks) * BlockSize, 0x100);
}

TEST_CASE("IStorage keeps the whole read for a region switch storage", "[core][fs][ipc]") {
    StorageFixture fixture;
    constexpr size_t Size = 0x300123;
    const auto data = Pattern(Size, 31);
    const std::array<u8, AesCtrStorage::KeySize> key{};
    const std::array<u8, AesCtrStorage::IvSize> iv{};
    const auto make_aes = [&] {
        const auto raw = MakeBytesFile(data);
        const auto claimed = std::make_shared<OffsetVfsFile>(raw, 0x400000, 0);
        return std::make_shared<AesCtrStorage>(claimed, key.data(), key.size(), iv.data(),
                                               iv.size());
    };
    const auto storage = std::make_shared<RegionSwitchStorage>(
        VirtualFile{make_aes()}, VirtualFile{make_aes()},
        RegionSwitchStorage::Region{.offset = 0x1000, .size = 0x2000});
    CheckServiceRead(fixture, storage, 0, 0x300200, 0x100, false, false);
    CheckServiceRead(fixture, storage, 3, 0x300200, 0x100, false, false);
    CheckServiceRead(fixture, storage, 0, 0x300123, 0x100, false, false);
}

TEST_CASE("IStorage reads a truncated aligned AES storage as one read did", "[core][fs][ipc]") {
    StorageFixture fixture;
    const std::array<u8, AesCtrStorage::KeySize> key{};
    const std::array<u8, AesCtrStorage::IvSize> iv{};
    const auto raw = MakeBytesFile(Pattern(0x300123, 23));
    const auto claimed = std::make_shared<OffsetVfsFile>(raw, 0x400000, 0);
    const auto aes =
        std::make_shared<AesCtrStorage>(claimed, key.data(), key.size(), iv.data(), iv.size());
    const auto aligned = std::make_shared<AlignmentMatchingStorage<0x10, 1>>(aes);
    CheckServiceRead(fixture, aligned, 0, 0x300200, 0x100);
    CheckServiceRead(fixture, aligned, 3, 0x300200, 0x100);
    CheckServiceRead(fixture, aligned, 0, 0x300123, 0x100);
    CheckServiceRead(fixture, aes, 0x100000, 0x300000, 0x100);
    CheckServiceRead(fixture, aes, 0x200000, 0x300000, 0x100, false);
}
