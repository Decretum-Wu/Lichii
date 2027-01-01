// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <charconv>
#include <chrono>
#include <mutex>
#include <string_view>
#include <utility>

#include <boost/asio.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/property_tree/detail/rapidxml.hpp>

#include "friend_play/mapping.h"

namespace FriendPlay {
namespace {

namespace asio = boost::asio;
namespace http = boost::beast::http;
namespace xml = boost::property_tree::detail::rapidxml;
using asio::ip::address_v4;
using asio::ip::tcp;
using asio::ip::udp;
using Node = xml::xml_node<char>;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr auto Lifetime = 120s;
constexpr std::string_view Device = "urn:schemas-upnp-org:device:InternetGatewayDevice:1";

struct Unavailable {};

void Check(bool valid) {
    if (!valid) {
        throw Unavailable{};
    }
}

bool Private(address_v4 ip) {
    const auto bytes = ip.to_bytes();
    return bytes[0] == 10 || (bytes[0] == 172 && (bytes[1] & 0xf0) == 16) ||
           (bytes[0] == 192 && bytes[1] == 168);
}

u16 Number(std::string_view text) {
    u16 value{};
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    Check(result.ec == std::errc{} && result.ptr == end && value != 0);
    return value;
}

struct Url {
    u16 port;
    std::string path;
};

Url Resolve(std::string_view host, std::string_view value, const Url* base = nullptr) {
    Check(!value.empty() && value.size() <= 1024 &&
          value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
                                  "0123456789-._~/?:=&+") == std::string_view::npos);
    Url result{80, "/"};
    if (value.starts_with("http://")) {
        value.remove_prefix(7);
        auto authority = value.substr(0, value.find('/'));
        value.remove_prefix(authority.size());
        Check(authority.starts_with(host));
        authority.remove_prefix(host.size());
        if (!authority.empty()) {
            Check(authority.front() == ':');
            result.port = Number(authority.substr(1));
        }
    } else {
        Check(base && value.find(':') == std::string_view::npos);
        result = *base;
    }
    Check(!value.starts_with("//"));
    result.path.resize(value.starts_with('/') ? 0 : result.path.rfind('/') + 1);
    result.path += value;
    Check(result.path.find("/..") == std::string::npos);
    return result;
}

std::string_view Name(const Node* node) {
    const std::string_view name{node->name(), node->name_size()};
    return name.substr(name.rfind(':') + 1);
}

const Node* Child(const Node* parent, std::string_view name) {
    const Node* match{};
    for (auto node = parent->first_node(); node; node = node->next_sibling()) {
        if (Name(node) == name) {
            Check(!match);
            match = node;
        }
    }
    Check(match);
    return match;
}

std::string Text(const Node* parent, std::string_view name) {
    const auto node = Child(parent, name);
    Check(!node->first_node() && node->value_size());
    return {node->value(), node->value_size()};
}

struct Xml {
    std::string body;
    xml::xml_document<char> doc;
    const Node* root;

    Xml(std::string text, const std::string& action) : body{std::move(text)} {
        Check(body.find('\0') == std::string::npos);
        int depth = 0;
        for (auto pos = body.find('<'); pos != std::string::npos; pos = body.find('<', pos + 1)) {
            if (body.compare(pos, 4, "<!--") == 0) {
                pos = body.find("-->", pos + 4);
                Check(pos != std::string::npos);
                continue;
            }
            const auto end = body.find_first_of("<>", pos + 1);
            Check(end != std::string::npos && body[end] == '>' && body[pos + 1] != '!');
            if (body[pos + 1] == '/') {
                Check(--depth >= 0);
            } else if (body[pos + 1] != '?' && body[end - 1] != '/') {
                Check(++depth <= 32);
            }
            pos = end;
        }
        Check(depth == 0);
        doc.parse<xml::parse_validate_closing_tags | xml::parse_no_data_nodes>(body.data());
        root = doc.first_node();
        Check(root && !root->next_sibling());
        if (action.empty()) {
            Check(Name(root) == "root");
        } else {
            Check(Name(root) == "Envelope");
            const auto response = Child(root, "Body");
            Check(response->first_node() && !response->first_node()->next_sibling());
            root = Child(response, action + "Response");
        }
    }
};

struct Service {
    std::string type;
    Url control;
};

struct Lease {
    Endpoint endpoint;
    Clock::time_point renew;
    Clock::time_point expires;
};

std::optional<Service> FindService(const Node* device, const std::string& host, const Url& base) {
    for (auto list = device->first_node(); list; list = list->next_sibling()) {
        for (auto node = list->first_node(); node; node = node->next_sibling()) {
            if (Name(list) == "serviceList" && Name(node) == "service") {
                const auto type = Text(node, "serviceType");
                if (type == "urn:schemas-upnp-org:service:WANIPConnection:1" ||
                    type == "urn:schemas-upnp-org:service:WANIPConnection:2" ||
                    type == "urn:schemas-upnp-org:service:WANPPPConnection:1") {
                    return Service{type, Resolve(host, Text(node, "controlURL"), &base)};
                }
            } else if (Name(list) == "deviceList" && Name(node) == "device") {
                if (auto found = FindService(node, host, base)) {
                    return found;
                }
            }
        }
    }
    return {};
}

struct Worker {
    asio::thread_pool pool{1};

    ~Worker() {
        pool.join();
    }
};

asio::thread_pool& RouterWorker() {
    static Worker worker;
    return worker.pool;
}

} // namespace

struct PortMapping::State {
    const address_v4 local;
    const address_v4 gateway;
    const u16 port;
    std::atomic_bool closing{};
    std::mutex mutex;
    Clock::time_point next{};
    std::optional<Lease> active;

    asio::io_context io{1};
    std::optional<Service> service;

    State(const Gateway& route, u16 internal)
        : local{asio::ip::make_address_v4(route.local)},
          gateway{asio::ip::make_address_v4(route.gateway)}, port{internal} {
        Check(port >= 1024 && local.to_string() == route.local &&
              gateway.to_string() == route.gateway &&
              ((Private(local) && Private(gateway)) ||
               (local.is_loopback() && gateway.is_loopback())));
    }

    template <typename Socket, typename Start>
    std::size_t Wait(Socket& socket, Clock::time_point deadline, Start start) {
        io.restart();
        boost::system::error_code error;
        std::size_t length{};
        start([&](boost::system::error_code ec, std::size_t size = 0) {
            error = ec;
            length = size;
        });
        io.run_until(deadline);
        if (!io.stopped()) {
            socket.close(error);
            io.run();
            throw Unavailable{};
        }
        Check(!error);
        return length;
    }

    Bytes Exchange(u16 destination, asio::const_buffer request, std::size_t limit,
                   std::chrono::milliseconds timeout) {
        const auto deadline = Clock::now() + timeout;
        udp::socket socket{io, {local, 0}};
        socket.connect({gateway, destination});
        Wait(socket, deadline, [&](auto done) { socket.async_send(request, done); });
        if (!limit) {
            return {};
        }
        Bytes response(limit + 1);
        const auto count = Wait(socket, deadline, [&](auto done) {
            socket.async_receive(asio::buffer(response), done);
        });
        Check(count <= limit);
        response.resize(count);
        return response;
    }

    Bytes Pmp(const Bytes& request, std::size_t length) {
        auto response = Exchange(5351, asio::buffer(request), length, 400ms);
        if (length) {
            Check(response.size() == length && response[0] == 0 &&
                  response[1] == (request[1] | 128) && response[2] == 0 && response[3] == 0);
        }
        return response;
    }

    Bytes PmpMap(u16 external, std::chrono::seconds lifetime) {
        Bytes request{0, 1, 0, 0};
        PutBE(request, port, 2);
        PutBE(request, external, 2);
        PutBE(request, lifetime.count(), 4);
        return Pmp(request, lifetime == 0s ? 0 : 16);
    }

    Xml Http(const Url& url, const std::string& action = {}, std::string body = {}) {
        const auto deadline = Clock::now() + (closing ? 400ms : 1500ms);
        http::request<http::string_body> request{
            action.empty() ? http::verb::get : http::verb::post, url.path, 11};
        request.set(http::field::host, gateway.to_string() + ":" + std::to_string(url.port));
        request.keep_alive(false);
        if (!action.empty()) {
            request.set(http::field::content_type, "text/xml; charset=\"utf-8\"");
            request.set("SOAPAction", "\"" + service->type + "#" + action + "\"");
            request.body() = std::move(body);
            request.prepare_payload();
        }
        tcp::socket socket{io, {local, 0}};
        Wait(socket, deadline, [&](auto done) { socket.async_connect({gateway, url.port}, done); });
        Wait(socket, deadline, [&](auto done) { http::async_write(socket, request, done); });
        boost::beast::flat_buffer buffer{8192};
        http::response_parser<http::string_body> response;
        response.header_limit(4096);
        response.body_limit(65536);
        Wait(socket, deadline,
             [&](auto done) { http::async_read(socket, buffer, response, done); });
        Check(response.get().result() == http::status::ok);
        return Xml{std::move(response.get().body()), action};
    }

    Service Discover() {
        const auto host = gateway.to_string();
        const auto request =
            "M-SEARCH * HTTP/1.1\r\nHOST: " + host +
            ":1900\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\nST: " + std::string{Device} + "\r\n\r\n";
        const auto reply = Exchange(1900, asio::buffer(request), 2048, 1200ms);
        http::response_parser<http::empty_body> parser;
        parser.skip(true);
        boost::system::error_code error;
        const auto size = parser.put(asio::buffer(reply), error);
        const auto& answer = parser.get();
        Check(!error && parser.is_done() && size == reply.size() && answer.result_int() == 200 &&
              answer.count(http::field::location) == 1 && answer["ST"] == Device && !closing);
        const auto location = Resolve(host, answer[http::field::location]);
        const auto description = Http(location);
        const auto root = description.root;
        const auto base =
            root->first_node("URLBase") ? Resolve(host, Text(root, "URLBase")) : location;
        const auto found = FindService(Child(root, "device"), host, base);
        Check(found.has_value());
        return *found;
    }

    Xml Soap(const std::string& action, const std::string& arguments = {}) {
        const auto& type = service->type;
        const auto body =
            "<?xml version=\"1.0\"?>"
            "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
            "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:" +
            action + " xmlns:u=\"" + type + "\">" + arguments + "</u:" + action +
            "></s:Body></s:Envelope>";
        return Http(service->control, action, body);
    }

    std::string MappingKey() const {
        return "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + std::to_string(port) +
               "</NewExternalPort><NewProtocol>UDP</NewProtocol>";
    }

    void Withdraw() {
        std::scoped_lock lock{mutex};
        active.reset();
    }

    void Remove() {
        Withdraw();
        try {
            if (service) {
                Soap("DeletePortMapping", MappingKey());
            } else {
                PmpMap(0, 0s);
            }
        } catch (...) {
        }
    }

    Lease MapUpnp() {
        if (!service) {
            service = Discover();
        }
        Check(!closing);
        const auto address = Soap("GetExternalIPAddress");
        Endpoint external{Text(address.root, "NewExternalIPAddress"), port};
        Check(IsPublic(external) &&
              asio::ip::make_address_v4(external.ip).to_string() == external.ip && !closing);
        const auto start = Clock::now();
        Soap("AddPortMapping", MappingKey() + "<NewInternalPort>" + std::to_string(port) +
                                   "</NewInternalPort><NewInternalClient>" + local.to_string() +
                                   "</NewInternalClient><NewEnabled>1</NewEnabled>"
                                   "<NewPortMappingDescription>Lichii</NewPortMappingDescription>"
                                   "<NewLeaseDuration>" +
                                   std::to_string(Lifetime.count()) + "</NewLeaseDuration>");
        bool ours = true;
        try {
            Check(!closing);
            const auto entry = Soap("GetSpecificPortMappingEntry", MappingKey());
            ours = false;
            Check(Text(entry.root, "NewInternalClient") == local.to_string() &&
                  Number(Text(entry.root, "NewInternalPort")) == port);
            ours = true;
            const auto enabled = Text(entry.root, "NewEnabled");
            Check(enabled == "1" || enabled == "true");
            const std::chrono::seconds duration{Number(Text(entry.root, "NewLeaseDuration"))};
            Check(duration >= 2s && duration <= Lifetime);
            return {std::move(external), start + duration / 2, start + duration};
        } catch (...) {
            if (ours) {
                Remove();
            } else {
                Withdraw();
            }
            throw;
        }
    }

    Lease MapPmp() {
        const auto response = Pmp({0, 0}, 12);
        const auto ip = address_v4{static_cast<u32>(GetBE(View{response}.subspan(8)))};
        Endpoint external{ip.to_string(), port};
        Check(IsPublic(external) && !closing);
        const auto start = Clock::now();
        const auto reply = PmpMap(active ? active->endpoint.port : port, Lifetime);
        const View data{reply};
        Check(GetBE(data.subspan(8, 2)) == port);
        external.port = static_cast<u16>(GetBE(data.subspan(10, 2)));
        const std::chrono::seconds duration{GetBE(data.subspan(12, 4))};
        if (duration < 2s || duration > Lifetime || !IsPublic(external)) {
            Remove();
            throw Unavailable{};
        }
        return {std::move(external), start + duration / 2, start + duration};
    }

    Lease Acquire() {
        if (!service) {
            try {
                return MapPmp();
            } catch (...) {
                Check(!active && !closing);
            }
        }
        return MapUpnp();
    }

    void Refresh() {
        if (closing) {
            return;
        }
        try {
            auto lease = Acquire();
            std::scoped_lock lock{mutex};
            next = lease.renew;
            active = std::move(lease);
        } catch (...) {
            std::scoped_lock lock{mutex};
            if (!active || Clock::now() >= active->expires) {
                active.reset();
                service.reset();
            }
            next = Clock::now() + (active ? 5s : 60s);
        }
    }
};

PortMapping::PortMapping(Gateway route, u16 port) {
    try {
        state = std::make_shared<State>(route, port);
        Poll();
    } catch (...) {
        state.reset();
    }
}

PortMapping::~PortMapping() {
    if (state) {
        state->closing = true;
        asio::post(RouterWorker(), [owner = std::move(state)] {
            if (owner->active && Clock::now() < owner->active->expires) {
                owner->Remove();
            }
        });
    }
}

std::optional<Endpoint> PortMapping::Poll(bool acquire) {
    if (!state) {
        return {};
    }
    const auto now = Clock::now();
    std::scoped_lock lock{state->mutex};
    if (now >= state->next && (acquire || state->active)) {
        state->next = Clock::time_point::max();
        asio::post(RouterWorker(), [owner = state] { owner->Refresh(); });
    }
    if (state->active && now < state->active->expires) {
        return state->active->endpoint;
    }
    return {};
}

} // namespace FriendPlay
