// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <limits>

#include <catch2/catch_test_macros.hpp>

#include "input_common/helpers/joycon2_rumble.h"

using namespace InputCommon::Switch2;

namespace {

RumbleSample Unpack(const JoyCon2RumblePacket& packet, std::size_t index) {
    u64 bits = 0;
    for (std::size_t i = 0; i < 5; ++i) {
        bits |= u64{packet[2 + index * 5 + i]} << (8 * i);
    }
    const auto field = [bits](int shift) { return static_cast<u16>((bits >> shift) & 0x3FF); };
    return {field(0), field(10), field(20), field(30)};
}

} // namespace

TEST_CASE("Joy-Con 2 rumble: encoding stays under the motor limit", "[input_common]") {
    CHECK(EncodeJoyCon2Rumble(0, 160, 0, 320, false) == RumbleSample{});
    CHECK(EncodeJoyCon2Rumble(1, 110, 0, 320, false) == RumbleSample{333, 450, 481, 0});
    CHECK(EncodeJoyCon2Rumble(0.5f, 160, 0, 320, false).low_amp == 225);
    CHECK(EncodeJoyCon2Rumble(0.01f, 160, 0, 320, true).low_amp >
          EncodeJoyCon2Rumble(0.01f, 160, 0, 320, false).low_amp);
    CHECK_FALSE(
        EncodeJoyCon2Rumble(std::numeric_limits<f32>::quiet_NaN(), 160, 0, 320, true).Audible());
    for (const bool mode2 : {false, true}) {
        for (f32 low = 0; low <= 1.5f; low += 0.037f) {
            for (f32 high = 0; high <= 1.5f; high += 0.041f) {
                const auto sample = EncodeJoyCon2Rumble(low, 160, high, 320, mode2);
                REQUIRE(sample.low_amp + sample.high_amp <= JoyCon2MaxRumbleAmplitude);
            }
        }
    }
}

TEST_CASE("Joy-Con 2 rumble: values play in 5 ms steps, then stop", "[input_common]") {
    JoyCon2RumbleStream stream;
    const auto low = EncodeJoyCon2Rumble(1, 160, 0, 320, false);
    const auto high = EncodeJoyCon2Rumble(0, 160, 1, 320, false);
    constexpr u64 Start = 10'000'000;
    stream.Push(Start - 100'000, {});
    CHECK_FALSE(stream.HasWork());
    CHECK_FALSE(stream.NextPacket(Start - 100'000));

    stream.Push(Start + 1, low);
    stream.Push(Start + 5'001, high);
    stream.Push(Start + 10'001, {});
    CHECK_FALSE(stream.Holds(Start + 10'002));
    const auto packet = stream.NextPacket(Start + 20'000);
    REQUIRE(packet);
    CHECK((*packet)[0] == 0);
    CHECK((*packet)[1] == 0x70);
    CHECK(Unpack(*packet, 0) == low);
    CHECK(Unpack(*packet, 1) == high);
    CHECK(Unpack(*packet, 2) == RumbleSample{});
    for (u64 i = 1; i <= 3; ++i) {
        const auto stop = stream.NextPacket(Start + 20'000 + i * JoyCon2RumbleStream::PacketUs);
        REQUIRE(stop);
        CHECK((*stop)[1] == (0x70 | i));
        CHECK_FALSE(Unpack(*stop, 2).Audible());
    }
    CHECK_FALSE(stream.HasWork());
    CHECK_FALSE(stream.NextPacket(Start + 80'000));
}

TEST_CASE("Joy-Con 2 rumble: a held tone needs refreshing", "[input_common]") {
    JoyCon2RumbleStream stream;
    const auto tone = EncodeJoyCon2Rumble(1, 160, 0, 320, false);
    u64 now = 10'000'000;
    stream.Push(now, tone);
    const auto audible_for = [&](u64 duration) {
        bool audible = true;
        for (const u64 end = now + duration; now < end;) {
            now += JoyCon2RumbleStream::PacketUs;
            const auto packet = stream.NextPacket(now);
            audible &= packet && Unpack(*packet, 2) == tone;
        }
        return audible;
    };
    CHECK(audible_for(900'000));
    CHECK_FALSE(stream.Holds(now));
    stream.Push(now, tone);
    CHECK(stream.Holds(now));
    CHECK(audible_for(900'000));
    CHECK_FALSE(audible_for(300'000));
    CHECK_FALSE(stream.HasWork());
}
