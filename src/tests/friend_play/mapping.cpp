// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <thread>
#include <utility>

#include <boost/asio.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <catch2/catch_test_macros.hpp>

#include "friend_play/mapping.h"

using namespace FriendPlay;

namespace {

namespace asio = boost::asio;
namespace http = boost::beast::http;
using asio::ip::tcp;
using asio::ip::udp;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

const Gateway Route{"127.0.0.1", "127.0.0.42"};
constexpr u16 Port = 0x4321;
constexpr auto Service = "urn:schemas-upnp-org:service:WANIPConnection:2";
constexpr auto Device = "urn:schemas-upnp-org:device:InternetGatewayDevice:1";

struct Router {
    const asio::ip::address_v4 gateway{asio::ip::make_address_v4(Route.gateway)};
    asio::io_context io;
    udp::socket pmp{io, {gateway, 5351}};
    udp::socket ssdp{io, {gateway, 1900}};
    tcp::acceptor http_server{io, {gateway, 0}};
    const std::string origin{"http://" + Route.gateway + ":" +
                             std::to_string(http_server.local_endpoint().port())};

    template <typename Operation>
    std::size_t Await(Operation operation) {
        io.restart();
        boost::system::error_code error;
        std::size_t length{};
        operation([&](boost::system::error_code ec, std::size_t count = 0) {
            error = ec;
            length = count;
        });
        io.run_for(3s);
        REQUIRE(io.stopped());
        REQUIRE_FALSE(error);
        return length;
    }

    Bytes Datagram(udp::socket& socket, asio::const_buffer response) {
        Bytes request(2048);
        udp::endpoint client;
        request.resize(Await(
            [&](auto done) { socket.async_receive_from(asio::buffer(request), client, done); }));
        REQUIRE(client.address().to_string() == Route.local);
        if (response.size()) {
            socket.send_to(response, client);
        }
        return request;
    }

    void PmpAddress(const Bytes& response = {0, 128, 0, 0, 0, 0, 0, 42, 11, 12, 13, 14}) {
        REQUIRE(Datagram(pmp, asio::buffer(response)) == Bytes{0, 0});
    }

    void PmpLease(u16 requested, const Bytes& response) {
        Bytes request{0, 1, 0, 0, 0x43, 0x21};
        PutBE(request, requested, 2);
        PutBE(request, requested ? 120 : 0, 4);
        REQUIRE(Datagram(pmp, asio::buffer(response)) == request);
    }

    void Search(const std::string& location) {
        PmpAddress({0, 128, 0, 5, 0, 0, 0, 42});
        const auto answer =
            "HTTP/1.1 200 OK\r\nLocation: " + location + "\r\nST: " + Device + "\r\n\r\n";
        const auto data = Datagram(ssdp, asio::buffer(answer));
        const std::string request{data.begin(), data.end()};
        REQUIRE(request.starts_with("M-SEARCH * HTTP/1.1\r\n"));
        REQUIRE(request.find("HOST: " + Route.gateway + ":1900\r\n") != std::string::npos);
        REQUIRE(request.find(std::string{"ST: "} + Device) != std::string::npos);
    }

    std::string Respond(const std::string& action, const std::string& body,
                        http::status status = http::status::ok) {
        tcp::socket socket{io};
        Await([&](auto done) { http_server.async_accept(socket, done); });
        REQUIRE(socket.remote_endpoint().address().to_string() == Route.local);
        boost::beast::flat_buffer buffer;
        http::request<http::string_body> request;
        Await([&](auto done) { http::async_read(socket, buffer, request, done); });
        REQUIRE(request[http::field::host] == origin.substr(7));
        if (action.empty()) {
            REQUIRE(request.method() == http::verb::get);
            REQUIRE(request.target() == "/igd/desc.xml");
        } else {
            REQUIRE(request.method() == http::verb::post);
            REQUIRE(request.target() == "/igd/control");
            REQUIRE(request["SOAPAction"] == std::string{"\""} + Service + "#" + action + "\"");
        }
        http::response<http::string_body> response{status, 11};
        response.set(http::field::location, origin + "/redirect");
        response.keep_alive(false);
        response.body() = body;
        response.prepare_payload();
        http::write(socket, response);
        return request.body();
    }

    void Description(const std::string& control = "control", const std::string& base = {}) {
        Search(origin + "/igd/desc.xml");
        Respond("",
                "<root>" + base +
                    "<device><deviceList><device><serviceList><service>"
                    "<serviceType>" +
                    Service + "</serviceType><controlURL>" + control +
                    "</controlURL></service></serviceList></device></deviceList></device></root>");
    }

    void Soap(const std::string& action, const std::string& fields = {}) {
        const auto request = Respond(
            action, "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body>"
                    "<u:" +
                        action + "Response xmlns:u=\"" + Service + "\">" + fields +
                        "</u:" + action + "Response></s:Body></s:Envelope>");
        REQUIRE(request.find("<u:" + action) != std::string::npos);
        if (action != "GetExternalIPAddress") {
            REQUIRE(request.find("<NewProtocol>UDP</NewProtocol>") != std::string::npos);
            REQUIRE(request.find("<NewExternalPort>17185</NewExternalPort>") != std::string::npos);
        }
        if (action == "AddPortMapping") {
            REQUIRE(request.find("<NewInternalPort>17185</NewInternalPort>") != std::string::npos);
            REQUIRE(request.find("<NewInternalClient>127.0.0.1</NewInternalClient>") !=
                    std::string::npos);
            REQUIRE(request.find("<NewLeaseDuration>120</NewLeaseDuration>") != std::string::npos);
        }
    }

    void UpnpLease(const std::string& lifetime, const std::string& client = Route.local,
                   const std::string& enabled = "1") {
        Soap("GetExternalIPAddress", "<NewExternalIPAddress>11.12.13.14</NewExternalIPAddress>");
        Soap("AddPortMapping");
        const auto entry = "<NewInternalPort>17185</NewInternalPort><NewInternalClient>" + client +
                           "</NewInternalClient><NewEnabled>" + enabled +
                           "</NewEnabled>"
                           "<NewLeaseDuration>" +
                           lifetime + "</NewLeaseDuration>";
        Soap("GetSpecificPortMappingEntry", entry);
    }

    void NoHttp(PortMapping& lease) {
        io.restart();
        tcp::socket socket{io};
        http_server.async_accept(socket, [](auto) {});
        io.run_for(100ms);
        REQUIRE_FALSE(socket.is_open());
        REQUIRE_FALSE(lease.Poll());
        http_server.cancel();
        io.run();
    }
};

void Published(PortMapping& lease, u16 port) {
    const auto until = Clock::now() + 1s;
    while (!lease.Poll() && Clock::now() < until) {
        std::this_thread::sleep_for(5ms);
    }
    REQUIRE(lease.Poll() == Endpoint{"11.12.13.14", port});
}

} // namespace

TEST_CASE("FriendPlay: NAT-PMP renews the assigned UDP port and releases it", "[friend_play]") {
    Router router;
    {
        PortMapping lease{Route, Port};
        router.PmpAddress();
        router.PmpLease(Port, {0, 129, 0, 0, 0, 0, 0, 42, 0x43, 0x21, 0x56, 0x78, 0, 0, 0, 2});
        Published(lease, 0x5678);
        std::this_thread::sleep_for(1050ms);
        REQUIRE(lease.Poll().has_value());
        router.PmpAddress();
        router.PmpLease(0x5678, {0, 129, 0, 0, 0, 0, 0, 43, 0x43, 0x21, 0x67, 0x89, 0, 0, 0, 120});
        std::this_thread::sleep_for(1050ms);
        Published(lease, 0x6789);
    }
    router.PmpLease(0, {});
}

TEST_CASE("FriendPlay: NAT-PMP does not advertise an expired lease", "[friend_play]") {
    Router router;
    PortMapping lease{Route, Port};
    router.PmpAddress();
    router.PmpLease(Port, {0, 129, 0, 0, 0, 0, 0, 42, 0x43, 0x21, 0x56, 0x78, 0, 0, 0, 2});
    Published(lease, 0x5678);
    std::this_thread::sleep_for(2050ms);
    REQUIRE_FALSE(lease.Poll());
}

TEST_CASE("FriendPlay: a late NAT-PMP grant is released after shutdown", "[friend_play]") {
    Router router;
    auto lease = std::make_unique<PortMapping>(Route, Port);
    router.PmpAddress();
    udp::endpoint client;
    Bytes request(13);
    const auto length = router.Await(
        [&](auto done) { router.pmp.async_receive_from(asio::buffer(request), client, done); });
    REQUIRE(length == 12);
    lease.reset();
    const Bytes grant{0, 129, 0, 0, 0, 0, 0, 42, 0x43, 0x21, 0x56, 0x78, 0, 0, 0, 120};
    router.pmp.send_to(asio::buffer(grant), client);
    router.PmpLease(0, {});
}

TEST_CASE("FriendPlay: malformed NAT-PMP replies do not publish a port", "[friend_play]") {
    Router router;
    PortMapping lease{Route, Port};
    SECTION("non-public address") {
        router.PmpAddress({0, 128, 0, 0, 0, 0, 0, 42, 192, 168, 1, 1});
    }
    SECTION("trailing bytes") {
        router.PmpAddress({0, 128, 0, 0, 0, 0, 0, 42, 11, 12, 13, 14, 0});
    }
    SECTION("wrong internal port") {
        router.PmpAddress();
        router.PmpLease(Port, {0, 129, 0, 0, 0, 0, 0, 42, 0x43, 0x22, 0x56, 0x78, 0, 0, 0, 120});
    }
    SECTION("lease longer than requested") {
        router.PmpAddress();
        router.PmpLease(Port, {0, 129, 0, 0, 0, 0, 0, 42, 0x43, 0x21, 0x56, 0x78, 0, 0, 0, 121});
        router.PmpLease(0, {});
    }
    REQUIRE_FALSE(router.Datagram(router.ssdp, asio::buffer("invalid")).empty());
    REQUIRE_FALSE(lease.Poll());
}

TEST_CASE("FriendPlay: UPnP verifies a finite UDP mapping before use and deletes on close",
          "[friend_play]") {
    Router router;
    {
        PortMapping lease{Route, Port};
        router.Description();
        router.UpnpLease("2");
        Published(lease, Port);
        std::this_thread::sleep_for(1050ms);
        REQUIRE(lease.Poll().has_value());
        router.UpnpLease("120");
        std::this_thread::sleep_for(1050ms);
        Published(lease, Port);
    }
    router.Soap("DeletePortMapping");
}

TEST_CASE("FriendPlay: UPnP rejects permanent or foreign entries", "[friend_play]") {
    Router router;
    PortMapping lease{Route, Port};
    router.Description();
    SECTION("permanent") {
        router.UpnpLease("0");
        router.Soap("DeletePortMapping");
    }
    SECTION("disabled") {
        router.UpnpLease("120", Route.local, "0");
        router.Soap("DeletePortMapping");
    }
    SECTION("other client") {
        router.UpnpLease("120", "127.0.0.2");
    }
    router.NoHttp(lease);
}

TEST_CASE("FriendPlay: gateway discovery rejects unsafe targets and malformed answers",
          "[friend_play]") {
    Router router;
    PortMapping lease{Route, Port};
    SECTION("userinfo") {
        router.Search(router.origin + "@127.0.0.2/igd/desc.xml");
    }
    SECTION("duplicate location") {
        router.Search(router.origin + "/igd/desc.xml\r\nLOCATION: " + router.origin + "/other");
    }
    SECTION("redirect") {
        router.Search(router.origin + "/igd/desc.xml");
        router.Respond("", "", http::status::found);
    }
    SECTION("off-gateway URL base") {
        router.Description("control", "<URLBase>http://127.0.0.2/</URLBase>");
    }
    SECTION("absolute control URL") {
        router.Description("http://127.0.0.2/control");
    }
    SECTION("network-path control URL") {
        router.Description("//127.0.0.2/control");
    }
    SECTION("mismatched tags") {
        router.Search(router.origin + "/igd/desc.xml");
        router.Respond("", std::string{"<root><device><serviceList><service><serviceType>"} +
                               Service +
                               "</serviceType><controlURL>/control</controlURL>"
                               "</service></serviceList></device></notroot>");
    }
    SECTION("excessive XML nesting") {
        router.Search(router.origin + "/igd/desc.xml");
        std::string text;
        for (int i = 0; i < 1024; ++i) {
            text += "<device>";
        }
        router.Respond("", text);
    }
    SECTION("forbidden document type") {
        router.Search(router.origin + "/igd/desc.xml");
        router.Respond("", "<!DOCTYPE root><root><device/></root>");
    }
    SECTION("oversized discovery reply") {
        router.Search(router.origin + "/igd/desc.xml\r\nX-Padding: " + std::string(2048, 'a'));
    }
    SECTION("unrelated SOAP action") {
        router.Description();
        router.Respond("GetExternalIPAddress",
                       "<Envelope><Body><Fault>"
                       "<NewExternalIPAddress>11.12.13.14</NewExternalIPAddress>"
                       "</Fault></Body></Envelope>");
    }
    router.NoHttp(lease);
}

TEST_CASE("FriendPlay: an unresponsive gateway does not block shutdown", "[friend_play]") {
    Router router;
    auto lease = std::make_unique<PortMapping>(Route, Port);
    router.PmpAddress({});
    const auto start = Clock::now();
    REQUIRE_FALSE(lease->Poll());
    lease.reset();
    REQUIRE(Clock::now() - start < 150ms);
}
