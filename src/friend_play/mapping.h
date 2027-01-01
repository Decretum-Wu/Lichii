// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "friend_play/wire.h"

namespace FriendPlay {

struct Gateway {
    std::string local;
    std::string gateway;
};

class PortMapping {
public:
    PortMapping(Gateway route, std::uint16_t port);
    ~PortMapping();
    PortMapping(const PortMapping&) = delete;
    PortMapping& operator=(const PortMapping&) = delete;

    std::optional<Endpoint> Poll(bool acquire = true);

private:
    struct State;
    std::shared_ptr<State> state;
};

} // namespace FriendPlay
