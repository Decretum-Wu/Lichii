// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <string_view>

namespace FriendPlay {

inline constexpr std::size_t MaxAvatarBytes = 64 * 1024;

[[nodiscard]] bool IsValidAvatar(std::string_view png);

} // namespace FriendPlay
