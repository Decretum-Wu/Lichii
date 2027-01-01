// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdint>
#include <vector>
#include <zlib.h>

#include "friend_play/avatar.h"

namespace FriendPlay {
namespace {

using namespace std::string_view_literals;

constexpr auto Header = "\x89PNG\r\n\x1a\n"
                        "\0\0\0\x0dIHDR"
                        "\0\0\0\x40\0\0\0\x40"
                        "\x08\x06\0\0\0\xaa\x69\x71\xde"sv;
constexpr auto End = "\0\0\0\0IEND\xae\x42\x60\x82"sv;
constexpr size_t RowSize = 1 + 64 * 4;

std::uint32_t BigEndian(std::string_view bytes) {
    std::uint32_t value = 0;
    for (const unsigned char byte : bytes.substr(0, 4)) {
        value = (value << 8) | byte;
    }
    return value;
}

} // namespace

bool IsValidAvatar(std::string_view png) {
    if (png.size() < Header.size() + End.size() || png.size() > MaxAvatarBytes ||
        !png.starts_with(Header) || !png.ends_with(End)) {
        return false;
    }
    png.remove_prefix(Header.size());
    png.remove_suffix(End.size());
    std::vector<Bytef> compressed;
    compressed.reserve(png.size());
    while (!png.empty()) {
        if (png.size() < 12 || png.substr(4, 4) != "IDAT") {
            return false;
        }
        const auto length = BigEndian(png);
        if (length > png.size() - 12) {
            return false;
        }
        const auto* type = reinterpret_cast<const Bytef*>(png.data() + 4);
        if (crc32(0, type, 4 + length) != BigEndian(png.substr(8 + length))) {
            return false;
        }
        compressed.insert(compressed.end(), type + 4, type + 4 + length);
        png.remove_prefix(12 + length);
    }

    std::array<Bytef, 64 * RowSize + 1> rows;
    z_stream stream{};
    stream.next_in = compressed.data();
    stream.avail_in = static_cast<uInt>(compressed.size());
    stream.next_out = rows.data();
    stream.avail_out = rows.size();
    if (inflateInit(&stream) != Z_OK) {
        return false;
    }
    const auto result = inflate(&stream, Z_FINISH);
    inflateEnd(&stream);
    if (result != Z_STREAM_END || stream.avail_in != 0 || stream.total_out != 64 * RowSize) {
        return false;
    }
    for (size_t row = 0; row < 64; ++row) {
        if (rows[row * RowSize] > 4) {
            return false;
        }
    }
    return true;
}

} // namespace FriendPlay
