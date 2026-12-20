// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <charconv>
#include <chrono>
#include <optional>
#include <string_view>

namespace Service::IpcLatency {

using Clock = std::chrono::steady_clock;
using Microseconds = std::chrono::microseconds;

inline Microseconds Threshold(const char* setting) {
    if (!setting) {
        return {};
    }
    const std::string_view text{setting};
    Microseconds::rep value{};
    const auto end = text.data() + text.size();
    const auto [ptr, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc{} || ptr != end || value <= 0) {
        return {};
    }
    return Microseconds{value};
}

struct Sample {
    Microseconds lock;
    Microseconds dispatch;
};

inline std::optional<Sample> Measure(Microseconds threshold, Clock::time_point start,
                                     Clock::time_point locked, Clock::time_point finish) {
    const auto total = std::chrono::duration_cast<Microseconds>(finish - start);
    if (threshold.count() == 0 || total < threshold) {
        return std::nullopt;
    }
    const auto lock = std::chrono::duration_cast<Microseconds>(locked - start);
    return Sample{lock, total - lock};
}

} // namespace Service::IpcLatency
