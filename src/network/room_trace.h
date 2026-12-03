// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include "common/cityhash.h"

namespace Network::RoomTrace {

inline u64 Hash(const void* data, std::size_t size) {
    return Common::CityHash64(static_cast<const char*>(data), size);
}

} // namespace Network::RoomTrace
