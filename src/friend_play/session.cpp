// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include "common/httplib.h"
#include "common/net/ca_store.h"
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

} // namespace

struct Session::Impl {
    const Game game;
    const bool relay_only;
    const Events events;
    const Service service;

    std::mutex mutex;
    std::condition_variable wake;
    bool stop{};
    bool play{};
    bool ready{};
    bool interruptible = true;
    bool asking{}; // A request is running
    std::optional<Launch> launch;
    std::optional<EndReason> failure;

    httplib::Client http;
    std::string bearer;
    std::string party;
    std::string pending;
    bool preparing{};
    Clock::time_point last_reply = Clock::now();
    std::optional<Transport> transport;
    std::string admission;
    bool party_relay_only{};

    std::jthread interrupter;
    std::jthread thread;

    Impl(Game game_, bool allow_direct, Events events_, Service service_)
        : game{std::move(game_)}, relay_only{!allow_direct}, events{std::move(events_)},
          service{std::move(service_)},
          http{"https://" + service.host + ":" + std::to_string(service.port)} {
        if (service.ca_file.empty()) {
            Common::Net::ConfigureCaStore(http);
        } else {
            http.set_ca_cert_path(service.ca_file);
        }
        http.set_address_family(AF_INET); // The server compares this address with the STUN result
        http.set_keep_alive(true);
        http.set_connection_timeout(3);
        http.set_read_timeout(6);
        http.set_write_timeout(3);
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
            interrupter = std::jthread{[this] { http.stop(); }};
        }
        wake.notify_all();
    }

    void Run() {
        auto reason = EndReason::ServiceUnavailable;
        try {
            SignIn();
            events.connected();
            Loop();
        } catch (const Finished& finished) {
            reason = finished.reason;
        } catch (const std::exception&) {
        }
        if (transport) {
            if (reason != EndReason::Disconnected && transport->SawUnreadable()) {
                reason = EndReason::VersionMismatch;
            }
            transport.reset();
        }
        {
            std::scoped_lock lock{mutex};
            interruptible = false;
            if (stop) {
                reason = EndReason::Disconnected;
            }
        }
        if (interrupter.joinable()) {
            interrupter.join();
        }
        http.set_connection_timeout(2);
        http.set_read_timeout(2);
        if (preparing) {
            Post("/disarm", Json::object());
        }
        if (!party.empty()) {
            Post("/leave", {{"party_id", party}});
        }
        if (!bearer.empty()) {
            Post("/disconnect", Json::object());
        }
        events.ended(reason);
    }

    // Status 0 means the server didn't answer.
    std::pair<int, Json> Post(const char* path, const Json& body) {
        httplib::Headers headers;
        if (!bearer.empty()) {
            headers.emplace("Authorization", "Bearer " + bearer);
        }
        {
            std::scoped_lock lock{mutex};
            if (interruptible && stop) {
                throw Finished{EndReason::Disconnected};
            }
            asking = true;
        }
        const auto response = http.Post(path, headers, body.dump(), "application/json");
        {
            std::scoped_lock lock{mutex};
            asking = false;
        }
        if (!response) {
            return {0, {}};
        }
        return {response->status, Json::parse(response->body, nullptr, false)};
    }

    // A short outage is survivable: the server keeps the seat for 15 seconds.
    std::optional<Json> Ask(const char* path, const Json& body) {
        auto [status, reply] = Post(path, body);
        if (status == 200 && reply.is_object()) {
            last_reply = Clock::now();
            return std::move(reply);
        }
        if (status == 401) {
            bearer.clear();
        }
        if (status == 401 || status == 403) {
            throw Finished{transport ? EndReason::FriendLeft : EndReason::ServiceUnavailable};
        }
        if (Clock::now() - last_reply > 12s) {
            throw Finished{EndReason::ServiceUnavailable};
        }
        return std::nullopt;
    }

    void SignIn() {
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
            throw Finished{EndReason::SignInFailed};
        }
        std::jthread server{[&] { listener.listen_after_bind(); }};
        listener.wait_until_ready();
        events.open_browser(
            std::string{"https://discord.com/oauth2/authorize?response_type=code"
                        "&scope=identify%20applications.commands&integration_type=1&client_id="} +
            ApplicationId + "&redirect_uri=" + RedirectEncoded + "&state=" + state +
            "&code_challenge_method=S256&code_challenge=" + UrlSafe(digest));
        {
            std::unique_lock lock{mutex};
            wake.wait_for(lock, 3min, [&] { return code || stop; });
        }
        listener.stop();
        server.join();
        if (!code || code->empty()) {
            throw Finished{EndReason::SignInFailed};
        }
        const auto [status, reply] =
            Post("/connect", {{"code", *code}, {"redirect", Redirect}, {"verifier", verifier}});
        if (status != 200 || !reply.contains("session")) {
            throw Finished{status && status < 500 ? EndReason::SignInFailed
                                                  : EndReason::ServiceUnavailable};
        }
        bearer = reply.at("session").get<std::string>();
        last_reply = Clock::now();
    }

    void Loop() {
        auto next = Clock::now();
        while (true) {
            std::optional<Launch> start;
            {
                std::unique_lock lock{mutex};
                wake.wait_until(lock, next,
                                [&] { return stop || failure || launch || play || ready; });
                if (stop) {
                    throw Finished{EndReason::Disconnected};
                }
                if (failure) {
                    throw Finished{*failure};
                }
                start = std::exchange(launch, std::nullopt);
                if (std::exchange(play, false) && party.empty()) {
                    preparing = true;
                    next = Clock::now();
                }
                if (std::exchange(ready, false) && transport) {
                    transport->Attached();
                }
            }
            if (start) {
                events.launch(*start);
            }
            if (Clock::now() < next) {
                continue;
            }
            next = Clock::now() + 1s;
            if (party.empty()) {
                FindParty();
            }
            if (!party.empty()) {
                KeepParty();
            }
        }
    }

    Json Request() const {
        return {{"title_id", game.title_id},
                {"version", game.version},
                {"route", relay_only ? "relay_only" : "direct_first"}};
    }

    void FindParty() {
        const auto reply = preparing ? Ask("/prepare", Request()) : Ask("/pending", Json::object());
        if (!reply) {
            return;
        }
        if (reply->contains("failed")) {
            throw Finished{EndReason::ServiceUnavailable};
        }
        if (reply->contains("party_id")) {
            party = reply->at("party_id").get<std::string>();
            preparing = false;
        } else if (reply->contains("reference")) {
            const Json reference{{"reference", reply->at("reference")}};
            const auto offer = Ask("/peek", reference);
            if (!offer) {
                throw Finished{EndReason::ServiceUnavailable};
            }
            if (Game{offer->at("title_id"), offer->at("version")} != game) {
                Ask("/decline", reference);
                throw Finished{EndReason::VersionMismatch};
            }
            auto accept = Request();
            accept.update(reference);
            const auto view = Ask("/accept", accept);
            if (!view) {
                throw Finished{EndReason::ServiceUnavailable};
            }
            party = view->at("party_id").get<std::string>();
            preparing = false;
            Join(*view);
        }
    }

    void Join(const Json& view) {
        const Json expected{{"party_id", party},
                            {"role", view.at("role")},
                            {"title_id", game.title_id},
                            {"version", game.version},
                            {"peer_id", view.at("peer_id")},
                            {"relay_only", view.at("relay_only")}};
        party_relay_only = view.at("relay_only").get<bool>();
        const auto role = view.at("role").get<std::string>();
        if (view != expected || (role != "host" && role != "guest") ||
            (relay_only && !party_relay_only) || party.size() != 22) {
            throw Finished{EndReason::ServiceUnavailable};
        }
        const auto grant = Ask("/transport/grant", view);
        if (!grant) {
            return; // The next pulse tries again. The server returns the same seat.
        }
        if (grant->at("transport") != "ice-v1" || grant->at("ws_path") != "/transport/ws" ||
            grant->at("relay_port") != 0) {
            throw Finished{EndReason::VersionMismatch};
        }
        admission = grant->at("admission").get<std::string>();
        transport.emplace(Grant{party, admission, bearer, role == "host", party_relay_only},
                          service, static_cast<ssl_ctx_st*>(http.tls_context()),
                          Transport::Hooks{[this](const Launch& value) {
                                               std::scoped_lock lock{mutex};
                                               launch = value;
                                               wake.notify_all();
                                           },
                                           [this](EndReason value) {
                                               std::scoped_lock lock{mutex};
                                               failure = value;
                                               wake.notify_all();
                                           }});
    }

    void KeepParty() {
        const auto view = Ask("/pulse", {{"party_id", party}});
        if (!transport) {
            if (view && !view->at("peer_id").is_null()) {
                Join(*view);
            }
            if (!transport) {
                return;
            }
        }
        UpdateLink();
        if (transport->WantsTurn()) {
            RequestTurn();
        }
        if (service.test_hook) {
            service.test_hook(*transport);
        }
    }

    void UpdateLink() {
        const auto offers = transport->GetOffers();
        Json request{{"party_id", party}, {"admission", admission}};
        const Json proof = request;
        if (offers.direct && !party_relay_only) {
            request["candidate"] = ToJson(*offers.direct);
        }
        if (offers.turn) {
            request["turn_candidate"] = ToJson(*offers.turn);
        }
        auto [status, reply] = Post("/transport/link", request);
        if (status == 403 && request.size() > proof.size() && reply.is_object()) {
            const auto error = reply.value("error", "");
            const bool limited = error == "change_limited";
            transport->Refused(limited || error == "source_mismatch",
                               limited || error == "turn_required");
        }
        std::optional<Json> link;
        if (status == 200 && reply.is_object()) {
            last_reply = Clock::now();
            link = std::move(reply);
        } else {
            link = Ask("/transport/link", proof);
        }
        if (!link || !link->at("linked").get<bool>()) {
            return;
        }
        if (link->at("transport") != "ice-v1" || link->at("relay_only") != party_relay_only ||
            (party_relay_only && link->contains("candidate"))) {
            throw Finished{EndReason::ServiceUnavailable};
        }
        transport->SetLink({link->at("room_admission"), link->at("send_key"),
                            link->at("receive_key"), ToEndpoint(*link, "candidate"),
                            ToEndpoint(*link, "turn_candidate")});
    }

    void RequestTurn() {
        const auto [status, reply] =
            Post("/transport/turn", {{"party_id", party}, {"admission", admission}});
        if (status == 401 || status == 403) {
            throw Finished{EndReason::FriendLeft};
        }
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
};

Session::Session(Game game, bool allow_direct, Events events, Service service)
    : impl{std::make_unique<Impl>(std::move(game), allow_direct, std::move(events),
                                  std::move(service))} {}

Session::~Session() = default;

void Session::Play() {
    std::scoped_lock lock{impl->mutex};
    impl->play = true;
    impl->wake.notify_all();
}

void Session::Ready() {
    std::scoped_lock lock{impl->mutex};
    impl->ready = true;
    impl->wake.notify_all();
}

void Session::Disconnect() {
    impl->Stop();
}

} // namespace FriendPlay
