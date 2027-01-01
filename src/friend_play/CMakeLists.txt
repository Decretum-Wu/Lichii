# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

add_library(friend_play STATIC
    avatar.cpp
    avatar.h
    direct.cpp
    direct.h
    display_name.cpp
    local_network.cpp
    local_network.h
    mapping.cpp
    mapping.h
    session.cpp
    session.h
    transport.cpp
    transport.h
    wire.cpp
    wire.h
)

create_target_directory_groups(friend_play)

find_package(OpenSSL REQUIRED)
target_link_libraries(friend_play PRIVATE common httplib::httplib nlohmann_json::nlohmann_json OpenSSL::SSL OpenSSL::Crypto ZLIB::ZLIB)
if (BOOST_NO_HEADERS)
    target_include_directories(friend_play SYSTEM PRIVATE ${Boost_SOURCE_DIR}/libs/beast/include ${Boost_SOURCE_DIR}/libs/property_tree/include)
    target_link_libraries(friend_play PRIVATE Boost::asio Boost::beast)
else()
    target_link_libraries(friend_play PRIVATE Boost::headers)
endif()

if (WIN32)
    target_link_libraries(friend_play PRIVATE ws2_32 mswsock crypt32 iphlpapi)
endif()

if (LICHII_TESTS)
    add_executable(friend_play_tests
        ../tests/friend_play/avatar.cpp
        ../tests/friend_play/direct.cpp
        ../tests/friend_play/display_name.cpp
        ../tests/friend_play/local_network.cpp
        ../tests/friend_play/mapping.cpp
        ../tests/friend_play/wire.cpp
    )
    target_link_libraries(friend_play_tests PRIVATE friend_play Catch2::Catch2WithMain ZLIB::ZLIB)
    if (BOOST_NO_HEADERS)
        target_include_directories(friend_play_tests SYSTEM PRIVATE ${Boost_SOURCE_DIR}/libs/beast/include)
        target_link_libraries(friend_play_tests PRIVATE Boost::asio Boost::beast)
    else()
        target_link_libraries(friend_play_tests PRIVATE Boost::headers)
    endif()
    add_test(NAME friend_play_tests COMMAND friend_play_tests)
endif()
