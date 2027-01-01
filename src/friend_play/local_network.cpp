// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "friend_play/local_network.h"

#include <bit>
#include <cstring>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>

#include <iphlpapi.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/rtnetlink.h>
#endif
#endif

namespace FriendPlay {
namespace {

std::string Address(int family, const void* address) {
    char text[INET6_ADDRSTRLEN]{};
    return inet_ntop(family, address, text, sizeof(text)) ? text : "";
}

bool IsPrivate(std::uint32_t ip) {
    return (ip >> 24) == 10 || (ip >> 20) == 0xac1 || (ip >> 16) == 0xc0a8;
}

std::uint32_t ParsePrivate(std::string_view ip) {
    in_addr address{};
    if (ip.size() >= INET_ADDRSTRLEN ||
        inet_pton(AF_INET, std::string{ip}.c_str(), &address) != 1 ||
        Address(AF_INET, &address) != ip) {
        return 0;
    }
    const auto host = ntohl(address.s_addr);
    return IsPrivate(host) ? host : 0;
}

bool IsGlobal(const in6_addr& address) {
    std::uint32_t word{};
    std::memcpy(&word, address.s6_addr, sizeof(word));
    const auto prefix = ntohl(word);
    return (prefix >> 29) == 1 && (prefix & 0xfffffe00u) != 0x20010000u && prefix != 0x20010db8u &&
           (prefix >> 16) != 0x2002 && (prefix >> 16) != 0x3ffe &&
           (prefix & 0xfffff000u) != 0x3fff0000u;
}

struct Sources {
    in_addr local{};
    in_addr gateway{};
    std::uint32_t mask{};
    in6_addr ipv6{};
};

#ifdef _WIN32

void ReadRoute(Sources& sources, ADDRESS_FAMILY family, const char* target) {
    SOCKADDR_INET destination{};
    destination.si_family = family;
    void* address = family == AF_INET ? static_cast<void*>(&destination.Ipv4.sin_addr)
                                      : static_cast<void*>(&destination.Ipv6.sin6_addr);
    DWORD index{};
    MIB_IPFORWARD_ROW2 route{};
    MIB_UNICASTIPADDRESS_ROW source{};
    if (inet_pton(family, target, address) != 1 ||
        GetBestInterfaceEx(reinterpret_cast<sockaddr*>(&destination), &index) != NO_ERROR ||
        GetBestRoute2(nullptr, index, nullptr, &destination, 0, &route, &source.Address) !=
            NO_ERROR ||
        route.DestinationPrefix.PrefixLength != 0 || source.Address.si_family != family) {
        return;
    }
    const auto type = route.InterfaceLuid.Info.IfType;
    if (type == IF_TYPE_SOFTWARE_LOOPBACK || type == IF_TYPE_TUNNEL || type == IF_TYPE_PPP) {
        return;
    }
    source.InterfaceLuid = route.InterfaceLuid;
    if (GetUnicastIpAddressEntry(&source) != NO_ERROR || source.SkipAsSource ||
        source.DadState != IpDadStatePreferred) {
        return;
    }
    if (family == AF_INET6) {
        sources.ipv6 = source.Address.Ipv6.sin6_addr;
    } else if (source.OnLinkPrefixLength > 0 && source.OnLinkPrefixLength <= 32) {
        sources.local = source.Address.Ipv4.sin_addr;
        sources.mask = 0xffffffffu << (32 - source.OnLinkPrefixLength);
        if (route.NextHop.si_family == AF_INET) {
            sources.gateway = route.NextHop.Ipv4.sin_addr;
        }
    }
}

#elif defined(__linux__) || defined(__APPLE__)

struct Route {
    unsigned int index{};
    in_addr gateway{};
    unsigned char source[sizeof(in6_addr)]{};
};

#ifdef __linux__

Route Lookup(int fd, int family, const char* target, unsigned int flags) {
    struct {
        nlmsghdr header;
        rtmsg route;
        rtattr attribute;
        unsigned char address[sizeof(in6_addr)];
    } request{};
    const auto size = family == AF_INET ? sizeof(in_addr) : sizeof(in6_addr);
    request.header.nlmsg_len = NLMSG_LENGTH(sizeof(rtmsg) + RTA_LENGTH(size));
    request.header.nlmsg_type = RTM_GETROUTE;
    request.header.nlmsg_flags = NLM_F_REQUEST;
    request.route.rtm_family = family;
    request.route.rtm_dst_len = size * 8;
    request.route.rtm_flags = flags;
    request.attribute.rta_type = RTA_DST;
    request.attribute.rta_len = RTA_LENGTH(size);
    if (inet_pton(family, target, request.address) != 1 ||
        send(fd, &request, request.header.nlmsg_len, 0) < 0) {
        return {};
    }

    alignas(nlmsghdr) unsigned char buffer[4096];
    const auto length = recv(fd, buffer, sizeof(buffer), 0);
    const auto* header = reinterpret_cast<const nlmsghdr*>(buffer);
    if (length < static_cast<int>(NLMSG_LENGTH(sizeof(rtmsg))) || !NLMSG_OK(header, length) ||
        header->nlmsg_type != RTM_NEWROUTE || header->nlmsg_len < NLMSG_LENGTH(sizeof(rtmsg))) {
        return {};
    }
    const auto* route = static_cast<const rtmsg*>(NLMSG_DATA(header));
    if (route->rtm_type != RTN_UNICAST || route->rtm_family != family ||
        (flags == RTM_F_FIB_MATCH && route->rtm_dst_len != 0)) {
        return {};
    }
    Route result;
    int remaining = RTM_PAYLOAD(header);
    for (auto* attr = RTM_RTA(route); RTA_OK(attr, remaining); attr = RTA_NEXT(attr, remaining)) {
        const auto bytes = RTA_PAYLOAD(attr);
        if (attr->rta_type == RTA_OIF && bytes == sizeof(result.index)) {
            std::memcpy(&result.index, RTA_DATA(attr), bytes);
        } else if (attr->rta_type == RTA_PREFSRC && bytes == size) {
            std::memcpy(result.source, RTA_DATA(attr), bytes);
        } else if (attr->rta_type == RTA_GATEWAY && family == AF_INET && bytes == sizeof(in_addr)) {
            std::memcpy(&result.gateway, RTA_DATA(attr), bytes);
        }
    }
    return result;
}

Route DefaultRoute(int family, const char* target) {
    const int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0) {
        return {};
    }
    const auto match = Lookup(fd, family, target, RTM_F_FIB_MATCH);
    const auto selected = match.index ? Lookup(fd, family, target, 0) : Route{};
    close(fd);
    return match.index == selected.index ? selected : Route{};
}

#else

Route DefaultRoute(int family, const char* target) {
    const int fd = socket(family, SOCK_DGRAM, 0);
    if (fd < 0) {
        return {};
    }
    Route result;
    sockaddr_storage endpoint{};
    auto* addr = reinterpret_cast<sockaddr*>(&endpoint);
    addr->sa_family = family;
    addr->sa_len = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    auto* v4 = reinterpret_cast<sockaddr_in*>(addr);
    auto* v6 = reinterpret_cast<sockaddr_in6*>(addr);
    void* ip =
        family == AF_INET ? static_cast<void*>(&v4->sin_addr) : static_cast<void*>(&v6->sin6_addr);
    if (family == AF_INET) {
        v4->sin_port = htons(9);
    } else {
        v6->sin6_port = htons(9);
    }
    socklen_t length = addr->sa_len;
    if (inet_pton(family, target, ip) == 1 && connect(fd, addr, length) == 0 &&
        getsockname(fd, addr, &length) == 0) {
        std::memcpy(result.source, ip, family == AF_INET ? sizeof(in_addr) : sizeof(in6_addr));
    }
    close(fd);
    return result;
}

#endif

void ReadRoute(Sources& sources, int family, const char* target) {
    const auto selected = DefaultRoute(family, target);
    const in6_addr empty{};
    if (std::memcmp(selected.source, &empty, sizeof(empty)) == 0) {
        return;
    }
    ifaddrs* interfaces{};
    if (getifaddrs(&interfaces) != 0) {
        return;
    }
    for (auto* entry = interfaces; entry; entry = entry->ifa_next) {
        if (!entry->ifa_addr || entry->ifa_addr->sa_family != family ||
            (entry->ifa_flags & (IFF_UP | IFF_RUNNING | IFF_LOOPBACK | IFF_POINTOPOINT)) !=
                (IFF_UP | IFF_RUNNING) ||
            (selected.index && if_nametoindex(entry->ifa_name) != selected.index)) {
            continue;
        }
        if (family == AF_INET && entry->ifa_netmask && (entry->ifa_flags & IFF_BROADCAST)) {
            const auto local = reinterpret_cast<sockaddr_in*>(entry->ifa_addr)->sin_addr;
            if (std::memcmp(&local, selected.source, sizeof(local)) == 0) {
                sources.local = local;
                const auto* mask = reinterpret_cast<sockaddr_in*>(entry->ifa_netmask);
                sources.mask = ntohl(mask->sin_addr.s_addr);
                sources.gateway = selected.gateway;
                break;
            }
        } else if (family == AF_INET6) {
            const auto local = reinterpret_cast<sockaddr_in6*>(entry->ifa_addr)->sin6_addr;
            if (std::memcmp(&local, selected.source, sizeof(local)) == 0) {
                sources.ipv6 = local;
                break;
            }
        }
    }
    freeifaddrs(interfaces);
}

#endif

} // namespace

bool IsGlobalUnicast(const std::string& ip) {
    in6_addr address{};
    return ip.size() < INET6_ADDRSTRLEN && inet_pton(AF_INET6, ip.c_str(), &address) == 1 &&
           IsGlobal(address) && Address(AF_INET6, &address) == ip;
}

bool LocalNetwork::Contains(std::string_view ip) const {
    const auto hosts = ~mask;
    if (!std::has_single_bit(hosts + 1) || hosts < 3 || ip == local || ip == gateway) {
        return false;
    }
    const auto self = ParsePrivate(local);
    const auto peer = ParsePrivate(ip);
    const auto network = self & mask;
    const auto broadcast = network | hosts;
    return self > network && self < broadcast && peer > network && peer < broadcast;
}

LocalNetwork GetLocalNetwork() {
    Sources sources;
#if defined(_WIN32) || defined(__linux__) || defined(__APPLE__)
    ReadRoute(sources, AF_INET, "192.0.2.1");
    ReadRoute(sources, AF_INET6, "2001:db8::1");
#endif
    LocalNetwork network;
    if (IsPrivate(ntohl(sources.local.s_addr))) {
        network.local = Address(AF_INET, &sources.local);
        network.mask = sources.mask;
        const auto gateway = Address(AF_INET, &sources.gateway);
        if (network.Contains(gateway)) {
            network.gateway = gateway;
        }
    }
    if (IsGlobal(sources.ipv6)) {
        network.ipv6 = Address(AF_INET6, &sources.ipv6);
    }
    return network;
}

} // namespace FriendPlay
