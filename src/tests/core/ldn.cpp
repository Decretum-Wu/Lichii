// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <mutex>
#include <thread>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "core/file_sys/control_metadata.h"
#include "core/hle/service/glue/glue_manager.h"
#include "core/hle/service/ldn/lan_discovery.h"
#include "core/internal_network/network_interface.h"
#include "tests/core/lobby_test_context.h"

using namespace std::chrono_literals;

namespace {

class TestLANDiscovery : public Service::LDN::LANDiscovery {
public:
    void SetConnectionTimeout(std::chrono::nanoseconds timeout) {
        connection_timeout = timeout;
    }

    std::chrono::nanoseconds GetConnectionTimeout() const {
        return connection_timeout;
    }

    bool WaitUntilConnecting() {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        do {
            {
                std::scoped_lock lock{packet_mutex};
                if (host_ip) {
                    // Connect has published its target and released this lock to wait for a reply.
                    return true;
                }
            }
            std::this_thread::sleep_for(1ms);
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
    }
};

} // namespace

TEST_CASE("LDN waits for the selected host's connection reply", "[core][ldn]") {
    using namespace Service::LDN;
    if (!Network::GetSelectedNetworkInterface()) {
        SKIP("LDN requires a host IPv4 interface");
    }

    TestLANDiscovery station;
    REQUIRE(station.Initialize([] {}).IsSuccess());
    REQUIRE(station.OpenStation().IsSuccess());

    NetworkInfo info{};
    info.network_id.session_id = {1, 2};
    info.ldn.node_count = 1;
    info.ldn.node_count_max = 8;
    info.ldn.nodes[0].ipv4_address = {1, 0, 168, 192};

    Network::LDNPacket reply{};
    reply.type = Network::LDNPacketType::SyncNetwork;
    reply.local_ip = {192, 168, 0, 1};
    reply.data.resize(sizeof(info));
    std::memcpy(reply.data.data(), &info, sizeof(info));

    // A scan result or unsolicited sync must not connect an idle station.
    station.ReceivePacket(reply);
    REQUIRE(station.GetState() == State::StationOpened);

    auto connecting = std::async(std::launch::async, [&] { return station.Connect(info, {}, 1); });
    REQUIRE(station.WaitUntilConnecting());

    auto unrelated = reply;
    unrelated.local_ip[3] = 2;
    station.ReceivePacket(unrelated);
    REQUIRE(connecting.wait_for(0ms) == std::future_status::timeout);

    auto stale = info;
    stale.network_id.session_id.low++;
    std::memcpy(unrelated.data.data(), &stale, sizeof(stale));
    unrelated.local_ip = reply.local_ip;
    station.ReceivePacket(unrelated);
    REQUIRE(connecting.wait_for(0ms) == std::future_status::timeout);

    unrelated.data.resize(1);
    station.ReceivePacket(unrelated);
    REQUIRE(connecting.wait_for(0ms) == std::future_status::timeout);

    station.ReceivePacket(reply);
    REQUIRE(connecting.wait_for(5s) == std::future_status::ready);
    REQUIRE(connecting.get().IsSuccess());
    REQUIRE(station.GetState() == State::StationConnected);
    REQUIRE(station.Finalize().IsSuccess());
}

TEST_CASE("LDN host validates join packets and does not allocate duplicate stations",
          "[core][ldn]") {
    using namespace Service::LDN;
    if (!Network::GetSelectedNetworkInterface()) {
        SKIP("LDN requires a host IPv4 interface");
    }

    LANDiscovery host;
    REQUIRE(host.Initialize([] {}).IsSuccess());
    REQUIRE(host.OpenAccessPoint().IsSuccess());
    NetworkConfig config{};
    config.node_count_max = 2;
    REQUIRE(host.CreateNetwork({}, {}, config).IsSuccess());

    NodeInfo node{};
    node.is_connected = 1;
    node.mac_address.raw[5] = 1;
    Network::LDNPacket request{};
    request.type = Network::LDNPacketType::Connect;
    request.local_ip = {192, 168, 0, 2};
    request.data.resize(sizeof(node));
    std::memcpy(request.data.data(), &node, sizeof(node));
    host.ReceivePacket(request);
    NetworkInfo info{};
    REQUIRE(host.GetNetworkInfo(info).IsSuccess());
    REQUIRE(info.ldn.node_count == 2);

    host.ReceivePacket(request);
    REQUIRE(host.GetNetworkInfo(info).IsSuccess());
    REQUIRE(info.ldn.node_count == 2);

    // A third console cannot enter a two-console network.
    request.local_ip[3] = 3;
    host.ReceivePacket(request);
    REQUIRE(host.GetNetworkInfo(info).IsSuccess());
    REQUIRE(info.ldn.node_count == 2);

    request.type = Network::LDNPacketType::Disconnect;
    request.data.resize(1);
    host.ReceivePacket(request);
    REQUIRE(host.GetNetworkInfo(info).IsSuccess());
    REQUIRE(info.ldn.node_count == 2);
    REQUIRE(host.Finalize().IsSuccess());
}

TEST_CASE("LDN reports a missing connection reply and ignores late replies", "[core][ldn]") {
    using namespace Service::LDN;
    if (!Network::GetSelectedNetworkInterface()) {
        SKIP("LDN requires a host IPv4 interface");
    }

    TestLANDiscovery station;
    REQUIRE(station.GetConnectionTimeout() == 5s);
    station.SetConnectionTimeout(25ms);
    REQUIRE(station.Initialize([] {}).IsSuccess());
    REQUIRE(station.OpenStation().IsSuccess());
    NetworkInfo info{};
    info.ldn.node_count = 1;
    info.ldn.nodes[0].ipv4_address = {1, 0, 168, 192};
    REQUIRE(station.Connect(info, {}, 1) == ResultAuthenticationTimeout);
    REQUIRE(station.GetState() == State::StationOpened);

    Network::LDNPacket reply{};
    reply.type = Network::LDNPacketType::SyncNetwork;
    reply.local_ip = {192, 168, 0, 1};
    reply.data.resize(sizeof(info));
    std::memcpy(reply.data.data(), &info, sizeof(info));
    station.ReceivePacket(reply);
    REQUIRE(station.GetState() == State::StationOpened);
    REQUIRE(station.Finalize().IsSuccess());
}

TEST_CASE("LDN replaces the default communication ID when creating a network", "[core][ldn]") {
    using namespace Service::LDN;
    if (!Network::GetSelectedNetworkInterface()) {
        SKIP("LDN requires a host IPv4 interface");
    }

    LANDiscovery host;
    REQUIRE(host.Initialize([] {}).IsSuccess());
    REQUIRE(host.OpenAccessPoint().IsSuccess());
    NetworkConfig config{};
    config.node_count_max = 2;
    config.intent_id.local_communication_id = ~u64{};
    config.intent_id.scene_id = 7;
    REQUIRE(host.CreateNetwork({}, {}, config).IsSuccess());

    NetworkInfo info{};
    REQUIRE(host.GetNetworkInfo(info).IsSuccess());
    CHECK(info.network_id.intent_id.local_communication_id == 0);
    CHECK(info.network_id.intent_id.scene_id == 7);
    REQUIRE(host.Finalize().IsSuccess());
}

TEST_CASE("LDN default scans match only the first communication ID for the calling title",
          "[core][ldn]") {
    using namespace Service::LDN;
    if (!Network::GetSelectedNetworkInterface()) {
        SKIP("LDN requires a host IPv4 interface");
    }

    constexpr u64 program_id = 0x0100000000001000;
    constexpr u64 primary = 0x0100000000002000;
    constexpr u64 secondary = 0x0100000000003000;
    Service::Glue::ARPManager arp;
    CHECK(arp.GetDefaultLocalCommunicationId(program_id) == 0);
    FileSys::RawNACP control{};
    control.local_communication[0] = primary;
    control.local_communication[1] = secondary;
    std::vector<u8> bytes(sizeof(control));
    std::memcpy(bytes.data(), &control, sizeof(control));
    REQUIRE(arp.Register(program_id, {}, std::move(bytes)).IsSuccess());

    LANDiscovery station;
    const auto default_id = arp.GetDefaultLocalCommunicationId(program_id);
    REQUIRE(default_id == primary);
    REQUIRE(station.Initialize([] {}, {}, default_id).IsSuccess());
    REQUIRE(station.OpenStation().IsSuccess());

    const auto advertise = [&](u8 index, u64 id, u16 scene) {
        NetworkInfo info{};
        info.common.bssid.raw[5] = index;
        info.common.network_type = PackedNetworkType::Ldn;
        info.network_id.intent_id.local_communication_id = id;
        info.network_id.intent_id.scene_id = scene;
        Network::LDNPacket reply{};
        reply.type = Network::LDNPacketType::ScanResp;
        reply.data.resize(sizeof(info));
        std::memcpy(reply.data.data(), &info, sizeof(info));
        station.ReceivePacket(reply);
    };

    ScanFilter filter{};
    filter.flag = ScanFilterFlag::IntentId;
    filter.network_id.intent_id.local_communication_id = ~u64{};
    filter.network_id.intent_id.scene_id = 1;
    std::array<NetworkInfo, 3> results{};
    s16 count{};
    {
        std::jthread hosts{[&](std::stop_token stop) {
            while (!stop.stop_requested()) {
                advertise(1, primary, 1);
                advertise(2, secondary, 1);
                advertise(3, primary, 2);
                std::this_thread::sleep_for(50ms);
            }
        }};
        REQUIRE(station.Scan(results, count, filter).IsSuccess());
    }
    REQUIRE(count == 1);
    CHECK(results[0].network_id.intent_id.local_communication_id == primary);
    CHECK(results[0].network_id.intent_id.scene_id == 1);
    REQUIRE(station.Finalize().IsSuccess());
}

TEST_CASE("An LDN scan missing title metadata uses one agreed ID from current lobby peers",
          "[core][ldn][lobby]") {
    using namespace Service::LDN;
    if (!Network::GetSelectedNetworkInterface()) {
        SKIP("LDN requires a host IPv4 interface");
    }
    LobbyTestContext lobby;
    const auto roster = lobby.Start();
    LANDiscovery station;
    REQUIRE(station.Initialize([] {}, {}, 0, lobby.game.id).IsSuccess());
    REQUIRE(station.OpenStation().IsSuccess());
    const auto source = roster.peers.front().ip;
    const auto reply = [&](u8 index, u64 id, u16 scene, Network::IPv4Address sender) {
        NetworkInfo info{};
        info.common.bssid.raw[5] = index;
        info.common.network_type = PackedNetworkType::Ldn;
        info.network_id.intent_id.local_communication_id = id;
        info.network_id.intent_id.scene_id = scene;
        info.ldn.node_count = 1;
        std::ranges::reverse_copy(source, info.ldn.nodes[0].ipv4_address.begin());
        Network::LDNPacket packet{};
        packet.type = Network::LDNPacketType::ScanResp;
        packet.local_ip = sender;
        packet.data.resize(sizeof(info));
        std::memcpy(packet.data.data(), &info, sizeof(info));
        station.ReceivePacket(packet);
    };
    ScanFilter filter{};
    filter.flag = ScanFilterFlag::IntentId;
    filter.network_id.intent_id.local_communication_id = ~u64{};
    filter.network_id.intent_id.scene_id = 1;
    const auto scan = [&](bool conflict = false) {
        std::jthread responses{[&](std::stop_token stop) {
            while (!stop.stop_requested()) {
                reply(1, 999, 1, source);
                reply(2, 999, 2, source);
                reply(3, 999, 1, {});
                if (conflict)
                    reply(4, 777, 1, source);
                std::this_thread::sleep_for(20ms);
            }
        }};
        std::array<NetworkInfo, 4> results{};
        s16 count{};
        REQUIRE(station.Scan(results, count, filter).IsSuccess());
        if (count)
            CHECK(results.front().common.bssid.raw[5] == 1);
        return count;
    };
    CHECK(scan() == 1);
    CHECK(scan(true) == 0);
    filter.network_id.intent_id.local_communication_id = 888;
    CHECK(scan() == 0);
    filter.network_id.intent_id.local_communication_id = ~u64{};
    Network::GetRoomMember().lock()->Leave();
    std::array<NetworkInfo, 1> results{};
    s16 count{};
    CHECK(station.Scan(results, count, filter) == ResultConnectionFailed);
    CHECK(count == 0);
    CHECK(station.GetState() == State::Error);
    REQUIRE(station.CloseStation().IsSuccess());
    REQUIRE(station.OpenStation().IsSuccess());
    CHECK(scan() == 0);
    REQUIRE(station.Finalize().IsSuccess());
}

TEST_CASE("LDN distinguishes a lost room from an empty scan and recovers after rejoin",
          "[core][ldn][lobby]") {
    using namespace Service::LDN;
    if (!Network::GetSelectedNetworkInterface()) {
        SKIP("LDN requires a host IPv4 interface");
    }
    LobbyTestContext lobby;
    lobby.Start();
    const auto member = Network::GetRoomMember().lock();
    const auto port = member->GetRoomInformationSnapshot().port;
    LANDiscovery station;
    REQUIRE(station.Initialize([] {}, {}, 123, lobby.game.id).IsSuccess());
    REQUIRE(station.OpenStation().IsSuccess());
    std::array<NetworkInfo, 1> results{};
    s16 count{};
    std::jthread leave{[&] {
        std::this_thread::sleep_for(100ms);
        member->Leave();
    }};
    CHECK(station.Scan(results, count, {}) == ResultConnectionFailed);
    CHECK(count == 0);
    leave.join();
    CHECK(station.GetState() == State::Error);
    CHECK(station.Scan(results, count, {}) == ResultConnectionFailed);
    member->Join("Host", "127.0.0.1", port);
    for (int i = 0; i < 500 && station.GetState() != State::Initialized; ++i)
        std::this_thread::sleep_for(10ms);
    REQUIRE(member->GetENetIdentity());
    REQUIRE(station.GetState() == State::Initialized);
    REQUIRE(station.OpenStation().IsSuccess());
    CHECK(station.Scan(results, count, {}).IsSuccess());
    CHECK(station.Scan(results, count, {}).IsSuccess());
    CHECK(count == 0);
    REQUIRE(station.Finalize().IsSuccess());
}

TEST_CASE("Losing an admitted room interrupts the LDN handshake and discards host state",
          "[core][ldn][lobby]") {
    using namespace Service::LDN;
    if (!Network::GetSelectedNetworkInterface()) {
        SKIP("LDN requires a host IPv4 interface");
    }
    LobbyTestContext lobby;
    const auto roster = lobby.Start();
    auto member = Network::GetRoomMember().lock();
    const auto port = member->GetRoomInformationSnapshot().port;
    std::atomic<int> notifications{};
    TestLANDiscovery discovery;
    REQUIRE(discovery.Initialize([&] { ++notifications; }, {}, 123, lobby.game.id).IsSuccess());
    REQUIRE(discovery.OpenStation().IsSuccess());
    NetworkInfo info{};
    info.ldn.node_count = 1;
    std::ranges::reverse_copy(roster.peers.front().ip, info.ldn.nodes[0].ipv4_address.begin());
    auto connecting = std::async(std::launch::async, [&] { return discovery.Connect(info, {}, 1); });
    REQUIRE(discovery.WaitUntilConnecting());
    member->Leave();
    REQUIRE(connecting.wait_for(500ms) == std::future_status::ready);
    CHECK(connecting.get() == ResultConnectionFailed);
    CHECK(discovery.GetState() == State::Error);
    CHECK(discovery.GetDisconnectReason() == DisconnectReason::SignalLost);
    CHECK(notifications == 1);

    member->Join("Host", "127.0.0.1", port);
    for (int i = 0; i < 500 && discovery.GetState() != State::Initialized; ++i)
        std::this_thread::sleep_for(10ms);
    REQUIRE(discovery.GetState() == State::Initialized);
    REQUIRE(discovery.OpenAccessPoint().IsSuccess());
    NetworkConfig config{};
    config.node_count_max = 2;
    REQUIRE(discovery.CreateNetwork({}, {}, config).IsSuccess());
    REQUIRE(discovery.GetNetworkInfo(info).IsSuccess());
    member->Leave();
    CHECK(discovery.GetNetworkInfo(info) == ResultBadState);
    CHECK(discovery.GetState() == State::Error);
    REQUIRE(discovery.Finalize().IsSuccess());
    CHECK(discovery.GetState() == State::None);
}

TEST_CASE("LDN creates fresh identities for recreated networks and separate hosts", "[core][ldn]") {
    using namespace Service::LDN;
    if (!Network::GetSelectedNetworkInterface()) {
        SKIP("LDN requires a host IPv4 interface");
    }

    LANDiscovery host;
    LANDiscovery other_host;
    REQUIRE(host.Initialize([] {}).IsSuccess());
    REQUIRE(other_host.Initialize([] {}).IsSuccess());
    REQUIRE(host.OpenAccessPoint().IsSuccess());
    REQUIRE(other_host.OpenAccessPoint().IsSuccess());
    NetworkConfig config{};
    config.node_count_max = 2;
    REQUIRE(host.CreateNetwork({}, {}, config).IsSuccess());
    NetworkInfo first{};
    REQUIRE(host.GetNetworkInfo(first).IsSuccess());

    REQUIRE(host.DestroyNetwork().IsSuccess());
    REQUIRE(host.CreateNetwork({}, {}, config).IsSuccess());
    NetworkInfo recreated{};
    REQUIRE(host.GetNetworkInfo(recreated).IsSuccess());
    REQUIRE(recreated.network_id.session_id != first.network_id.session_id);

    REQUIRE(other_host.CreateNetwork({}, {}, config).IsSuccess());
    NetworkInfo other{};
    REQUIRE(other_host.GetNetworkInfo(other).IsSuccess());
    REQUIRE(other.network_id.session_id != first.network_id.session_id);
    REQUIRE(other.network_id.session_id != recreated.network_id.session_id);
    REQUIRE(host.Finalize().IsSuccess());
    REQUIRE(other_host.Finalize().IsSuccess());
}
