// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// An installed NCA can be a file or a folder of split files, in either case, flat or inside the
// two-digit directory. Replacing one must find every form and must keep the installed copy until
// the new copy is complete.

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <openssl/evp.h>

#include "common/fs/path_util.h"
#include "common/hex_util.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/fssystem/fssystem_nca_header.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/loader/loader.h"
#include "frontend_common/content_manager.h"
#include "tests/common/temp_dir.h"

namespace {

using namespace FileSys;

template <typename T>
void Put(std::vector<u8>& out, std::size_t offset, const T& value) {
    if (out.size() < offset + sizeof(T)) {
        out.resize(offset + sizeof(T));
    }
    std::memcpy(out.data() + offset, &value, sizeof(T));
}

std::vector<u8> MakePfs0WithFiles(
    const std::vector<std::pair<std::string, std::vector<u8>>>& files) {
    std::string strtab;
    std::vector<u32> name_offsets;
    for (const auto& file : files) {
        name_offsets.push_back(static_cast<u32>(strtab.size()));
        strtab += file.first;
        strtab += '\0';
    }
    const u32 num_entries = static_cast<u32>(files.size());
    std::vector<u8> out;
    Put(out, 0, Common::MakeMagic('P', 'F', 'S', '0'));
    Put(out, 4, num_entries);
    Put(out, 8, static_cast<u32>(strtab.size()));
    out.resize(0x10 + num_entries * 0x18);
    for (u32 i = 0; i < num_entries; ++i) {
        Put(out, 0x10 + i * 0x18 + 0x10, name_offsets[i]);
    }
    out.insert(out.end(), strtab.begin(), strtab.end());
    u64 offset = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        Put(out, 0x10 + i * 0x18, offset);
        Put(out, 0x10 + i * 0x18 + 8, static_cast<u64>(files[i].second.size()));
        offset += files[i].second.size();
    }
    for (const auto& file : files) {
        out.insert(out.end(), file.second.begin(), file.second.end());
    }
    return out;
}

std::vector<u8> MakeDiscoveryNca(u64 title_id, NcaHeader::ContentType type,
                                 const std::vector<u8>& partition) {
    std::vector<u8> bytes(0xC00);
    NcaHeader header{};
    header.magic = NcaHeader::MagicDecrypted;
    header.content_type = type;
    header.program_id = title_id;
    header.sdk_addon_version = 0x000C0000;
    header.fs_info[0].start_sector = 6;
    header.fs_info[0].end_sector = 6 + static_cast<u32>((partition.size() + 0x1FF) / 0x200);
    NcaFsHeader fs{};
    fs.version = 2;
    fs.fs_type = NcaFsHeader::FsType::PartitionFs;
    fs.hash_type = NcaFsHeader::HashType::None;
    fs.encryption_type = NcaFsHeader::EncryptionType::None;
    Put(bytes, 0, header);
    Put(bytes, sizeof(header), fs);
    bytes.insert(bytes.end(), partition.begin(), partition.end());
    bytes.resize(size_t{header.fs_info[0].end_sector} * 0x200);
    return bytes;
}

struct SyntheticNca {
    std::vector<u8> bytes;
    NcaID id;
};

SyntheticNca MakeSyntheticNca(u64 title_id, u8 marker) {
    SyntheticNca out;
    out.bytes = MakeDiscoveryNca(title_id, NcaHeader::ContentType::Program,
                                 MakePfs0WithFiles({{"main", {marker}}}));
    std::array<u8, 32> hash{};
    u32 length = 0;
    const auto hash_size = std::min<std::size_t>(out.bytes.size(), 0x100000);
    EVP_Digest(out.bytes.data(), hash_size, hash.data(), &length, EVP_sha256(), nullptr);
    std::memcpy(out.id.data(), hash.data(), out.id.size());
    return out;
}

struct InstallTitle {
    std::string meta_name;
    std::string content_name;
    std::vector<u8> meta_bytes;
    std::vector<u8> content_bytes;
};

InstallTitle MakeInstallTitle(u64 title_id, TitleType type, u32 version, char meta_digit,
                              char content_digit) {
    CNMTHeader header{};
    header.title_id = title_id;
    header.title_version = version;
    header.type = type;
    header.table_offset = sizeof(OptionalHeader);
    header.number_content_entries = 1;
    ContentRecord record{};
    record.nca_id = Common::HexStringToArray<16>(std::string(32, content_digit));
    record.type = type == TitleType::AOC ? ContentRecordType::Data : ContentRecordType::Program;
    const CNMT cnmt{header, {}, {record}, {}};
    const auto content_type =
        type == TitleType::AOC ? NcaHeader::ContentType::Data : NcaHeader::ContentType::Program;
    return {
        std::string(32, meta_digit) + ".cnmt.nca",
        std::string(32, content_digit) + ".nca",
        MakeDiscoveryNca(title_id, NcaHeader::ContentType::Meta,
                         MakePfs0WithFiles({{"title.cnmt", cnmt.Serialize()}})),
        MakeDiscoveryNca(title_id, content_type, MakePfs0WithFiles({{"main", {0}}})),
    };
}

struct SubPatchUpdate {
    std::shared_ptr<VectorVfsFile> container;
    std::vector<u8> sub_nca;
    std::string record_name;
};

SubPatchUpdate MakeSubPatchUpdate(u64 update_id, u64 sub_title_id, u32 version, char meta_digit,
                                  char content_digit, u8 marker, char extra_digit = 0) {
    auto sub_nca = MakeDiscoveryNca(sub_title_id, NcaHeader::ContentType::Program,
                                    MakePfs0WithFiles({{"main", {marker}}}));
    NcaFsHeader fs{};
    std::memcpy(&fs, sub_nca.data() + NcaHeader::Size, sizeof(fs));
    fs.encryption_type = NcaFsHeader::EncryptionType::AesCtrEx;
    Put(sub_nca, NcaHeader::Size, fs);
    CNMTHeader header{};
    header.title_id = update_id;
    header.title_version = version;
    header.type = TitleType::Update;
    header.table_offset = sizeof(OptionalHeader);
    header.number_content_entries = extra_digit == 0 ? 1 : 2;
    ContentRecord record{};
    record.nca_id = Common::HexStringToArray<16>(std::string(32, content_digit));
    record.type = ContentRecordType::Program;
    std::vector<ContentRecord> records{record};
    std::vector<std::pair<std::string, std::vector<u8>>> files;
    if (extra_digit != 0) {
        ContentRecord extra{};
        extra.nca_id = Common::HexStringToArray<16>(std::string(32, extra_digit));
        extra.type = ContentRecordType::Data;
        records.push_back(extra);
    }
    const CNMT cnmt{header, {}, records, {}};
    const auto meta_bytes =
        MakeDiscoveryNca(update_id, NcaHeader::ContentType::Meta,
                         MakePfs0WithFiles({{"title.cnmt", cnmt.Serialize()}}));
    files.emplace_back(std::string(32, meta_digit) + ".cnmt.nca", meta_bytes);
    files.emplace_back(std::string(32, content_digit) + ".nca", sub_nca);
    if (extra_digit != 0) {
        files.emplace_back(std::string(32, extra_digit) + ".nca",
                           MakeDiscoveryNca(update_id, NcaHeader::ContentType::Data,
                                            MakePfs0WithFiles({{"main", {0x77}}})));
    }
    return {
        std::make_shared<VectorVfsFile>(MakePfs0WithFiles(files), "update.nsp"),
        sub_nca,
        fmt::format("Patch_{:016x}.cnmt", sub_title_id),
    };
}

std::string NcaDirName(const NcaID& id) {
    std::array<u8, 32> hash{};
    u32 length = 0;
    EVP_Digest(id.data(), id.size(), hash.data(), &length, EVP_sha256(), nullptr);
    return fmt::format("000000{:02X}", hash[0]);
}

std::string NcaRelativePath(const NcaID& id, bool upper, bool two_digit, bool cnmt = false) {
    const auto hex = Common::HexToString(id, upper);
    if (!two_digit) {
        return cnmt ? fmt::format("/{}.cnmt.nca", hex) : fmt::format("/{}.nca", hex);
    }
    return fmt::format("/{}/{}.nca", NcaDirName(id), hex);
}

void WriteBytes(const VirtualFile& file, const std::vector<u8>& bytes) {
    REQUIRE(file != nullptr);
    REQUIRE(file->Resize(bytes.size()));
    REQUIRE(file->Write(bytes.data(), bytes.size(), 0) == bytes.size());
    REQUIRE(file->Flush());
}

void WriteFile(const VirtualDir& root, const std::string& relative_path,
               const std::vector<u8>& bytes) {
    WriteBytes(root->CreateFileRelative(relative_path), bytes);
}

void WriteFolder(const VirtualDir& root, const std::string& relative_path,
                 const std::vector<u8>& bytes, std::size_t parts) {
    const auto dir = root->CreateDirectoryRelative(relative_path);
    REQUIRE(dir != nullptr);
    const std::size_t chunk = (bytes.size() + parts - 1) / parts;
    for (std::size_t i = 0; i < parts; ++i) {
        const std::size_t begin = std::min(bytes.size(), i * chunk);
        const std::size_t end = std::min(bytes.size(), begin + chunk);
        if (begin == end) {
            break;
        }
        const std::vector<u8> part{bytes.begin() + static_cast<std::ptrdiff_t>(begin),
                                   bytes.begin() + static_cast<std::ptrdiff_t>(end)};
        WriteBytes(dir->CreateFile(fmt::format("{:02X}", i)), part);
    }
}

enum class Layout {
    CanonicalFile,
    UppercaseFile,
    FlatUpperFile,
    FlatLowerFile,
    CnmtFile,
    FolderSingle,
    FolderSplit,
    FlatFolderSplit,
};

std::string OldPathFor(const NcaID& id, Layout layout) {
    switch (layout) {
    case Layout::CanonicalFile:
    case Layout::FolderSingle:
    case Layout::FolderSplit:
        return NcaRelativePath(id, false, true, false);
    case Layout::UppercaseFile:
        return NcaRelativePath(id, true, true, false);
    case Layout::FlatUpperFile:
        return NcaRelativePath(id, true, false, false);
    case Layout::FlatLowerFile:
    case Layout::FlatFolderSplit:
        return NcaRelativePath(id, false, false, false);
    case Layout::CnmtFile:
        return NcaRelativePath(id, false, false, true);
    }
    return {};
}

void PlaceOldNca(const VirtualDir& root, const NcaID& id, Layout layout,
                 const std::vector<u8>& bytes) {
    const auto path = OldPathFor(id, layout);
    switch (layout) {
    case Layout::CanonicalFile:
    case Layout::UppercaseFile:
    case Layout::FlatUpperFile:
    case Layout::FlatLowerFile:
    case Layout::CnmtFile:
        WriteFile(root, path, bytes);
        break;
    case Layout::FolderSingle:
        WriteFolder(root, path, bytes, 1);
        break;
    case Layout::FolderSplit:
    case Layout::FlatFolderSplit:
        WriteFolder(root, path, bytes, 2);
        break;
    }
}

void CheckNoTemporaryEntries(const VirtualDir& dir) {
    for (const auto& file : dir->GetFiles()) {
        CHECK_FALSE(file->GetName().ends_with(".tmp"));
        CHECK_FALSE(file->GetName().ends_with(".bak"));
    }
    for (const auto& subdir : dir->GetSubdirectories()) {
        CHECK_FALSE(subdir->GetName().ends_with(".tmp"));
        CHECK_FALSE(subdir->GetName().ends_with(".bak"));
        CheckNoTemporaryEntries(subdir);
    }
}

struct TestCache {
    explicit TestCache(const Tests::TempDir& temp) : root(real.CreateDirectory(
                                          Common::FS::PathToUTF8String(temp.Path()),
                                          OpenMode::ReadWrite)),
                                                    cache(root) {
        REQUIRE(root != nullptr);
    }

    RealVfsFilesystem real;
    VirtualDir root;
    RegisteredCache cache;
};

constexpr std::array kLayouts{
    Layout::CanonicalFile,  Layout::UppercaseFile, Layout::FlatUpperFile,
    Layout::FlatLowerFile,  Layout::CnmtFile,     Layout::FolderSingle,
    Layout::FolderSplit,    Layout::FlatFolderSplit,
};

std::string LayoutName(Layout layout) {
    switch (layout) {
    case Layout::CanonicalFile:
        return "canonical file";
    case Layout::UppercaseFile:
        return "uppercase file";
    case Layout::FlatUpperFile:
        return "flat uppercase file";
    case Layout::FlatLowerFile:
        return "flat lowercase file";
    case Layout::CnmtFile:
        return "flat .cnmt.nca file";
    case Layout::FolderSingle:
        return "single-file folder";
    case Layout::FolderSplit:
        return "split-file folder";
    case Layout::FlatFolderSplit:
        return "flat split-file folder";
    }
    return {};
}

} // namespace

TEST_CASE("Installing over an installed NCA replaces every supported storage layout",
          "[core][file_sys][nand_install]") {
    constexpr u64 TitleId = 0x0100ABCD00010000ULL;
    const auto old_nca = MakeSyntheticNca(TitleId, 0x11);
    const auto new_nca = MakeSyntheticNca(TitleId, 0x33);
    REQUIRE(old_nca.id != new_nca.id);

    for (const auto layout : kLayouts) {
        DYNAMIC_SECTION("existing layout is " << LayoutName(layout)) {
            const Tests::TempDir temp{"lichii-registered-replace"};
            TestCache test{temp};
            const auto old_path = OldPathFor(new_nca.id, layout);
            const auto canonical_path = NcaRelativePath(new_nca.id, false, true, false);
            PlaceOldNca(test.root, new_nca.id, layout, old_nca.bytes);

            const NCA nca{std::make_shared<VectorVfsFile>(new_nca.bytes, "new.nca")};
            REQUIRE(nca.GetStatus() == Loader::ResultStatus::Success);
            CHECK(test.cache.InstallEntry(nca, TitleType::Application, true, &VfsRawCopy) ==
                  InstallResult::Success);

            {
                const auto installed = test.root->GetFileRelative(canonical_path);
                REQUIRE(installed != nullptr);
                CHECK(installed->ReadAllBytes() == new_nca.bytes);
            }
            const auto nca_dir = test.root->GetDirectoryRelative(NcaDirName(new_nca.id));
            REQUIRE(nca_dir != nullptr);
            {
                const auto files = nca_dir->GetFiles();
                REQUIRE(files.size() == 1);
                CHECK(files[0]->GetName() ==
                      fmt::format("{}.nca", Common::HexToString(new_nca.id, false)));
            }
            CHECK(test.root->GetFiles().empty());
            CHECK(test.root->GetDirectoryRelative(old_path) == nullptr);

            const auto entry = test.cache.GetEntryRaw(TitleId, ContentRecordType::Program);
            REQUIRE(entry != nullptr);
            CHECK(entry->ReadAllBytes() == new_nca.bytes);
            CheckNoTemporaryEntries(test.root);
        }
    }
}

TEST_CASE("Deleting an installed NCA removes every supported storage layout",
          "[core][file_sys][nand_install]") {
    constexpr u64 TitleId = 0x0100ABCD00010000ULL;
    const auto old_nca = MakeSyntheticNca(TitleId, 0x11);
    for (const auto layout : kLayouts) {
        DYNAMIC_SECTION("existing layout is " << LayoutName(layout)) {
            const Tests::TempDir temp{"lichii-registered-delete"};
            TestCache test{temp};
            const auto old_path = OldPathFor(old_nca.id, layout);
            PlaceOldNca(test.root, old_nca.id, layout, old_nca.bytes);
            CHECK(test.cache.Delete(old_nca.id));
            CHECK(test.root->GetFileRelative(old_path) == nullptr);
            CHECK(test.root->GetDirectoryRelative(old_path) == nullptr);
            CheckNoTemporaryEntries(test.root);
        }
    }
}

TEST_CASE("A failed NCA replace keeps the installed copy and reports failure",
          "[core][file_sys][nand_install]") {
    constexpr u64 TitleId = 0x0100ABCD00010000ULL;
    const auto old_nca = MakeSyntheticNca(TitleId, 0x11);
    const auto new_nca = MakeSyntheticNca(TitleId, 0x33);

    const auto failing_copy = [](const VirtualFile& src, const VirtualFile& dest, std::size_t) {
        if (!dest->Resize(src->GetSize())) {
            return false;
        }
        std::vector<u8> partial(std::min<std::size_t>(src->GetSize(), 32), 0xEE);
        dest->Write(partial.data(), partial.size(), 0);
        return false;
    };
    const auto short_copy = [](const VirtualFile& src, const VirtualFile& dest, std::size_t) {
        const auto half = src->GetSize() / 2;
        if (!dest->Resize(half)) {
            return false;
        }
        std::vector<u8> partial(half, 0xCC);
        return dest->Write(partial.data(), partial.size(), 0) == partial.size();
    };

    constexpr std::array layouts{Layout::CanonicalFile, Layout::FolderSingle,
                                 Layout::FolderSplit,    Layout::FlatFolderSplit,
                                 Layout::FlatUpperFile};
    for (const auto layout : layouts) {
        DYNAMIC_SECTION("existing layout is " << LayoutName(layout)) {
            for (const bool short_write : {false, true}) {
                const auto copy_name = short_write
                                           ? "copy writes a prefix and reports success"
                                           : "copy fails after writing a prefix";
                DYNAMIC_SECTION(copy_name) {
                    const Tests::TempDir temp{"lichii-registered-failed"};
                    TestCache test{temp};
                    const auto old_path = OldPathFor(new_nca.id, layout);
                    const auto canonical_path = NcaRelativePath(new_nca.id, false, true, false);
                    PlaceOldNca(test.root, new_nca.id, layout, old_nca.bytes);

                    const NCA nca{std::make_shared<VectorVfsFile>(new_nca.bytes, "new.nca")};
                    REQUIRE(nca.GetStatus() == Loader::ResultStatus::Success);
                    CHECK(test.cache.InstallEntry(nca, TitleType::Application, true,
                                                  short_write ? short_copy : failing_copy) ==
                          InstallResult::ErrorCopyFailed);

                    {
                        const auto entry = test.cache.GetEntryRaw(TitleId,
                                                                  ContentRecordType::Program);
                        REQUIRE(entry != nullptr);
                        CHECK(entry->ReadAllBytes() == old_nca.bytes);
                    }
                    const bool is_folder = layout == Layout::FolderSingle ||
                                           layout == Layout::FolderSplit ||
                                           layout == Layout::FlatFolderSplit;
                    if (is_folder) {
                        REQUIRE(test.root->GetDirectoryRelative(old_path) != nullptr);
                    } else {
                        const auto kept = test.root->GetFileRelative(old_path);
                        REQUIRE(kept != nullptr);
                        CHECK(kept->ReadAllBytes() == old_nca.bytes);
                    }
                    if (old_path != canonical_path || is_folder) {
                        CHECK(test.root->GetFileRelative(canonical_path) == nullptr);
                    }
                    CheckNoTemporaryEntries(test.root);
                }
            }
        }
    }
}

TEST_CASE("A container install keeps the installed title until the replacement succeeds",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    const auto old_title = MakeInstallTitle(Update, TitleType::Update, 0x10000, 'b', '2');
    const auto new_title = MakeInstallTitle(Update, TitleType::Update, 0x20000, 'd', '4');
    const auto old_meta_id = Common::HexStringToArray<16>(std::string(32, 'b'));
    const auto old_content_id = Common::HexStringToArray<16>(std::string(32, '2'));
    const auto new_meta_id = Common::HexStringToArray<16>(std::string(32, 'd'));
    const auto new_content_id = Common::HexStringToArray<16>(std::string(32, '4'));

    for (const bool flat : {true, false}) {
        const auto layout_name = flat ? "old title is stored flat"
                                      : "old title is stored in the two-digit directory";
        DYNAMIC_SECTION(layout_name) {
            for (const bool fail : {true, false}) {
                const auto outcome_name =
                    fail ? "the content copy fails" : "the container install succeeds";
                DYNAMIC_SECTION(outcome_name) {
                    const Tests::TempDir temp{"lichii-registered-container"};
                    TestCache test{temp};
                    const auto old_meta_path =
                        flat ? NcaRelativePath(old_meta_id, false, false, true)
                             : NcaRelativePath(old_meta_id, false, true, false);
                    const auto old_content_path =
                        flat ? NcaRelativePath(old_content_id, false, false, false)
                             : NcaRelativePath(old_content_id, false, true, false);
                    WriteFile(test.root, old_meta_path, old_title.meta_bytes);
                    WriteFile(test.root, old_content_path, old_title.content_bytes);
                    test.cache.Refresh();
                    REQUIRE(test.cache.HasEntry(Update, ContentRecordType::Meta));
                    REQUIRE(test.cache.GetEntryVersion(Update) == 0x10000);

                    int copies = 0;
                    const auto fail_second_copy = [&copies](const VirtualFile& src,
                                                           const VirtualFile& dest,
                                                           std::size_t block_size) {
                        if (++copies == 1) {
                            return VfsRawCopy(src, dest, block_size);
                        }
                        if (!dest->Resize(src->GetSize())) {
                            return false;
                        }
                        std::vector<u8> partial(std::min<std::size_t>(src->GetSize(), 16), 0xEE);
                        dest->Write(partial.data(), partial.size(), 0);
                        return false;
                    };
                    const auto container = std::make_shared<VectorVfsFile>(
                        MakePfs0WithFiles({{new_title.meta_name, new_title.meta_bytes},
                                           {new_title.content_name, new_title.content_bytes}}),
                        "update.nsp");
                    const VfsCopyFunction copy =
                        fail ? VfsCopyFunction{fail_second_copy} : VfsCopyFunction{&VfsRawCopy};
                    const auto result =
                        ContentManager::InstallContainer(test.cache, container, copy);

                    const auto new_meta_path = NcaRelativePath(new_meta_id, false, true, false);
                    const auto new_content_path =
                        NcaRelativePath(new_content_id, false, true, false);
                    if (fail) {
                        CHECK(result == ContentManager::InstallResult::Failure);
                        const auto kept_meta = test.root->GetFileRelative(old_meta_path);
                        const auto kept_content = test.root->GetFileRelative(old_content_path);
                        REQUIRE(kept_meta != nullptr);
                        REQUIRE(kept_content != nullptr);
                        CHECK(kept_meta->ReadAllBytes() == old_title.meta_bytes);
                        CHECK(kept_content->ReadAllBytes() == old_title.content_bytes);
                        CHECK(test.root->GetFileRelative(new_meta_path) == nullptr);
                        CHECK(test.root->GetFileRelative(new_content_path) == nullptr);
                        test.cache.Refresh();
                        REQUIRE(test.cache.HasEntry(Update, ContentRecordType::Meta));
                        CHECK(test.cache.GetEntryVersion(Update) == 0x10000);
                        const auto entry =
                            test.cache.GetEntryRaw(Update, ContentRecordType::Program);
                        REQUIRE(entry != nullptr);
                        CHECK(entry->ReadAllBytes() == old_title.content_bytes);
                    } else {
                        CHECK(result == ContentManager::InstallResult::Overwrite);
                        CHECK(test.root->GetFileRelative(old_meta_path) == nullptr);
                        CHECK(test.root->GetFileRelative(old_content_path) == nullptr);
                        const auto installed_meta = test.root->GetFileRelative(new_meta_path);
                        const auto installed_content =
                            test.root->GetFileRelative(new_content_path);
                        REQUIRE(installed_meta != nullptr);
                        REQUIRE(installed_content != nullptr);
                        CHECK(installed_meta->ReadAllBytes() == new_title.meta_bytes);
                        CHECK(installed_content->ReadAllBytes() == new_title.content_bytes);
                        REQUIRE(test.cache.HasEntry(Update, ContentRecordType::Meta));
                        CHECK(test.cache.GetEntryVersion(Update) == 0x20000);
                        const auto entry =
                            test.cache.GetEntryRaw(Update, ContentRecordType::Program);
                        REQUIRE(entry != nullptr);
                        CHECK(entry->ReadAllBytes() == new_title.content_bytes);
                    }
                    CheckNoTemporaryEntries(test.root);
                }
            }
        }
    }
}

TEST_CASE("Reinstalling a multiprogram update keeps its sub-patch yuzu_meta record",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 SubTitle = Update + 1;

    const auto update = MakeSubPatchUpdate(Update, SubTitle, 0x20000, 'e', '5', 0x55);
    const auto sub_id = Common::HexStringToArray<16>(std::string(32, '5'));

    const Tests::TempDir temp{"lichii-registered-subpatch"};
    TestCache test{temp};
    CHECK(ContentManager::InstallContainer(test.cache, update.container, &VfsRawCopy) ==
          ContentManager::InstallResult::Success);
    const auto meta_dir = test.root->GetDirectoryRelative("yuzu_meta");
    REQUIRE(meta_dir != nullptr);
    REQUIRE(meta_dir->GetFile(update.record_name) != nullptr);

    CHECK(ContentManager::InstallContainer(test.cache, update.container, &VfsRawCopy) ==
          ContentManager::InstallResult::Overwrite);
    const auto persisted = meta_dir->GetFile(update.record_name);
    REQUIRE(persisted != nullptr);
    const CNMT persisted_cnmt{persisted};
    const auto records = persisted_cnmt.GetContentRecords();
    REQUIRE(records.size() == 1);
    CHECK(records[0].nca_id == sub_id);
    CHECK(records[0].type == ContentRecordType::Program);
    const auto entry = test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program);
    REQUIRE(entry != nullptr);
    CHECK(entry->ReadAllBytes() == update.sub_nca);
}

TEST_CASE("Multiprogram update upgrade replaces the sub-patch record and restores it on failure",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 SubTitle = Update + 1;
    const auto old_update = MakeSubPatchUpdate(Update, SubTitle, 0x20000, 'e', '5', 0x11);
    const auto new_update = MakeSubPatchUpdate(Update, SubTitle, 0x30000, 'f', '6', 0x22);
    const auto old_id = Common::HexStringToArray<16>(std::string(32, '5'));
    const auto new_id = Common::HexStringToArray<16>(std::string(32, '6'));
    const auto old_path = NcaRelativePath(old_id, false, true, false);
    const auto new_path = NcaRelativePath(new_id, false, true, false);

    const Tests::TempDir temp{"lichii-registered-subpatch-upgrade"};
    TestCache test{temp};
    REQUIRE(ContentManager::InstallContainer(test.cache, old_update.container, &VfsRawCopy) ==
            ContentManager::InstallResult::Success);
    REQUIRE(test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program) != nullptr);

    SECTION("upgrade replaces the record and removes the old sub-patch NCA") {
        CHECK(ContentManager::InstallContainer(test.cache, new_update.container, &VfsRawCopy) ==
              ContentManager::InstallResult::Overwrite);
        const auto entry = test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program);
        REQUIRE(entry != nullptr);
        CHECK(entry->ReadAllBytes() == new_update.sub_nca);
        CHECK(test.root->GetFileRelative(old_path) == nullptr);
        CHECK(test.root->GetFileRelative(new_path) != nullptr);
        const auto meta_dir = test.root->GetDirectoryRelative("yuzu_meta");
        REQUIRE(meta_dir != nullptr);
        const auto persisted = meta_dir->GetFile(new_update.record_name);
        REQUIRE(persisted != nullptr);
        const CNMT persisted_cnmt{persisted};
        const auto records = persisted_cnmt.GetContentRecords();
        REQUIRE(records.size() == 1);
        CHECK(records[0].nca_id == new_id);
    }
    SECTION("failed upgrade restores the old record and keeps the old NCA") {
        int copies = 0;
        const auto fail_second_copy = [&copies](const VirtualFile& src, const VirtualFile& dest,
                                               std::size_t block_size) {
            if (++copies == 1) {
                return VfsRawCopy(src, dest, block_size);
            }
            if (!dest->Resize(src->GetSize())) {
                return false;
            }
            std::vector<u8> partial(std::min<std::size_t>(src->GetSize(), 16), 0xEE);
            dest->Write(partial.data(), partial.size(), 0);
            return false;
        };
        CHECK(ContentManager::InstallContainer(test.cache, new_update.container,
                                               VfsCopyFunction{fail_second_copy}) ==
              ContentManager::InstallResult::Failure);
        const auto entry = test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program);
        REQUIRE(entry != nullptr);
        CHECK(entry->ReadAllBytes() == old_update.sub_nca);
        CHECK(test.root->GetFileRelative(old_path) != nullptr);
        CHECK(test.root->GetFileRelative(new_path) == nullptr);
        const auto meta_dir = test.root->GetDirectoryRelative("yuzu_meta");
        REQUIRE(meta_dir != nullptr);
        const auto persisted = meta_dir->GetFile(old_update.record_name);
        REQUIRE(persisted != nullptr);
        const CNMT persisted_cnmt{persisted};
        const auto records = persisted_cnmt.GetContentRecords();
        REQUIRE(records.size() == 1);
        CHECK(records[0].nca_id == old_id);
    }
}

TEST_CASE("A failed multiprogram update restores the sub-patch record when later content fails",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 SubTitle = Update + 1;
    const auto old_update = MakeSubPatchUpdate(Update, SubTitle, 0x20000, 'e', '5', 0x11);
    const auto new_update = MakeSubPatchUpdate(Update, SubTitle, 0x30000, 'f', '6', 0x22, '7');
    const auto old_sub_id = Common::HexStringToArray<16>(std::string(32, '5'));
    const auto new_sub_id = Common::HexStringToArray<16>(std::string(32, '6'));
    const auto new_extra_id = Common::HexStringToArray<16>(std::string(32, '7'));
    const auto old_sub_path = NcaRelativePath(old_sub_id, false, true, false);
    const auto new_sub_path = NcaRelativePath(new_sub_id, false, true, false);
    const auto new_extra_path = NcaRelativePath(new_extra_id, false, true, false);

    const Tests::TempDir temp{"lichii-registered-subpatch-late"};
    TestCache test{temp};
    REQUIRE(ContentManager::InstallContainer(test.cache, old_update.container, &VfsRawCopy) ==
            ContentManager::InstallResult::Success);
    REQUIRE(test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program) != nullptr);

    int copies = 0;
    const auto fail_third_copy = [&copies](const VirtualFile& src, const VirtualFile& dest,
                                           std::size_t block_size) {
        if (++copies <= 2) {
            return VfsRawCopy(src, dest, block_size);
        }
        if (!dest->Resize(src->GetSize())) {
            return false;
        }
        std::vector<u8> partial(std::min<std::size_t>(src->GetSize(), 16), 0xEE);
        dest->Write(partial.data(), partial.size(), 0);
        return false;
    };
    CHECK(ContentManager::InstallContainer(test.cache, new_update.container,
                                           VfsCopyFunction{fail_third_copy}) ==
          ContentManager::InstallResult::Failure);

    const auto entry = test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program);
    REQUIRE(entry != nullptr);
    CHECK(entry->ReadAllBytes() == old_update.sub_nca);
    CHECK(test.root->GetFileRelative(old_sub_path) != nullptr);
    CHECK(test.root->GetFileRelative(new_sub_path) == nullptr);
    CHECK(test.root->GetFileRelative(new_extra_path) == nullptr);
    const auto meta_dir = test.root->GetDirectoryRelative("yuzu_meta");
    REQUIRE(meta_dir != nullptr);
    const auto persisted = meta_dir->GetFile(old_update.record_name);
    REQUIRE(persisted != nullptr);
    const CNMT persisted_cnmt{persisted};
    const auto records = persisted_cnmt.GetContentRecords();
    REQUIRE(records.size() == 1);
    CHECK(records[0].nca_id == old_sub_id);
    CHECK(test.cache.GetEntryVersion(Update) == 0x20000);
}

TEST_CASE("Standalone NCA install replaces a folder NCA and keeps it when cancelled",
          "[core][file_sys][nand_install]") {
    constexpr u64 TitleId = 0x0100ABCD00010000ULL;
    const auto old_nca = MakeSyntheticNca(TitleId, 0x11);
    const auto new_nca = MakeSyntheticNca(TitleId, 0x33);

    const Tests::TempDir temp{"lichii-registered-menu"};
    TestCache test{temp};
    const auto old_path = OldPathFor(new_nca.id, Layout::FolderSplit);
    PlaceOldNca(test.root, new_nca.id, Layout::FolderSplit, old_nca.bytes);

    const auto source_path = temp / "update.nca";
    WriteFile(test.root, "/update.nca", new_nca.bytes);
    const auto filename = Common::FS::PathToUTF8String(source_path);

    SECTION("install replaces the folder") {
        CHECK(ContentManager::InstallNCA(test.real, filename, test.cache, TitleType::Application,
                                         [](std::size_t, std::size_t) { return false; }) ==
              ContentManager::InstallResult::Success);
        const auto entry = test.cache.GetEntryRaw(TitleId, ContentRecordType::Program);
        REQUIRE(entry != nullptr);
        CHECK(entry->ReadAllBytes() == new_nca.bytes);
        CHECK(test.root->GetDirectoryRelative(old_path) == nullptr);
        CheckNoTemporaryEntries(test.root);
    }
    SECTION("cancelled install keeps the folder") {
        CHECK(ContentManager::InstallNCA(test.real, filename, test.cache, TitleType::Application,
                                         [](std::size_t, std::size_t) { return true; }) ==
              ContentManager::InstallResult::Failure);
        const auto entry = test.cache.GetEntryRaw(TitleId, ContentRecordType::Program);
        REQUIRE(entry != nullptr);
        CHECK(entry->ReadAllBytes() == old_nca.bytes);
        REQUIRE(test.root->GetDirectoryRelative(old_path) != nullptr);
        CheckNoTemporaryEntries(test.root);
    }
}
