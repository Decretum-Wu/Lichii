// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Linux ATT discovery sequence informed by jacc/joy2con (GPL-3.0-or-later):
// https://github.com/jacc/joy2con/blob/b02fc6218e7cf04e299fd6734e0ce643efd444eb/joy2con/att.py

#include <algorithm>
#include <cerrno>
#include <charconv>

#include <endian.h>
#include <sys/socket.h>
#include <unistd.h>

#include <fmt/format.h>

#include "common/uuid.h"
#include "input_common/drivers/joycon2_ble_att.h"
#include "input_common/helpers/switch2_protocol.h"

namespace InputCommon {
namespace {

// Linux sockaddr_l2 ABI (net/bluetooth/l2cap.h), without a libbluetooth dependency.
struct L2capAddress {
    sa_family_t family{AF_BLUETOOTH};
    u16 psm{};
    std::array<u8, 6> address{};
    u16 cid{htole16(4)};
    u8 type{1};
};
static_assert(sizeof(L2capAddress) == 14);

bool ParseAddress(std::string_view text, L2capAddress& result) {
    if (text.size() != 17) {
        return false;
    }
    for (size_t i = 0; i < 6; ++i) {
        const auto* first = text.data() + 3 * i;
        const auto [end, ec] = std::from_chars(first, first + 2, result.address[5 - i], 16);
        if (ec != std::errc{} || end != first + 2 || (i < 5 && *end != ':')) {
            return false;
        }
    }
    return std::ranges::any_of(result.address, [](u8 byte) { return byte != 0; });
}

u16 Read16(std::span<const u8> bytes, size_t offset) {
    return static_cast<u16>(bytes[offset] | (bytes[offset + 1] << 8));
}

void Put16(std::span<u8> bytes, size_t offset, u16 value) {
    bytes[offset] = static_cast<u8>(value);
    bytes[offset + 1] = static_cast<u8>(value >> 8);
}

bool Matches(std::span<const u8> bytes, const Common::UUID& uuid) {
    return std::equal(bytes.begin(), bytes.end(), uuid.uuid.rbegin(), uuid.uuid.rend());
}

constexpr u8 ExchangeMtu = 0x02;
constexpr u8 FindInformation = 0x04;
constexpr u8 ReadByType = 0x08;
constexpr u8 ReadByGroup = 0x10;
constexpr u8 WriteRequest = 0x12;
constexpr u8 Notification = 0x1b;
constexpr u8 Indication = 0x1d;
constexpr u8 WriteWithoutResponse = 0x52;
constexpr u8 AttributeNotFound = 0x0a;

} // namespace

JoyCon2Att::~JoyCon2Att() {
    if (fd >= 0) {
        close(fd);
    }
}

const char* JoyCon2Att::StageName() const {
    switch (stage) {
    case Stage::Waiting:
        return "device check";
    case Stage::Connecting:
        return "connect";
    case Stage::Mtu:
        return "MTU exchange";
    case Stage::Primary:
        return "primary services";
    case Stage::Characteristics:
        return "characteristics";
    case Stage::ReplyDescriptor:
        return "reply descriptors";
    case Stage::InputDescriptor:
        return "input descriptors";
    case Stage::EnableReplies:
        return "enable replies";
    case Stage::SetReportRate:
        return "report rate";
    case Stage::EnableInput:
        return "enable input";
    case Stage::Ready:
        return "notifications active";
    }
    return "unknown";
}

void JoyCon2Att::SocketError(int code) {
    switch (code) {
    case EACCES:
    case EPERM:
        error = "Linux denied Bluetooth socket access.";
        break;
    case EBUSY:
    case EAGAIN:
    case EADDRINUSE:
    case EALREADY:
    case EISCONN:
        error = "Bluetooth controller or adapter is busy.";
        break;
    case EAFNOSUPPORT:
    case EPROTONOSUPPORT:
        error = "Linux Bluetooth LE sockets are unavailable.";
        break;
    default:
        error = fmt::format("Bluetooth socket error {}.", code);
        break;
    }
}

void JoyCon2Att::Open(std::string_view local, std::string_view remote,
                      std::string_view address_type) {
    L2capAddress adapter;
    L2capAddress peer;
    if (!ParseAddress(local, adapter) || !ParseAddress(remote, peer) ||
        (address_type != "public" && address_type != "random")) {
        error = "BlueZ did not provide a usable Bluetooth LE address.";
        return;
    }
    peer.type = address_type == "random" ? 2 : 1;
    stage = Stage::Connecting;
    deadline = Clock::now() + std::chrono::seconds{10};
    constexpr int L2capProtocol = 0;
    fd = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, L2capProtocol);
    if (fd < 0) {
        SocketError(errno);
        error = "Socket: " + error;
        return;
    }
    // A slow link must not queue seconds of rumble in front of new packets.
    constexpr int SendBufferSize = 4096;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &SendBufferSize, sizeof(SendBufferSize));
    if (bind(fd, reinterpret_cast<const sockaddr*>(&adapter), sizeof(adapter)) < 0) {
        SocketError(errno);
        error = "Adapter bind: " + error;
    } else if (connect(fd, reinterpret_cast<const sockaddr*>(&peer), sizeof(peer)) < 0 &&
               errno != EINPROGRESS) {
        SocketError(errno);
    }
}

pollfd JoyCon2Att::PollFd() const {
    return {fd, static_cast<short>(stage == Stage::Connecting ? POLLOUT : POLLIN), 0};
}

bool JoyCon2Att::Send(std::span<const u8> data) {
    const auto sent = send(fd, data.data(), data.size(), MSG_NOSIGNAL);
    if (sent != static_cast<ssize_t>(data.size())) {
        if (sent < 0 && errno == EAGAIN && stage == Stage::Ready) {
            return false;
        }
        SocketError(sent < 0 ? errno : EIO);
        return false;
    }
    return true;
}

bool JoyCon2Att::WriteCommand(std::span<const u8> data) {
    return Write(command, data);
}

void JoyCon2Att::WriteRumble(std::span<const u8> data) {
    // The socket is writable while half its buffer is free, which leaves room for commands.
    pollfd writable{fd, POLLOUT, 0};
    if (rumble && poll(&writable, 1, 0) == 1 && (writable.revents & POLLOUT)) {
        Write(rumble, data);
    }
}

bool JoyCon2Att::Write(u16 handle, std::span<const u8> data) {
    if (stage != Stage::Ready || !error.empty() || data.empty() || data.size() + 3 > mtu) {
        return false;
    }
    std::array<u8, MaxMtu> packet{WriteWithoutResponse};
    Put16(packet, 1, handle);
    std::ranges::copy(data, packet.begin() + 3);
    return Send(std::span{packet}.first(data.size() + 3));
}

JoyCon2Att::Event JoyCon2Att::Update(short events) {
    if (!error.empty() || stage == Stage::Waiting) {
        return Event::None;
    }
    if (stage != Stage::Ready && Clock::now() >= deadline) {
        error = fmt::format("Timed out during Bluetooth {}.", StageName());
        return Event::None;
    }
    if (!events) {
        return Event::None;
    }
    if (stage == Stage::Connecting || (events & (POLLHUP | POLLERR | POLLNVAL))) {
        int code = 0;
        socklen_t length = sizeof(code);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &code, &length) < 0) {
            SocketError(errno);
        } else if (code != 0) {
            SocketError(code);
        } else if (events & (POLLHUP | POLLERR | POLLNVAL)) {
            error = "Bluetooth connection lost.";
        } else {
            stage = Stage::Mtu;
            deadline = Clock::now() + std::chrono::seconds{12};
            std::array<u8, 3> request{ExchangeMtu};
            Put16(request, 1, MaxMtu);
            Send(request);
        }
        return Event::None;
    }
    const auto n = recv(fd, buffer.data(), buffer.size(), MSG_TRUNC);
    if (n < 0) {
        if (errno != EAGAIN && errno != EINTR) {
            SocketError(errno);
        }
    } else if (n == 0) {
        error = "Bluetooth connection lost.";
    } else if (n > mtu) {
        error = "Bluetooth packet exceeds the negotiated MTU.";
    } else {
        return Receive(std::span{buffer}.first(static_cast<size_t>(n)));
    }
    return Event::None;
}

void JoyCon2Att::Request(Stage next, u16 first, u16 last) {
    stage = next;
    first_handle = first;
    last_handle = last;
    std::array<u8, 7> request{};
    Put16(request, 1, first);
    Put16(request, 3, last);
    if (next == Stage::Primary || next == Stage::Characteristics) {
        request[0] = next == Stage::Primary ? ReadByGroup : ReadByType;
        Put16(request, 5, next == Stage::Primary ? 0x2800 : 0x2803);
        Send(request);
    } else {
        request[0] = FindInformation;
        Send(std::span{request}.first<5>());
    }
}

void JoyCon2Att::WriteDescriptor(Stage next, u16 handle, std::array<u8, 2> value) {
    stage = next;
    std::array<u8, 5> request{WriteRequest, 0, 0, value[0], value[1]};
    Put16(request, 1, handle);
    Send(request);
}

void JoyCon2Att::SubscribeInput() {
    WriteDescriptor(Stage::EnableInput, input.cccd, Subscribe);
}

void JoyCon2Att::ParseServices(std::span<const u8> packet) {
    static const Common::UUID ReportService{"ab7de9be-89fe-49ad-828f-118f09df7fd0"};
    const size_t width = packet[1];
    if ((width != 6 && width != 20) || packet.size() <= 2 || (packet.size() - 2) % width) {
        error = "Invalid Bluetooth primary services.";
        return;
    }
    u16 last = first_handle - 1;
    for (size_t i = 2; i < packet.size(); i += width) {
        const u16 start = Read16(packet, i);
        const u16 end = Read16(packet, i + 2);
        if (start <= last || end < start) {
            error = "Invalid Bluetooth primary service range.";
            return;
        }
        if (Matches(packet.subspan(i + 4, width - 4), ReportService)) {
            Request(Stage::Characteristics, start, end);
            return;
        }
        last = end;
    }
    if (last == 0xffff) {
        error = "Joy-Con 2 report service not found.";
    } else {
        Request(Stage::Primary, last + 1, 0xffff);
    }
}

void JoyCon2Att::ParseCharacteristics(std::span<const u8> packet) {
    static const Common::UUID InputUuid{Switch2::InputReportUuidStr};
    static const Common::UUID ReplyUuid{Switch2::CommandResponseUuidStr};
    static const Common::UUID CommandUuid{Switch2::CommandUuidStr};
    static const Common::UUID RumbleLeftUuid{Switch2::VibrationJoyConLUuidStr};
    static const Common::UUID RumbleRightUuid{Switch2::VibrationJoyConRUuidStr};
    const size_t width = packet[1];
    if ((width != 7 && width != 21) || packet.size() <= 2 || (packet.size() - 2) % width) {
        error = "Invalid Bluetooth characteristics.";
        return;
    }
    u16 last = first_handle - 1;
    for (size_t i = 2; i < packet.size(); i += width) {
        const u16 declaration = Read16(packet, i);
        const u8 properties = packet[i + 2];
        const u16 value = Read16(packet, i + 3);
        if (declaration <= last || value <= declaration || value > last_handle) {
            error = "Invalid Bluetooth characteristic range.";
            return;
        }
        for (auto* notifier : {&reply, &input}) {
            if (notifier->value && !notifier->end) {
                notifier->end = declaration - 1;
            }
        }
        const auto uuid = packet.subspan(i + 5, width - 5);
        if (!input.value && (properties & 0x10) && Matches(uuid, InputUuid)) {
            input.value = value;
        } else if (!reply.value && (properties & 0x10) && Matches(uuid, ReplyUuid)) {
            reply.value = value;
        } else if (!command && (properties & 0x04) && Matches(uuid, CommandUuid)) {
            command = value;
        } else if (!rumble && (properties & 0x04) &&
                   (Matches(uuid, RumbleLeftUuid) || Matches(uuid, RumbleRightUuid))) {
            rumble = value;
        }
        last = value;
    }
    if (last == last_handle || (reply.end && input.end && command)) {
        FinishCharacteristics();
    } else {
        Request(Stage::Characteristics, last + 1, last_handle);
    }
}

void JoyCon2Att::FinishCharacteristics() {
    for (auto* notifier : {&reply, &input}) {
        if (!notifier->end) {
            notifier->end = last_handle;
        }
        if (!notifier->value || notifier->value >= notifier->end || !command) {
            error = "Missing Joy-Con 2 controls or notification descriptors.";
            return;
        }
    }
    Request(Stage::ReplyDescriptor, reply.value + 1, reply.end);
}

void JoyCon2Att::ParseDescriptors(std::span<const u8> packet) {
    static const Common::UUID ReportRateUuid{Switch2::ReportRateUuidStr};
    const size_t width = packet[1] == 1 ? 4 : packet[1] == 2 ? 18 : 0;
    if (!width || packet.size() <= 2 || (packet.size() - 2) % width) {
        error = "Invalid Bluetooth notification descriptors.";
        return;
    }
    u16 last = first_handle - 1;
    for (size_t i = 2; i < packet.size(); i += width) {
        const u16 handle = Read16(packet, i);
        if (handle <= last || handle > last_handle) {
            error = "Invalid Bluetooth descriptor range.";
            return;
        }
        if (width == 4 && Read16(packet, i + 2) == 0x2902) {
            if (stage == Stage::ReplyDescriptor) {
                reply.cccd = handle;
                Request(Stage::InputDescriptor, input.value + 1, input.end);
                return;
            }
            input.cccd = handle;
        } else if (width == 18 && stage == Stage::InputDescriptor &&
                   Matches(packet.subspan(i + 2, 16), ReportRateUuid)) {
            report_rate = handle;
        }
        last = handle;
    }
    if (input.cccd && (report_rate || last == last_handle)) {
        WriteDescriptor(Stage::EnableReplies, reply.cccd, Subscribe);
    } else if (last == last_handle) {
        error = "Joy-Con 2 notification descriptor not found.";
    } else {
        Request(stage, last + 1, last_handle);
    }
}

JoyCon2Att::Event JoyCon2Att::Receive(std::span<const u8> packet) {
    const u8 opcode = packet[0];
    if (opcode == Notification || opcode == Indication) {
        if (packet.size() < 3) {
            error = "Invalid Bluetooth notification.";
            return Event::None;
        }
        if (opcode == Indication) {
            Send(std::array<u8, 1>{0x1e});
        }
        if (stage == Stage::Ready) {
            payload = packet.subspan(3);
            const auto handle = Read16(packet, 1);
            if (handle == input.value) {
                return Event::Input;
            }
            if (handle == reply.value) {
                return Event::Reply;
            }
        }
        return Event::None;
    }
    if (opcode == ExchangeMtu && packet.size() == 3) {
        std::array<u8, 3> response{ExchangeMtu + 1};
        Put16(response, 1, MaxMtu);
        Send(response);
        return Event::None;
    }
    if (opcode == 0x01 && packet.size() == 5) {
        if (stage == Stage::Characteristics && packet[1] == ReadByType &&
            packet[4] == AttributeNotFound) {
            FinishCharacteristics();
        } else if (stage == Stage::InputDescriptor && packet[1] == FindInformation && input.cccd) {
            WriteDescriptor(Stage::EnableReplies, reply.cccd, Subscribe);
        } else if (stage == Stage::SetReportRate && packet[1] == WriteRequest) {
            SubscribeInput();
        } else {
            error = fmt::format("Bluetooth {} failed (ATT error {}).", StageName(), packet[4]);
        }
    } else if (stage == Stage::Mtu && opcode == ExchangeMtu + 1 && packet.size() == 3) {
        mtu = std::min(MaxMtu, Read16(packet, 1));
        if (mtu < Switch2::InputReportSize + 3) {
            error = "Bluetooth MTU is too small for Joy-Con 2 reports.";
        } else {
            Request(Stage::Primary, 1, 0xffff);
        }
    } else if (stage == Stage::Primary && opcode == ReadByGroup + 1 && packet.size() >= 2) {
        ParseServices(packet);
    } else if (stage == Stage::Characteristics && opcode == ReadByType + 1 && packet.size() >= 2) {
        ParseCharacteristics(packet);
    } else if ((stage == Stage::ReplyDescriptor || stage == Stage::InputDescriptor) &&
               opcode == FindInformation + 1 && packet.size() >= 2) {
        ParseDescriptors(packet);
    } else if (stage == Stage::EnableReplies && opcode == WriteRequest + 1 && packet.size() == 1) {
        if (report_rate) {
            WriteDescriptor(Stage::SetReportRate, report_rate, Switch2::ReportRateValue);
        } else {
            SubscribeInput();
        }
    } else if (stage == Stage::SetReportRate && opcode == WriteRequest + 1 && packet.size() == 1) {
        report_rate_set = true;
        SubscribeInput();
    } else if (stage == Stage::EnableInput && opcode == WriteRequest + 1 && packet.size() == 1) {
        stage = Stage::Ready;
        return Event::Connected;
    } else {
        error = fmt::format("Unexpected Bluetooth response during {}.", StageName());
    }
    return Event::None;
}

} // namespace InputCommon
