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
#include "lichii/slow_session.h"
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
    Spotlight::BuildMark MarkOf(u64 id) const;
    /// What was started since Lichii did, until all of it is done. Without the work on `open`
    /// alone, which that game's own page shows.
    Spotlight::BuildWorkList Work(u64 open) const;
    void PauseAll();
    void ContinueAll();
    /// Finds out whether the game can be built, for PageOf.
    void Look(const Game& game);
    /// Goes on with what a closed Lichii left, and brings builds up to date that no longer fit,
    /// one game at a time and in the order of `library`.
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
    /// Suggests a build on the game's page after a slow session. False when it isn't for this game.
    bool Suggest(const Game& game, SlowSession::Result session);
    /// Looks again at a game whose mods, cheats or version may have changed.
    void Recheck(const Game& game);
    void AcceptMessage(const Game& game);
    void DismissMessage(const Game& game);

signals:
    void Changed(quint64 id);
    void ChoiceReady(const GameBuilds::Game& game, const Spotlight::BuildPlan& plan);
    /// A first build is done. `built` is the share of the game's code in it.
    void Finished(quint64 id, const QString& title, double built);
    /// The player wants to go on with emulation after the built game stopped.
    void PlayRequested();

private:
    enum class Problem { None, Space, Failed, EndedBadly, Slow, Declined };

    void Check(const Game& game, std::function<void(const Core::GameBuild::Check&)> then);
    void CatchUpNext();
    void Update(u64 id);
    Problem ProblemOf(u64 id, const Core::GameBuild::State& state) const;

    std::shared_ptr<Core::GameBuild::Manager> manager;
    OpenFile open;
    bool supported;
    std::map<u64, Core::GameBuild::Check> checks;
    std::map<u64, double> stopped_at;
    std::vector<Game> to_check;
    bool checking = false;
    std::vector<Game> batch;
    std::set<u64> first_builds;
    std::set<u64> no_space;
    std::set<u64> dismissed;
    std::map<u64, SlowSession::Result> slow;
    std::set<u64> declined;
};
