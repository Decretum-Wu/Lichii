// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/game_builds.h"

#include <algorithm>
#include <chrono>
#include <utility>

#include <QCoreApplication>
#include <QPointer>
#include <QThreadPool>
#include <QTimer>

#include "lichii/spotlight/build_parts.h"

using namespace Core::GameBuild;
using Spotlight::BuildMessage;
using Spotlight::BuildPart;
using Spotlight::BuildProgress;
using Spotlight::GameBuildView;
using Spotlight::PlayWay;

namespace {

StartWith StartOf(PlayWay way) {
    return way == PlayWay::Build ? StartWith::Build : StartWith::Emulation;
}

bool Works(Phase phase) {
    return phase == Phase::Waiting || phase == Phase::Reading || phase == Phase::Building ||
           phase == Phase::Writing;
}

/// A first build has the page's panel. Anything later is an update of a game that plays already.
bool IsFirst(const State& state) {
    return !state.build.exists || state.reason == Reason::FirstBuild;
}

BuildPart PartOf(const Progress& progress) {
    return {.kept = progress.KeptFraction(),
            .made = progress.Of(progress.made_size),
            .left = 1.0 - progress.Fraction()};
}

std::optional<BuildPart> ShadersOf(const State& state) {
    return state.shaders.total == 0 ? std::nullopt : std::optional{PartOf(state.shaders)};
}

double Fraction(const State& state) {
    return state.shaders.total == 0
               ? state.code.Fraction()
               : (state.code.Fraction() + state.shaders.Fraction()) / 2.0;
}

std::optional<u64> SecondsLeft(const State& state) {
    return state.seconds_left < 0 ? std::nullopt
                                  : std::optional{static_cast<u64>(state.seconds_left)};
}

} // namespace

GameBuilds::GameBuilds(std::unique_ptr<Manager> manager_, OpenFile open_, QObject* parent)
    : QObject(parent), manager(std::move(manager_)), open(std::move(open_)),
      supported(manager->Supported()) {
    if (!supported) {
        return;
    }
    manager->SetCallback([this](u64 id) {
        QMetaObject::invokeMethod(this, [this, id] { Update(id); }, Qt::QueuedConnection);
    });
}

GameBuilds::~GameBuilds() {
    manager->SetCallback({});
}

GameBuilds::Problem GameBuilds::ProblemOf(u64 id, const State& state) const {
    if (declined.contains(id)) {
        return Problem::Declined;
    }
    if (dismissed.contains(id)) {
        return Problem::None;
    }
    if (no_space.contains(id)) {
        return Problem::Space;
    }
    if (state.phase == Phase::Failed) {
        return Problem::Failed;
    }
    const LastRun run = manager->GetLastRun(id);
    if (run.used_build && run.ended_badly) {
        return Problem::EndedBadly;
    }
    return slow.contains(id) && state.phase == Phase::Idle && !state.build.exists ? Problem::Slow
                                                                                  : Problem::None;
}

GameBuilds::Page GameBuilds::PageOf(const Game& game) const {
    Page page;
    if (!supported || game.id == 0) {
        return page;
    }
    const State state = manager->GetState(game.id);
    const auto check = checks.find(game.id);
    const bool working = Works(state.phase) || state.phase == Phase::Paused;
    const bool first = IsFirst(state);

    page.view.size_on_disk = state.build.size_on_disk;
    page.view.way =
        manager->GetStart(game.id) == StartWith::Build ? PlayWay::Build : PlayWay::Emulation;
    if (state.build.exists && !first) {
        page.view.state = GameBuildView::State::Ready;
    } else if (state.build.complete) {
        page.view.state = GameBuildView::State::Ready;
    } else if (working) {
        page.view.state = GameBuildView::State::Building;
    } else {
        page.view.state = GameBuildView::State::NotBuilt;
        if (check != checks.end()) {
            const auto cannot = [&](const QString& why) {
                page.view.state = GameBuildView::State::Unavailable;
                page.view.why_not = why;
            };
            switch (check->second.availability) {
            case Availability::Program32Bit:
                cannot(tr("Lichii can’t build this game for your PC, because it is one of the "
                          "older 32-bit Switch 1 games."));
                break;
            case Availability::Processor:
                cannot(tr("This PC’s processor is too old for built games. Emulation works as "
                          "before."));
                break;
            case Availability::Unreadable:
                cannot(tr("Lichii can’t read this game’s program, so it can’t build it."));
                break;
            case Availability::NotInThisVersion:
                cannot(tr("This version of Lichii can’t build games."));
                break;
            case Availability::DiskSpace:
            case Availability::Available:
                break;
            }
        }
    }

    if (working && page.view.state == GameBuildView::State::Building) {
        using enum BuildProgress::Stage;
        const auto stopped = stopped_at.find(game.id);
        page.progress = BuildProgress{
            .stage = state.phase == Phase::Paused      ? Paused
                     : state.phase == Phase::Waiting   ? Waiting
                     : stopped != stopped_at.end()     ? Resumed
                                                       : Building,
            .fraction = Fraction(state),
            .stopped_at = stopped != stopped_at.end() ? stopped->second : 0,
            .seconds_left = SecondsLeft(state),
            .code = PartOf(state.code),
            .shaders = ShadersOf(state),
        };
    } else if (working) {
        QString title;
        switch (state.reason) {
        case Reason::GameUpdate:
            title = check != checks.end() && !check->second.version.empty()
                        ? tr("Version %1 is in").arg(QString::fromStdString(check->second.version))
                        : tr("The game was updated");
            break;
        case Reason::CodeChange:
            title = tr("A mod or cheat changed the game’s code");
            break;
        case Reason::LichiiUpdate:
            title = tr("Lichii builds games differently now");
            break;
        case Reason::FilesMissing:
            title = tr("Parts of the build were missing");
            break;
        case Reason::None:
        case Reason::FirstBuild:
            title = tr("The build is being brought up to date");
            break;
        }
        // What is kept isn't known before the program is read.
        if (state.code.total != 0 && state.phase != Phase::Waiting &&
            state.phase != Phase::Reading) {
            page.view.update = Spotlight::BuildUpdate{
                .title = title,
                .fraction = Fraction(state),
                .paused = state.phase == Phase::Paused,
                .seconds_left = SecondsLeft(state),
                .code = PartOf(state.code),
                .shaders = ShadersOf(state),
            };
        }
    }

    switch (ProblemOf(game.id, state)) {
    case Problem::None:
        break;
    case Problem::Space:
        if (check != checks.end()) {
            page.message = BuildMessage{
                .tone = BuildMessage::Tone::Warning,
                .icon = QStringLiteral("hard-drives"),
                .title = tr("There isn’t enough space: %1 is free, %2 is needed")
                             .arg(Spotlight::BuildParts::Size(check->second.disk_free),
                                  Spotlight::BuildParts::Size(check->second.disk_needed)),
                .text = tr("Lichii hasn’t started yet."),
                .dismiss = tr("Close"),
            };
        }
        break;
    case Problem::Failed: {
        BuildMessage message{.tone = BuildMessage::Tone::Warning,
                             .text = tr("Every finished part is kept."),
                             .action = tr("Continue"),
                             .dismiss = tr("Close")};
        switch (state.failure) {
        case Failure::DiskFull:
            message.icon = QStringLiteral("hard-drives");
            message.title = tr("The disk is full, so building stopped at %1")
                                .arg(Spotlight::BuildParts::Percent(Fraction(state)));
            break;
        case Failure::Unreadable:
            message.icon = QStringLiteral("folder-open");
            message.title = tr("The game file isn’t where it was");
            message.text = game.path;
            break;
        case Failure::None:
        case Failure::Internal:
            message.icon = QStringLiteral("warning-circle");
            message.title = tr("Building stopped because of a fault in Lichii");
            message.text = tr("Every finished part is kept. Play works as before.");
            break;
        }
        page.message = message;
        break;
    }
    case Problem::EndedBadly:
        page.message = BuildMessage{
            .tone = BuildMessage::Tone::Warning,
            .icon = QStringLiteral("warning-circle"),
            .title = tr("%1 stopped while using its build").arg(game.title),
            .text = tr("You can go on with emulation, from the same save. The build is kept in "
                       "case you want to try it again."),
            .action = tr("Play with emulation"),
            .dismiss = tr("Close"),
        };
        break;
    case Problem::Slow: {
        const auto& session = slow.at(game.id);
        page.message = BuildMessage{
            .tone = BuildMessage::Tone::Warning,
            .icon = QStringLiteral("clock"),
            .title = tr("%1 ran slowly for %2 of the last %3 minutes")
                         .arg(game.title)
                         .arg(session.slow_minutes)
                         .arg(session.played_minutes),
            .text = tr("The processor couldn’t keep up. Building the game for this PC can help "
                       "with that. Emulation stays."),
            .action = tr("See what it takes"),
            .dismiss = tr("Not for this game"),
        };
        break;
    }
    case Problem::Declined:
        page.message = BuildMessage{
            .tone = BuildMessage::Tone::Success,
            .icon = QStringLiteral("check-circle"),
            .title = tr("Okay, Lichii won’t suggest it for this game again"),
            .text = tr("It stays under the arrow in the Play button."),
        };
        break;
    }
    return page;
}

Spotlight::BuildMark GameBuilds::MarkOf(u64 id) const {
    using Kind = Spotlight::BuildMark::Kind;
    const State state = manager->GetState(id);
    if (Works(state.phase) || state.phase == Phase::Paused) {
        return {.kind = Kind::Working, .fraction = Fraction(state)};
    }
    return {.kind = state.build.complete && manager->GetStart(id) == StartWith::Build ? Kind::Built
                                                                                     : Kind::None};
}

Spotlight::BuildWorkList GameBuilds::Work(u64 open_id) const {
    using Stage = Spotlight::BuildWork::Stage;
    Spotlight::BuildWorkList list;
    bool unfinished = false;
    bool all_lichii = true;
    bool all_shaders = true;
    for (const Game& game : batch) {
        const State state = manager->GetState(game.id);
        if (state.phase == Phase::Failed) {
            continue;
        }
        const bool ready = state.phase == Phase::Idle;
        const bool read =
            state.code.total != 0 && state.phase != Phase::Waiting && state.phase != Phase::Reading;
        list.games.push_back({
            .id = game.id,
            .game = game.title,
            .stage = ready                            ? Stage::Ready
                     : state.phase == Phase::Paused  ? Stage::Paused
                     : state.phase == Phase::Waiting ? Stage::Waiting
                                                     : Stage::Working,
            .update = !first_builds.contains(game.id),
            .fraction = Fraction(state),
            .seconds_left = SecondsLeft(state),
            .code = read ? std::optional{PartOf(state.code)} : std::nullopt,
            .shaders = read ? ShadersOf(state) : std::nullopt,
        });
        if (!ready) {
            unfinished = true;
            all_lichii &= state.reason == Reason::LichiiUpdate;
            all_shaders &= read && state.code.KeptFraction() >= 1.0f && state.shaders.total != 0;
        }
    }
    if (!unfinished || (list.games.size() == 1 && list.games.front().id == open_id)) {
        return {};
    }
    using Cause = Spotlight::BuildWorkList::Cause;
    list.cause = all_lichii ? Cause::LichiiUpdate : all_shaders ? Cause::Shaders : Cause::Any;
    return list;
}

void GameBuilds::Check(const Game& game, std::function<void(const Core::GameBuild::Check&)> then) {
    QThreadPool::globalInstance()->start([self = QPointer(this), builds = manager, open_file = open,
                                          game, then = std::move(then)] {
        const auto file = open_file(game.path);
        Core::GameBuild::Check check;
        if (file) {
            check = builds->CheckGame(game.id, file);
        } else {
            check.availability = Availability::Unreadable;
        }
        QMetaObject::invokeMethod(
            qApp,
            [self, id = game.id, check, then] {
                if (self) {
                    self->checks.insert_or_assign(id, check);
                    then(check);
                }
            },
            Qt::QueuedConnection);
    });
}

void GameBuilds::Look(const Game& game) {
    if (!supported || game.id == 0 || checks.contains(game.id)) {
        return;
    }
    Check(game, [this, id = game.id](const auto&) { emit Changed(id); });
}

void GameBuilds::CatchUp(const std::vector<Game>& library) {
    if (!supported) {
        return;
    }
    std::set<u64> stored;
    for (const auto& build : manager->List()) {
        stored.insert(build.title_id);
    }
    to_check.clear();
    for (const Game& game : library) {
        if (stored.erase(game.id)) {
            to_check.push_back(game);
        }
    }
    if (!checking) {
        CatchUpNext();
    }
}

void GameBuilds::CatchUpNext() {
    checking = !to_check.empty();
    if (!checking) {
        return;
    }
    const Game game = to_check.front();
    to_check.erase(to_check.begin());
    Check(game, [this, game](const auto& check) {
        const State state = manager->GetState(game.id);
        const bool able = check.availability == Availability::Available;
        if (able && !state.paused_by_user) {
            if (state.phase == Phase::Paused) {
                stopped_at.insert_or_assign(game.id, Fraction(state));
                Start(game);
            } else if (state.phase == Phase::Idle &&
                       !(state.build.current && state.build.complete)) {
                Start(game);
            }
        }
        emit Changed(game.id);
        CatchUpNext();
    });
}

void GameBuilds::Ask(const Game& game) {
    if (!supported || game.id == 0) {
        return;
    }
    Check(game, [this, game](const Core::GameBuild::Check& check) {
        dismissed.erase(game.id);
        no_space.erase(game.id);
        if (check.availability == Availability::DiskSpace) {
            no_space.insert(game.id);
        } else if (check.availability == Availability::Available) {
            emit ChoiceReady(game, {.game = game.title,
                                    .space_needed = check.disk_needed == 0
                                                        ? std::nullopt
                                                        : std::optional{check.disk_needed},
                                    .space_free = check.disk_free});
        }
        emit Changed(game.id);
    });
}

void GameBuilds::Start(const Game& game) {
    const auto file = open(game.path);
    if (!file) {
        return;
    }
    dismissed.erase(game.id);
    no_space.erase(game.id);
    if (!manager->GetState(game.id).build.complete) {
        first_builds.insert(game.id);
    }
    const auto done = [this](const Game& other) {
        const Phase phase = manager->GetState(other.id).phase;
        return !Works(phase) && phase != Phase::Paused;
    };
    if (std::ranges::all_of(batch, done)) {
        batch.clear();
    }
    if (std::ranges::find(batch, game.id, &Game::id) == batch.end()) {
        batch.push_back(game);
    }
    manager->Start(game.id, file, true);
}

void GameBuilds::Pause(const Game& game) {
    manager->Pause(game.id);
}

void GameBuilds::PauseAll() {
    for (const Game& game : batch) {
        if (Works(manager->GetState(game.id).phase)) {
            manager->Pause(game.id);
        }
    }
}

void GameBuilds::ContinueAll() {
    for (const Game& game : std::vector{batch}) {
        if (manager->GetState(game.id).phase == Phase::Paused) {
            Start(game);
        }
    }
}

void GameBuilds::Cancel(const Game& game) {
    std::erase_if(batch, [&](const Game& other) { return other.id == game.id; });
    first_builds.erase(game.id);
    stopped_at.erase(game.id);
    manager->Cancel(game.id);
}

void GameBuilds::Remove(u64 id) {
    std::erase_if(batch, [&](const Game& game) { return game.id == id; });
    first_builds.erase(id);
    stopped_at.erase(id);
    manager->SetStart(id, StartWith::Emulation);
    QThreadPool::globalInstance()->start([self = QPointer(this), builds = manager, id] {
        builds->Remove(id);
        QMetaObject::invokeMethod(
            qApp,
            [self, id] {
                if (self) {
                    emit self->Changed(id);
                }
            },
            Qt::QueuedConnection);
    });
}

void GameBuilds::List(std::function<void(std::vector<Stored>)> then) {
    QThreadPool::globalInstance()->start([self = QPointer(this), builds = manager,
                                          then = std::move(then)] {
        QMetaObject::invokeMethod(
            qApp,
            [self, list = builds->List(), then] {
                if (self) {
                    then(list);
                }
            },
            Qt::QueuedConnection);
    });
}

void GameBuilds::Choose(const Game& game, PlayWay way) {
    manager->SetStart(game.id, StartOf(way));
    emit Changed(game.id);
}

void GameBuilds::ChooseOnce(const Game& game, PlayWay way) {
    manager->SetStartOnce(game.id, StartOf(way));
}

void GameBuilds::AcceptMessage(const Game& game) {
    switch (ProblemOf(game.id, manager->GetState(game.id))) {
    case Problem::Failed:
        Start(game);
        break;
    case Problem::EndedBadly:
        DismissMessage(game);
        ChooseOnce(game, PlayWay::Emulation);
        emit PlayRequested();
        break;
    case Problem::Slow:
        slow.erase(game.id);
        emit Changed(game.id);
        Ask(game);
        break;
    case Problem::None:
    case Problem::Space:
    case Problem::Declined:
        break;
    }
}

bool GameBuilds::Suggest(const Game& game, SlowSession::Result session) {
    const auto check = checks.find(game.id);
    const State state = manager->GetState(game.id);
    if (!supported || check == checks.end() ||
        check->second.availability != Availability::Available || state.phase != Phase::Idle ||
        state.build.exists) {
        return false;
    }
    dismissed.erase(game.id);
    slow.insert_or_assign(game.id, session);
    emit Changed(game.id);
    return true;
}

void GameBuilds::Recheck(const Game& game) {
    if (!supported || game.id == 0) {
        return;
    }
    checks.erase(game.id);
    if (!manager->GetState(game.id).build.exists) {
        Look(game);
        return;
    }
    std::erase_if(to_check, [&](const Game& other) { return other.id == game.id; });
    to_check.insert(to_check.begin(), game);
    if (!checking) {
        CatchUpNext();
    }
}

void GameBuilds::DismissMessage(const Game& game) {
    if (ProblemOf(game.id, manager->GetState(game.id)) == Problem::Slow) {
        slow.erase(game.id);
        declined.insert(game.id);
        QTimer::singleShot(std::chrono::seconds{8}, this, [this, id = game.id] {
            declined.erase(id);
            emit Changed(id);
        });
        emit Changed(game.id);
        return;
    }
    dismissed.insert(game.id);
    emit Changed(game.id);
}

void GameBuilds::Update(u64 id) {
    const State state = manager->GetState(id);
    if (state.phase == Phase::Idle && state.build.complete) {
        stopped_at.erase(id);
        if (first_builds.erase(id)) {
            manager->SetStart(id, StartWith::Build);
            const auto game = std::ranges::find(batch, id, &Game::id);
            const double functions = state.build.functions;
            emit Finished(id, game == batch.end() ? QString{} : game->title,
                          functions > 0 ? 1.0 - state.build.emulated_functions / functions : 1.0);
        }
    }
    emit Changed(id);
}
