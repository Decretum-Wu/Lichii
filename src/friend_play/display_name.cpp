// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <utility>
#include "common/string_util.h"
#include "friend_play/session.h"

namespace FriendPlay {
namespace {

bool IsHidden(char32_t c) {
    constexpr std::pair<char32_t, char32_t> hidden[]{
        {0, 0x1f},          {0x7f, 0xa0},       {0xad, 0xad},       {0x34f, 0x34f},
        {0x600, 0x605},     {0x61c, 0x61c},     {0x6dd, 0x6dd},     {0x70f, 0x70f},
        {0x890, 0x891},     {0x8e2, 0x8e2},     {0x115f, 0x1160},   {0x1680, 0x1680},
        {0x17b4, 0x17b5},   {0x180b, 0x180f},   {0x2000, 0x200f},   {0x2028, 0x202f},
        {0x205f, 0x206f},   {0x2800, 0x2800},   {0x3000, 0x3000},   {0x3164, 0x3164},
        {0xe000, 0xf8ff},   {0xfe00, 0xfe0f},   {0xfeff, 0xfeff},   {0xffa0, 0xffa0},
        {0xfff9, 0xfffb},   {0x110bd, 0x110bd}, {0x110cd, 0x110cd}, {0x13430, 0x1343f},
        {0x1bca0, 0x1bca3}, {0x1d173, 0x1d17a}, {0xe0000, 0x10ffff}};
    return std::ranges::any_of(hidden,
                               [c](auto range) { return c >= range.first && c <= range.second; });
}

bool IsEmoji(char32_t c) {
    constexpr std::u32string_view symbols = U"©®‼⁉™ℹ↩↪Ⓜ⤴⤵〰〽㊗㊙";
    return symbols.find(c) != symbols.npos || (c >= 0x2194 && c <= 0x2199) ||
           (c >= 0x2300 && c <= 0x23ff) || (c >= 0x25aa && c <= 0x27bf) ||
           (c >= 0x2b05 && c <= 0x2b55) || (c >= 0x1f000 && c <= 0x1faff);
}

} // namespace

bool IsSafeDisplayName(std::string_view name) {
    if (name.empty() || name.size() > 128 || name.front() == ' ' || name.back() == ' ' ||
        !Common::IsValidUTF8(name)) {
        return false;
    }
    const auto text = Common::UTF8ToUTF32(name);
    if (text.size() > 32) {
        return false;
    }
    constexpr std::u32string_view markup = U"<>@＜＞＠﹤﹥﹫";
    std::u32string_view remaining{text};
    while (!remaining.empty()) {
        const auto c = remaining.front();
        remaining.remove_prefix(1);
        if (IsHidden(c) || markup.find(c) != markup.npos) {
            return false;
        }
        if (IsEmoji(c)) {
            if (remaining.starts_with(U'\ufe0e') || remaining.starts_with(U'\ufe0f')) {
                remaining.remove_prefix(1);
            }
            if (!remaining.empty() && remaining.front() >= 0x1f3fb &&
                remaining.front() <= 0x1f3ff) {
                remaining.remove_prefix(1);
            }
            if (remaining.size() >= 2 && remaining.front() == 0x200d && IsEmoji(remaining[1])) {
                remaining.remove_prefix(1);
            }
        } else if (((c >= '0' && c <= '9') || c == '#' || c == '*') &&
                   remaining.starts_with(U"\ufe0f\u20e3")) {
            remaining.remove_prefix(2);
        }
    }
    return true;
}

} // namespace FriendPlay
