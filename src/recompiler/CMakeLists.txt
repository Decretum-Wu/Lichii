# SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# LLVM's packages name the system's zstd: give them the one Lichii has
if (NOT TARGET zstd::libzstd_shared)
    add_library(zstd::libzstd_shared INTERFACE IMPORTED)
    target_link_libraries(zstd::libzstd_shared INTERFACE zstd::zstd)
endif()
find_package(LLVM REQUIRED CONFIG)
if (NOT LLVM_VERSION_MAJOR EQUAL 23)
    message(FATAL_ERROR "The recompiler needs LLVM 23, not ${LLVM_VERSION}")
endif()

add_library(recompiler STATIC
    a64_flow.h
    compiler.cpp
    compiler.h
    fault.cpp
    fault.h
    guest_state.h
    image.cpp
    image.h
    operations.inc
    program.cpp
    program.h
    tables.cpp
    usage.cpp
    usage.h
)
# Dynarmic's inner headers shadow names, which is an error in our own files
target_include_directories(recompiler SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/src/dynarmic/src)
# LLVM is built without type information, so the code that derives from its classes is too
set_source_files_properties(compiler.cpp PROPERTIES COMPILE_OPTIONS "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-fno-rtti>")
llvm_map_components_to_libnames(recompiler_llvm x86codegen x86desc x86info passes object)
target_link_libraries(recompiler PUBLIC common PRIVATE dynarmic::dynarmic fmt::fmt ${recompiler_llvm})
create_target_directory_groups(recompiler)
