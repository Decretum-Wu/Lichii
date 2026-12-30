// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct evp_cipher_ctx_st;

namespace FriendPlay {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using Bytes = std::vector<u8>;
using View = std::span<const u8>;
using Key = std::array<u8, 32>;

constexpr std::size_t MaxFrame = 1200;

Bytes RandomBytes(std::size_t size);
Key ParseKey(std::string_view hex);
Bytes Hmac(const char* digest, View key, View data);
void PutBE(Bytes& out, u64 value, int bytes);
u64 GetBE(View data);

// ChaCha20-Poly1305 between the two players. The frame is an 8-byte counter, the ciphertext and a
// 16-byte tag, and the counter is the nonce. The server gives each direction its own random key and
// a Session takes one grant, so one Channel must carry every frame of that grant on every route.
class Channel {
public:
    enum class Status { Ok, Replayed, Unreadable };
    struct Opened {
        Status status;
        Bytes data;
    };

    static constexpr std::size_t Overhead = 24;

    Channel(const Key& send_key, const Key& receive_key);
    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;

    Bytes Seal(View data);
    Opened Open(View frame);

private:
    static constexpr u64 Window = 1024;

    struct Free {
        void operator()(evp_cipher_ctx_st* ctx) const;
    };
    using Cipher = std::unique_ptr<evp_cipher_ctx_st, Free>;

    Cipher sealer;
    Cipher opener;
    u64 sequence{};
    u64 highest{};
    std::array<u64, Window> seen{};
};

// Confirms that both players read each other's frames. Asking and answering are separate messages,
// so a player whose own question was answered still answers the friend.
class Handshake {
public:
    // The question to send now and to repeat until it returns nothing.
    std::optional<Bytes> Ask() const;
    // Takes every readable frame's body and returns the answer to send, if any.
    std::optional<Bytes> Receive(View body);

    bool Heard() const {
        return heard;
    }
    bool Complete() const {
        return heard && acknowledged;
    }

private:
    bool heard{};
    bool acknowledged{};
};

struct Endpoint {
    std::string ip;
    u16 port{};
    bool operator==(const Endpoint&) const = default;
};

// Public unicast IPv4 with an unprivileged port, the only addresses players may exchange.
bool IsPublic(const Endpoint& endpoint);

namespace Stun {

enum : u16 {
    Bind = 1,
    Allocate = 3,
    Refresh = 4,
    Permit = 8,
    Send = 0x16,
    Data = 0x17,
    Success = 0x100,
    Failure = 0x110,
};

enum : u16 {
    Username = 0x06,
    Integrity = 0x08,
    ErrorCode = 0x09,
    Lifetime = 0x0d,
    PeerAddress = 0x12,
    Payload = 0x13,
    Realm = 0x14,
    Nonce = 0x15,
    RelayedAddress = 0x16,
    Transport = 0x19,
    MappedAddress = 0x20,
};

using Id = std::array<u8, 12>;
using Fields = std::vector<std::pair<u16, Bytes>>;

struct Message {
    u16 kind{};
    Id id{};
    std::map<u16, Bytes> fields;
};

Id NewId();
Bytes Encode(u16 kind, const Id& id, const Fields& fields, View key = {});
// Checks the message integrity when a key is given.
std::optional<Message> Decode(View data, View key = {});
Bytes EncodeAddress(const Endpoint& endpoint);
std::optional<Endpoint> DecodeAddress(View data);

} // namespace Stun

} // namespace FriendPlay
