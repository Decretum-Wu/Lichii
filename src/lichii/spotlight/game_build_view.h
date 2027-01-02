// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QString>

#include "common/common_types.h"

namespace Spotlight {

/// How a game starts: emulated, or as the program Lichii built from it for this PC.
enum class PlayWay { Emulation, Build };

/// What the launcher shows about a game's build.
struct GameBuildView {
    enum class State {
        Hidden,      ///< This Lichii doesn't build games, so nothing about it shows.
        Unavailable, ///< This game can't be built. why_not says it in a sentence.
        NotBuilt,
        Ready,
    };
    State state = State::Hidden;
    PlayWay way = PlayWay::Emulation;
    QString why_not{};
    u64 size_on_disk = 0;
};

} // namespace Spotlight
