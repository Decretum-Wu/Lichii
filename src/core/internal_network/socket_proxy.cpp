// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstring>

#include "common/assert.h"
#include "common/logging.h"
#include "common/zstd_compression.h"
#include "core/internal_network/local_redirect.h"
#include "core/internal_network/network.h"
#include "core/internal_network/network_interface.h"
#include "core/internal_network/room_source.h"
#include "core/internal_network/socket_proxy.h"
#include "network/network.h"

#ifdef __unix__
#include <sys/socket.h>
#endif

namespace Network {

namespace {
enum class Route { Native, Room, Blocked };

bool IsUdp(Protocol protocol) {
    return protocol == Protocol::UDP || protocol == Protocol::IP ||
           protocol == Protocol::Unspecified;
}

bool IsRoomAddress(const IPv4Address& ip) {
    return ip[0] == 192 && ip[1] == 168;
}

bool IsMulticast(const IPv4Address& ip) {
    return (ip[0] & 0xf0) == 0xe0;
}

Route Destination(const SockAddrIn& addr) {
    if (addr.family == Domain::INET6) {
        constexpr std::array<u8, 12> mapped{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 255, 255};
        const auto& ip = addr.ip6;
        if (std::equal(mapped.begin(), mapped.end(), ip.begin())) {
            return Destination({Domain::INET, {ip[12], ip[13], ip[14], ip[15]}, addr.portno});
        }
        return LocalRedirect::IsLoopback(addr) || (ip[0] & 0xe0) == 0x20 ? Route::Native
                                                                         : Route::Blocked;
    }
    if (addr.family != Domain::INET)
        return Route::Blocked;
    const auto& ip = addr.ip;
    if (IsRoomAddress(ip) || ip == IPv4Address{255, 255, 255, 255} || IsMulticast(ip))
        return Route::Room;
    if (ip[0] == 0 || ip[0] == 10 || (ip[0] == 100 && (ip[1] & 0xc0) == 64) ||
        (ip[0] == 169 && ip[1] == 254) || (ip[0] == 172 && (ip[1] & 0xf0) == 16) || ip[0] >= 240)
        return Route::Blocked;
    return Route::Native;
}

struct RoomBinding {
    const ProxySocket* owner;
    Protocol protocol;
    SockAddrIn endpoint;
    bool reuse_addr;
    bool reuse_port;
    bool local_identity;
    bool automatic;
};
// Always acquired after the owning socket's packets_mutex; never calls a socket.
struct RoomBindings {
    std::mutex mutex;
    std::vector<RoomBinding> entries;
    u16 next_ephemeral_port = 49152;
};

RoomBindings& GetBindings() {
    // BSD descriptors can survive service teardown. Keep the small registry alive until
    // process exit, so their late destructors never use destroyed statics from another TU.
    static auto* const registry = new RoomBindings;
    return *registry;
}

void ReleaseBinding(const ProxySocket* socket) {
    auto& registry = GetBindings();
    std::lock_guard guard(registry.mutex);
    std::erase_if(registry.entries,
                  [socket](const auto& binding) { return binding.owner == socket; });
}

bool Wildcard(const IPv4Address& ip) {
    return ip == IPv4Address{};
}
} // namespace

ProxySocket::ProxySocket(LocalAddressProvider addresses) : local_addresses{std::move(addresses)} {}

ProxySocket::~ProxySocket() {
    Close();
}

void ProxySocket::DiscardPackets() {
    std::lock_guard guard(packets_mutex);
    received_packets = {};
    front_read_offset = 0;
}

bool ProxySocket::MatchesPacket(const ProxyPacket& packet) const {
    if (closed || !is_bound || packet.local_endpoint.family != Domain::INET ||
        packet.remote_endpoint.family != Domain::INET ||
        (protocol != packet.protocol &&
         !(socket_type == Type::DGRAM && IsUdp(protocol) && IsUdp(packet.protocol))) ||
        local_endpoint.portno != packet.remote_endpoint.portno) {
        return false;
    }
    if (!broadcast && packet.broadcast && !IsMulticast(packet.remote_endpoint.ip)) {
        LOG_INFO(Network, "Received broadcast packet, but not configured for broadcast mode");
        return false;
    }
    return true;
}

bool ProxySocket::AcceptsProxyPacket(const ProxyPacket& packet) {
    std::lock_guard guard(packets_mutex);
    return MatchesPacket(packet);
}

void ProxySocket::HandleProxyPacket(const ProxyPacket& packet) {
    {
        // Runs on the room thread, while the game thread may bind, close or reconfigure the socket.
        // Check again: the socket may have changed since AcceptsProxyPacket.
        std::lock_guard guard(packets_mutex);
        if (!MatchesPacket(packet)) {
            return;
        }
        received_packets.push(packet);
    }
    // A MSG_PEEK reader leaves the packet queued, so every waiter must see it
    packets_cv.notify_all();
}

std::optional<PollEvents> ProxySocket::EmulatedPoll(PollEvents events) {
    std::lock_guard guard(packets_mutex);
    PollEvents revents{};
    // A queued packet reads at once. So does a closed socket, whose reads fail, and a stream,
    // whose reads report its end while nothing is queued (see Recv).
    if (closed || !received_packets.empty() || socket_type == Type::STREAM) {
        revents |= events & (PollEvents::In | PollEvents::RdNorm);
    }
    // Sends go to the room without waiting.
    revents |= events & PollEvents::Out;
    return revents;
}

template <typename T>
Errno ProxySocket::SetSockOpt(SOCKET fd_, int option, T value) {
    LOG_DEBUG(Network, "(STUBBED) called");
    return Errno::SUCCESS;
}

Errno ProxySocket::Initialize(Domain domain, Type type, Protocol socket_protocol) {
    if (domain != Domain::INET) {
        return Errno::AFNOSUPPORT;
    }
    {
        std::lock_guard guard(packets_mutex);
        socket_type = type;
        protocol = socket_protocol;
    }
    SetSockOpt(fd, SO_TYPE, type);

    return Errno::SUCCESS;
}

std::pair<ProxySocket::AcceptResult, Errno> ProxySocket::Accept() {
    LOG_WARNING(Network, "(STUBBED) called");
    return {AcceptResult{}, Errno::SUCCESS};
}

Errno ProxySocket::Connect(SockAddrIn addr_in) {
    if (addr_in.family == Domain::INET6) {
        return Errno::AFNOSUPPORT;
    }
    LOG_WARNING(Network, "(STUBBED) called");
    return Errno::SUCCESS;
}

std::pair<SockAddrIn, Errno> ProxySocket::GetPeerName() {
    LOG_WARNING(Network, "(STUBBED) called");
    return {SockAddrIn{}, Errno::SUCCESS};
}

std::pair<SockAddrIn, Errno> ProxySocket::GetSockName() {
    std::lock_guard guard(packets_mutex);
    if (closed) {
        return {SockAddrIn{}, Errno::BADF};
    }

    auto endpoint = local_endpoint;
    if (!is_bound) {
        endpoint.family = Domain::INET;
    }
    return {endpoint, Errno::SUCCESS};
}

Errno ProxySocket::Bind(SockAddrIn addr) {
    return Bind(addr, {});
}

Errno ProxySocket::Bind(SockAddrIn addr, const std::function<Errno(u16)>& reserve_port) {
    std::lock_guard guard(packets_mutex);
    if (closed) {
        return Errno::BADF;
    }
    if (is_bound) {
        return Errno::INVAL;
    }
    if (addr.family != Domain::INET) {
        return Errno::INVAL;
    }

    bool local_bind = false;
    const auto member = GetRoomMember().lock();
    const auto identity = member ? member->GetENetIdentity() : std::nullopt;
    if (member) {
        if (IsDirectLanActive() || !identity) {
            return Errno::NOTCONN;
        }
        std::vector<IPv4Address> local, peers;
        if (local_addresses) {
            local = local_addresses();
        } else {
            for (const auto& adapter : GetAvailableNetworkInterfaces(true)) {
                local.push_back(TranslateIPv4(adapter.ip_address));
            }
        }
        for (const auto& peer : member->GetMemberInformationSnapshot()) {
            if (peer.fake_ip != identity->ip)
                peers.push_back(peer.fake_ip);
        }
        local_bind = IsRoomLocalBind(addr.ip, identity->ip, local, peers);
        if (!local_bind)
            return Errno::INVAL;
    }

    auto binding_protocol = protocol;
    if (protocol == Protocol::Unspecified || protocol == Protocol::IP) {
        if (socket_type == Type::STREAM) {
            binding_protocol = Protocol::TCP;
        } else if (socket_type == Type::DGRAM) {
            binding_protocol = Protocol::UDP;
        }
    }
    auto& registry = GetBindings();
    std::lock_guard registry_guard(registry.mutex);
    const auto occupied = [&](u16 port, bool automatic) {
        bool shared_addr = reuse_addr, shared_port = reuse_port;
        for (const auto& binding : registry.entries) {
            if (binding.protocol != binding_protocol || binding.endpoint.portno != port ||
                !((local_bind && binding.local_identity) || Wildcard(addr.ip) ||
                  Wildcard(binding.endpoint.ip) || addr.ip == binding.endpoint.ip)) {
                continue;
            }
            shared_addr &= binding.reuse_addr;
            shared_port &= binding.reuse_port;
            if (automatic || binding.automatic || (!shared_addr && !shared_port))
                return true;
        }
        return false;
    };
    const u16 requested_port = addr.portno;
    if (requested_port == 0) {
        bool available = false;
        for (u32 attempts = 0; attempts < 16384; ++attempts) {
            const u16 candidate = registry.next_ephemeral_port;
            registry.next_ephemeral_port = candidate == 65535 ? 49152 : candidate + 1;
            if (occupied(candidate, true))
                continue;
            if (reserve_port) {
                const auto error = reserve_port(candidate);
                if (error == Errno::ADDRINUSE)
                    continue;
                if (error != Errno::SUCCESS)
                    return error;
            }
            addr.portno = candidate;
            available = true;
            break;
        }
        if (!available) {
            return Errno::ADDRINUSE;
        }
    } else if (occupied(addr.portno, false)) {
        return Errno::ADDRINUSE;
    }
    if (member) {
        const auto current = member->GetENetIdentity();
        if (!current || current->generation != identity->generation)
            return Errno::NOTCONN;
    }
    registry.entries.push_back(
        {this, binding_protocol, addr, reuse_addr, reuse_port, local_bind, requested_port == 0});
    local_endpoint = addr;
    room_local_bind = local_bind;
    is_bound = true;
    LOG_INFO(Network, "Room socket bound requested_port={} assigned_port={} protocol={}",
             requested_port, addr.portno, binding_protocol);
    return Errno::SUCCESS;
}

Errno ProxySocket::Listen(s32 backlog) {
    LOG_WARNING(Network, "(STUBBED) called");
    return Errno::SUCCESS;
}

Errno ProxySocket::Shutdown(ShutdownHow how) {
    LOG_WARNING(Network, "(STUBBED) called");
    return Errno::SUCCESS;
}

std::pair<s32, Errno> ProxySocket::Recv(int flags, std::span<u8> message) {
    u32 msg_flags = 0;
    return RecvMsg(flags, message, nullptr, msg_flags);
}

std::pair<s32, Errno> ProxySocket::RecvFrom(int flags, std::span<u8> message, SockAddrIn* addr) {
    u32 msg_flags = 0;
    return Receive(flags, message, addr, msg_flags);
}

std::pair<s32, Errno> ProxySocket::RecvMsg(int flags, std::span<u8> message, SockAddrIn* addr,
                                           u32& msg_flags) {
    msg_flags = 0;
    {
        // Room TCP sockets have no peer (Connect and Send are stubs). Report an empty queue as the
        // end of the stream, as before, instead of blocking the bsd service until the timeout.
        std::lock_guard guard(packets_mutex);
        if (closed) {
            return {-1, Errno::BADF};
        }
        if (socket_type == Type::STREAM && received_packets.empty()) {
            return {0, Errno::SUCCESS};
        }
    }
    return Receive(flags, message, addr, msg_flags);
}

std::pair<s32, Errno> ProxySocket::Receive(int flags, std::span<u8> message, SockAddrIn* addr,
                                           u32& msg_flags) {
    ASSERT((flags & ~(FLAG_MSG_PEEK | FLAG_MSG_DONTWAIT)) == 0);
    ASSERT(message.size() < static_cast<size_t>((std::numeric_limits<int>::max)()));

    std::unique_lock lock(packets_mutex);
    if (closed) {
        return {-1, Errno::BADF};
    }
    if (received_packets.empty()) {
        if (!blocking || (flags & FLAG_MSG_DONTWAIT) != 0) {
            return {-1, Errno::AGAIN};
        }
        // TODO (flTobi): Verify the timeout behavior and break when connection is lost
        // When receive_timeout is set to zero, the socket is supposed to wait indefinitely until a
        // packet arrives. In order to prevent lost packets from hanging the emulation thread, we set
        // the timeout to 5s instead. An expired wait is reported like an SO_RCVTIMEO timeout.
        const u32 timeout = receive_timeout == 0 ? 5000 : receive_timeout;
        if (!packets_cv.wait_for(lock, std::chrono::milliseconds{timeout},
                                 [this] { return closed || !received_packets.empty(); })) {
            return {-1, Errno::AGAIN};
        }
        if (closed) {
            return {-1, Errno::BADF};
        }
    }

    return ReceivePacket(flags, message, addr, message.size(), msg_flags);
}

std::pair<s32, Errno> ProxySocket::ReceivePacket(int flags, std::span<u8> message, SockAddrIn* addr,
                                                 std::size_t max_length, u32& msg_flags) {
    const ProxyPacket& packet = received_packets.front();
    if (addr) {
        addr->family = Domain::INET;
        addr->ip = packet.local_endpoint.ip;         // The senders ip address
        addr->portno = packet.local_endpoint.portno; // The senders port number
    }

    const std::span<const u8> unread = std::span{packet.data}.subspan(front_read_offset);
    const std::size_t read_bytes = (std::min)(unread.size(), max_length);
    if (read_bytes != 0) {
        std::memcpy(message.data(), unread.data(), read_bytes);
    }

    // Unlike a stream's, the part of a datagram that does not fit is never read: report it.
    if (socket_type != Type::STREAM && read_bytes < unread.size()) {
        msg_flags |= FLAG_MSG_TRUNC;
    }

    if ((flags & FLAG_MSG_PEEK) != 0) {
        return {static_cast<s32>(read_bytes), Errno::SUCCESS};
    }

    if (socket_type == Type::STREAM && read_bytes < unread.size()) {
        // Keep the unread part of the stream for the next call
        front_read_offset += read_bytes;
    } else {
        // Like BSD recv(), the rest of a datagram that does not fit is discarded
        received_packets.pop();
        front_read_offset = 0;
    }

    return {static_cast<s32>(read_bytes), Errno::SUCCESS};
}

std::pair<s32, Errno> ProxySocket::Send(std::span<const u8> message, int flags) {
    std::lock_guard guard(packets_mutex);
    if (closed) {
        return {-1, Errno::BADF};
    }
    LOG_WARNING(Network, "(STUBBED) called");
    ASSERT(message.size() < static_cast<size_t>((std::numeric_limits<int>::max)()));
    ASSERT((flags & ~FLAG_MSG_DONTWAIT) == 0);

    return {static_cast<s32>(0), Errno::SUCCESS};
}

std::pair<s32, Errno> ProxySocket::SendTo(u32 flags, std::span<const u8> message,
                                          const SockAddrIn* addr) {
    ASSERT((flags & ~FLAG_MSG_DONTWAIT) == 0);
    if (!addr)
        return {-1, Errno::INVAL};

    ProxyPacket packet;
    bool bound, local_bind;
    {
        std::lock_guard guard(packets_mutex);
        if (closed) {
            return {-1, Errno::BADF};
        }
        if (addr->family != Domain::INET) {
            return {-1, Errno::AFNOSUPPORT};
        }
        bound = is_bound;
        local_bind = room_local_bind;
        packet.local_endpoint = local_endpoint;
        packet.protocol = protocol;
        packet.broadcast = IsMulticast(addr->ip) || (broadcast && addr->ip[3] == 255);
    }

    if (!bound) {
        LOG_ERROR(Network, "ProxySocket is not bound!");
        return {static_cast<s32>(message.size()), Errno::SUCCESS};
    }

    const auto room_member = Network::GetRoomMember().lock();
    if (room_member && !room_member->IsConnected()) {
        return {-1, Errno::CONNRESET};
    }

    packet.remote_endpoint = *addr;

    if (!local_bind || !room_member)
        return {-1, Errno::NOTCONN};
    const auto identity = room_member->GetENetIdentity();
    if (!identity)
        return {-1, Errno::CONNRESET};
    packet.local_endpoint.ip = identity->ip;
    packet.enet_generation = identity->generation;

    packet.data = Common::Compression::CompressDataZSTDDefault(message.data(), message.size());
    if (!room_member->SendProxyPacket(packet))
        return {-1, Errno::CONNRESET};

    return {static_cast<s32>(message.size()), Errno::SUCCESS};
}

Errno ProxySocket::Close() {
    {
        std::lock_guard guard(packets_mutex);
        fd = INVALID_SOCKET;
        closed = true;
        if (is_bound)
            ReleaseBinding(this);
        received_packets = {};
        front_read_offset = 0;
    }
    packets_cv.notify_all();

    return Errno::SUCCESS;
}

Errno ProxySocket::SetLinger(bool enable, u32 linger) {
    struct Linger {
        u16 linger_enable;
        u16 linger_time;
    } values;
    values.linger_enable = enable ? 1 : 0;
    values.linger_time = static_cast<u16>(linger);

    return SetSockOpt(fd, SO_LINGER, values);
}

Errno ProxySocket::SetReuseAddr(bool enable) {
    {
        std::lock_guard guard(packets_mutex);
        reuse_addr = enable;
        if (is_bound) {
            auto& registry = GetBindings();
            std::lock_guard registry_guard(registry.mutex);
            for (auto& binding : registry.entries) {
                if (binding.owner == this) {
                    binding.reuse_addr = enable;
                }
            }
        }
    }
    return SetSockOpt<u32>(fd, SO_REUSEADDR, enable ? 1 : 0);
}

Errno ProxySocket::SetReusePort(bool enable) {
    std::lock_guard guard(packets_mutex);
    reuse_port = enable;
    if (is_bound) {
        auto& registry = GetBindings();
        std::lock_guard registry_guard(registry.mutex);
        for (auto& binding : registry.entries) {
            if (binding.owner == this) {
                binding.reuse_port = enable;
            }
        }
    }
    return Errno::SUCCESS;
}

Errno ProxySocket::SetBroadcast(bool enable) {
    {
        std::lock_guard guard(packets_mutex);
        broadcast = enable;
    }
    return SetSockOpt<u32>(fd, SO_BROADCAST, enable ? 1 : 0);
}

Errno ProxySocket::SetSndBuf(u32 value) {
    return SetSockOpt(fd, SO_SNDBUF, value);
}

Errno ProxySocket::SetKeepAlive(bool enable) {
    return Errno::SUCCESS;
}

Errno ProxySocket::SetRcvBuf(u32 value) {
    return SetSockOpt(fd, SO_RCVBUF, value);
}

Errno ProxySocket::SetSndTimeo(u32 value) {
    send_timeout = value;
    return SetSockOpt(fd, SO_SNDTIMEO, static_cast<int>(value));
}

Errno ProxySocket::SetRcvTimeo(u32 value) {
    {
        std::lock_guard guard(packets_mutex);
        receive_timeout = value;
    }
    return SetSockOpt(fd, SO_RCVTIMEO, static_cast<int>(value));
}

Errno ProxySocket::SetNoDelay(bool enable) {
    // Room sockets have no TCP stack; the option is only kept for GetNoDelay.
    std::lock_guard guard(packets_mutex);
    no_delay = enable;
    return Errno::SUCCESS;
}

Errno ProxySocket::SetNonBlock(bool enable) {
    std::lock_guard guard(packets_mutex);
    blocking = !enable;
    return Errno::SUCCESS;
}

Errno ProxySocket::SetIpv6Option(Ipv6Option option, s32 value) {
    // Rooms carry IPv4 alone, so a room socket is never an INET6 one.
    return Errno::INVAL;
}

std::pair<s32, Errno> ProxySocket::GetIpv6Option(Ipv6Option option) {
    return {0, Errno::INVAL};
}

std::pair<Errno, Errno> ProxySocket::GetPendingError() {
    std::lock_guard guard(packets_mutex);
    if (closed) {
        return {Errno::SUCCESS, Errno::BADF};
    }
    LOG_DEBUG(Network, "(STUBBED) called");
    return {Errno::SUCCESS, Errno::SUCCESS};
}

std::pair<bool, Errno> ProxySocket::GetReuseAddr() {
    std::lock_guard guard(packets_mutex);
    return {reuse_addr, Errno::SUCCESS};
}

std::pair<bool, Errno> ProxySocket::GetReusePort() {
    std::lock_guard guard(packets_mutex);
    return {reuse_port, Errno::SUCCESS};
}

std::pair<bool, Errno> ProxySocket::GetNoDelay() {
    std::lock_guard guard(packets_mutex);
    return {no_delay, Errno::SUCCESS};
}

bool ProxySocket::IsOpened() const {
    return fd != INVALID_SOCKET;
}

RoomSocket::RoomSocket(std::function<void()> notify) : notify_change{std::move(notify)} {}

Errno RoomSocket::Initialize(Domain domain, Type type, Protocol protocol) {
    if (!((type == Type::STREAM && (protocol == Protocol::IP || protocol == Protocol::TCP)) ||
          (type == Type::DGRAM && IsUdp(protocol))))
        return Errno::AFNOSUPPORT;
    if (protocol == Protocol::Unspecified)
        protocol = Protocol::IP;
    const auto result = Socket::Initialize(domain, type, protocol);
    if (result == Errno::SUCCESS && type == Type::DGRAM && domain == Domain::INET)
        return room.emplace().Initialize(domain, type, protocol);
    return result;
}

Errno RoomSocket::Close() {
    if (room) {
        std::lock_guard lock{mutex};
        closed = true;
        room->Close();
        changed.notify_all();
    }
    return Socket::Close();
}

Errno RoomSocket::Bind(SockAddrIn addr) {
    if (!room) {
        if (addr.family == Domain::INET && GetRoomIPv4Address() == addr.ip)
            addr.ip = {};
        return Socket::Bind(addr);
    }
    std::lock_guard lock{mutex};
    if (native_state != NativeState::Unbound)
        return Errno::INVAL;
    return BindRoom(addr);
}

Errno RoomSocket::BindRoom(SockAddrIn addr) {
    return room->Bind(addr, [this](u16 port) {
        const auto result = Socket::Bind({Domain::INET, {}, port});
        if (result == Errno::SUCCESS)
            native_state = NativeState::Reserved;
        return result;
    });
}

Errno RoomSocket::Listen(s32 backlog) {
    const auto [endpoint, error] = Socket::GetSockName();
    if (error != Errno::SUCCESS || !LocalRedirect::IsLoopback(endpoint))
        return Errno::NETUNREACH;
    return Socket::Listen(backlog);
}

Errno RoomSocket::EnsureBound(bool native) {
    if (closed)
        return Errno::BADF;
    const auto local = room->GetSockName().first;
    if (!native) {
        if (local.portno != 0)
            return Errno::SUCCESS;
        const u16 port =
            native_state == NativeState::Active ? Socket::GetSockName().first.portno : 0;
        return BindRoom({Domain::INET, {}, port});
    }
    if (native_state == NativeState::Unbound) {
        const auto result = Socket::Bind({Domain::INET, {}, local.portno});
        if (result != Errno::SUCCESS)
            return result;
    }
    native_state = NativeState::Active;
    return Errno::SUCCESS;
}

Errno RoomSocket::Connect(SockAddrIn addr) {
    if (!room) {
        if (Destination(LocalRedirect::ConnectTarget(addr)) != Route::Native)
            return Errno::NETUNREACH;
        return Socket::Connect(addr);
    }
    const auto route = Destination(addr);
    if (route == Route::Blocked || addr.family != Domain::INET)
        return Errno::NETUNREACH;
    {
        std::lock_guard lock{mutex};
        if (const auto error = EnsureBound(route == Route::Native); error != Errno::SUCCESS)
            return error;
        if (route == Route::Native) {
            if (const auto error = Socket::Connect(addr); error != Errno::SUCCESS)
                return error;
        }
        peer = addr;
        room->DiscardPackets();
    }
    changed.notify_all();
    if (notify_change)
        notify_change();
    return Errno::SUCCESS;
}

std::pair<SockAddrIn, Errno> RoomSocket::GetSockName() {
    if (room) {
        std::lock_guard lock{mutex};
        auto result = room->GetSockName();
        if (native_state != NativeState::Active || result.first.portno != 0)
            return result;
    }
    return Socket::GetSockName();
}

std::pair<SockAddrIn, Errno> RoomSocket::GetPeerName() {
    std::lock_guard lock{mutex};
    if (peer && !closed)
        return {*peer, Errno::SUCCESS};
    return Socket::GetPeerName();
}

std::pair<s32, Errno> RoomSocket::Send(std::span<const u8> message, int flags) {
    if (room) {
        std::optional<SockAddrIn> target;
        {
            std::lock_guard lock{mutex};
            target = peer;
        }
        if (!target)
            return {-1, Errno::NOTCONN};
        if (Destination(*target) == Route::Room)
            return room->SendTo(flags, message, &*target);
    }
    return Socket::Send(message, flags);
}

std::pair<s32, Errno> RoomSocket::SendTo(u32 flags, std::span<const u8> message,
                                         const SockAddrIn* addr) {
    if (!addr)
        return Send(message, flags);
    const auto route = Destination(*addr);
    if (route == Route::Blocked || (route == Route::Room && !room))
        return {-1, Errno::NETUNREACH};
    if (room) {
        bool activated;
        {
            std::lock_guard lock{mutex};
            activated = native_state != NativeState::Active && route == Route::Native;
            if (const auto error = EnsureBound(route == Route::Native); error != Errno::SUCCESS)
                return {-1, error};
        }
        if (route == Route::Room)
            return room->SendTo(flags, message, addr);
        if (activated) {
            changed.notify_all();
            if (notify_change)
                notify_change();
        }
    }
    return Socket::SendTo(flags, message, addr);
}

bool RoomSocket::Matches(const ProxyPacket& packet) {
    if (!room || !IsRoomAddress(packet.local_endpoint.ip) || packet.local_endpoint.portno == 0 ||
        packet.local_endpoint.ip[3] == 255 || Destination(packet.remote_endpoint) != Route::Room)
        return false;
    if (const auto own = GetRoomIPv4Address();
        own && !packet.broadcast && *own != packet.remote_endpoint.ip)
        return false;
    if (peer &&
        (peer->ip != packet.local_endpoint.ip || peer->portno != packet.local_endpoint.portno))
        return false;
    return room->AcceptsProxyPacket(packet);
}

bool RoomSocket::AcceptsProxyPacket(const ProxyPacket& packet) {
    std::lock_guard lock{mutex};
    return Matches(packet);
}

void RoomSocket::HandleProxyPacket(const ProxyPacket& packet) {
    std::lock_guard lock{mutex};
    if (Matches(packet)) {
        room->HandleProxyPacket(packet);
        changed.notify_all();
    }
}

std::optional<PollEvents> RoomSocket::EmulatedPoll(PollEvents events) {
    if (!room)
        return std::nullopt;
    std::lock_guard lock{mutex};
    const auto ready = *room->EmulatedPoll(events);
    if (native_state != NativeState::Active || (peer && Destination(*peer) == Route::Room) ||
        True(ready & (PollEvents::In | PollEvents::RdNorm)))
        return ready;
    return std::nullopt;
}

std::pair<s32, Errno> RoomSocket::Recv(int flags, std::span<u8> message) {
    if (!room)
        return Socket::Recv(flags, message);
    return RecvFrom(flags, message, nullptr);
}

std::pair<s32, Errno> RoomSocket::RecvFrom(int flags, std::span<u8> message, SockAddrIn* addr) {
    if (!room)
        return Socket::RecvFrom(flags, message, addr);
    u32 msg_flags{};
    return RecvMsg(flags, message, addr, msg_flags);
}

std::pair<s32, Errno> RoomSocket::RecvMsg(int flags, std::span<u8> message, SockAddrIn* addr,
                                          u32& msg_flags) {
    if (!room)
        return Socket::RecvMsg(flags, message, addr, msg_flags);
    using namespace std::chrono;
    std::unique_lock lock{mutex};
    const auto deadline = timeout == 0 && native_state == NativeState::Active
                              ? steady_clock::time_point::max()
                              : steady_clock::now() + milliseconds{timeout == 0 ? 5000 : timeout};
    for (;;) {
        const auto queued = room->RecvMsg(flags | FLAG_MSG_DONTWAIT, message, addr, msg_flags);
        if (queued.second != Errno::AGAIN)
            return queued;
        const bool native =
            native_state == NativeState::Active && (!peer || Destination(*peer) == Route::Native);
        if (native) {
            const auto result =
                Socket::RecvMsg(flags | FLAG_MSG_DONTWAIT, message, addr, msg_flags);
            if (result.second != Errno::AGAIN)
                return result;
        }
        if (nonblocking || (flags & FLAG_MSG_DONTWAIT) != 0 || SocketOperationsCancelled() ||
            steady_clock::now() >= deadline)
            return {-1, Errno::AGAIN};
        if (!native) {
            changed.wait_until(lock, (std::min)(deadline, steady_clock::now() + milliseconds{100}));
        } else {
            const auto left = duration_cast<milliseconds>(deadline - steady_clock::now()).count();
            std::vector<PollFD> fds{{this, PollEvents::RdNorm, {}}};
            lock.unlock();
            const auto [count, error] = Poll(fds, static_cast<s32>(std::clamp<s64>(left, 0, 10)));
            lock.lock();
            if (count < 0)
                return {-1, error};
        }
    }
}

Errno RoomSocket::SetNonBlock(bool enable) {
    const auto result = Socket::SetNonBlock(enable);
    if (room && result == Errno::SUCCESS) {
        std::lock_guard lock{mutex};
        nonblocking = enable;
        changed.notify_all();
    }
    return result;
}

Errno RoomSocket::SetRcvTimeo(u32 value) {
    const auto result = Socket::SetRcvTimeo(value);
    if (room && result == Errno::SUCCESS) {
        std::lock_guard lock{mutex};
        timeout = value;
    }
    return result;
}

Errno RoomSocket::SetBroadcast(bool enable) {
    return room ? room->SetBroadcast(enable) : Errno::SUCCESS;
}

Errno RoomSocket::SetReuseAddr(bool enable) {
    const auto result = Socket::SetReuseAddr(enable);
    return room && result == Errno::SUCCESS ? room->SetReuseAddr(enable) : result;
}

Errno RoomSocket::SetReusePort(bool enable) {
    const auto result = Socket::SetReusePort(enable);
    return room && result == Errno::SUCCESS ? room->SetReusePort(enable) : result;
}

} // namespace Network
