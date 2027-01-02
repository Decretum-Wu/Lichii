// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <thread>
#include <catch2/catch_test_macros.hpp>

#include "core/internal_network/sockets.h"
#include "network/network.h"

struct LobbyTestContext {
    Network::NetworkInstance network_instance;
    Network::RoomMember guest;
    const Network::GameInfo game{"Fixture", 123, "1"};

    Network::LobbyRoster Start() {
        REQUIRE(Network::Init());
        const auto room = Network::GetRoom().lock();
        const auto host = Network::GetRoomMember().lock();
        Network::Socket reserve;
        REQUIRE(reserve.Initialize(Network::Domain::INET, Network::Type::DGRAM,
                                   Network::Protocol::UDP) == Network::Errno::SUCCESS);
        REQUIRE(reserve.Bind({Network::Domain::INET, {127, 0, 0, 1}, 0}) == Network::Errno::SUCCESS);
        const auto port = reserve.GetSockName().first.portno;
        REQUIRE(port != 0);
        REQUIRE(reserve.Close() == Network::Errno::SUCCESS);
        REQUIRE(room->Create("room", "", "127.0.0.1", port, "", 2, "Host", game));
        host->Join("Host", "127.0.0.1", port);
        guest.Join("Guest", "127.0.0.1", port);
        host->SendGameInfo(game);
        guest.SendGameInfo(game);
        for (int i = 0; i < 500; ++i) {
            const auto roster = Network::GetLobbyRoster(game.id);
            if (roster && roster->peers.size() == 1)
                return *roster;
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        FAIL("Lobby peers did not start the game");
        return {};
    }

    ~LobbyTestContext() {
        guest.Leave();
        Network::Shutdown();
    }
};
