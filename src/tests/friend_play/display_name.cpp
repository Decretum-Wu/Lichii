// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "friend_play/session.h"

using FriendPlay::IsSafeDisplayName;

TEST_CASE("FriendPlay: display names count Unicode scalars, not bytes", "[friend_play]") {
    CHECK(IsSafeDisplayName("Zoë 王"));
    CHECK(IsSafeDisplayName("👩🏽‍💻"));
    CHECK(IsSafeDisplayName("❤️‍🔥"));
    CHECK(IsSafeDisplayName("1️⃣"));
    CHECK(IsSafeDisplayName("あ"));
    std::string name;
    for (int i = 0; i < 32; ++i) {
        name += "🎲";
    }
    CHECK(IsSafeDisplayName(name));
    CHECK_FALSE(IsSafeDisplayName(name + "a"));
    CHECK_FALSE(IsSafeDisplayName(std::string(33, 'a')));
    CHECK_FALSE(IsSafeDisplayName("\xf0\x9f"));
}

TEST_CASE("FriendPlay: unsafe display labels are not shown", "[friend_play]") {
    CHECK_FALSE(IsSafeDisplayName(std::string{"A\0B", 3}));
    for (const auto* label :
         {"",         " A",       "A ",          "A\tB",       "A\nB",   "A\u00a0B",
          "A\u2028B", "A\u3000B", "<b>Name</b>", "A@B",        "＜b＞",  "\u061cA",
          "a\u202eb", "a\u2066b", "a\u200bb",    "a\u200db",   "\u2800", "\u3164",
          "A\ufe0f",  "👩‍",  "x\ufeff",     "x\U000e0001"}) {
        CHECK_FALSE(IsSafeDisplayName(label));
    }
}
