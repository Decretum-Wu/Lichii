# SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

find_package(LLVM 23 REQUIRED CONFIG)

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
    usage.cpp
    usage.h
)
target_include_directories(recompiler SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
# LLVM is built without type information, so the code that derives from its classes is too
set_source_files_properties(compiler.cpp PROPERTIES COMPILE_OPTIONS "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-fno-rtti>")
llvm_map_components_to_libnames(recompiler_llvm x86codegen x86desc x86info passes object)
target_link_libraries(recompiler PUBLIC common PRIVATE dynarmic::dynarmic fmt::fmt ${recompiler_llvm})
create_target_directory_groups(recompiler)
