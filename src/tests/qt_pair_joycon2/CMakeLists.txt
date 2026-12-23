# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(qt_pair_joycon2_tests
    pair_joycon2.cpp
    ../../lichii/configuration/joycon2_artwork.cpp
    ../../lichii/configuration/joycon2_artwork.h
    ../../lichii/configuration/pair_joycon2_page.cpp
    ../../lichii/configuration/pair_joycon2_page.h
    ../../lichii/configuration/configuration_shared.cpp
    ../../lichii/configuration/shared_widget.cpp
    ../../lichii/game/search_field.cpp
    ../../lichii/spotlight/dialog.cpp
    ../../lichii/spotlight/dither.cpp
    ../../lichii/spotlight/fullscreen_hint.cpp
    ../../lichii/spotlight/menu.cpp
    ../../lichii/spotlight/quick_settings.cpp
    ../../lichii/spotlight/settings_page.cpp
    ../../lichii/spotlight/style.cpp
    ../../lichii/spotlight/big_picture.cpp
    ../../lichii/spotlight/theme.cpp
    ../../lichii/spotlight/top_bar.cpp
    ../../lichii/spotlight/widgets.cpp
    ../../lichii/util/controller_navigation.cpp
    ../../../dist/qt_themes/lichii/spotlight.qrc
)
target_include_directories(qt_pair_joycon2_tests PRIVATE ../..)
target_link_libraries(qt_pair_joycon2_tests PRIVATE
    common core qt_common frontend_common input_common video_core Qt6::Widgets Qt6::Test SDL3::SDL3 ${PLATFORM_LIBRARIES}
)
if(WIN32)
    target_link_libraries(qt_pair_joycon2_tests PRIVATE dwmapi)
endif()
if(NOT MSVC)
    target_compile_options(qt_pair_joycon2_tests PRIVATE -Wno-unused-variable -Wno-missing-field-initializers)
endif()
add_test(NAME qt_pair_joycon2 COMMAND qt_pair_joycon2_tests -platform offscreen)

if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND DBUS1_FOUND AND TARGET Qt6::DBus)
    find_program(DBUS_DAEMON dbus-daemon)
    if (DBUS_DAEMON)
        add_executable(qt_joycon2_bluez_tests bluez.cpp)
        target_link_libraries(qt_joycon2_bluez_tests PRIVATE input_common Qt6::DBus Qt6::Test)
        target_link_options(qt_joycon2_bluez_tests PRIVATE
            "LINKER:--wrap=socket" "LINKER:--wrap=bind" "LINKER:--wrap=connect")
        add_test(NAME qt_joycon2_bluez COMMAND qt_joycon2_bluez_tests ${DBUS_DAEMON})
    endif()
endif()
