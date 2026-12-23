// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 seedds
// SPDX-License-Identifier: GPL-3.0-or-later AND MIT

#include <algorithm>
#include <cmath>

#include "input_common/helpers/joycon2_rumble.h"

namespace InputCommon::Switch2 {
namespace {

constexpr u64 SlotUs = 5'000;
constexpr u64 LagUs = 5'000;
constexpr u64 MaxWaitUs = 5 * SlotUs;
constexpr u64 RefreshUs = 500'000;
constexpr u64 SilenceUs = 1'000'000;
constexpr int StopPackets = 3;

f32 FrequencyOf(int code) {
    return 110.0f * std::exp2((static_cast<f32>(code) - 333.0f) / 96.0f);
}

u16 EncodeFrequency(f32 hz, u16 fallback) {
    if (!std::isfinite(hz) || hz <= 0.0f) {
        return fallback;
    }
    hz = std::clamp(hz, 9.935f, 3500.0f);
    const int code = std::max(0, static_cast<int>(96.0f * std::log2(hz) - 318.01053f));
    const bool next_is_nearer =
        std::abs(FrequencyOf(code + 1) - hz) < std::abs(FrequencyOf(code) - hz);
    return static_cast<u16>(next_is_nearer ? code + 1 : code);
}

f32 Strength(f32 amplitude, bool nx2_mode2) {
    if (!std::isfinite(amplitude) || amplitude <= 0.001f) {
        return 0.0f;
    }
    return std::min(1.0f, nx2_mode2 ? 3.5f * std::pow(amplitude, 0.75f) : amplitude);
}

} // namespace

RumbleSample EncodeJoyCon2Rumble(f32 low_amplitude, f32 low_hz, f32 high_amplitude, f32 high_hz,
                                 bool nx2_mode2) {
    const f32 low = Strength(low_amplitude, nx2_mode2);
    const f32 high = Strength(high_amplitude, nx2_mode2);
    const f32 scale = static_cast<f32>(JoyCon2MaxRumbleAmplitude) / std::max(1.0f, low + high);
    RumbleSample sample;
    sample.low_amp = static_cast<u16>(std::lround(low * scale));
    sample.high_amp = std::min(static_cast<u16>(std::lround(high * scale)),
                               static_cast<u16>(JoyCon2MaxRumbleAmplitude - sample.low_amp));
    if (sample.low_amp != 0) {
        sample.low_freq = EncodeFrequency(low_hz, sample.low_freq);
    }
    if (sample.high_amp != 0) {
        sample.high_freq = EncodeFrequency(high_hz, sample.high_freq);
    }
    return sample;
}

void JoyCon2RumbleStream::Push(u64 now_us, const RumbleSample& sample) {
    if (!sample.Audible() && !HasWork()) {
        return;
    }
    log[count++ % log.size()] = {now_us, sample};
    last_push_us = now_us;
}

bool JoyCon2RumbleStream::HasWork() const {
    return next < count || playing.Audible() || was_audible || stops_left > 0;
}

bool JoyCon2RumbleStream::Holds(u64 now_us) const {
    return count != 0 && log[(count - 1) % log.size()].sample.Audible() &&
           now_us - last_push_us < RefreshUs;
}

void JoyCon2RumbleStream::PlaySlot() {
    slot_end_us += SlotUs;
    if (count - next > log.size()) {
        next = count - log.size();
    }
    for (; next < count; ++next) {
        const auto& entry = log[next % log.size()];
        if (entry.time_us >= slot_end_us) {
            return;
        }
        if (next + 1 < count && log[(next + 1) % log.size()].time_us + MaxWaitUs < slot_end_us) {
            continue;
        }
        if (entry.sample != playing) {
            playing = entry.sample;
            ++next;
            return;
        }
    }
}

std::optional<JoyCon2RumblePacket> JoyCon2RumbleStream::NextPacket(u64 now_us) {
    if (now_us > last_push_us && now_us - last_push_us >= SilenceUs) {
        next = count;
        playing = {};
    }
    const u64 start = now_us > LagUs + PacketUs ? now_us - LagUs - PacketUs : 0;
    if (slot_end_us + PacketUs < start || slot_end_us > start + PacketUs) {
        slot_end_us = start;
    }
    std::array<RumbleSample, 3> samples;
    for (auto& sample : samples) {
        PlaySlot();
        sample = playing;
    }
    if (std::ranges::any_of(samples, &RumbleSample::Audible)) {
        was_audible = true;
        stops_left = 0;
    } else {
        if (was_audible) {
            was_audible = false;
            stops_left = StopPackets;
        }
        if (stops_left == 0) {
            return std::nullopt;
        }
        --stops_left;
    }

    JoyCon2RumblePacket packet{};
    packet[1] = static_cast<u8>(0x70 | sequence);
    sequence = (sequence + 1) & 0x0F;
    auto out = packet.begin() + 2;
    for (const auto& sample : samples) {
        const u64 bits = u64{sample.low_freq} | u64{sample.low_amp} << 10 |
                         u64{sample.high_freq} << 20 | u64{sample.high_amp} << 30;
        for (int shift = 0; shift < 40; shift += 8) {
            *out++ = static_cast<u8>(bits >> shift);
        }
    }
    return packet;
}

} // namespace InputCommon::Switch2
