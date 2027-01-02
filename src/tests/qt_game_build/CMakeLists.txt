# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.16)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(qt_game_build_tests LANGUAGES CXX)
    enable_testing()
endif()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
find_package(Qt6 REQUIRED COMPONENTS Widgets Test)

# The real launcher widgets, without the emulator or a user profile.
set(fixtures "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
set(game_list_header "${CMAKE_CURRENT_SOURCE_DIR}/../../qt_common/game_list/game_list_p.h")
# qt_big_picture_nav already configures again when this header changes. Saying so twice, through two
# paths to one file, is an error in Ninja.
file(STRINGS "${game_list_header}" roles REGEX "static constexpr int .*Role = (Qt::UserRole|SortRole) \\+ [0-9]+;")
list(JOIN roles "\n" roles)
file(GENERATE OUTPUT "${fixtures}/qt_common/game_list/game_list_p.h" CONTENT
"#pragma once
#include <QStandardItem>
enum class GameListItemType { Game, Favorites };
struct GameListItem {
${roles}
};
using GameListItemPath = GameListItem;
struct GameListItemPlayTime {
    static constexpr int PlayTimeRole = GameListItem::SortRole;
};
")

add_executable(qt_game_build_tests
    game_build.cpp
    ../../core/game_build/stand_in.cpp
    ../../lichii/game_builds.cpp
    ../../lichii/game_builds.h
    ../../lichii/slow_session.cpp
    ../../lichii/slow_session.h
    ../../lichii/spotlight/big_picture.cpp
    ../../lichii/spotlight/big_picture.h
    ../../lichii/spotlight/build_background.cpp
    ../../lichii/spotlight/build_background.h
    ../../lichii/spotlight/build_choice.cpp
    ../../lichii/spotlight/build_choice.h
    ../../lichii/spotlight/build_line.cpp
    ../../lichii/spotlight/build_line.h
    ../../lichii/spotlight/build_mark.cpp
    ../../lichii/spotlight/build_mark.h
    ../../lichii/spotlight/build_parts.cpp
    ../../lichii/spotlight/build_parts.h
    ../../lichii/spotlight/build_ready.cpp
    ../../lichii/spotlight/build_ready.h
    ../../lichii/spotlight/build_storage.cpp
    ../../lichii/spotlight/build_storage.h
    ../../lichii/spotlight/build_strip.cpp
    ../../lichii/spotlight/build_strip.h
    ../../lichii/spotlight/dialog.cpp
    ../../lichii/spotlight/dialog.h
    ../../lichii/spotlight/hero.cpp
    ../../lichii/spotlight/hero.h
    ../../lichii/spotlight/nextendo_live.h
    ../../lichii/spotlight/play_ways.cpp
    ../../lichii/spotlight/play_ways.h
    ../../lichii/spotlight/theme.cpp
    ../../lichii/spotlight/theme.h
    ../../lichii/spotlight/widgets.cpp
    ../../lichii/spotlight/widgets.h
    ../../../dist/qt_themes/lichii/spotlight.qrc
    ../../../dist/qt_themes/lichii/style.qrc
    ../../../dist/qt_themes/default/default.qrc
)
target_compile_features(qt_game_build_tests PRIVATE cxx_std_20)
target_compile_definitions(qt_game_build_tests PRIVATE
    QT_NO_CAST_FROM_ASCII
    QT_NO_CAST_TO_ASCII
)
if(NOT MSVC)
    target_compile_options(qt_game_build_tests PRIVATE -Wall -Wextra -Werror)
endif()
target_include_directories(qt_game_build_tests BEFORE PRIVATE "${fixtures}" ../..)
target_link_libraries(qt_game_build_tests PRIVATE Qt6::Widgets Qt6::Test)

add_test(NAME qt_game_build COMMAND qt_game_build_tests)
set_tests_properties(qt_game_build PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=1"
)
