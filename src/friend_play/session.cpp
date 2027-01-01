// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include "common/httplib.h"
#include "common/net/ca_store.h"
#include "friend_play/avatar.h"
#include "friend_play/direct.h"
#include "friend_play/session.h"
#include "friend_play/transport.h"
#include "friend_play/wire.h"

namespace FriendPlay {

namespace {

using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;
using namespace std::chrono_literals;

constexpr char ApplicationId[] = "1583820464520953918";
constexpr int CallbackPort = 43821; // Registered with Discord, so it can't change
constexpr char CallbackHost[] = "127.0.0.1:43821";
constexpr char Redirect[] = "http://127.0.0.1:43821/callback";
constexpr char RedirectEncoded[] = "http%3A%2F%2F127.0.0.1%3A43821%2Fcallback";

struct Finished {
    EndReason reason;
};

std::string UrlSafe(View data) {
    std::string out((data.size() + 2) / 3 * 4 + 1, '\0');
    out.resize(EVP_EncodeBlock(reinterpret_cast<u8*>(out.data()), data.data(),
                               static_cast<int>(data.size())));
    std::erase(out, '=');
    std::ranges::replace(out, '+', '-');
    std::ranges::replace(out, '/', '_');
    return out;
}

Json ToJson(const std::optional<Endpoint>& endpoint) {
    return endpoint ? Json{{"ip", endpoint->ip}, {"port", endpoint->port}} : Json(nullptr);
}

std::optional<Endpoint> ToEndpoint(const Json& link, const char* name) {
    if (!link.contains(name)) {
        return std::nullopt;
    }
    Endpoint endpoint{link.at(name).at("ip"), link.at(name).at("port")};
    if (!IsPublic(endpoint)) {
        throw Finished{EndReason::ServiceUnavailable};
    }
    return endpoint;
}

constexpr char Protocol[] = "LFP2";
constexpr auto ReadTimeout = 6s;
constexpr auto WriteTimeout = 3s;

void Require(bool condition) {
    if (!condition) {
        throw Finished{EndReason::ServiceUnavailable};
    }
}

std::string DisplayName(const Json& row, const char* field = "display_name") {
    const auto it = row.find(field);
    if (it == row.end() || !it->is_string()) {
        return {};
    }
    const auto& name = it->get_ref<const std::string&>();
    return IsSafeDisplayName(name) ? name : std::string{};
}

bool IsLobbyId(std::string_view value) {
    return value.size() == 22 &&
           value.find_first_not_of(
               "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") ==
               std::string_view::npos;
}

Lobby ReadLobby(const Json& row) {
    Lobby lobby{row.at("lobby_id"),   row.at("name"),      row.at("description"),
                row.at("host"),       row.at("game_name"), {row.at("title_id"), row.at("version")},
                row.at("capacity"),   row.at("count"),     row.at("has_password"),
                row.at("relay_only"), row.at("protocol"),  DisplayName(row, "host_display_name")};
    Require(lobby.lobby_id.size() == 22 && lobby.capacity >= 2 && lobby.capacity <= MaxPlayers &&
            lobby.count >= 1 && lobby.count <= lobby.capacity);
    const auto host = row.find("host_member_id");
    if (host != row.end() && host->is_string() && IsLobbyId(host->get_ref<const std::string&>())) {
        lobby.host_member_id = host->get<std::string>();
    }
    return lobby;
}

Member ReadMember(const Json& row) {
    const auto route = row.at("route").get<std::string>();
    Member member{row.at("member_id"),
                  row.at("nickname"),
                  row.at("host"),
                  route == "direct"      ? Route::Direct
                  : route == "turn"      ? Route::Turn
                  : route == "websocket" ? Route::WebSocket
                                         : Route::None,
                  {},
                  DisplayName(row)};
    Require(member.member_id.size() == 22);
    if (!row.at("ping_ms").is_null()) {
        member.ping_ms = row.at("ping_ms").get<int>();
        Require(*member.ping_ms >= 0 && *member.ping_ms <= 60000);
    }
    return member;
}

struct Api {
    httplib::Client http;
    std::string bearer;

    explicit Api(const Service& service)
        : http{"https://" + service.host + ":" + std::to_string(service.port)} {
        if (service.ca_file.empty()) {
            Common::Net::ConfigureCaStore(http);
        } else {
            http.set_ca_cert_path(service.ca_file);
        }
        http.set_address_family(AF_INET); // The server compares this address with the STUN result
        http.set_keep_alive(true);
        http.set_connection_timeout(3);
        http.set_read_timeout(ReadTimeout);
        http.set_write_timeout(WriteTimeout);

        http.set_payload_max_length(256 * 1024);
    }

    std::pair<int, Json> Post(const char* path, const Json& body, httplib::Error* error = nullptr) {
        httplib::Headers headers;
        if (!bearer.empty()) {
            headers.emplace("Authorization", "Bearer " + bearer);
        }
        const auto response = http.Post(path, headers, body.dump(), "application/json");
        if (!response) {
            if (error) {
                *error = response.error();
            }
            return {0, {}};
        }
        return {response->status, Json::parse(response->body, nullptr, false)};
    }
};

using AvatarKey = std::pair<std::string, std::string>;

struct AvatarRequests {
    std::set<AvatarKey> visible;
    std::optional<AvatarKey> invitation;
    std::deque<AvatarKey> pending;
    std::optional<AvatarKey> active;
    Clock::time_point next{};
    std::optional<Api> api;
    std::jthread worker;

    bool Visible(const AvatarKey& key) const {
        return visible.contains(key) || invitation == key;
    }

    void Prune() {
        std::erase_if(pending, [&](const auto& key) { return !Visible(key); });
        if (active && !Visible(*active)) {
            active.reset();
        }
    }

    void Clear() {
        visible.clear();
        invitation.reset();
        pending.clear();
        active.reset();
    }

    void Request(AvatarKey key) {
        if (!Visible(key) || active == key) {
            return;
        }
        std::erase(pending, key);
        pending.push_front(std::move(key));
    }

    std::vector<u8> Fetch(const Service& service, const std::string& bearer, const AvatarKey& key) {
        if (!api) {
            auto& http = api.emplace(service).http;
            http.set_payload_max_length(MaxAvatarBytes);
            http.set_decompress(false);
            http.set_follow_location(false);
            http.set_max_timeout(3s);
            http.set_read_timeout(3s);
        }
        const httplib::Headers headers{{"Authorization", "Bearer " + bearer}};
        const Json body{{"lobby_id", key.first}, {"member_id", key.second}};
        const auto response =
            api->http.Post("/lobby/avatar", headers, body.dump(), "application/json");
        if (!response || response->status != 200 ||
            response->get_header_value("Content-Type") != "image/png" ||
            !IsValidAvatar(response->body)) {
            return {};
        }
        return {response->body.begin(), response->body.end()};
    }
};

const char* FailureCategory(httplib::Error error, Clock::duration elapsed) {
    using Error = httplib::Error;
    switch (error) {
    case Error::Success:
        return "http_error";
    case Error::Timeout:
    case Error::ConnectionTimeout:
        return "timeout";
    case Error::Read:
        return elapsed >= ReadTimeout ? "timeout" : "read_failed";
    case Error::Write:
        return elapsed >= WriteTimeout ? "timeout" : "write_failed";
    case Error::SSLConnection:
    case Error::SSLLoadingCerts:
    case Error::SSLServerVerification:
    case Error::SSLServerHostnameVerification:
        return "tls_failed";
    default:
        return "network_error";
    }
}

class Pair {
    const Service service;
    const Json view;
    const std::string room_password;
    const u16 room_port;
    const std::string party;
    const bool party_relay_only;
    Transport::Hooks hooks;
    std::string admission;
    std::mutex mutex;
    std::condition_variable_any wake;
    std::optional<Transport> transport;
    bool playing{};
    bool supports_candidates{};
    bool source_mismatch{};
    std::optional<Endpoint> published;
    std::optional<Endpoint> published_ipv6;
    Clock::time_point next_ipv6{};
    Clock::time_point next_extras{};
    Clock::duration best_rtt = Clock::duration::max();
    Clock::duration server_offset{};
    std::jthread thread;

    void Run(std::stop_token token, std::string bearer) {
        Api api{service};
        api.bearer = std::move(bearer);
        api.http.set_read_timeout(3);
        api.http.set_tcp_nodelay(true);
        auto last_reply = Clock::now();
        while (!token.stop_requested()) {
            const auto next = Clock::now() + 1s;
            if (!transport) {
                const auto [status, grant] = api.Post("/transport/grant", view);
                if (status == 200) {
                    Require(grant.at("transport") == "ice-v1" &&
                            grant.at("ws_path") == "/transport/ws" && grant.at("relay_port") == 0);
                    admission = grant.at("admission").get<std::string>();
                    std::scoped_lock lock{mutex};
                    if (token.stop_requested()) {
                        return;
                    }
                    transport.emplace(
                        Grant{party, admission, api.bearer, room_port, party_relay_only}, service,
                        static_cast<ssl_ctx_st*>(api.http.tls_context()), hooks);
                    transport->SetGameRunning(playing);
                    if (room_port) {
                        transport->Attached();
                    }
                }
            }
            if (transport && UpdateLink(api)) {
                last_reply = Clock::now();
                if (transport->WantsTurn() && !token.stop_requested()) {
                    RequestTurn(api);
                }
                if (service.test_hook) {
                    service.test_hook(*transport);
                }
            }
            if (Clock::now() - last_reply > 12s) {
                throw Finished{EndReason::FriendUnreachable};
            }
            std::unique_lock lock{mutex};
            wake.wait_until(lock, token, next, [] { return false; });
        }
    }

    bool UpdateLink(Api& api) {
        const auto offers = transport->GetOffers();
        Json request{{"party_id", party}, {"admission", admission}};
        const Json proof = request;
        if (offers.direct && !party_relay_only) {
            request["candidate"] = ToJson(*offers.direct);
        }
        if (supports_candidates && Clock::now() >= next_extras) {
            auto& candidates = request["candidates"] = Json::array();
            if (offers.local) {
                candidates.push_back(ToJson(offers.local));
            }
            if (offers.mapped) {
                candidates.push_back(ToJson(offers.mapped));
            }
        }
        if (offers.turn) {
            request["turn_candidate"] = ToJson(*offers.turn);
        }
        const auto sent = Clock::now();
        auto [status, reply] = api.Post("/transport/link", request);
        if (status == 403 && request.contains("candidates") && !request.at("candidates").empty() &&
            reply.is_object()) {
            const auto reason = reply.value("error", "");
            if (reason == "invalid_candidate" || reason == "source_mismatch" ||
                reason == "change_limited") {
                request.erase("candidates");
                next_extras = Clock::now() + 30s;
                std::tie(status, reply) = api.Post("/transport/link", request);
            }
        }
        if (status == 200 && request.contains("candidate")) {
            published = *offers.direct;
            source_mismatch = false;
        }
        if (status == 403 && request.size() > proof.size() && reply.is_object()) {
            const auto error = reply.value("error", "");
            const bool limited = error == "change_limited";
            if (error == "source_mismatch") {
                source_mismatch = true;
            }
            transport->Refused(limited || error == "source_mismatch",
                               limited || error == "turn_required");
        }

        if (status == 403 && request.size() > proof.size()) {
            std::tie(status, reply) = api.Post("/transport/link", proof);
        }
        if (status != 200 || !reply.at("linked").get<bool>()) {
            return false;
        }
        Require(reply.at("transport") == "ice-v1" && reply.at("relay_only") == party_relay_only &&
                reply.at("room_admission") == room_password &&
                (!party_relay_only || !reply.contains("candidate")));
        Link next{room_password, reply.at("send_key"), reply.at("receive_key"),
                  ToEndpoint(reply, "candidate"), ToEndpoint(reply, "turn_candidate")};
        next.published = published;
        next.source_mismatch = source_mismatch;
        supports_candidates = !party_relay_only && reply.contains("candidates");
        if (supports_candidates) {
            const auto& candidates = reply.at("candidates");
            next.supports_candidates = true;
            next.synchronized = reply.value("peer_candidates_supported", false);
            if (candidates.is_array() && candidates.size() <= 3) {
                for (const auto& endpoint : candidates) {
                    if (endpoint.is_object() && endpoint.contains("ip") &&
                        endpoint.at("ip").is_string() &&
                        endpoint.at("ip").get_ref<const std::string&>().size() <= 45 &&
                        endpoint.contains("port") && endpoint.at("port").is_number_unsigned() &&
                        endpoint.at("port") >= 1024 && endpoint.at("port") <= 65535) {
                        next.candidates.push_back({endpoint.at("ip"), endpoint.at("port")});
                    }
                }
            }
            const auto now = Clock::now();
            const auto server = reply.value("server_ms", std::int64_t{});
            const auto probe = reply.value("probe_at_ms", std::int64_t{});
            if (server > 0 && server < 4'102'444'800'000) {
                if (now - sent < best_rtt) {
                    best_rtt = now - sent;
                    server_offset = (sent + best_rtt / 2).time_since_epoch() -
                                    std::chrono::milliseconds{server};
                }
                if (next.synchronized && probe > 0 && probe <= server + 3000) {
                    next.probe_at =
                        Clock::time_point{server_offset + std::chrono::milliseconds{probe}};
                }
            }
        }
        transport->SetLink(std::move(next));
        if (supports_candidates && offers.ipv6 && offers.ipv6 != published_ipv6 &&
            Clock::now() >= next_ipv6) {
            next_ipv6 = Clock::now() + 30s;
            Api v6{service};
            v6.http.set_address_family(AF_INET6);
            v6.http.set_connection_timeout(1);
            v6.http.set_max_timeout(1500ms);
            v6.bearer = api.bearer;
            Json update = proof;
            update["candidates"] = Json::array({ToJson(offers.ipv6)});
            if (v6.Post("/transport/link", update).first == 200) {
                published_ipv6 = offers.ipv6;
            }
        }
        return true;
    }

    void RequestTurn(Api& api) {
        const auto [status, reply] =
            api.Post("/transport/turn", {{"party_id", party}, {"admission", admission}});
        if (status != 200 || !reply.is_object()) {
            return transport->SetTurn(std::nullopt);
        }
        TurnAccess access{reply.at("username"), reply.at("credential"), {}, reply.at("ttl")};
        for (const auto& url : reply.at("urls")) {
            if (url == "turn:turn.cloudflare.com:3478?transport=udp") {
                access.ports.push_back(3478);
            } else if (url == "turn:turn.cloudflare.com:443?transport=udp") {
                access.ports.push_back(443);
            }
        }
        const bool valid = !access.username.empty() && access.username.size() <= 512 &&
                           !access.credential.empty() && access.credential.size() <= 512 &&
                           access.seconds > 0 && access.seconds <= 86400;
        transport->SetTurn(valid ? std::optional{std::move(access)} : std::nullopt);
    }

public:
    std::atomic<bool> done{};
    Pair(Service service_, Json view_, std::string password, u16 port, Transport::Hooks callbacks,
         std::string bearer)
        : service{std::move(service_)}, view(std::move(view_)), room_password{std::move(password)},
          room_port{port}, party{view.at("party_id").get<std::string>()},
          party_relay_only{view.at("relay_only").get<bool>()}, hooks{std::move(callbacks)} {
        thread = std::jthread{[this, auth = std::move(bearer)](std::stop_token token) mutable {
            try {
                Run(token, std::move(auth));
            } catch (const Finished& failure) {
                hooks.failed(failure.reason);
            } catch (const std::exception&) {
                hooks.failed(EndReason::ServiceUnavailable);
            }
            done = true;
        }};
    }

    ~Pair() {
        Stop();
        thread.join();
    }

    void Stop() {
        thread.request_stop();
        std::scoped_lock lock{mutex};
        if (transport) {
            transport->Stop();
        }
    }

    Stats Snapshot() {
        std::scoped_lock lock{mutex};
        return transport ? transport->GetStats() : Stats{};
    }

    void SetGameRunning(bool running) {
        std::scoped_lock lock{mutex};
        playing = running;
        if (transport)
            transport->SetGameRunning(running);
    }
};

} // namespace

bool CheckLobbyService() {
    try {
        Api api{Service{}};
        const auto [status, reply] = api.Post("/lobby/list", Json::object());
        return status == 401 && reply.contains("error") && reply.at("error") == "sign_in_required";
    } catch (const std::exception&) {
        return false;
    }
}

struct Session::Impl {
    const Events events;
    const Service service;
    std::mutex mutex;
    std::condition_variable wake;
    bool stop{};
    bool interruptible = true;
    bool asking{};
    std::deque<std::function<void()>> actions;
    std::map<u16, Member> peers;
    std::set<u16> used_ports;

    Api api;
    AvatarRequests avatars;
    std::optional<Membership> current;
    std::string room_password;
    u16 room_port{};
    bool ready{};
    bool playing{};
    unsigned link_number{};
    bool relay_only{};
    Clock::time_point last_reply = Clock::now();
    std::map<std::string, std::unique_ptr<Pair>> pairs;
    std::vector<std::unique_ptr<Pair>> retiring;
    std::jthread interrupter;
    std::jthread thread;

    Impl(Events events_, Service service_)
        : events{std::move(events_)}, service{std::move(service_)}, api{service} {
        thread = std::jthread{[this] { Run(); }};
    }
    ~Impl() {
        Stop();
        thread.join();
    }

    void Stop() {
        std::scoped_lock lock{mutex};
        stop = true;
        // Stopping the client waits for a connection attempt or the server's TLS goodbye.
        if (interruptible && asking && !interrupter.joinable()) {
            interrupter = std::jthread{[this] { api.http.stop(); }};
        }
        wake.notify_all();
    }

    void Run() {
        auto reason = EndReason::ServiceUnavailable;
        try {
            events.connected(SignIn());
            Loop();
        } catch (const Finished& finished) {
            reason = finished.reason;
        } catch (const std::exception&) {
        }

        Clear();
        avatars.worker = {};
        avatars.api.reset();
        retiring.clear();
        {
            std::scoped_lock lock{mutex};
            interruptible = false;
            if (stop) {
                reason = EndReason::Disconnected;
            }
            stop = true;
            actions.clear();
        }
        if (interrupter.joinable()) {
            interrupter.join();
        }
        if (!api.bearer.empty()) {
            api.http.set_connection_timeout(2);
            api.http.set_read_timeout(2);
            api.Post("/disconnect", Json::object());
        }
        events.ended(reason);
    }

    void Diagnose(const char* phase, const char* category, int status = 0) const {
        if (events.diagnostic) {
            events.diagnostic(phase, category, status);
        }
    }

    std::pair<int, Json> Post(const char* path, const Json& body, const char* phase = nullptr) {
        {
            std::scoped_lock lock{mutex};
            if (stop) {
                throw Finished{EndReason::Disconnected};
            }
            asking = true;
        }
        const auto started = Clock::now();
        auto error = httplib::Error::Success;
        auto response = api.Post(path, body, &error);
        bool cancelled;
        {
            std::scoped_lock lock{mutex};
            asking = false;
            cancelled = stop;
        }
        if (phase && !cancelled && response.first != 200) {
            Diagnose(phase, FailureCategory(error, Clock::now() - started), response.first);
        }
        if (response.first == 401) {
            const auto reason =
                api.bearer.empty() ? EndReason::SignInFailed : EndReason::SessionExpired;
            api.bearer.clear();
            throw Finished{reason};
        }
        return response;
    }
    std::string SignIn() {
        const auto state = UrlSafe(RandomBytes(32));
        const auto verifier = UrlSafe(RandomBytes(32));
        std::array<u8, 32> digest;
        EVP_Digest(verifier.data(), verifier.size(), digest.data(), nullptr, EVP_sha256(), nullptr);

        std::optional<std::string> code;
        httplib::Server listener;
        listener.set_keep_alive_max_count(1);
        listener.set_read_timeout(3);
        listener.set_write_timeout(3);
        listener.Get("/callback", [&](const httplib::Request& request,
                                      httplib::Response& response) {
            response.set_header("Cache-Control", "no-store");
            response.set_header("Referrer-Policy", "no-referrer");
            const auto only = [&](const char* name, std::string_view value) {
                return request.get_param_value_count(name) == 1 &&
                       request.get_param_value(name) == value;
            };
            std::scoped_lock lock{mutex};
            if (code || request.get_header_value("Host") != CallbackHost || !only("state", state) ||
                !only("iss", "https://discord.com") ||
                request.get_param_value_count("code") + request.get_param_value_count("error") !=
                    1) {
                response.status = 400;
                return;
            }
            code = request.get_param_value("code");
            response.set_content("Return to Lichii to check your connection.", "text/plain");
            wake.notify_all();
        });
        if (!listener.bind_to_port("127.0.0.1", CallbackPort)) {
            Diagnose("sign_in", "callback_unavailable");
            throw Finished{EndReason::SignInFailed};
        }
        std::jthread server{[&] { listener.listen_after_bind(); }};
        listener.wait_until_ready();
        events.open_browser(
            std::string{"https://discord.com/oauth2/authorize?response_type=code"
                        "&scope=identify%20applications.commands&integration_type=1&client_id="} +
            ApplicationId + "&redirect_uri=" + RedirectEncoded + "&state=" + state +
            "&code_challenge_method=S256&code_challenge=" + UrlSafe(digest));
        bool cancelled;
        {
            std::unique_lock lock{mutex};
            wake.wait_for(lock, 3min, [&] { return code || stop; });
            cancelled = stop;
        }
        listener.stop();
        server.join();
        if (cancelled) {
            throw Finished{EndReason::Disconnected};
        }
        if (!code || code->empty()) {
            Diagnose("sign_in", code ? "denied" : "timeout");
            throw Finished{EndReason::SignInFailed};
        }
        const auto [status, reply] =
            Post("/connect", {{"code", *code}, {"redirect", Redirect}, {"verifier", verifier}},
                 "sign_in");
        if (status != 200) {
            throw Finished{status && status < 500 ? EndReason::SignInFailed
                                                  : EndReason::ServiceUnavailable};
        }
        if (!reply.contains("session") || !reply.at("session").is_string() ||
            reply.at("session") == "") {
            Diagnose("sign_in", "invalid_response", status);
            throw Finished{EndReason::ServiceUnavailable};
        }
        api.bearer = reply.at("session").get<std::string>();
        last_reply = Clock::now();
        return DisplayName(reply);
    }

    void Queue(std::function<void()> action) {
        std::scoped_lock lock{mutex};
        if (!stop) {
            actions.push_back(std::move(action));
            wake.notify_one();
        }
    }

    void StartAvatar() {
        if (avatars.pending.empty() || avatars.worker.joinable() || Clock::now() < avatars.next) {
            return;
        }
        avatars.active = std::move(avatars.pending.front());
        avatars.pending.pop_front();
        avatars.next = Clock::now() + 500ms;
        avatars.worker = std::jthread{[this, key = *avatars.active, bearer = api.bearer] {
            std::vector<u8> png;
            try {
                png = avatars.Fetch(service, bearer, key);
            } catch (const std::exception&) {
            }
            Queue([this, key, png = std::move(png)] {
                avatars.worker.join();
                if (avatars.active) {
                    avatars.active.reset();
                    events.avatar(key.first, key.second, png);
                }
            });
        }};
    }

    void Loop() {
        auto next = Clock::now();
        while (true) {
            std::function<void()> action;
            {
                std::unique_lock lock{mutex};
                const auto deadline = avatars.pending.empty() || avatars.worker.joinable()
                                          ? next
                                          : std::min(next, avatars.next);
                wake.wait_until(lock, deadline, [&] { return stop || !actions.empty(); });
                if (stop) {
                    return;
                }
                if (!actions.empty()) {
                    action = std::move(actions.front());
                    actions.pop_front();
                }
            }
            if (action) {
                action();
            }
            if (Clock::now() >= next) {
                next = Clock::now() + 1s;
                std::erase_if(retiring, [](const auto& pair) { return pair->done.load(); });
                Pulse();
            }
            StartAvatar();
        }
    }

    void Retire(std::unique_ptr<Pair>& pair) {
        if (pair) {
            pair->Stop();
            retiring.push_back(std::move(pair));
        }
    }

    void Clear() {
        avatars.Clear();
        for (auto& [id, pair] : pairs) {
            Retire(pair);
        }
        pairs.clear();
        current.reset();
        room_password.clear();
        room_port = 0;
        ready = false;
        std::scoped_lock lock{mutex};
        peers.clear();
        used_ports.clear();
    }

    void Leave(EndReason reason) {
        if (!current) {
            return;
        }
        auto id = current->lobby.lobby_id;
        Clear();
        if (reason != EndReason::Kicked && reason != EndReason::Banned &&
            reason != EndReason::FriendLeft) {
            const auto [status, reply] = Post("/lobby/leave", {{"lobby_id", id}});
            Require(status == 200);
        }
        events.left(reason);
    }

    std::optional<Json> Command(const std::string& op, const Json& body) {
        auto [status, reply] =
            Post(("/lobby/" + op).c_str(), body, op == "list" ? "lobby_list" : nullptr);
        if (status == 200) {
            return reply;
        }
        if (status == 0 && (op == "create" || op == "join")) {
            throw Finished{EndReason::ServiceUnavailable};
        }
        events.refused(op, reply.is_object() ? reply.value("error", "service_unavailable")
                                             : "service_unavailable");
        return {};
    }

    void List() {
        if (auto reply = Command("list", Json::object())) {
            std::vector<Lobby> rows;
            try {
                const auto& list = reply->at("lobbies");
                Require(list.is_array() && list.size() <= 64);
                for (const auto& row : list) {
                    rows.push_back(ReadLobby(row));
                }
            } catch (...) {
                Diagnose("lobby_list", "invalid_response", 200);
                throw;
            }
            if (!current) {
                avatars.visible.clear();
                for (const auto& row : rows) {
                    if (!row.host_member_id.empty()) {
                        avatars.visible.emplace(row.lobby_id, row.host_member_id);
                    }
                }
                avatars.Prune();
            }
            events.listed(rows);
        }
    }

    void Enter(const Player& player, const std::optional<Room>& room, const std::string& id) {
        if (current) {
            return;
        }
        Json body{{"nickname", player.nickname},        {"title_id", player.game.title_id},
                  {"version", player.game.version},     {"password", player.password},
                  {"relay_only", !player.allow_direct}, {"protocol", Protocol}};
        if (!player.display_name.empty()) {
            if (!IsSafeDisplayName(player.display_name)) {
                events.refused(room ? "create" : "join", "invalid_display_name");
                return;
            }
            body["display_name"] = player.display_name;
        }
        if (room) {
            body.update({{"name", room->name},
                         {"description", room->description},
                         {"game_name", room->game_name},
                         {"capacity", room->capacity}});
        } else {
            body["lobby_id"] = id;
        }
        const auto reply = Command(room ? "create" : "join", body);
        if (!reply) {
            return;
        }
        relay_only = !player.allow_direct;
        room_password = reply->at("room_admission").get<std::string>();
        Require(room_password.size() == 32);
        if (room) {
            room_port = Transport::RoomPort();
        }
        const auto row = ReadLobby(reply->at("lobby"));
        Require(row.game == player.game &&
                (room ? row.relay_only == relay_only : row.lobby_id == id));
        last_reply = Clock::now();
        avatars.Clear();
        Update(*reply);
        if (room) {
            events.launch({true, room_password, room_port});
        }
    }

    void Moderate(const std::string& op, const std::string& target, const std::string& reason) {
        if (!current) {
            return;
        }
        Json body{{"lobby_id", current->lobby.lobby_id}, {"member_id", target}};
        if (op == "report") {
            body["reason"] = reason;
        }
        if (!Command(op, body)) {
            return;
        }
        if (op == "report") {
            events.reported();
        } else {
            avatars.visible.erase({current->lobby.lobby_id, target});
            avatars.Prune();
            if (auto it = pairs.find(target); it != pairs.end()) {
                Retire(it->second);
            }
            std::scoped_lock lock{mutex};
            std::erase_if(peers,
                          [&](const auto& entry) { return entry.second.member_id == target; });
        }
    }

    void Pulse() {
        Json body = Json::object();
        if (current) {
            body["lobby_id"] = current->lobby.lobby_id;
            auto& stats = body["stats"] = Json::array();
            if (room_port) {
                for (const auto& [id, pair] : pairs) {
                    const auto state = pair ? pair->Snapshot() : Stats{};
                    const char* route = state.route == Route::Direct      ? "direct"
                                        : state.route == Route::Turn      ? "turn"
                                        : state.route == Route::WebSocket ? "websocket"
                                                                          : "pending";
                    stats.push_back(
                        {{"member_id", id},
                         {"route", route},
                         {"ping_ms", state.ping_ms ? Json(*state.ping_ms) : Json(nullptr)}});
                }
            }
        }
        const auto [status, reply] = Post(current ? "/lobby/pulse" : "/lobby/pending", body);
        if (status == 200) {
            last_reply = Clock::now();
            if (current) {
                Update(reply);
            } else if (reply.contains("lobby")) {
                const auto lobby = ReadLobby(reply.at("lobby"));
                avatars.invitation = AvatarKey{lobby.lobby_id, lobby.host_member_id};
                avatars.Prune();
                events.invite(lobby);
            }
        } else if (status == 403 && current) {
            const auto error = reply.value("error", "");
            Leave(error == "kicked"   ? EndReason::Kicked
                  : error == "banned" ? EndReason::Banned
                                      : EndReason::FriendLeft);
        } else if (Clock::now() - last_reply > 12s) {
            throw Finished{EndReason::ServiceUnavailable};
        }
    }

    void Update(const Json& reply) {
        Membership state{ReadLobby(reply.at("lobby")), reply.at("member_id"), {}};
        const auto& lobby = state.lobby;
        const auto& rows = reply.at("members");
        const auto& links = reply.at("links");
        Require(lobby.protocol == Protocol && reply.at("room_admission") == room_password &&
                rows.is_array() && rows.size() == static_cast<size_t>(lobby.count) &&
                links.is_array() && links.size() == (room_port ? rows.size() - 1 : 1) &&
                (!current ||
                 (lobby.lobby_id == current->lobby.lobby_id &&
                  state.member_id == current->member_id && lobby.game == current->lobby.game)));
        for (const auto& row : rows) {
            state.members.push_back(ReadMember(row));
        }
        const auto member = [&](const std::string& id) -> const Member& {
            const auto it = std::ranges::find(state.members, id, &Member::member_id);
            Require(it != state.members.end());
            return *it;
        };
        Require(member(state.member_id).host == (room_port != 0));
        std::set<std::string> active;
        for (const auto& link : links) {
            const auto id = link.at("peer_id").get<std::string>();
            const auto& peer = member(id);
            Require(peer.host == (room_port == 0) && active.insert(id).second &&
                    link.at("title_id") == lobby.game.title_id &&
                    link.at("version") == lobby.game.version &&
                    link.at("role") == (room_port ? "host" : "guest") &&
                    link.at("party_id").get<std::string>().size() == 22 &&
                    (!(relay_only || lobby.relay_only) || link.at("relay_only").get<bool>()));
            if ((!room_port || ready) && !pairs.contains(id)) {
                Connect(link, peer, state.member_id);
            }
        }
        for (auto it = pairs.begin(); it != pairs.end();) {
            if (active.contains(it->first)) {
                ++it;
            } else {
                Retire(it->second);
                it = pairs.erase(it);
            }
        }
        {
            std::scoped_lock lock{mutex};
            std::erase_if(
                peers, [&](const auto& entry) { return !active.contains(entry.second.member_id); });
        }
        if (current != state) {
            avatars.visible.clear();
            if (!lobby.host_member_id.empty()) {
                for (const auto& row : state.members) {
                    avatars.visible.emplace(lobby.lobby_id, row.member_id);
                }
            }
            avatars.Prune();
            current = std::move(state);
            events.updated(*current);
        }
    }

    void Connect(const Json& link, const Member& peer, const std::string& self) {
        const auto& id = peer.member_id;
        Transport::Hooks callbacks{
            [this, self](const Launch& launch) {
                Queue([this, self, launch] {
                    if (current && current->member_id == self) {
                        events.launch(launch);
                    }
                });
            },
            [this, self, id](EndReason reason) {
                Queue([this, self, id, reason] {
                    if (current && current->member_id == self) {
                        if (!room_port) {
                            Leave(reason);
                        } else if (auto it = pairs.find(id); it != pairs.end()) {
                            Retire(it->second);
                            std::scoped_lock lock{mutex};
                            std::erase_if(peers, [&](const auto& entry) {
                                return entry.second.member_id == id;
                            });
                        }
                    }
                });
            },
            [this, peer](u16 port) {
                std::scoped_lock lock{mutex};
                if (!used_ports.insert(port).second) {
                    return false;
                }
                peers.emplace(port, peer);
                return true;
            },
            [this, number = ++link_number](std::string detail) {
                Queue([this, message = std::to_string(number) + " " + detail] {
                    Diagnose("link", message.c_str());
                });
            }};
        auto pair = std::make_unique<Pair>(service, link, room_password, room_port,
                                           std::move(callbacks), api.bearer);
        pair->SetGameRunning(playing);
        pairs.emplace(id, std::move(pair));
    }
};

Session::Session(Events events, Service service)
    : impl{std::make_unique<Impl>(std::move(events), std::move(service))} {}
Session::~Session() = default;

void Session::List() {
    impl->Queue([state = impl.get()] { state->List(); });
}

void Session::SetGameRunning(bool running) {
    impl->Queue([state = impl.get(), running] {
        state->playing = running;
        for (auto& [id, pair] : state->pairs) {
            if (pair)
                pair->SetGameRunning(running);
        }
    });
}

void Session::FetchAvatar(std::string lobby_id, std::string member_id) {
    if (impl->events.avatar && IsLobbyId(lobby_id) && IsLobbyId(member_id)) {
        impl->Queue(
            [state = impl.get(), key = AvatarKey{std::move(lobby_id), std::move(member_id)}] {
                state->avatars.Request(key);
            });
    }
}

void Session::Create(Room room, Player player) {
    impl->Queue([state = impl.get(), room = std::move(room), player = std::move(player)] {
        state->Enter(player, room, {});
    });
}

void Session::Join(std::string lobby_id, Player player) {
    impl->Queue([state = impl.get(), id = std::move(lobby_id), player = std::move(player)] {
        state->Enter(player, {}, id);
    });
}

void Session::Leave() {
    impl->Queue([state = impl.get()] { state->Leave(EndReason::Disconnected); });
}

void Session::Kick(std::string member_id) {
    impl->Queue(
        [state = impl.get(), id = std::move(member_id)] { state->Moderate("kick", id, {}); });
}

void Session::Ban(std::string member_id) {
    impl->Queue(
        [state = impl.get(), id = std::move(member_id)] { state->Moderate("ban", id, {}); });
}

void Session::Report(std::string member_id, std::string reason) {
    impl->Queue([state = impl.get(), id = std::move(member_id), reason = std::move(reason)] {
        state->Moderate("report", id, reason);
    });
}

std::optional<Member> Session::Peer(std::uint16_t port) const {
    std::scoped_lock lock{impl->mutex};
    const auto it = impl->peers.find(port);
    return it == impl->peers.end() ? std::nullopt : std::optional{it->second};
}

void Session::Ready() {
    impl->Queue([state = impl.get()] {
        if (state->current) {
            state->ready = true;
        }
    });
}

void Session::Disconnect() {
    impl->Stop();
}

} // namespace FriendPlay
