// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>

#include <catch2/catch_test_macros.hpp>
#include "core/file_sys/fssrv/fssrv_sf_path.h"

TEST_CASE("Sf::Path knows when the guest left it without a terminator", "[core][fs]") {
    FileSys::Sf::Path path{};
    CHECK(FileSys::Sf::Path::IsTerminated(path));

    std::memset(path.str, 'A', 0x300);
    CHECK(FileSys::Sf::Path::IsTerminated(path));
    CHECK(FileSys::Sf::Path::GetPathLength(path) == 0x300);

    path.str[0x300] = 'A';
    CHECK_FALSE(FileSys::Sf::Path::IsTerminated(path));

    // nn::fs copies the name into a buffer it does not clear.
    path.str[5] = '\0';
    CHECK(FileSys::Sf::Path::IsTerminated(path));
    CHECK(FileSys::Sf::Path::GetPathLength(path) == 5);
}
