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
    /// Deletes the game's build. It starts with emulation afterwards.
    void Remove(u64 id);
    /// Reads the disk, then hands over what is there.
    void List(std::function<void(std::vector<Core::GameBuild::Stored>)> then);
    void Choose(const Game& game, Spotlight::PlayWay way);
    /// The next start uses `way`, without changing the player's choice.
    void ChooseOnce(const Game& game, Spotlight::PlayWay way);
    void AcceptMessage(const Game& game);
    void DismissMessage(const Game& game);

signals:
    void Changed(quint64 id);
    void ChoiceReady(const GameBuilds::Game& game, const Spotlight::BuildPlan& plan);
    void Finished(quint64 id);
    /// The player wants to go on with emulation after the built game stopped.
    void PlayRequested();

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
    std::set<u64> no_space;
    std::set<u64> dismissed;
};
