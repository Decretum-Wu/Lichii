// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "video_core/nvn_direct/nvn_direct.h"

#ifdef __cplusplus
extern "C" {
#endif

void emit_triangle(nvn_direct_shader* shader, int indirect);

#ifdef __cplusplus
}
#endif
