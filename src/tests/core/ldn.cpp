// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <catch2/catch_test_macros.hpp>

#include "common/common_funcs.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/ldn/direct_lan.h"
#include "core/hle/service/ldn/lan_discovery.h"
#include "core/hle/service/ldn/ldn_results.h"
#include "core/hle/service/ldn/user_local_communication_service.h"
#include "core/hle/service/server_manager.h"
#include "core/internal_network/network.h"
#include "core/internal_network/network_interface.h"
#include "core/internal_network/sockets.h"
#include "network/network.h"
#include "tests/audio_core/sysmix_test_context.h"

// windows.h, reached through the socket headers, defines SendMessage.
#undef SendMessage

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

TEST_CASE("LDN initialize honours airplane mode outside a room or LAN play", "[core][ldn]") {
    using namespace Service::LDN;
    if (!Network::GetSelectedNetworkInterface()) {
        SKIP("LDN requires a host IPv4 interface");
    }
    const bool previous_airplane = Settings::values.airplane_mode.GetValue();
    const bool previous_lan_play = Settings::values.lan_play.GetValue();
    Settings::values.lan_play.SetValue(false);

    Network::NetworkInstance network_instance;
    REQUIRE(Network::Init());
    const auto room = Network::GetRoom().lock();
    const auto member = Network::GetRoomMember().lock();
    REQUIRE(room);
    REQUIRE(member);

    SysmixTests::Context context;
    auto& kernel = context.system.Kernel();
    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(context.system, &client, &*context.process)
                .IsSuccess());
    std::optional<std::jthread> server_thread;
    Service::ServerManager server{context.system};
    server_thread.emplace(
        kernel.RunOnHostCoreProcess("ldn-airplane-test", [&] { server.LoopProcess(); }));
    auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);
    manager->ConvertToDomain();
    std::optional<IUserLocalCommunicationService> service;
    service.emplace(context.system);
    SCOPE_EXIT {
        service.reset();
        context.process->UnregisterThread(kernel, &client);
        context.process->Close(kernel);
        kernel.UnregisterKernelObject(&client);
        member->Leave();
        room->Destroy();
        Network::Shutdown();
        Settings::values.airplane_mode.SetValue(previous_airplane);
        Settings::values.lan_play.SetValue(previous_lan_play);
    };

    using Reply = std::array<u32, IPC::COMMAND_BUFFER_LENGTH>;
    const auto call = [&](u32 command) {
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.data_size.Assign(16);
        std::memcpy(words.data(), &header, sizeof(header));
        IPC::DomainMessageHeader domain{};
        domain.command.Assign(IPC::DomainMessageHeader::CommandType::SendMessage);
        domain.size.Assign(16);
        domain.object_id = 1;
        std::memcpy(words.data() + 4, &domain, sizeof(domain));
        words[8] = Common::MakeMagic('S', 'F', 'C', 'I');
        words[10] = command;

        Service::HLERequestContext request{kernel, context.Memory(), nullptr, &client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        service->InvokeRequest(request);
        REQUIRE(request.WriteToOutgoingCommandBuffer().IsSuccess());
        Reply reply{};
        std::copy_n(request.CommandBuffer(), reply.size(), reply.begin());
        const auto sfco = std::ranges::find(reply, Common::MakeMagic('S', 'F', 'C', 'O'));
        REQUIRE(sfco + 4 < reply.end());
        return std::array<u32, 2>{sfco[2], sfco[4]};
    };
    constexpr u32 GetState = 0;
    constexpr u32 Initialize = 400;
    constexpr u32 Finalize = 401;
    const auto state = [&] {
        const auto reply = call(GetState);
        REQUIRE(reply[0] == ResultSuccess.raw);
        return static_cast<State>(reply[1]);
    };

    Settings::values.airplane_mode.SetValue(true);
    CHECK(call(Initialize)[0] == ResultAirplaneModeEnabled.raw);
    CHECK(state() == State::Error);

    Settings::values.airplane_mode.SetValue(false);
    REQUIRE(call(Initialize)[0] == ResultSuccess.raw);
    CHECK(state() == State::Initialized);
    REQUIRE(call(Finalize)[0] == ResultSuccess.raw);

    const auto lan = Network::GetSelectedNetworkInterface();
    DirectLan probe{[](const Network::LDNPacket&) {}};
    const bool direct_lan = probe.Open(Network::TranslateIPv4(lan->ip_address),
                                       Network::TranslateIPv4(lan->subnet_mask));
    probe.Close();
    if (direct_lan) {
        Settings::values.lan_play.SetValue(true);
        Settings::values.airplane_mode.SetValue(true);
        REQUIRE(call(Initialize)[0] == ResultSuccess.raw);
        CHECK(state() == State::Initialized);
        REQUIRE(call(Finalize)[0] == ResultSuccess.raw);
        Settings::values.lan_play.SetValue(false);
    } else {
        WARN("LAN play cannot open its sockets here");
    }

    Network::Socket reserve;
    REQUIRE(reserve.Initialize(Network::Domain::INET, Network::Type::DGRAM,
                               Network::Protocol::UDP) == Network::Errno::SUCCESS);
    REQUIRE(reserve.Bind({Network::Domain::INET, {127, 0, 0, 1}, 0}) == Network::Errno::SUCCESS);
    const auto [reserved, reserve_error] = reserve.GetSockName();
    REQUIRE(reserve_error == Network::Errno::SUCCESS);
    REQUIRE(reserve.Close() == Network::Errno::SUCCESS);
    REQUIRE(room->Create("LDN airplane fixture", "", "127.0.0.1", reserved.portno, "fixture", 2));
    member->Join("Player", "127.0.0.1", reserved.portno, 0, {192, 168, 0, 1}, "fixture");
    for (unsigned i = 0; i < 400 && !member->IsConnected(); ++i) {
        std::this_thread::sleep_for(10ms);
    }
    REQUIRE(member->IsConnected());

    Settings::values.airplane_mode.SetValue(true);
    REQUIRE(call(Initialize)[0] == ResultSuccess.raw);
    CHECK(state() == State::Initialized);
    REQUIRE(call(Finalize)[0] == ResultSuccess.raw);
}
