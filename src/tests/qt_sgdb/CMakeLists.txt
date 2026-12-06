# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(steamgriddb_tests
    steamgriddb.cpp
    ../../lichii/util/steamgriddb.cpp
)
target_link_libraries(steamgriddb_tests PRIVATE common Qt6::Test)
add_test(NAME steamgriddb COMMAND steamgriddb_tests)
