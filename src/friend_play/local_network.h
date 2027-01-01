// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace FriendPlay {

struct LocalNetwork {
    std::string local;
    std::string gateway;
    std::uint32_t mask{};
    std::string ipv6;
    bool operator==(const LocalNetwork&) const = default;
    bool Contains(std::string_view ip) const;
};

LocalNetwork GetLocalNetwork();
bool IsGlobalUnicast(const std::string& ip);

} // namespace FriendPlay
