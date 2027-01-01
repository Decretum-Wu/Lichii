// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdint>
#include <string>
#include <catch2/catch_test_macros.hpp>
#include <zlib.h>

#include "friend_play/avatar.h"

namespace {

using FriendPlay::IsValidAvatar;

std::string BigEndian(std::uint32_t value) {
    return {static_cast<char>(value >> 24), static_cast<char>(value >> 16),
            static_cast<char>(value >> 8), static_cast<char>(value)};
}

std::string Chunk(std::string type, const std::string& data) {
    type += data;
    const auto crc = crc32(0, reinterpret_cast<const Bytef*>(type.data()), type.size());
    return BigEndian(data.size()) + type + BigEndian(crc);
}

std::string Header(int width = 64, int height = 64) {
    return "\x89PNG\r\n\x1a\n" +
           Chunk("IHDR", BigEndian(width) + BigEndian(height) + std::string{"\x08\x06\0\0\0", 5});
}

std::string Compress(const std::string& rows) {
    auto size = compressBound(rows.size());
    std::string data(size, '\0');
    REQUIRE(compress(reinterpret_cast<Bytef*>(data.data()), &size,
                     reinterpret_cast<const Bytef*>(rows.data()), rows.size()) == Z_OK);
    data.resize(size);
    return data;
}

TEST_CASE("FriendPlay: avatars accept only stripped 64x64 RGBA PNGs", "[friend_play]") {
    const auto compressed = Compress(std::string(64 * 257, '\0'));
    const auto pixels = Chunk("IDAT", compressed);
    const auto end = Chunk("IEND", "");
    auto png = Header() + pixels + end;
    CHECK(IsValidAvatar(png));
    CHECK(IsValidAvatar(Header() + Chunk("IDAT", compressed.substr(0, 1)) +
                        Chunk("IDAT", compressed.substr(1)) + end));
    for (size_t i = 0; i < png.size(); ++i) {
        CHECK_FALSE(IsValidAvatar(std::string_view{png}.substr(0, i)));
        auto changed = png;
        changed[i] ^= 1;
        CHECK_FALSE(IsValidAvatar(changed));
    }
    CHECK_FALSE(IsValidAvatar(Header(65) + pixels + end));
    CHECK_FALSE(IsValidAvatar(Header(64, 63) + pixels + end));
    CHECK_FALSE(IsValidAvatar(Header() + Chunk("acTL", "animation") + pixels + end));
    CHECK_FALSE(IsValidAvatar(Header() + pixels + Chunk("tEXt", "extra") + end));
    CHECK_FALSE(IsValidAvatar(Header() + end));
    CHECK_FALSE(IsValidAvatar(png + "extra"));
    CHECK_FALSE(IsValidAvatar(Header() + Chunk("IDAT", std::string(65536, '\0')) + end));
}

TEST_CASE("FriendPlay: avatar inflation has an exact size and valid row filters", "[friend_play]") {
    const auto valid = [](const std::string& compressed) {
        return IsValidAvatar(Header() + Chunk("IDAT", compressed) + Chunk("IEND", ""));
    };
    std::string rows(64 * 257, '\0');
    rows[63 * 257] = 4;
    const auto compressed = Compress(rows);
    CHECK(valid(compressed));
    CHECK_FALSE(valid(compressed + "extra"));
    CHECK_FALSE(valid(compressed.substr(0, compressed.size() - 1)));
    CHECK_FALSE(valid("not compressed"));
    CHECK_FALSE(valid(Compress(rows + "x")));
    CHECK_FALSE(valid(Compress(rows.substr(1))));
    rows[63 * 257] = 5;
    CHECK_FALSE(valid(Compress(rows)));
}

} // namespace
