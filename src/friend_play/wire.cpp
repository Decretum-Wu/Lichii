// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <stdexcept>
#include <boost/asio/ip/address_v4.hpp>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include "friend_play/wire.h"

namespace FriendPlay {

namespace {

// Change this whenever the frames between players change. Clients with different values can't read
// each other, which Transport reports as a version mismatch.
constexpr std::array<u8, 4> Protocol{'L', 'F', 'P', '2'};
constexpr int TagSize = 16;
constexpr u32 Cookie = 0x2112A442;

void Check(int result) {
    if (result != 1) {
        throw std::runtime_error("OpenSSL failure");
    }
}

std::array<u8, 12> Nonce(View counter) {
    std::array<u8, 12> nonce{};
    std::ranges::copy(counter, nonce.begin() + 4);
    return nonce;
}

} // namespace

Bytes RandomBytes(std::size_t size) {
    Bytes out(size);
    Check(RAND_bytes(out.data(), static_cast<int>(size)));
    return out;
}

Key ParseKey(std::string_view hex) {
    Key key;
    const auto digit = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        throw std::invalid_argument("invalid key");
    };
    if (hex.size() != key.size() * 2) {
        throw std::invalid_argument("invalid key");
    }
    for (std::size_t i = 0; i < key.size(); ++i) {
        key[i] = static_cast<u8>(digit(hex[i * 2]) << 4 | digit(hex[i * 2 + 1]));
    }
    return key;
}

Bytes Hmac(const char* digest, View key, View data) {
    Bytes out(EVP_MAX_MD_SIZE);
    std::size_t size{};
    if (!EVP_Q_mac(nullptr, "HMAC", nullptr, digest, nullptr, key.data(), key.size(), data.data(),
                   data.size(), out.data(), out.size(), &size)) {
        throw std::runtime_error("OpenSSL failure");
    }
    out.resize(size);
    return out;
}

void PutBE(Bytes& out, u64 value, int bytes) {
    for (int shift = (bytes - 1) * 8; shift >= 0; shift -= 8) {
        out.push_back(static_cast<u8>(value >> shift));
    }
}

u64 GetBE(View data) {
    u64 value{};
    for (const u8 byte : data) {
        value = value << 8 | byte;
    }
    return value;
}

void Channel::Free::operator()(evp_cipher_ctx_st* ctx) const {
    EVP_CIPHER_CTX_free(ctx);
}

Channel::Channel(const Key& send_key, const Key& receive_key)
    : sealer{EVP_CIPHER_CTX_new()}, opener{EVP_CIPHER_CTX_new()} {
    if (send_key == receive_key) {
        throw std::invalid_argument("shared key");
    }
    Check(EVP_EncryptInit_ex(sealer.get(), EVP_chacha20_poly1305(), nullptr, send_key.data(),
                             nullptr));
    Check(EVP_DecryptInit_ex(opener.get(), EVP_chacha20_poly1305(), nullptr, receive_key.data(),
                             nullptr));
}

Bytes Channel::Seal(View data) {
    Bytes frame;
    frame.reserve(data.size() + Overhead);
    PutBE(frame, ++sequence, 8);
    const auto nonce = Nonce(frame);
    frame.resize(data.size() + Overhead);
    int size{};
    Check(EVP_EncryptInit_ex(sealer.get(), nullptr, nullptr, nullptr, nonce.data()));
    Check(EVP_EncryptUpdate(sealer.get(), nullptr, &size, Protocol.data(),
                            static_cast<int>(Protocol.size())));
    Check(EVP_EncryptUpdate(sealer.get(), frame.data() + 8, &size, data.data(),
                            static_cast<int>(data.size())));
    Check(EVP_EncryptFinal_ex(sealer.get(), frame.data() + 8 + size, &size));
    Check(EVP_CIPHER_CTX_ctrl(sealer.get(), EVP_CTRL_AEAD_GET_TAG, TagSize,
                              frame.data() + 8 + data.size()));
    return frame;
}

Channel::Opened Channel::Open(View frame) {
    if (frame.size() <= Overhead) {
        return {Status::Unreadable, {}};
    }
    const auto counter = frame.first(8);
    const auto body = frame.subspan(8, frame.size() - Overhead);
    const auto nonce = Nonce(counter);
    Bytes tag(frame.end() - TagSize, frame.end());
    Bytes data(body.size());
    int size{};
    Check(EVP_DecryptInit_ex(opener.get(), nullptr, nullptr, nullptr, nonce.data()));
    Check(EVP_CIPHER_CTX_ctrl(opener.get(), EVP_CTRL_AEAD_SET_TAG, TagSize, tag.data()));
    Check(EVP_DecryptUpdate(opener.get(), nullptr, &size, Protocol.data(),
                            static_cast<int>(Protocol.size())));
    Check(EVP_DecryptUpdate(opener.get(), data.data(), &size, body.data(),
                            static_cast<int>(body.size())));
    if (EVP_DecryptFinal_ex(opener.get(), data.data() + size, &size) != 1) {
        return {Status::Unreadable, {}};
    }
    const u64 number = GetBE(counter);
    u64& slot = seen[number % Window];
    if (number == 0 || number + Window <= highest || slot == number) {
        return {Status::Replayed, {}};
    }
    slot = number;
    highest = std::max(highest, number);
    return {Status::Ok, std::move(data)};
}

std::optional<Bytes> Handshake::Ask() const {
    return acknowledged ? std::nullopt : std::optional{Bytes{'H'}};
}

std::optional<Bytes> Handshake::Receive(View body) {
    heard = true;
    if (body.size() == 1 && body[0] == 'h') {
        acknowledged = true;
    }
    return body.size() == 1 && body[0] == 'H' ? std::optional{Bytes{'h'}} : std::nullopt;
}

bool IsPublic(const Endpoint& endpoint) {
    boost::system::error_code ec;
    const u32 ip = boost::asio::ip::make_address_v4(endpoint.ip, ec).to_uint();
    if (ec || endpoint.port < 1024) {
        return false;
    }
    struct Range {
        u32 base;
        int bits;
    };
    static constexpr Range Reserved[]{
        {0x00000000, 8},  {0x0A000000, 8},  {0x64400000, 10}, {0x7F000000, 8},  {0xA9FE0000, 16},
        {0xAC100000, 12}, {0xC0000000, 24}, {0xC0000200, 24}, {0xC0A80000, 16}, {0xC6120000, 15},
        {0xC6336400, 24}, {0xCB007100, 24}, {0xE0000000, 3},
    };
    return std::ranges::none_of(
        Reserved, [ip](Range range) { return (ip ^ range.base) >> (32 - range.bits) == 0; });
}

namespace Stun {

Id NewId() {
    Id id;
    std::ranges::copy(RandomBytes(id.size()), id.begin());
    return id;
}

static Bytes Header(u16 kind, std::size_t size, const Id& id) {
    Bytes out;
    PutBE(out, kind, 2);
    PutBE(out, size, 2);
    PutBE(out, Cookie, 4);
    out.insert(out.end(), id.begin(), id.end());
    return out;
}

Bytes Encode(u16 kind, const Id& id, const Fields& fields, View key) {
    Bytes body;
    for (const auto& [tag, value] : fields) {
        PutBE(body, tag, 2);
        PutBE(body, value.size(), 2);
        body.insert(body.end(), value.begin(), value.end());
        body.resize((body.size() + 3) / 4 * 4);
    }
    Bytes out = Header(kind, body.size() + (key.empty() ? 0 : 24), id);
    out.insert(out.end(), body.begin(), body.end());
    if (!key.empty()) {
        const auto mac = Hmac("SHA1", key, out);
        PutBE(out, Integrity, 2);
        PutBE(out, mac.size(), 2);
        out.insert(out.end(), mac.begin(), mac.end());
    }
    return out;
}

std::optional<Message> Decode(View data, View key) {
    if (data.size() < 20 || data.size() % 4 || GetBE(data.subspan(2, 2)) != data.size() - 20 ||
        GetBE(data.subspan(4, 4)) != Cookie || data[0] >> 6) {
        return std::nullopt;
    }
    Message message;
    message.kind = static_cast<u16>(GetBE(data.first(2)));
    std::ranges::copy(data.subspan(8, 12), message.id.begin());
    for (std::size_t pos = 20; pos < data.size();) {
        const auto tag = static_cast<u16>(GetBE(data.subspan(pos, 2)));
        const auto size = static_cast<std::size_t>(GetBE(data.subspan(pos + 2, 2)));
        if (size > data.size() - pos - 4) {
            return std::nullopt;
        }
        const auto value = data.subspan(pos + 4, size);
        if (tag == Integrity) {
            if (!key.empty()) {
                Bytes covered = Header(message.kind, pos + 4, message.id);
                covered.insert(covered.end(), data.begin() + 20, data.begin() + pos);
                const auto mac = Hmac("SHA1", key, covered);
                if (value.size() != mac.size() ||
                    CRYPTO_memcmp(value.data(), mac.data(), mac.size())) {
                    return std::nullopt;
                }
            }
            return message;
        }
        if (!message.fields.emplace(tag, Bytes(value.begin(), value.end())).second) {
            return std::nullopt;
        }
        pos += 4 + (size + 3) / 4 * 4;
    }
    return key.empty() ? std::optional{std::move(message)} : std::nullopt;
}

Bytes EncodeAddress(const Endpoint& endpoint) {
    Bytes out;
    PutBE(out, 1, 2);
    PutBE(out, endpoint.port ^ (Cookie >> 16), 2);
    PutBE(out, boost::asio::ip::make_address_v4(endpoint.ip).to_uint() ^ Cookie, 4);
    return out;
}

std::optional<Endpoint> DecodeAddress(View data) {
    if (data.size() != 8 || GetBE(data.first(2)) != 1) {
        return std::nullopt;
    }
    const auto ip = static_cast<u32>(GetBE(data.subspan(4))) ^ Cookie;
    Endpoint endpoint{boost::asio::ip::address_v4{ip}.to_string(),
                      static_cast<u16>(GetBE(data.subspan(2, 2)) ^ (Cookie >> 16))};
    return IsPublic(endpoint) ? std::optional{std::move(endpoint)} : std::nullopt;
}

} // namespace Stun

} // namespace FriendPlay
