// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/slow_session.h"

#include <algorithm>
#include <array>

namespace {

using std::chrono::minutes;
using std::chrono::seconds;

// Shaders, menus and first areas make a game's first minutes slower than the rest.
constexpr auto Skipped = minutes{5};
constexpr auto Least = minutes{5};
constexpr double LeastShare = 0.2;

// Games hold one of these rates, or fall short of it.
constexpr std::array Rates{30.0, 40.0, 60.0};
constexpr double Holds = 0.95;

double RateFor(double fps) {
    const auto rate = std::ranges::find_if(Rates, [&](double r) { return fps <= r * 1.02; });
    return rate == Rates.end() ? Rates.back() : *rate;
}

} // namespace

void SlowSession::Add(const Sample& sample) {
    played += sample.length;
    if (played < Skipped || sample.fps < 1.0 || sample.preparing_shaders) {
        return;
    }
    const double rate = RateFor(sample.fps);
    if (sample.fps >= rate * Holds) {
        // A rate the game held for a while is the one it should have.
        at_usual = rate == usual_fps ? at_usual + sample.length : sample.length;
        usual_fps = rate;
        return;
    }
    const double target = at_usual >= seconds{30} ? std::max(rate, usual_fps) : rate;
    if (sample.fps >= target * 0.9 || !sample.game_code || !sample.graphics) {
        return;
    }
    if (*sample.game_code >= 0.85 && *sample.game_code > sample.drawing.value_or(0) &&
        *sample.graphics < 0.8) {
        slow += sample.length;
    }
}

std::optional<SlowSession::Result> SlowSession::Finish() const {
    if (slow < Least || slow < played * LeastShare) {
        return std::nullopt;
    }
    return Result{static_cast<int>(slow / minutes{1}), static_cast<int>(played / minutes{1})};
}
