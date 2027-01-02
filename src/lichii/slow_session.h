// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <optional>

/// Finds out whether a game ran slowly because its own code was too much for the processor. Only
/// then can building the game help.
class SlowSession {
public:
    using Seconds = std::chrono::duration<double>;

    struct Sample {
        Seconds length{};
        double fps = 0;
        /// Busy time of the busiest thread that runs the game's code, as a share of one core.
        std::optional<double> game_code{};
        /// The same for the thread that carries out the game's drawing.
        std::optional<double> drawing{};
        /// Busy time of the graphics card, as a share of the time between two pictures.
        std::optional<double> graphics{};
        bool preparing_shaders = false;
    };
    struct Result {
        int slow_minutes = 0;
        int played_minutes = 0;
    };

    void Add(const Sample& sample);
    /// Unset when it ran well enough, or when something else was the limit.
    std::optional<Result> Finish() const;

private:
    Seconds played{};
    Seconds slow{};
    double usual_fps = 0;
    Seconds at_usual{};
};
