// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <deque>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <openssl/evp.h>
#include <openssl/ssl.h>

#include "friend_play/direct.h"
#include "friend_play/mapping.h"
#include "friend_play/transport.h"

namespace FriendPlay {

namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
using asio::awaitable;
using asio::ip::udp;
using boost::system::error_code;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr std::size_t ChunkSize = 1170;
constexpr std::size_t MaxQueue = 48;
constexpr auto Never = Clock::time_point::min();

auto Catch(error_code& ec) {
    return asio::redirect_error(asio::use_awaitable, ec);
}

awaitable<void> Sleep(Clock::duration time) {
    asio::steady_timer timer{co_await asio::this_coro::executor, time};
    error_code ec;
    co_await timer.async_wait(Catch(ec));
}

BOOST_NOINLINE std::optional<udp::endpoint> First(const error_code& ec,
                                                  const udp::resolver::results_type& found,
                                                  bool alternate) {
    if (ec || found.empty()) {
        return std::nullopt;
    }
    auto it = found.begin();
    if (alternate && found.size() > 1)
        ++it;
    return it->endpoint();
}

// LLVM 22.1.8 crashed while optimizing this coroutine in a Windows ThinLTO link.
#ifdef __clang__
[[clang::optnone]]
#endif
awaitable<std::optional<udp::endpoint>> Resolve(std::string host, u16 port,
                                                bool alternate = false) {
    udp::resolver resolver{co_await asio::this_coro::executor};
    error_code ec;
    const auto found =
        co_await resolver.async_resolve(udp::v4(), host, std::to_string(port), Catch(ec));
    co_return First(ec, found, alternate);
}

udp::endpoint ToUdp(const Endpoint& endpoint) {
    return {asio::ip::make_address(endpoint.ip), endpoint.port};
}

Endpoint FromUdp(const udp::endpoint& endpoint) {
    return {endpoint.address().to_string(), endpoint.port()};
}

void SendTo(udp::socket& socket, const Bytes& data, const udp::endpoint& to) {
    error_code ec;
    socket.send_to(asio::buffer(data), to, 0, ec);
}

using Receiver = std::function<void(View, const udp::endpoint&)>;

// Socket holds the udp::socket alive for as long as the loop runs.
template <typename Socket>
awaitable<void> Receive(std::shared_ptr<Socket> owner, Receiver handler) {
    std::array<u8, 2048> buffer;
    udp::endpoint from;
    while (owner->socket.is_open()) {
        error_code ec;
        const auto size =
            co_await owner->socket.async_receive_from(asio::buffer(buffer), from, Catch(ec));
        if (ec == asio::error::operation_aborted) {
            co_return;
        }
        if (ec) {
            // Windows reports an earlier send to a closed port here. The socket is still good.
            co_await Sleep(1ms);
            continue;
        }
        handler(View{buffer}.first(size), from);
    }
}

struct LocalSocket {
    udp::socket socket;
};

// A UDP socket that shares game traffic with STUN and TURN requests.
struct Datagram {
    struct Pending {
        asio::steady_timer done;
        udp::endpoint server;
        u16 method;
        Bytes key;
        std::optional<Stun::Message> reply;
    };

    udp::socket socket;
    std::map<Stun::Id, std::shared_ptr<Pending>> pending;

    awaitable<std::optional<Stun::Message>> Request(udp::endpoint server, u16 method,
                                                    Stun::Fields fields, Bytes key = {}) {
        const auto id = Stun::NewId();
        const auto raw = Stun::Encode(method, id, fields, key);
        const auto wait = std::make_shared<Pending>(asio::steady_timer{socket.get_executor()},
                                                    server, method, std::move(key));
        pending[id] = wait;
        for (const auto delay : {350ms, 700ms, 1400ms}) {
            if (!socket.is_open()) {
                break;
            }
            SendTo(socket, raw, server);
            wait->done.expires_after(delay);
            error_code ec;
            co_await wait->done.async_wait(Catch(ec));
            if (wait->reply) {
                break;
            }
        }
        pending.erase(id);
        co_return std::move(wait->reply);
    }

    bool TakeReply(View data, const udp::endpoint& from) {
        if (data.size() < 20) {
            return false;
        }
        Stun::Id id;
        std::ranges::copy(data.subspan(8, 12), id.begin());
        const auto it = pending.find(id);
        if (it == pending.end() || it->second->server != from) {
            return false;
        }
        auto& wait = *it->second;
        auto reply = Stun::Decode(data, wait.key);
        if (reply && (reply->kind == (wait.method | Stun::Success) ||
                      reply->kind == (wait.method | Stun::Failure))) {
            wait.reply = std::move(reply);
            wait.done.cancel();
        }
        return true;
    }
};

struct Allocation : Datagram {
    udp::endpoint server;
    std::string username;
    std::string credential;
    Bytes realm;
    Bytes nonce;
    Bytes key;
    std::optional<Endpoint> relay;
    std::optional<Endpoint> peer;
    Clock::time_point refresh_at = Never;
    Clock::time_point permit_at = Never;

    Allocation(udp::socket socket_, udp::endpoint server_, const TurnAccess& access)
        : Datagram{std::move(socket_), {}}, server{std::move(server_)}, username{access.username},
          credential{access.credential} {}

    Stun::Fields Auth() const {
        return {{Stun::Username, Bytes(username.begin(), username.end())},
                {Stun::Realm, realm},
                {Stun::Nonce, nonce}};
    }

    awaitable<std::optional<Stun::Message>> Command(u16 method, Stun::Fields fields) {
        for (int attempt = 0; attempt < 3; ++attempt) {
            auto all = key.empty() ? Stun::Fields{} : Auth();
            all.insert(all.end(), fields.begin(), fields.end());
            auto reply = co_await Request(server, method, std::move(all), key);
            if (!reply) {
                co_return std::nullopt;
            }
            if (reply->kind == (method | Stun::Success)) {
                co_return key.empty() ? std::nullopt : std::move(reply);
            }
            const auto& error = reply->fields[Stun::ErrorCode];
            const int code = error.size() >= 4 ? (error[2] & 7) * 100 + error[3] : 0;
            auto& new_realm = reply->fields[Stun::Realm];
            auto& new_nonce = reply->fields[Stun::Nonce];
            if (code != (key.empty() ? 401 : 438) || new_realm.empty() || new_nonce.empty()) {
                co_return std::nullopt;
            }
            realm = std::move(new_realm);
            nonce = std::move(new_nonce);
            const std::string secret =
                username + ':' + std::string(realm.begin(), realm.end()) + ':' + credential;
            key.resize(EVP_MAX_MD_SIZE);
            unsigned size{};
            EVP_Digest(secret.data(), secret.size(), key.data(), &size, EVP_md5(), nullptr);
            key.resize(size);
        }
        co_return std::nullopt;
    }

    // The fields have names because GCC 13 crashes on brace lists inside co_await.
    awaitable<bool> Maintain(std::optional<Endpoint> wanted) {
        if (Clock::now() >= refresh_at) {
            std::optional<Stun::Message> reply;
            if (relay) {
                Bytes time;
                PutBE(time, 600, 4);
                Stun::Fields fields{{Stun::Lifetime, std::move(time)}};
                reply = co_await Command(Stun::Refresh, std::move(fields));
            } else {
                Stun::Fields fields{{Stun::Transport, {17, 0, 0, 0}}};
                reply = co_await Command(Stun::Allocate, std::move(fields));
                if (reply) {
                    relay = Stun::DecodeAddress(reply->fields[Stun::RelayedAddress]);
                }
            }
            if (!reply || !relay) {
                co_return false;
            }
            const auto lifetime = GetBE(reply->fields[Stun::Lifetime]);
            if (lifetime == 0) {
                co_return false;
            }
            refresh_at = Clock::now() + std::chrono::seconds{std::min<u64>(300, lifetime / 2)};
        }
        if (wanted != peer || Clock::now() >= permit_at) {
            peer.reset();
            if (wanted) {
                Stun::Fields fields{{Stun::PeerAddress, Stun::EncodeAddress(*wanted)}};
                if (!co_await Command(Stun::Permit, std::move(fields))) {
                    co_return false;
                }
                peer = std::move(wanted);
                permit_at = Clock::now() + 180s;
            }
        }
        co_return true;
    }

    void SendData(const Bytes& frame) {
        if (peer) {
            SendTo(socket,
                   Stun::Encode(
                       Stun::Send, Stun::NewId(),
                       {{Stun::PeerAddress, Stun::EncodeAddress(*peer)}, {Stun::Payload, frame}}),
                   server);
        }
    }

    void Close() {
        if (relay && !key.empty() && socket.is_open()) {
            auto fields = Auth();
            fields.emplace_back(Stun::Lifetime, Bytes(4));
            SendTo(socket, Stun::Encode(Stun::Refresh, Stun::NewId(), fields, key), server);
        }
        error_code ec;
        socket.close(ec);
        for (auto& [id, wait] : pending) {
            wait->done.cancel();
        }
    }
};

// Authenticated round trips that decide whether a UDP route works in both directions.
struct RouteCheck {
    std::map<u64, Clock::time_point> sent;
    Clock::time_point confirmed = Never;
    Clock::time_point seen = Never;
    Clock::time_point next = Never;
    int count{};
    bool authenticated{};
    std::optional<int> ping;

    void Confirm(u64 token, Clock::time_point now) {
        const auto it = sent.find(token);
        if (it == sent.end()) {
            return;
        }
        ping = static_cast<int>(
            std::chrono::round<std::chrono::milliseconds>(now - it->second).count());
        confirmed = now;
        sent.erase(it);
    }

    bool Ready(Clock::time_point now) const {
        const auto oldest = std::min(confirmed, seen);
        return oldest != Never && now - oldest < 450ms;
    }

    std::optional<Bytes> Probe(Clock::time_point now, bool websocket = false) {
        // Never keep sending to an address that hasn't proven it belongs to the friend.
        if (now < next || (!websocket && !authenticated && count >= 12)) {
            return std::nullopt;
        }
        std::erase_if(sent, [now](const auto& probe) { return now - probe.second >= 3s; });
        const auto token = RandomBytes(8);
        sent[GetBE(token)] = now;
        next = now + (websocket                                           ? 1000ms
                      : count++ < 9 || (seen != Never && now - seen < 1s) ? 100ms
                                                                          : 3000ms);
        Bytes body{'?'};
        body.insert(body.end(), token.begin(), token.end());
        return body;
    }
};

using WebSocketStream = beast::websocket::stream<asio::ssl::stream<beast::tcp_stream>>;

struct WebSocketLink {
    WebSocketStream stream;
    std::deque<Bytes> queue;
    std::optional<Clock::time_point> writing;

    void Close() {
        error_code ec;
        beast::get_lowest_layer(stream).socket().close(ec);
    }
};

struct UdpRoute {
    std::optional<Endpoint> peer;
    RouteCheck check;
};

} // namespace

struct Transport::Impl {
    const Grant grant;
    const Service service;
    const Hooks hooks;
    const Key admission;

    asio::io_context io{1};
    asio::ssl::context tls{asio::ssl::context::tls_client};
    std::shared_ptr<LocalSocket> game;
    std::shared_ptr<Datagram> direct;
    std::shared_ptr<Datagram> direct6;
    std::shared_ptr<Allocation> turn;
    std::shared_ptr<WebSocketLink> socket;
    std::optional<Channel> channel;
    Link link;
    LocalNetwork network;
    DirectPaths paths;
    DirectRetry retry;
    std::optional<PortMapping> mapping;
    Clock::time_point opened_at = Never;
    Clock::time_point rescan = Never;
    Clock::time_point overlap_until = Never;
    std::optional<Endpoint> primary;
    std::string last_result;
    Route previous{};
    bool waiting_publication{};
    bool attempted{};
    bool port_varies{};
    bool address_found{};
    UdpRoute turn_route;
    RouteCheck ws_check;
    bool relay_busy{};
    std::optional<udp::endpoint> room; // The game's room socket on this PC
    std::map<u32, std::pair<Clock::time_point, std::array<Bytes, 2>>> fragments;
    Clock::time_point linked_at = Never;
    Clock::time_point next_hello = Never;
    Clock::time_point next_start = Never;
    u64 relay_sequence{};
    u32 message{};
    Handshake handshake;
    bool launched{};
    bool attached{};
    bool received_game{};
    bool failed{};

    std::mutex mutex; // Guards everything below, shared with the control thread
    Stats stats;
    Offers offers;
    std::array<Clock::time_point, 2> offer_retry{Never, Never};
    std::optional<TurnAccess> access;
    Clock::time_point access_until = Never;
    Clock::time_point access_renew = Never;
    bool linked{};
    bool readable{};
    std::atomic<bool> block_direct{};

    std::jthread thread;

    Impl(Grant grant_, Service service_, ssl_ctx_st* trusted, Hooks hooks_)
        : grant{std::move(grant_)}, service{std::move(service_)}, hooks{std::move(hooks_)},
          admission{ParseKey(grant.admission)} {
        SSL_CTX_set1_cert_store(tls.native_handle(), SSL_CTX_get_cert_store(trusted));
        SSL_CTX_set_min_proto_version(tls.native_handle(), TLS1_2_VERSION);
        const udp::endpoint loopback{asio::ip::address_v4::loopback(), 0};
        for (int attempt = 0;; ++attempt) {
            game = std::make_shared<LocalSocket>(udp::socket{io, loopback});
            if (!grant.room_port || hooks.reserve(game->socket.local_endpoint().port())) {
                break;
            }
            if (attempt == 31) {
                throw std::runtime_error("No fresh loopback port");
            }
        }
        if (grant.room_port) {
            room = udp::endpoint{asio::ip::address_v4::loopback(), grant.room_port};
        }
        thread = std::jthread{[this] { Run(); }};
    }

    void Stop() {
        asio::post(io, [this] {
            if (turn) {
                turn->Close();
            }
            if (socket) {
                socket->Close();
            }
            io.stop();
        });
    }

    ~Impl() {
        Stop();
        thread.join();
    }

    void Run() {
        const auto guard = asio::make_work_guard(io);
        try {
            io.run();
        } catch (const std::exception&) {
            Fail(EndReason::ServiceUnavailable);
        }
    }

    void Spawn(awaitable<void> task) {
        asio::co_spawn(io, std::move(task), [](std::exception_ptr error) {
            if (error) {
                std::rethrow_exception(error);
            }
        });
    }

    void Fail(EndReason reason) {
        if (!std::exchange(failed, true)) {
            hooks.failed(reason);
        }
    }

    void SetLink(Link next) {
        if (channel) {
            if (next.room_password != link.room_password || next.send_key != link.send_key ||
                next.receive_key != link.receive_key) {
                return Fail(EndReason::ServiceUnavailable);
            }
        } else {
            channel.emplace(ParseKey(next.send_key), ParseKey(next.receive_key));
            linked_at = Clock::now();
            {
                std::scoped_lock lock{mutex};
                linked = true;
            }
            Spawn(Receive(game,
                          [this](View data, const udp::endpoint& from) { FromGame(data, from); }));
            Spawn(Heartbeat());
            Spawn(KeepWebSocket());
            Spawn(KeepTurn());
            if (!grant.relay_only) {
                OpenDirect();
            }
        }
        const auto update = [](UdpRoute& route, const std::optional<Endpoint>& peer) {
            if (route.peer != peer) {
                route = {peer, {}};
            }
        };
        update(turn_route, next.turn);
        link = std::move(next);
        if (!grant.relay_only) {
            paths.Update(network, link.direct, link.candidates);
            if (primary && link.published == primary) {
                waiting_publication = false;
            }
        }
    }

    awaitable<std::optional<udp::endpoint>> Server(std::string host, u16 port) {
        if (service.test_udp) {
            co_return udp::endpoint{asio::ip::address_v4::loopback(), service.test_udp};
        }
        const bool alternate = port == 443 && host == "stun.cloudflare.com";
        co_return co_await Resolve(std::move(host), port, alternate);
    }

    std::shared_ptr<Datagram> Listen(const asio::ip::address& ip) {
        error_code ec;
        udp::socket fd{io};
        fd.open(ip.is_v4() ? udp::v4() : udp::v6(), ec);
        if (!ec && ip.is_v6())
            fd.set_option(asio::ip::v6_only(true), ec);
        if (!ec)
            fd.bind({ip, 0}, ec);
        if (ec)
            return {};
        auto receiver = std::make_shared<Datagram>(std::move(fd));
        Spawn(Receive(receiver, [this, receiver](View data, const udp::endpoint& from) {
            if ((receiver == direct || receiver == direct6) && !receiver->TakeReply(data, from)) {
                FromFriend(Route::Direct, data, FromUdp(from));
            }
        }));
        return receiver;
    }

    void OpenDirect() {
        opened_at = Clock::now();
        auto selected = service.test_interface.empty() && !service.test_udp ? GetLocalNetwork()
                                                                            : LocalNetwork{};
        auto ipv4 = Listen(service.test_interface.empty()
                               ? asio::ip::address_v4::any()
                               : asio::ip::make_address_v4(service.test_interface));
        error_code ec;
        if (network.ipv6 != selected.ipv6 || !direct6) {
            if (direct6)
                direct6->socket.close(ec);
            direct6 =
                selected.ipv6.empty() ? nullptr : Listen(asio::ip::make_address_v6(selected.ipv6));
        }
        network = std::move(selected);
        mapping.reset();
        if (direct)
            direct->socket.close(ec);
        direct = std::move(ipv4);
        if (direct && !network.gateway.empty() && !service.test_skip_mapping) {
            mapping.emplace(Gateway{network.local, network.gateway},
                            direct->socket.local_endpoint().port());
        }
        primary.reset();
        attempted = false;
        port_varies = false;
        waiting_publication = true;
        paths = {};
        {
            std::scoped_lock lock{mutex};
            offers.direct.reset();
            offers.local.reset();
            offers.ipv6.reset();
            offers.mapped.reset();
            if (direct && !network.local.empty() && !network.local.ends_with(".0") &&
                !network.local.ends_with(".255")) {
                offers.local = Endpoint{network.local, direct->socket.local_endpoint().port()};
            }
            if (direct6) {
                offers.ipv6 = FromUdp(direct6->socket.local_endpoint());
            }
        }
        Discover();
    }

    void Discover() {
        rescan = Clock::now() + 15s;
        address_found = false;
        if (direct) {
            Spawn(FindAddress(direct, 3478));
            if (!service.test_udp)
                Spawn(FindAddress(direct, 443));
        }
    }

    awaitable<void> FindAddress(std::shared_ptr<Datagram> sender, u16 port) {
        const auto server = co_await Server("stun.cloudflare.com", port);
        if (!server || sender != direct)
            co_return;
        const auto reply = co_await sender->Request(*server, Stun::Bind, {});
        if (!reply || sender != direct || reply->kind != (Stun::Bind | Stun::Success))
            co_return;
        const auto mapped = reply->fields.find(Stun::MappedAddress);
        if (mapped == reply->fields.end())
            co_return;
        if (const auto address = Stun::DecodeAddress(mapped->second)) {
            if (address_found) {
                if (primary != address)
                    port_varies = true;
                co_return;
            }
            address_found = true;
            primary = address;
            std::scoped_lock lock{mutex};
            offers.direct = address;
        }
    }

    void DropTurn() {
        if (turn) {
            turn->Close();
            turn.reset();
            turn_route.check = {};
            std::scoped_lock lock{mutex};
            offers.turn = std::optional<Endpoint>{};
        }
    }

    awaitable<void> KeepTurn() {
        while (true) {
            std::optional<TurnAccess> current;
            {
                std::scoped_lock lock{mutex};
                if (Clock::now() < access_until) {
                    current = access;
                }
            }
            if (turn && (!current || current->username != turn->username ||
                         current->credential != turn->credential)) {
                DropTurn();
            }
            if (current && !turn) {
                for (const u16 port : current->ports) {
                    const auto server = co_await Server("turn.cloudflare.com", port);
                    if (!server) {
                        continue;
                    }
                    const auto next = std::make_shared<Allocation>(
                        udp::socket{io, udp::endpoint{udp::v4(), 0}}, *server, *current);
                    // The loop must not own the allocation through its own handler.
                    Spawn(Receive(next,
                                  [this, raw = next.get()](View data, const udp::endpoint& from) {
                                      FromTurn(*raw, data, from);
                                  }));
                    if (co_await next->Maintain(std::nullopt)) {
                        turn = next;
                        std::scoped_lock lock{mutex};
                        offers.turn = next->relay;
                        break;
                    }
                    next->Close();
                }
                if (!turn) {
                    co_await Sleep(5s);
                }
            }
            if (const auto active = turn; active && !co_await active->Maintain(turn_route.peer)) {
                DropTurn();
                co_await Sleep(2s);
            }
            co_await Sleep(200ms);
        }
    }

    void FromTurn(Allocation& from_turn, View data, const udp::endpoint& from) {
        if (from != from_turn.server || from_turn.TakeReply(data, from)) {
            return;
        }
        auto packet = Stun::Decode(data);
        if (!packet || packet->kind != Stun::Data || !from_turn.peer) {
            return;
        }
        if (const auto peer = Stun::DecodeAddress(packet->fields[Stun::PeerAddress]);
            peer == from_turn.peer) {
            FromFriend(Route::Turn, packet->fields[Stun::Payload], *peer);
        }
    }

    awaitable<void> KeepWebSocket() {
        while (true) {
            const auto next = std::make_shared<WebSocketLink>(WebSocketStream{io, tls});
            try {
                co_await RunWebSocket(next);
            } catch (const std::exception&) {
                if (next->stream.reason().code == 1013) {
                    relay_busy = true;
                }
            }
            socket.reset();
            ws_check = {};
            next->Close();
            co_await Sleep(1s);
        }
    }

    awaitable<void> RunWebSocket(std::shared_ptr<WebSocketLink> next) {
        auto& stream = next->stream;
        auto& tcp = beast::get_lowest_layer(stream);
        asio::ip::tcp::resolver resolver{io};
        const auto found = co_await resolver.async_resolve(
            asio::ip::tcp::v4(), service.host, std::to_string(service.port), asio::use_awaitable);
        tcp.expires_after(5s);
        co_await tcp.async_connect(found, asio::use_awaitable);
        tcp.socket().set_option(asio::ip::tcp::no_delay{true});
        auto& secure = stream.next_layer();
        secure.set_verify_mode(asio::ssl::verify_peer);
        secure.set_verify_callback(asio::ssl::host_name_verification{service.host});
        if (service.host != "127.0.0.1" &&
            !SSL_set_tlsext_host_name(secure.native_handle(), service.host.c_str())) {
            co_return;
        }
        co_await secure.async_handshake(asio::ssl::stream_base::client, asio::use_awaitable);
        tcp.expires_never();
        stream.set_option(beast::websocket::stream_base::timeout{5s, 24s, true});
        stream.set_option(beast::websocket::stream_base::decorator{
            [this](beast::websocket::request_type& request) {
                request.set("Authorization", "Bearer " + grant.bearer);
                request.set("X-Party-ID", grant.party_id);
                request.set("X-Admission", grant.admission);
            }});
        stream.read_message_max(MaxFrame + 1);
        beast::websocket::response_type response;
        error_code ec;
        co_await stream.async_handshake(response, service.host, "/transport/ws", Catch(ec));
        if (ec) {
            if (response.result_int() == 503) {
                relay_busy = true;
            }
            co_return;
        }
        relay_busy = false;
        stream.binary(true);
        socket = next;
        {
            std::scoped_lock lock{mutex};
            ++stats.connections;
        }
        beast::flat_buffer buffer;
        while (true) {
            co_await stream.async_read(buffer, asio::use_awaitable);
            if (!stream.got_binary()) {
                co_return;
            }
            const auto data = buffer.cdata();
            FromFriend(Route::WebSocket, {static_cast<const u8*>(data.data()), data.size()}, {});
            buffer.consume(buffer.size());
        }
    }

    void Write(const std::shared_ptr<WebSocketLink>& to) {
        if (to->writing || to->queue.empty()) {
            return;
        }
        to->writing = Clock::now();
        to->stream.async_write(asio::buffer(to->queue.front()),
                               [this, to](error_code ec, std::size_t) {
                                   to->queue.pop_front();
                                   to->writing.reset();
                                   if (!ec) {
                                       Write(to);
                                   }
                               });
    }

    void SendWebSocket(const Bytes& frame) {
        if (!socket || socket->queue.size() >= MaxQueue) {
            return;
        }
        Bytes body(grant.party_id.begin(), grant.party_id.end());
        body.push_back(grant.room_port ? 0 : 1);
        PutBE(body, ++relay_sequence, 8);
        body.insert(body.end(), frame.begin(), frame.end());
        const auto tag = Hmac("SHA256", admission, body);
        body.insert(body.end(), tag.begin(), tag.end());
        socket->queue.push_back(std::move(body));
        Write(socket);
    }

    void SendDirect(const Endpoint& peer, View plain) {
        const auto to = ToUdp(peer);
        const auto& sender = to.address().is_v4() ? direct : direct6;
        if (sender && !block_direct)
            SendTo(sender->socket, channel->Seal(plain), to);
    }

    void SendTurn(const Bytes& frame) {
        if (turn && turn->peer == turn_route.peer)
            turn->SendData(frame);
    }

    Route Best(Clock::time_point now) const {
        if (paths.Best(now)) {
            return Route::Direct;
        }
        if (turn_route.check.Ready(now)) {
            return Route::Turn;
        }
        return socket ? Route::WebSocket : Route::None;
    }

    void Send(View plain) {
        const auto now = Clock::now();
        const auto route = Best(now);
        if (route == Route::None) {
            return;
        }
        const auto frame = channel->Seal(plain);
        if (const auto* path = paths.Best(now)) {
            const auto to = ToUdp(path->peer);
            const auto& sender = to.address().is_v4() ? direct : direct6;
            if (sender && !block_direct)
                SendTo(sender->socket, frame, to);
            if (previous == Route::Direct && now >= overlap_until)
                return;
        }
        if (turn_route.check.Ready(now))
            SendTurn(frame);
        else if (socket)
            SendWebSocket(frame);
    }

    bool PreparingTurnRenewal(Clock::time_point now) {
        if (!turn || !socket || paths.Best(now)) {
            return false;
        }
        std::scoped_lock lock{mutex};
        return access && now + 2s >= access_renew;
    }

    void RecordResult(Clock::time_point now) {
        if (!hooks.diagnostic)
            return;
        const auto* best = paths.Best(now);
        if (!grant.relay_only && !best && (!attempted || paths.Trying(now)))
            return;
        const std::string result = grant.relay_only       ? "relay_only"
                                   : best                 ? PathName(best->kind)
                                   : link.source_mismatch ? "source_mismatch"
                                   : !primary             ? "stun_unavailable"
                                   : !link.direct         ? "no_peer_address"
                                   : port_varies          ? "mapping_varies"
                                                          : "no_round_trip";
        if (result == last_result)
            return;
        last_result = result;
        std::string offered = primary ? "v4" : "";
        if (link.supports_candidates) {
            std::scoped_lock lock{mutex};
            if (offers.local)
                offered += ",lan";
            if (offers.ipv6)
                offered += ",v6";
            if (offers.mapped)
                offered += ",mapped";
        }
        if (offered.starts_with(','))
            offered.erase(0, 1);
        hooks.diagnostic("offered=" + (offered.empty() ? "none" : offered) +
                         " tried=" + paths.Tried() + " direct=" + result);
    }

    void CheckDirect(Clock::time_point now) {
        if (grant.relay_only) {
            RecordResult(now);
            return;
        }
        if (opened_at == Never) {
            return;
        }
        const auto best = Best(now);
        if (mapping) {
            auto offered = mapping->Poll(!retry.Idle());
            if (offered && primary && offered->ip != primary->ip)
                offered.reset();
            std::scoped_lock lock{mutex};
            offers.mapped = std::move(offered);
        }
        if (best == Route::Direct) {
            if (previous != Route::Direct)
                overlap_until = now + 300ms;
            retry.Connected();
        } else {
            if (previous == Route::Direct || (previous != Route::None && best == Route::None)) {
                retry.Lost(now);
                rescan = now;
                if (!service.test_udp && service.test_interface.empty() &&
                    network != GetLocalNetwork()) {
                    OpenDirect();
                }
            }
            if ((!waiting_publication || now - opened_at > 5s) &&
                (!link.probe_at || now >= *link.probe_at) &&
                (link.direct || !link.candidates.empty() || now - opened_at > 5s)) {
                const auto action = retry.Poll(now, link.synchronized && link.probe_at.has_value());
                if (action == DirectRetry::Action::Reopen) {
                    OpenDirect();
                } else if (action == DirectRetry::Action::Probe) {
                    attempted = true;
                    paths.Start(now);
                    if (now >= rescan)
                        Discover();
                }
            }
        }
        previous = best;
        paths.Tick(now, [this](const Endpoint& peer, View data) { SendDirect(peer, data); });
        RecordResult(now);
    }

    awaitable<void> Heartbeat() {
        asio::steady_timer timer{io};
        while (!failed) {
            const auto now = Clock::now();
            std::erase_if(fragments,
                          [now](const auto& entry) { return now - entry.second.first >= 500ms; });
            if (socket && socket->writing && now - *socket->writing > 500ms) {
                socket->Close();
            }
            const bool renewing = PreparingTurnRenewal(now);
            CheckDirect(now);
            if (turn_route.peer &&
                !(renewing && ws_check.confirmed != Never && now - ws_check.confirmed < 2s)) {
                if (const auto probe = turn_route.check.Probe(now)) {
                    SendTurn(channel->Seal(*probe));
                }
            }
            const auto route = Best(now);
            if (route == Route::WebSocket || renewing) {
                if (const auto probe = ws_check.Probe(now, true)) {
                    SendWebSocket(channel->Seal(*probe));
                }
            }
            // The room traffic can't start until both players read each other's frames.
            if (now >= next_hello) {
                next_hello = now + 250ms;
                if (const auto question = handshake.Ask()) {
                    Send(*question);
                }
            }
            if (handshake.Complete()) {
                // Give the better routes time to come up before the game starts on a slower one.
                const auto waited = now - linked_at;
                if (grant.room_port && (route == Route::Direct ||
                                        (route == Route::Turn && waited > 3s &&
                                         (grant.relay_only || !link.synchronized ||
                                          (attempted && !paths.Trying(now)) || waited > 7s)) ||
                                        (route == Route::WebSocket && waited > 8s))) {
                    Start();
                }
            } else {
                CheckSilence(now);
            }
            if (grant.room_port && launched && attached && !received_game && now >= next_start) {
                next_start = now + 250ms;
                Send(Bytes{'R'});
            }
            {
                std::scoped_lock lock{mutex};
                stats.route = handshake.Complete() ? route : Route::None;
                const auto& check = route == Route::Turn ? turn_route.check : ws_check;
                stats.ping_ms = stats.route == Route::Direct ? paths.Best(now)->ping
                                : stats.route != Route::None && check.confirmed != Never &&
                                        now - check.confirmed < 3s
                                    ? check.ping
                                    : std::nullopt;
            }
            auto deadline = now + 50ms;
            if (link.probe_at && *link.probe_at > now)
                deadline = std::min(deadline, *link.probe_at);
            timer.expires_at(deadline);
            error_code ec;
            co_await timer.async_wait(Catch(ec));
        }
    }

    void CheckSilence(Clock::time_point now) {
        u64 unreadable;
        {
            std::scoped_lock lock{mutex};
            unreadable = stats.unreadable;
        }
        if (!handshake.Heard() && unreadable >= 5 && now - linked_at > 3s) {
            Fail(EndReason::VersionMismatch);
        } else if (now - linked_at > 25s) {
            Fail(!handshake.Heard() && unreadable ? EndReason::VersionMismatch
                 : relay_busy                     ? EndReason::RelayBusy
                                                  : EndReason::FriendUnreachable);
        }
    }

    void Start() {
        if (!std::exchange(launched, true) && !grant.room_port) {
            hooks.launch({false, link.room_password, game->socket.local_endpoint().port()});
        }
    }

    void FromGame(View data, const udp::endpoint& from) {
        if (!launched || data.empty() || data.size() > MaxFrame) {
            return;
        }
        if (!room) {
            room = from;
        }
        if (from != *room) {
            return;
        }
        ++message;
        {
            std::scoped_lock lock{mutex};
            ++stats.sent;
        }
        for (std::size_t offset = 0; offset < data.size(); offset += ChunkSize) {
            const u8 part = data.size() <= ChunkSize ? 0 : (offset ? 2 : 1);
            const auto chunk = data.subspan(offset, std::min(ChunkSize, data.size() - offset));
            Bytes body{'D'};
            PutBE(body, message, 4);
            body.push_back(part);
            body.insert(body.end(), chunk.begin(), chunk.end());
            Send(body);
        }
    }

    void FromFriend(Route route, View frame, const Endpoint& from) {
        if (frame.size() > MaxFrame ||
            (route == Route::Direct && (grant.relay_only || block_direct)) ||
            (route == Route::Turn && from != turn_route.peer)) {
            return;
        }
        const auto [status, body] = channel->Open(frame);
        if (status != Channel::Status::Ok) {
            if (status == Channel::Status::Unreadable &&
                (route != Route::Direct || paths.Listed(from))) {
                std::scoped_lock lock{mutex};
                ++stats.unreadable;
            }
            return;
        }
        if (!handshake.Heard()) {
            std::scoped_lock lock{mutex};
            readable = true;
        }
        if (const auto answer = handshake.Receive(body)) {
            Send(*answer);
        }
        const auto now = Clock::now();
        const u8 type = body.front();
        if (route == Route::Direct) {
            paths.Authenticated(from, body, now, [this](const Endpoint& peer, View data) {
                SendDirect(peer, data);
            });
            if (type == '?' || type == '!')
                return;
        }
        if ((type == '?' || type == '!') && body.size() == 9) {
            auto& check = route == Route::Turn ? turn_route.check : ws_check;
            check.authenticated = true;
            if (type == '?') {
                check.seen = now;
                if (route != Route::WebSocket) {
                    check.next = std::min(check.next, now + 100ms);
                }
                Bytes answer = body;
                answer.front() = '!';
                if (route == Route::WebSocket) {
                    SendWebSocket(channel->Seal(answer));
                } else {
                    SendTurn(channel->Seal(answer));
                }
            } else {
                check.Confirm(GetBE(View{body}.subspan(1)), now);
            }
        } else if (type == 'R' && body.size() == 1 && !grant.room_port) {
            Start();
        } else if (type == 'D' && body.size() > 6 && launched && room) {
            ToGame(route, body, now);
        }
    }

    void ToGame(Route route, const Bytes& body, Clock::time_point now) {
        const auto number = static_cast<u32>(GetBE(View{body}.subspan(1, 4)));
        const u8 part = body[5];
        Bytes payload(body.begin() + 6, body.end());
        {
            std::scoped_lock lock{mutex};
            ++(route == Route::Direct ? stats.direct
               : route == Route::Turn ? stats.turn
                                      : stats.websocket);
        }
        if (part) {
            if (part > 2 || (part == 1 && payload.size() != ChunkSize) ||
                (part == 2 && payload.size() > MaxFrame - ChunkSize) ||
                (fragments.size() >= 128 && !fragments.contains(number))) {
                return;
            }
            auto& [time, parts] =
                fragments.try_emplace(number, now, std::array<Bytes, 2>{}).first->second;
            parts[part - 1] = std::move(payload);
            if (parts[0].empty() || parts[1].empty()) {
                return;
            }
            payload = std::move(parts[0]);
            payload.insert(payload.end(), parts[1].begin(), parts[1].end());
            fragments.erase(number);
        }
        received_game = true;
        SendTo(game->socket, payload, *room);
    }
};

Transport::Transport(Grant grant, Service service, ssl_ctx_st* trusted, Hooks hooks)
    : impl{std::make_unique<Impl>(std::move(grant), std::move(service), trusted,
                                  std::move(hooks))} {}

Transport::~Transport() = default;

u16 Transport::RoomPort() {
    asio::io_context io;
    return udp::socket{io, udp::endpoint{asio::ip::address_v4::loopback(), 0}}
        .local_endpoint()
        .port();
}

void Transport::Stop() {
    impl->Stop();
}

void Transport::SetLink(Link link) {
    asio::post(impl->io, [state = impl.get(), link = std::move(link)]() mutable {
        state->SetLink(std::move(link));
    });
}

void Transport::SetGameRunning(bool running) {
    asio::post(impl->io, [state = impl.get(), running] {
        if (running && !state->retry.Idle())
            state->paths.Stop();
        state->retry.SetPlaying(running);
    });
}

void Transport::Refused(bool direct, bool turn) {
    std::scoped_lock lock{impl->mutex};
    const auto retry = Clock::now() + 30s;
    if (direct) {
        impl->offer_retry[0] = retry;
    }
    if (turn) {
        impl->offer_retry[1] = retry;
    }
}

Offers Transport::GetOffers() {
    std::scoped_lock lock{impl->mutex};
    auto offers = impl->offers;
    const auto now = Clock::now();
    if (now < impl->offer_retry[0]) {
        offers.direct.reset();
    }
    if (now < impl->offer_retry[1]) {
        offers.turn.reset();
    }
    return offers;
}

bool Transport::WantsTurn() {
    std::scoped_lock lock{impl->mutex};
    return impl->linked && Clock::now() >= impl->access_renew;
}

void Transport::SetTurn(std::optional<TurnAccess> access) {
    std::scoped_lock lock{impl->mutex};
    const auto now = Clock::now();
    if (!access) {
        impl->access_renew = now + 10s;
        return;
    }
    impl->access_until = now + std::chrono::seconds{access->seconds};
    impl->access_renew =
        impl->access_until - std::chrono::seconds{std::min(75, access->seconds / 2)};
    impl->access = std::move(access);
}

void Transport::Attached() {
    asio::post(impl->io, [state = impl.get()] { state->attached = true; });
}

bool Transport::SawUnreadable() {
    std::scoped_lock lock{impl->mutex};
    return impl->stats.unreadable && !impl->readable;
}

Stats Transport::GetStats() {
    std::scoped_lock lock{impl->mutex};
    return impl->stats;
}

void Transport::BlockDirect(bool block) {
    impl->block_direct = block;
}

} // namespace FriendPlay
