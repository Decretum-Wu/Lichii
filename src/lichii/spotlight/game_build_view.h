// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>

#include <QString>

#include "common/common_types.h"

namespace Spotlight {

/// How a game starts: emulated, or as the program Lichii built from it for this PC.
enum class PlayWay { Emulation, Build };

/// The game's code or its shaders, as shares of its size that add up to 1.
struct BuildPart {
    double kept = 0; ///< Still good from an earlier build.
    double made = 0;
    double left = 1;
};

/// A built game being brought up to date. It can be played meanwhile.
struct BuildUpdate {
    QString title{}; ///< What changed, such as "Version 1.1.0 is in".
    double fraction = 0;
    bool paused = false;
    std::optional<u64> seconds_left{};
    BuildPart code{};
    std::optional<BuildPart> shaders{};
};

/// What the launcher shows about a game's build.
struct GameBuildView {
    enum class State {
        Hidden,      ///< This Lichii doesn't build games, so nothing about it shows.
        Unavailable, ///< This game can't be built. why_not says it in a sentence.
        NotBuilt,
        Building,    ///< The first build runs or is paused.
        Ready,
    };
    State state = State::Hidden;
    PlayWay way = PlayWay::Emulation;
    QString why_not{};
    u64 size_on_disk = 0;
    std::optional<BuildUpdate> update{}; ///< Only while Ready.
};

/// What the player learns before a build starts.
struct BuildPlan {
    QString game;
    std::optional<u64> space_needed{}; ///< Unset when Lichii can't estimate it.
    u64 space_free = 0;
};

/// One sentence about a build on the game's page, with the one thing that helps.
struct BuildMessage {
    enum class Tone { Info, Success, Warning };
    Tone tone = Tone::Info;
    QString icon{};
    QString title{};
    QString text{};
    QString action{};  ///< Empty for no button.
    QString dismiss{}; ///< Empty when it goes away by itself.
};

/// A build on disk, for the storage window.
struct StoredBuild {
    u64 id = 0;
    QString game;
    u64 size = 0;
    bool complete = false;
};

struct BuildProgress {
    enum class Stage {
        Waiting, ///< Another game comes first.
        Building,
        Resumed, ///< Lichii was closed in between. stopped_at says how far it was.
        Paused,
    };
    Stage stage = Stage::Building;
    double fraction = 0;
    double stopped_at = 0;
    std::optional<u64> seconds_left{};
    BuildPart code{};
    std::optional<BuildPart> shaders{};
};

} // namespace Spotlight
