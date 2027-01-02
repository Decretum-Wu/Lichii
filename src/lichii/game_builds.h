// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

#include <QObject>
#include <QString>

#include "core/game_build/game_build.h"
#include "lichii/spotlight/game_build_view.h"

/// Turns the engine's builds into what the launcher shows, and the player's choices into work.
class GameBuilds final : public QObject {
    Q_OBJECT

public:
    struct Game {
        u64 id = 0;
        QString title;
        QString path;
    };
    struct Page {
        Spotlight::GameBuildView view;
        std::optional<Spotlight::BuildProgress> progress;
        std::optional<Spotlight::BuildMessage> message;
    };
    using OpenFile = std::function<FileSys::VirtualFile(const QString& path)>;

    GameBuilds(std::unique_ptr<Core::GameBuild::Manager> manager, OpenFile open,
               QObject* parent = nullptr);
    ~GameBuilds() override;

    bool Supported() const {
        return supported;
    }
    /// Games whose work the player paused. They stay paused when Lichii starts again.
    void SetPaused(std::set<u64> games) {
        paused = std::move(games);
    }
    const std::set<u64>& Paused() const {
        return paused;
    }

    Page PageOf(const Game& game) const;
    /// Finds out whether the game can be built, for PageOf.
    void Look(const Game& game);
    /// Goes on with what a closed Lichii left, and brings builds up to date that no longer fit.
    void CatchUp(const std::vector<Game>& library);

    /// Checks the game, then emits ChoiceReady or shows what is in the way.
    void Ask(const Game& game);
    void Start(const Game& game);
    void Pause(const Game& game);
    void Cancel(const Game& game);
    void Choose(const Game& game, Spotlight::PlayWay way);
    void AcceptMessage(const Game& game);
    void DismissMessage(const Game& game);

signals:
    void Changed(quint64 id);
    void PausedChanged();
    void ChoiceReady(const GameBuilds::Game& game, const Spotlight::BuildPlan& plan);
    void Finished(quint64 id);
    void PlayOnceRequested(Spotlight::PlayWay way);

private:
    enum class Problem { None, Space, Failed, EndedBadly };

    void Check(const Game& game, std::function<void(const Core::GameBuild::Check&)> then);
    void Update(u64 id);
    Problem ProblemOf(u64 id, const Core::GameBuild::State& state) const;

    std::shared_ptr<Core::GameBuild::Manager> manager;
    OpenFile open;
    bool supported;
    std::map<u64, Core::GameBuild::Check> checks;
    std::map<u64, double> stopped_at;
    std::set<u64> first_builds;
    std::set<u64> paused;
    std::set<u64> no_space;
    std::set<u64> dismissed;
};
