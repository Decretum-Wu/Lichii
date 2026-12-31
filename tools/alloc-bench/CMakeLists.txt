# SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(alloc-bench
    main.cpp
)
target_link_libraries(alloc-bench PRIVATE common shader_recompiler Threads::Threads)
target_include_directories(alloc-bench PRIVATE ${CMAKE_SOURCE_DIR}/src)

set(ALLOC_BENCH_MIMALLOC_DIR "" CACHE PATH "mimalloc install prefix for the dynamic override")
if(ALLOC_BENCH_MIMALLOC_DIR)
    target_compile_definitions(alloc-bench PRIVATE ALLOC_BENCH_MIMALLOC)
    target_include_directories(alloc-bench PRIVATE
        "${ALLOC_BENCH_MIMALLOC_DIR}/include"
        "${ALLOC_BENCH_MIMALLOC_DIR}/include/mimalloc-3.7")
    if(WIN32)
        target_link_libraries(alloc-bench PRIVATE "${ALLOC_BENCH_MIMALLOC_DIR}/lib/mimalloc.lib")
    endif()
endif()
