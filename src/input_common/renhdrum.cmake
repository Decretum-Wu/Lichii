# SPDX-License-Identifier: GPL-3.0-or-later

AddJsonPackage(NAME renhdrum DOWNLOAD_ONLY)

set(renhdrum_filename "${CMAKE_SHARED_LIBRARY_PREFIX}renhdrum${CMAKE_SHARED_LIBRARY_SUFFIX}")
set(renhdrum_lib "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${renhdrum_filename}")
set(renhdrum_target "${CMAKE_CURRENT_BINARY_DIR}/renhdrum")
add_custom_command(
    OUTPUT "${renhdrum_lib}"
    COMMAND "${RENHDRUM_CARGO}" build --release --locked --target-dir "${renhdrum_target}"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${renhdrum_target}/release/${renhdrum_filename}" "${renhdrum_lib}"
    WORKING_DIRECTORY "${renhdrum_SOURCE_DIR}"
    DEPENDS "${renhdrum_SOURCE_DIR}/Cargo.lock" "${PROJECT_SOURCE_DIR}/cpmfile.json"
    VERBATIM)
add_custom_target(build_renhdrum DEPENDS "${renhdrum_lib}")
add_library(renhdrum INTERFACE)
add_dependencies(renhdrum build_renhdrum)
target_include_directories(renhdrum INTERFACE "${renhdrum_SOURCE_DIR}/include")

set(renhdrum_notices "${renhdrum_SOURCE_DIR}/LICENSE-MIT" "${renhdrum_SOURCE_DIR}/NOTICE"
                     "${renhdrum_SOURCE_DIR}/vendor/opus/COPYING")
file(COPY ${renhdrum_notices} DESTINATION "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/licenses/renhdrum")
install(FILES "${renhdrum_lib}" DESTINATION bin)
install(FILES ${renhdrum_notices} DESTINATION share/licenses/renhdrum)
