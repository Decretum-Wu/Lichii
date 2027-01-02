// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdint>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/held_writes.h"

namespace {

using Vulkan::HeldWrites;

VkBuffer Handle(std::uintptr_t value) {
    return reinterpret_cast<VkBuffer>(value);
}

const VkBuffer A = Handle(1);
const VkBuffer B = Handle(2);

} // namespace

TEST_CASE("A held write is found by every read of its bytes", "[video_core][held_writes]") {
    HeldWrites held;
    CHECK_FALSE(held.Touches(A, 0, VK_WHOLE_SIZE));
    held.Hold({.buffer = A, .offset = 0x100, .value = 1, .size = 8});
    CHECK(held.Touches(A, 0x100, 1));
    CHECK(held.Touches(A, 0x107, 1));
    CHECK(held.Touches(A, 0, VK_WHOLE_SIZE));
    CHECK(held.Touches(A, 0xff, 2));
    CHECK_FALSE(held.Touches(A, 0xff, 1));
    CHECK_FALSE(held.Touches(A, 0x108, VK_WHOLE_SIZE));
    CHECK_FALSE(held.Touches(B, 0x100, 8));
}

TEST_CASE("A later value of the same bytes replaces the held one", "[video_core][held_writes]") {
    HeldWrites held;
    const HeldWrites::Write first{.buffer = B, .offset = 0x10, .value = 1, .size = 4};
    const HeldWrites::Write other{.buffer = A, .offset = 0x10, .value = 2, .size = 4};
    const HeldWrites::Write wider{.buffer = B, .offset = 0x10, .value = 3, .size = 8};
    for (const auto& write : {first, other, wider}) {
        REQUIRE(held.CanHold(write));
        held.Hold(write);
    }
    // Part of a held value: the two have no order among themselves, so this one cannot wait.
    CHECK_FALSE(held.CanHold(first));
    const u64 serial = held.Serial();
    CHECK(held.Take() == std::vector{other, wider});
    CHECK(held.Empty());
    CHECK(held.Serial() == serial);
    held.Hold(first);
    CHECK(held.Serial() != serial);
}

TEST_CASE("A write to bytes that stay bound for draws is not held", "[video_core][held_writes]") {
    HeldWrites held;
    const HeldWrites::Write write{.buffer = A, .offset = 0x40, .value = 1, .size = 4};
    held.NoteVertexBinding(3, A, 0, 0x44);
    CHECK_FALSE(held.CanHold(write));
    held.NoteVertexBinding(3, A, 0, 0x40);
    CHECK(held.CanHold(write));
    held.NoteIndexBinding(A, 0x40, 2);
    CHECK_FALSE(held.CanHold(write));
    held.NoteIndexBinding(B, 0x40, 2);
    CHECK(held.CanHold(write));
}
