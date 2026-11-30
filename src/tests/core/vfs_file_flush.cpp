// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>

#ifdef __linux__
#include <csignal>
#include <sys/resource.h>
#endif

#include <catch2/catch_test_macros.hpp>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "core/file_sys/fsa/fs_i_file.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "tests/common/temp_dir.h"

TEST_CASE("A guest flush writes buffered bytes while the file is still open",
          "[core][vfs][guest_flush]") {
    const Tests::TempDir temp{"lichii-save-flush"};
    const auto path = temp / "save.bin";
    FileSys::RealVfsFilesystem real;
    const auto backend = real.CreateFile(Common::FS::PathToUTF8String(path));
    REQUIRE(backend);
    FileSys::Fsa::IFile file{backend};
    constexpr u8 byte = 0x42;

    SECTION("explicit flush") {
        REQUIRE(file.Write(0, &byte, sizeof(byte), FileSys::WriteOption::None) == ResultSuccess);
        REQUIRE(file.Flush() == ResultSuccess);
    }
    SECTION("nonempty write with the flush flag") {
        REQUIRE(file.Write(0, &byte, sizeof(byte), FileSys::WriteOption::Flush) == ResultSuccess);
    }
    CHECK(std::filesystem::file_size(path) == sizeof(byte));
    CHECK(file.Flush() == ResultSuccess);
}

#ifdef __linux__
TEST_CASE("A guest flush reports a buffered write that the host rejected",
          "[core][vfs][guest_flush]") {
    const Tests::TempDir temp{"lichii-save-flush"};
    const auto path = temp / "save.bin";
    FileSys::RealVfsFilesystem real;
    const auto backend = real.CreateFile(Common::FS::PathToUTF8String(path));
    REQUIRE(backend);
    FileSys::Fsa::IFile file{backend};
    constexpr u8 byte = 0x42;

    struct rlimit previous_limit {};
    REQUIRE(getrlimit(RLIMIT_FSIZE, &previous_limit) == 0);
    const auto previous_handler = std::signal(SIGXFSZ, SIG_IGN);
    REQUIRE(previous_handler != SIG_ERR);
    SCOPE_EXIT { std::signal(SIGXFSZ, previous_handler); };
    const struct rlimit blocked_limit {0, previous_limit.rlim_max};
    REQUIRE(setrlimit(RLIMIT_FSIZE, &blocked_limit) == 0);
    SCOPE_EXIT { setrlimit(RLIMIT_FSIZE, &previous_limit); };

    SECTION("explicit flush after a successful buffered write") {
        REQUIRE(file.Write(0, &byte, sizeof(byte), FileSys::WriteOption::None) == ResultSuccess);
        CHECK(file.Flush() == ResultUnknown);
    }
    SECTION("nonempty write with the flush flag") {
        CHECK(file.Write(0, &byte, sizeof(byte), FileSys::WriteOption::Flush) == ResultUnknown);
    }
    REQUIRE(setrlimit(RLIMIT_FSIZE, &previous_limit) == 0);
    CHECK(file.Flush() == ResultUnknown);
    CHECK(std::filesystem::file_size(path) == 0);
}
#endif
