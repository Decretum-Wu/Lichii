// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <cstring>
#include <future>
#include <optional>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/hle/service/ldn/lan_discovery.h"
#include "core/hle/service/ldn/user_local_communication_service.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/sockets/sfdnsres.h"
#include "core/hle/service/ssl/ssl_backend.h"
#include "core/internal_network/local_redirect.h"
#include "core/internal_network/loopback.h"
#include "core/internal_network/sockets.h"
#include "tests/audio_core/sysmix_test_context.h"

namespace {
namespace Redirect = Network::LocalRedirect;

struct BlockedGame {
    const bool previous = Settings::values.block_game_network.GetValue();
    BlockedGame() {
        Settings::values.block_game_network.SetValue(true);
        Redirect::Configure();
    }
    ~BlockedGame() {
        Settings::values.block_game_network.SetValue(previous);
        Redirect::Configure();
    }
};
} // namespace

TEST_CASE("A blocked game has no host redirect, including across setting changes", "[network]") {
    auto& settings = Settings::values;
    CHECK_FALSE(settings.block_game_network.GetDefault());
    const auto server = settings.online_redirect_server.GetValue();
    const auto hosts = settings.online_redirect_hosts.GetValue();
    const auto enabled = settings.online_service_redirect.GetValue();
    SCOPE_EXIT {
        settings.online_redirect_server.SetValue(server);
        settings.online_redirect_hosts.SetValue(hosts);
        settings.online_service_redirect.SetValue(enabled);
        Redirect::Configure();
    };
    settings.online_service_redirect.SetValue(true);
    settings.online_redirect_hosts.SetValue("game.example");
    settings.online_redirect_server.SetValue("192.0.2.1:8443");
    const Network::SockAddrIn local{Network::Domain::INET, {127, 0, 0, 1}, 443};
    BlockedGame game;
    settings.block_game_network.SetValue(false);
    REQUIRE(Redirect::Isolated());
    CHECK_FALSE(Redirect::OnlinePlayAllowed());
    CHECK_FALSE(Redirect::Matches("game.example"));
    CHECK(Redirect::ConnectTarget(local).portno == 443);
    for (const auto& host :
         {"game.example", "example.org", "192.0.2.1", "2001:db8::1", "::ffff:192.0.2.1"}) {
        for (const auto family : {Network::Domain::INET, Network::Domain::INET6}) {
            CAPTURE(host, family);
            const auto result = Network::GetAddressInfo(host, "https", family);
            CHECK(std::get<Network::GetAddrInfoError>(result) == Network::GetAddrInfoError::AGAIN);
        }
    }
    for (const auto family : {Network::Domain::INET, Network::Domain::INET6}) {
        const auto result = Network::GetAddressInfo("localhost", "443", family);
        const auto& addresses = std::get<std::vector<Network::AddrInfo>>(result);
        REQUIRE_FALSE(addresses.empty());
        CHECK(Redirect::IsLoopback(addresses.front().addr));
        CHECK(addresses.front().addr.portno == 443);
    }
    Redirect::Configure();
    CHECK_FALSE(Redirect::Isolated());
    CHECK(Redirect::Matches("game.example"));
    CHECK(Redirect::ConnectTarget(local).portno == 8443);
}

TEST_CASE("Private loopback distinguishes IPv6 from mapped IPv4", "[network]") {
    using namespace Network;
    LoopbackNetwork game;
    auto server = game.Open([] {});
    auto server6 = game.Open([] {});
    auto client = game.Open([] {});
    constexpr SockAddrIn local{Domain::INET, {127, 0, 0, 1}, 6701};
    constexpr SockAddrIn mapped{.family = Domain::INET6,
                                .portno = 6701,
                                .ip6 = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 127, 0, 0, 1}};
    auto outside = mapped;
    outside.ip6[12] = 192;
    REQUIRE(server->Initialize(Domain::INET, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
    REQUIRE(server->Bind(local) == Errno::SUCCESS);
    REQUIRE(server->Listen(1) == Errno::SUCCESS);
    REQUIRE(server6->Initialize(Domain::INET6, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
    REQUIRE(server6->Bind({.family = Domain::INET6, .portno = 6701}) == Errno::SUCCESS);
    REQUIRE(server6->Listen(1) == Errno::SUCCESS);
    REQUIRE(client->Initialize(Domain::INET6, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
    CHECK(client->Connect(mapped) == Errno::NETUNREACH);
    REQUIRE(client->SetIpv6Option(Ipv6Option::V6Only, 0) == Errno::SUCCESS);
    CHECK(client->Connect(outside) == Errno::NETUNREACH);
    REQUIRE(client->Connect(mapped) == Errno::SUCCESS);
    CHECK(client->GetSockName().first.ip6 == mapped.ip6);
    REQUIRE(server->SetNonBlock(true) == Errno::SUCCESS);
    auto [connection, error] = server->Accept();
    REQUIRE(error == Errno::SUCCESS);
    CHECK(connection.sockaddr_in.ip == local.ip);
    CHECK(connection.sockaddr_in.family == Domain::INET);
    CHECK_FALSE(client->IsOpened());
}

TEST_CASE("The game's private datagrams cannot cross into another network", "[network]") {
    using namespace Network;
    LoopbackNetwork game;
    LoopbackNetwork other;
    auto source = game.Open([] {});
    auto destination = game.Open([] {});
    auto unrelated = other.Open([] {});
    constexpr SockAddrIn local{Domain::INET, {127, 0, 0, 1}, 6701};
    for (const auto& socket : {source, destination, unrelated}) {
        REQUIRE(socket->Initialize(Domain::INET, Type::DGRAM, Protocol::UDP) == Errno::SUCCESS);
    }
    REQUIRE(destination->Bind(local) == Errno::SUCCESS);
    REQUIRE(unrelated->Bind(local) == Errno::SUCCESS);
    const std::array<u8, 3> sent{7, 17, 27};
    CHECK(source->SendTo(0, sent, &local).first == 3);
    CHECK(source->GetSockName().first.ip == local.ip);
    std::array<u8, 3> received{};
    CHECK(unrelated->Recv(FLAG_MSG_DONTWAIT, received).second == Errno::AGAIN);
    CHECK(destination->Recv(0, received).first == 3);
    CHECK(sent == received);
    REQUIRE(source->Connect(local) == Errno::SUCCESS);
    constexpr SockAddrIn outside{Domain::INET, {192, 0, 2, 1}, 6701};
    CHECK(source->SendTo(0, sent, &outside).second == Errno::NETUNREACH);
    CHECK(source->Send(sent, 0).first == 3);
    CHECK(destination->Recv(0, received).first == 3);
}

TEST_CASE("A blocked game cannot reach a real host listener, even on localhost", "[network]") {
    using namespace Network;
    BlockedGame game;
    NetworkInstance instance;
    Socket host;
    REQUIRE(host.Initialize(Domain::INET, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
    REQUIRE(host.Bind({Domain::INET, {127, 0, 0, 1}, 0}) == Errno::SUCCESS);
    REQUIRE(host.Listen(1) == Errno::SUCCESS);
    const auto [address, error] = host.GetSockName();
    REQUIRE(error == Errno::SUCCESS);
    REQUIRE(address.portno != 0);
    LoopbackNetwork sockets;
    auto guest = sockets.Open([] {});
    REQUIRE(guest->Initialize(Domain::INET, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
    CHECK(guest->Connect(address) == Errno::CONNREFUSED);
    Socket app;
    REQUIRE(app.Initialize(Domain::INET, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
    REQUIRE(app.Connect(address) == Errno::SUCCESS);
    CHECK(host.Accept().second == Errno::SUCCESS);
}

TEST_CASE("Closing a private stream wakes readers and writers", "[network]") {
    using namespace Network;
    LoopbackNetwork network;
    auto listener = network.Open([] {});
    auto client = network.Open([] {});
    for (const auto& socket : {listener, client}) {
        REQUIRE(socket->Initialize(Domain::INET, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
    }
    REQUIRE(listener->Listen(1) == Errno::SUCCESS);
    REQUIRE(client->Connect(listener->GetSockName().first) == Errno::SUCCESS);
    auto [accepted, error] = listener->Accept();
    REQUIRE(error == Errno::SUCCESS);
    std::array<u8, 1> data{};
    REQUIRE(client->SetRcvTimeo(1) == Errno::SUCCESS);
    CHECK(client->Recv(0, data).second == Errno::AGAIN);
    REQUIRE(accepted.socket->Close() == Errno::SUCCESS);
    accepted.socket.reset();
    CHECK(client->EmulatedPoll(PollEvents::RdNorm) == PollEvents::RdNorm);
    CHECK(client->EmulatedPoll(PollEvents::Out) == PollEvents::Out);
    CHECK(client->Recv(0, data).first == 0);
    CHECK(client->Send(data, 0).second == Errno::PIPE);
}

TEST_CASE("Private stream readiness follows available bytes and listener timeouts", "[network]") {
    using namespace Network;
    LoopbackNetwork network;
    auto listener = network.Open([] {});
    auto client = network.Open([] {});
    for (const auto& socket : {listener, client}) {
        REQUIRE(socket->Initialize(Domain::INET, Type::STREAM, Protocol::TCP) == Errno::SUCCESS);
    }
    REQUIRE(listener->SetRcvTimeo(10) == Errno::SUCCESS);
    REQUIRE(listener->SetSndTimeo(10) == Errno::SUCCESS);
    REQUIRE(listener->Listen(1) == Errno::SUCCESS);
    REQUIRE(client->Connect(listener->GetSockName().first) == Errno::SUCCESS);
    auto [accepted, error] = listener->Accept();
    REQUIRE(error == Errno::SUCCESS);
    auto& server = *accepted.socket;
    constexpr size_t chunk = 256 * 1024;
    std::vector<u8> data(4 * chunk);
    SECTION("stream writes can use a partially full buffer") {
        REQUIRE(server.Send(std::span{data}.first(3 * chunk), 0).first == 3 * chunk);
        const bool non_blocking = GENERATE(false, true);
        REQUIRE(server.SetNonBlock(non_blocking) == Errno::SUCCESS);
        const int flags = non_blocking ? 0 : FLAG_MSG_DONTWAIT;
        REQUIRE(server.EmulatedPoll(PollEvents::Out) == PollEvents::Out);
        REQUIRE(server.Send(std::span{data}.first(2 * chunk), flags).first == chunk);
        CHECK(server.EmulatedPoll(PollEvents::Out) == PollEvents{});
        CHECK(server.Send(data, flags).second == Errno::AGAIN);
        REQUIRE(client->Recv(0, std::span{data}.first(17)).first == 17);
        CHECK(server.EmulatedPoll(PollEvents::Out) == PollEvents::Out);
        CHECK(server.Send(data, flags).first == 17);
    }
    SECTION("a blocking write waits for the reader to make room") {
        REQUIRE(server.SetSndTimeo(2000) == Errno::SUCCESS);
        REQUIRE(server.Send(std::span{data}.first(3 * chunk), 0).first == 3 * chunk);
        auto write = std::async(std::launch::async,
                                [&] { return server.Send(std::span{data}.first(2 * chunk), 0); });
        CHECK(write.wait_for(std::chrono::milliseconds{50}) == std::future_status::timeout);
        std::vector<u8> read(chunk);
        REQUIRE(client->Recv(0, read).first == chunk);
        CHECK(write.get().first == 2 * chunk);
    }
    SECTION("a write larger than the queue makes progress before timing out") {
        REQUIRE(server.Send(std::span{data}.first(17), 0).first == 17);
        data.resize(8 * chunk);
        CHECK(server.Send(data, 0).first == 4 * chunk - 17);
        CHECK(server.EmulatedPoll(PollEvents::Out) == PollEvents{});
    }
    SECTION("a blocking write can span more than one full queue") {
        REQUIRE(server.SetSndTimeo(2000) == Errno::SUCCESS);
        REQUIRE(client->SetRcvTimeo(2000) == Errno::SUCCESS);
        data.resize(8 * chunk);
        auto write = std::async(std::launch::async, [&] { return server.Send(data, 0); });
        std::vector<u8> read(4 * chunk);
        REQUIRE(client->Recv(0, read).first == 4 * chunk);
        REQUIRE(write.get().first == 8 * chunk);
        CHECK(client->Recv(0, read).first == 4 * chunk);
    }
    SECTION("the accepted socket inherits timeouts in both directions") {
        const bool send = GENERATE(false, true);
        if (send) {
            REQUIRE(server.Send(data, 0).first == static_cast<s32>(data.size()));
        }
        auto result = std::async(
            std::launch::async, [&] { return send ? server.Send(data, 0) : server.Recv(0, data); });
        if (result.wait_for(std::chrono::seconds{2}) == std::future_status::timeout) {
            client->Close();
        }
        CHECK(result.get().second == Errno::AGAIN);
    }
}

TEST_CASE("TLS cannot connect a blocked game's socket", "[network][ssl]") {
    BlockedGame game;
    Network::LoopbackNetwork sockets;
    auto socket = sockets.Open([] {});
    REQUIRE(socket->Initialize(Network::Domain::INET, Network::Type::STREAM,
                               Network::Protocol::TCP) == Network::Errno::SUCCESS);
    CHECK(socket->Connect({Network::Domain::INET, {192, 0, 2, 1}, 443}) ==
          Network::Errno::NETUNREACH);
    CHECK(socket->Connect({Network::Domain::INET, {127, 0, 0, 1}, 443}) ==
          Network::Errno::CONNREFUSED);
    std::unique_ptr<Service::SSL::SSLConnectionBackend> tls;
    if (Service::SSL::CreateSSLConnectionBackend(&tls).IsError()) {
        SKIP("SSL backend unavailable");
    }
    tls->SetSocket(socket);
    REQUIRE(tls->SetHostName("game.example").IsSuccess());
    CHECK(tls->DoHandshake({}).IsError());
    CHECK_FALSE(socket->IsOpened());
}

TEST_CASE("Offline resolver and local wireless fail before host I/O", "[network][ipc]") {
    BlockedGame game;
    SysmixTests::Context context;
    auto& kernel = context.system.Kernel();
    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(context.system, &client, &*context.process)
                .IsSuccess());
    SCOPE_EXIT {
        context.process->UnregisterThread(kernel, &client);
        context.process->Close(kernel);
        kernel.UnregisterKernelObject(&client);
    };
    std::optional<std::jthread> server_thread;
    Service::ServerManager server{context.system};
    server_thread.emplace(
        kernel.RunOnHostCoreProcess("offline-ipc", [&] { server.LoopProcess(); }));
    auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);
    const auto call = [&](Service::ServiceFrameworkBase& service, u32 command) {
        constexpr char host[] = "game.example";
        std::memcpy(context.backing, host, sizeof(host));
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.enable_handle_descriptor.Assign(1);
        header.num_buf_a_descriptors.Assign(1);
        header.data_size.Assign(9);
        std::memcpy(words.data(), &header, sizeof(header));
        IPC::HandleDescriptorHeader handles{};
        handles.send_current_pid.Assign(1);
        std::memcpy(words.data() + 2, &handles, sizeof(handles));
        IPC::BufferDescriptorABW input{};
        input.size_bits_0_31 = sizeof(host);
        input.address_bits_0_31 = SysmixTests::Context::Base;
        std::memcpy(words.data() + 5, &input, sizeof(input));
        words[8] = 0x49434653;
        words[10] = command;
        Service::HLERequestContext request{kernel, context.Memory(), nullptr, &client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        service.InvokeRequest(request);
        const auto* reply = request.CommandBuffer();
        REQUIRE(reply[4] == 0x4f434653);
        return std::array<u32, 4>{reply[6], reply[8], reply[9], reply[10]};
    };
    Service::Sockets::SFDNSRES resolver{context.system};
    constexpr u32 try_again = 2;
    CHECK(call(resolver, 2) == std::array<u32, 4>{0, try_again, 0, 0});
    CHECK(call(resolver, 10) == std::array<u32, 4>{0, 0, try_again, 0});
    CHECK(call(resolver, 6) == std::array<u32, 4>{0, 0, try_again, 0});
    CHECK(call(resolver, 12) == std::array<u32, 4>{0, 0, try_again, try_again});
    using namespace Service::LDN;
    IUserLocalCommunicationService ldn{context.system};
    CHECK(call(ldn, 400)[0] == ResultAirplaneModeEnabled.raw);
    CHECK(call(ldn, 402)[0] == ResultAirplaneModeEnabled.raw);
    CHECK(call(ldn, 2)[0] == ResultNoIpAddress.raw);
    LANDiscovery discovery;
    s16 count{};
    CHECK(discovery.Scan({}, count, {}) == ResultAirplaneModeEnabled);
}
