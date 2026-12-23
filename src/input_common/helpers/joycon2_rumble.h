// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 seedds
// SPDX-License-Identifier: GPL-3.0-or-later AND MIT

// HD Rumble 2 for Joy-Con 2 over Bluetooth LE. The strength curve, the Joy-Con 2 amplitude limit
// and the 17-byte packet come from mrformaggio005's bridge in Eglantine-Community/Eglantine#1320
// (GPL-3.0-or-later). The sample encoding and 5 ms slot timing come from nxnative's
// switch2_proto.h (MIT), which that bridge also builds on.

#pragma once

#include <array>
#include <optional>

#include "common/common_types.h"

namespace InputCommon::Switch2 {

struct RumbleSample {
    u16 low_freq{385};
    u16 low_amp{};
    u16 high_freq{481};
    u16 high_amp{};

    bool Audible() const {
        return low_amp != 0 || high_amp != 0;
    }
    bool operator==(const RumbleSample&) const = default;
};

/// Both bands of a Joy-Con 2 sample together stay at or below this 10-bit amplitude.
constexpr u16 JoyCon2MaxRumbleAmplitude = 450;

RumbleSample EncodeJoyCon2Rumble(f32 low_amplitude, f32 low_hz, f32 high_amplitude, f32 high_hz,
                                 bool nx2_mode2);

using JoyCon2RumblePacket = std::array<u8, 17>;

/// Turns the values a game sets into packets of three 5 ms samples, one packet every 15 ms.
class JoyCon2RumbleStream {
public:
    static constexpr u64 PacketUs = 15'000;

    void Push(u64 now_us, const RumbleSample& sample);
    /// Returns nothing when there is nothing to play or stop.
    std::optional<JoyCon2RumblePacket> NextPacket(u64 now_us);
    bool HasWork() const;
    /// False when a held value needs sending again before the stream stops it.
    bool Holds(u64 now_us) const;

private:
    struct Entry {
        u64 time_us{};
        RumbleSample sample;
    };

    void PlaySlot();

    std::array<Entry, 64> log{};
    u64 count{};
    u64 next{};
    u64 slot_end_us{};
    RumbleSample playing;
    u64 last_push_us{};
    int stops_left{};
    bool was_audible{};
    u8 sequence{};
};

} // namespace InputCommon::Switch2
