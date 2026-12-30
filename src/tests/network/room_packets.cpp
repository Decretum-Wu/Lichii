// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "network/network.h"
#include "network/packet.h"
#include "network/room.h"
#include "network/room_enet.h"
#include "network/room_member.h"

namespace {

using namespace std::chrono_literals;
using Host = std::unique_ptr<ENetHost, decltype(&enet_host_destroy)>;

template <typename Func>
bool WaitUntil(Func&& func) {
    const auto end = std::chrono::steady_clock::now() + 10s;
    while (!func()) {
        if (std::chrono::steady_clock::now() > end) {
            return false;
        }
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

struct NetworkScope {
    NetworkScope() {
        REQUIRE(Network::Init());
    }
    ~NetworkScope() {
        Network::Shutdown();
    }
};

/// A host on a free port of this machine
Host LocalHost() {
    ENetAddress address{};
    REQUIRE(enet_address_set_host_ip(&address, "127.0.0.1") == 0);
    Host host{Network::CreateRoomHost(&address, 4), &enet_host_destroy};
    REQUIRE(host);
    return host;
}

void Send(ENetPeer* peer, const Network::Packet& packet) {
    ENetPacket* const enet_packet =
        enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
    REQUIRE(enet_packet);
    REQUIRE(enet_peer_send(peer, 0, enet_packet) == 0);
}

/// Runs the host until func holds
template <typename Func>
bool PumpUntil(ENetHost* host, Func&& func) {
    const auto end = std::chrono::steady_clock::now() + 10s;
    while (!func()) {
        if (std::chrono::steady_clock::now() > end) {
            return false;
        }
        ENetEvent event{};
        if (enet_host_service(host, &event, 5) > 0 && event.type == ENET_EVENT_TYPE_RECEIVE) {
            enet_packet_destroy(event.packet);
        }
    }
    return true;
}

Network::Packet JoinRequest(const std::string& nickname) {
    Network::Packet packet;
    packet.Write(static_cast<u8>(Network::IdJoinRequest));
    packet.Write(nickname);
    packet.Write(Network::NoPreferredIP);
    packet.Write(Network::network_version);
    packet.Write(std::string{});
    packet.Write(std::string{});
    return packet;
}

ENetPeer* Connect(ENetHost* client, u16 port) {
    ENetAddress address{};
    REQUIRE(enet_address_set_host_ip(&address, "127.0.0.1") == 0);
    address.port = port;
    auto* peer = enet_host_connect(client, &address, Network::RoomChannelCount, 0);
    REQUIRE(peer);
    REQUIRE(PumpUntil(client, [&] { return peer->state == ENET_PEER_STATE_CONNECTED; }));
    return peer;
}

u8 NextMessage(ENetHost* client) {
    const auto end = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < end) {
        ENetEvent event{};
        if (enet_host_service(client, &event, 5) > 0 && event.type == ENET_EVENT_TYPE_RECEIVE) {
            const u8 id = event.packet->dataLength ? event.packet->data[0] : 0;
            enet_packet_destroy(event.packet);
            return id;
        }
    }
    return 0;
}

Network::Packet ChatFromRoom(const std::string& message) {
    Network::Packet packet;
    packet.Write(static_cast<u8>(Network::IdChatMessage));
    packet.Write(std::string{"sender"});
    packet.Write(std::string{});
    packet.Write(message);
    return packet;
}

} // Anonymous namespace

TEST_CASE("Ordinary rooms still accept more than eight members", "[network][room]") {
    const NetworkScope network;
    const u16 port = LocalHost()->address.port;
    const auto room = Network::GetRoom().lock();
    REQUIRE(room->Create("room", "", "127.0.0.1", port, "", 16));
    std::vector<Host> clients;
    for (int i = 0; i < 12; ++i) {
        auto& client = clients.emplace_back(LocalHost());
        auto* peer = Connect(client.get(), port);
        Send(peer, JoinRequest("Player" + std::to_string(i)));
        REQUIRE(NextMessage(client.get()) == Network::IdRoomInformation);
        REQUIRE(NextMessage(client.get()) == Network::IdJoinSuccess);
    }
    CHECK(room->GetRoomMemberList().size() == 12);
}

TEST_CASE("A policy room binds the host first and tracks each guest by port, name and ID",
          "[network][room]") {
    std::atomic<int> roster{1};
    const NetworkScope network;
    const auto host = LocalHost();
    const auto guest = LocalHost();
    const u16 port = LocalHost()->address.port;
    const auto room = Network::GetRoom().lock();
    const Network::Room::MembershipPolicy policy{
        "Host",
        [&, guest_port = guest->address.port](u16 source, std::string_view nickname)
            -> std::optional<std::string> {
            const auto id = roster.load();
            if (source != guest_port || nickname != "Guest" || id == 0) {
                return std::nullopt;
            }
            return std::to_string(id);
        },
        [](std::string_view message) { return message == "hello"; }};
    REQUIRE_FALSE(room->Create("room", "", "", port, "", 2, "Host", {}, nullptr, {}, policy));
    REQUIRE(room->Create("room", "", "127.0.0.1", port, "", 2, "Host", {}, nullptr, {}, policy));
    auto* guest_peer = Connect(guest.get(), port);
    Send(guest_peer, JoinRequest("Guest"));
    REQUIRE(NextMessage(guest.get()) == Network::IdWrongPassword);

    auto* host_peer = Connect(host.get(), port);
    Send(host_peer, JoinRequest("Host"));
    REQUIRE(NextMessage(host.get()) == Network::IdRoomInformation);
    REQUIRE(NextMessage(host.get()) == Network::IdJoinSuccess);
    const auto other = LocalHost();
    auto* other_peer = Connect(other.get(), port);
    Network::Packet scan;
    scan.Write(static_cast<u8>(Network::IdLdnPacket))
        .Write(static_cast<u8>(Network::LDNPacketType::Scan))
        .Write(room->GetRoomMemberList().front().fake_ip)
        .Write(Network::IPv4Address{})
        .Write(true)
        .Write(std::vector<u8>{});
    Send(other_peer, scan);
    Send(other_peer, JoinRequest("Guest"));
    REQUIRE(NextMessage(other.get()) == Network::IdWrongPassword);
    Send(guest_peer, JoinRequest("Other"));
    REQUIRE(NextMessage(guest.get()) == Network::IdWrongPassword);
    Send(guest_peer, JoinRequest("Guest"));
    REQUIRE(NextMessage(guest.get()) == Network::IdRoomInformation);
    REQUIRE(NextMessage(guest.get()) == Network::IdJoinSuccess);
    REQUIRE(NextMessage(host.get()) == Network::IdStatusMessage);
    REQUIRE(NextMessage(host.get()) == Network::IdRoomInformation);

    const auto members = room->GetRoomMemberList();
    REQUIRE(members.size() == 2);
    Network::Packet blocked;
    blocked.Write(static_cast<u8>(Network::IdChatMessage)).Write("not allowed");
    Send(guest_peer, blocked);
    Network::Packet accepted;
    accepted.Write(static_cast<u8>(Network::IdChatMessage)).Write("hello");
    Send(guest_peer, accepted);
    enet_host_flush(guest.get());
    REQUIRE(NextMessage(host.get()) == Network::IdChatMessage);
    Send(host_peer, scan);
    enet_host_flush(host.get());
    REQUIRE(NextMessage(guest.get()) == Network::IdLdnPacket);
    Network::Packet response;
    response.Write(static_cast<u8>(Network::IdProxyPacket))
        .Write(static_cast<u8>(Network::Domain::INET))
        .Write(members[1].fake_ip)
        .Write(u16{1234})
        .Write(static_cast<u8>(Network::Domain::INET))
        .Write(members[0].fake_ip)
        .Write(u16{1234})
        .Write(static_cast<u8>(Network::Protocol::UDP))
        .Write(false)
        .Write(std::vector<u8>{1, 2});
    Send(guest_peer, scan);
    Send(guest_peer, response);
    enet_host_flush(guest.get());
    REQUIRE(NextMessage(host.get()) == Network::IdProxyPacket);

    Network::Packet ban;
    ban.Write(static_cast<u8>(Network::IdModBan)).Write("Guest");
    Send(host_peer, ban);
    REQUIRE(NextMessage(host.get()) == Network::IdModPermissionDenied);
    CHECK(room->GetBanList().second.empty());
    REQUIRE(room->GetRoomMemberList().size() == 2);

    SECTION("the member leaves") {
        roster = 0;
    }
    SECTION("the same port and name now belong to a different member") {
        roster = 2;
    }
    REQUIRE(WaitUntil([&] { return room->GetRoomMemberList().size() == 1; }));
    CHECK(room->GetRoomMemberList().front().nickname == "Host");
}

TEST_CASE("A room ignores packets without data", "[network][room]") {
    const NetworkScope network;
    const u16 port = LocalHost()->address.port;
    const auto room = Network::GetRoom().lock();
    REQUIRE(room->Create("room", "", "127.0.0.1", port, "", 4, "host", {}, nullptr, {}));

    const Host client{Network::CreateRoomHost(nullptr, 1), &enet_host_destroy};
    REQUIRE(client);
    ENetAddress address{};
    REQUIRE(enet_address_set_host_ip(&address, "127.0.0.1") == 0);
    address.port = port;
    ENetPeer* const peer = enet_host_connect(client.get(), &address, Network::RoomChannelCount, 0);
    REQUIRE(peer);
    REQUIRE(PumpUntil(client.get(), [&] { return peer->state == ENET_PEER_STATE_CONNECTED; }));

    // The packets are reliable and in order, so the room has read the empty one when it takes the
    // next
    Send(peer, {});
    Send(peer, JoinRequest("first"));
    CHECK(PumpUntil(client.get(), [&] { return room->GetRoomMemberList().size() == 1; }));
    Send(peer, {});
    CHECK(PumpUntil(client.get(), [&] { return enet_peer_has_outgoing_commands(peer) == 0; }));

    const auto member = Network::GetRoomMember().lock();
    member->Join("second", "127.0.0.1", port, 0, Network::NoPreferredIP, "", "");
    CHECK(WaitUntil([&] { return member->GetState() == Network::RoomMember::State::Joined; }));
    CHECK(room->GetRoomMemberList().size() == 2);
    member->Leave();
}

TEST_CASE("A room member ignores packets without data", "[network][room]") {
    const NetworkScope network;
    const Host host = LocalHost();
    std::atomic<bool> hosting{true};
    std::thread room{[&] {
        while (hosting) {
            ENetEvent event{};
            if (enet_host_service(host.get(), &event, 5) <= 0 ||
                event.type != ENET_EVENT_TYPE_RECEIVE) {
                continue;
            }
            const bool join =
                event.packet->dataLength != 0 && event.packet->data[0] == Network::IdJoinRequest;
            enet_packet_destroy(event.packet);
            if (join) {
                Network::Packet joined;
                joined.Write(static_cast<u8>(Network::IdJoinSuccess));
                joined.Write(Network::IPv4Address{192, 168, 0, 2});
                const auto send = [&](const Network::Packet& packet) {
                    enet_peer_send(event.peer, 0,
                                   enet_packet_create(packet.GetData(), packet.GetDataSize(),
                                                      ENET_PACKET_FLAG_RELIABLE));
                };
                send({});
                send(joined);
                send({});
                send(ChatFromRoom("still here"));
            }
        }
    }};

    const auto member = Network::GetRoomMember().lock();
    std::atomic<bool> chatted{};
    const auto handle = member->BindOnChatMessageReceived(
        [&](const Network::ChatEntry& chat) { chatted = chat.message == "still here"; });
    member->Join("player", "127.0.0.1", host->address.port, 0, Network::NoPreferredIP, "", "");
    CHECK(WaitUntil([&] { return chatted.load(); }));
    CHECK(member->GetState() == Network::RoomMember::State::Joined);
    member->Leave();
    member->Unbind(handle);
    hosting = false;
    room.join();
}
