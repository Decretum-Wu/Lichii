# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

find_package(Qt6 REQUIRED COMPONENTS Widgets Test)
if(UNIX AND NOT APPLE)
    find_package(Qt6 REQUIRED COMPONENTS DBus)
endif()

add_executable(qt_render_mouse_tests
    render_mouse.cpp
    ../../lichii/bootmanager.cpp
    ../../lichii/bootmanager.h
    ../../lichii/render/screenshot.cpp
    ../../lichii/render/screenshot.h
)

target_link_libraries(qt_render_mouse_tests PRIVATE
    common core qt_common frontend_common input_common video_core Qt6::Widgets Qt6::Test GPUOpen::VulkanMemoryAllocator ${PLATFORM_LIBRARIES}
)
if(UNIX AND NOT APPLE)
    target_link_libraries(qt_render_mouse_tests PRIVATE Qt6::DBus)
endif()
if(WIN32)
    target_link_libraries(qt_render_mouse_tests PRIVATE dwmapi)
endif()
add_test(NAME qt_render_mouse COMMAND qt_render_mouse_tests)
set_tests_properties(qt_render_mouse PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=1"
)
if(NOT MSVC)
    target_compile_options(qt_render_mouse_tests PRIVATE -Wno-unused-variable -Wno-missing-field-initializers)
endif()
