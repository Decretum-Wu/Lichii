# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(save_backups_tests
    save_backups.cpp
    ../../frontend_common/save_files.cpp
    ../../qt_common/util/save_backups.cpp
)
target_include_directories(save_backups_tests PRIVATE ../..)
target_link_libraries(save_backups_tests PRIVATE
    common QuaZip::QuaZip ZLIB::ZLIB OpenSSL::Crypto
    Qt6::Core Qt6::Test
    ${PLATFORM_LIBRARIES}
)
add_test(NAME save_backups COMMAND save_backups_tests)
