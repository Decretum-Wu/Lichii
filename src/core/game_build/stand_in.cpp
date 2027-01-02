// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>

#include "core/game_build/game_build.h"

namespace Core::GameBuild {
namespace {

constexpr u64 CodeSize = 48'000'000;
constexpr u32 Functions = 96'000;
constexpr u32 Shaders = 3'200;
constexpr u64 BuildSize = 420'000'000;
constexpr double KeptByUpdate = 0.94;
constexpr auto Step = std::chrono::milliseconds{100};

class StandIn final : public Manager {
public:
    explicit StandIn(double seconds_)
        : seconds{std::max(seconds_, 0.1)}, worker{[this](std::stop_token token) { Run(token); }} {}

    bool Supported() const override {
        return true;
    }

    Check CheckGame(u64, const FileSys::VirtualFile&) override {
        return {.availability = Availability::Available,
                .version = "1.0.0",
                .code_size = CodeSize,
                .disk_needed = BuildSize,
                .disk_free = 200'000'000'000};
    }

    void Start(u64 title_id, const FileSys::VirtualFile&, bool with_shaders) override {
        Change(title_id, [&](Game& game) {
            State& state = game.state;
            if (state.phase != Phase::Idle && state.phase != Phase::Paused &&
                state.phase != Phase::Failed) {
                return;
            }
            if (state.phase == Phase::Idle) {
                state.reason = state.build.exists ? Reason::GameUpdate : Reason::FirstBuild;
                const double kept = state.build.exists ? KeptByUpdate : 0.0;
                state.code = Begin(CodeSize, Functions, kept);
                state.shaders = with_shaders ? Begin(Shaders, Shaders, kept) : Progress{};
            }
            state.phase = Phase::Waiting;
            state.paused_by_user = false;
        });
    }

    void Pause(u64 title_id) override {
        Change(title_id, [](Game& game) {
            if (game.state.phase != Phase::Idle && game.state.phase != Phase::Failed) {
                game.state.phase = Phase::Paused;
                game.state.paused_by_user = true;
            }
        });
    }

    void Cancel(u64 title_id) override {
        Change(title_id, [](Game& game) {
            const Build build = game.state.build;
            game.state = {};
            if (build.complete) {
                game.state.build = build;
            }
        });
    }

    void Remove(u64 title_id) override {
        Change(title_id, [](Game& game) { game.state = {}; });
    }

    State GetState(u64 title_id) const override {
        std::scoped_lock lock{mutex};
        const auto it = games.find(title_id);
        return it == games.end() ? State{} : it->second.state;
    }

    LastRun GetLastRun(u64) const override {
        return {};
    }

    std::vector<Stored> List() const override {
        std::scoped_lock lock{mutex};
        std::vector<Stored> list;
        for (const auto& [title_id, game] : games) {
            if (game.state.build.exists) {
                list.push_back({title_id, game.state.build.size_on_disk, game.state.build.complete});
            }
        }
        return list;
    }

    StartWith GetStart(u64 title_id) const override {
        std::scoped_lock lock{mutex};
        const auto it = games.find(title_id);
        return it == games.end() ? StartWith::Emulation : it->second.start;
    }

    void SetStart(u64 title_id, StartWith start) override {
        Change(title_id, [&](Game& game) { game.start = start; });
    }

    void SetStartOnce(u64 title_id, StartWith start) override {
        Change(title_id, [&](Game& game) { game.start_once = start; });
    }

    StartWith TakeStart(u64 title_id) override {
        std::scoped_lock lock{mutex};
        Game& game = games[title_id];
        return std::exchange(game.start_once, std::nullopt).value_or(game.start);
    }

    bool GetExactMath(u64 title_id) const override {
        std::scoped_lock lock{mutex};
        const auto it = games.find(title_id);
        return it != games.end() && it->second.exact_math;
    }

    void SetExactMath(u64 title_id, bool exact) override {
        Change(title_id, [&](Game& game) {
            if (std::exchange(game.exact_math, exact) != exact) {
                game.state.build.current = false;
            }
        });
    }

    Effort GetEffort() const override {
        std::scoped_lock lock{mutex};
        return effort;
    }

    void SetEffort(Effort effort_) override {
        std::scoped_lock lock{mutex};
        effort = effort_;
    }

    void SetCallback(Callback callback_) override {
        std::scoped_lock lock{mutex};
        callback = std::move(callback_);
    }

private:
    struct Game {
        State state;
        StartWith start{StartWith::Emulation};
        std::optional<StartWith> start_once;
        bool exact_math{};
    };

    template <typename Fn>
    void Change(u64 title_id, Fn&& change) {
        Callback call;
        {
            std::scoped_lock lock{mutex};
            change(games[title_id]);
            call = callback;
        }
        if (call) {
            call(title_id);
        }
    }

    static Progress Begin(u64 total, u32 count, double kept) {
        const u64 kept_size = static_cast<u64>(total * kept);
        const u32 kept_count = static_cast<u32>(count * kept);
        return {.done = kept_size,
                .total = total,
                .kept_size = kept_size,
                .kept = kept_count,
                .left = count - kept_count};
    }

    static bool Advance(Progress& progress, double share) {
        if (progress.done >= progress.total) {
            return true;
        }
        const u64 step = std::max<u64>(1, static_cast<u64>(progress.total * share));
        const u32 count = progress.made + progress.left;
        const u64 size = progress.total - progress.kept_size;
        progress.done = std::min(progress.total, progress.done + step);
        progress.made_size = progress.done - progress.kept_size;
        progress.made = static_cast<u32>(count * static_cast<double>(progress.made_size) / size);
        progress.left = count - progress.made;
        return progress.done == progress.total;
    }

    void Work(Game& game) const {
        State& state = game.state;
        const double share = std::chrono::duration<double>(Step).count() / seconds;
        switch (state.phase) {
        case Phase::Waiting:
            state.phase = state.code.made == 0 ? Phase::Reading : Phase::Building;
            break;
        case Phase::Reading:
            state.phase = Phase::Building;
            break;
        case Phase::Building: {
            const bool code = Advance(state.code, share);
            const bool shaders = Advance(state.shaders, share);
            state.seconds_left = static_cast<s64>((1.0 - state.code.Fraction()) * seconds);
            state.build.exists = true;
            state.build.functions = Functions;
            state.build.size_on_disk = static_cast<u64>(BuildSize * state.code.Fraction());
            if (code && shaders) {
                state.phase = Phase::Writing;
            }
            break;
        }
        case Phase::Writing:
            state.build = {.exists = true,
                           .complete = true,
                           .current = true,
                           .version = "1.0.0",
                           .size_on_disk = BuildSize,
                           .finished_at = std::chrono::duration_cast<std::chrono::seconds>(
                                              std::chrono::system_clock::now().time_since_epoch())
                                              .count(),
                           .functions = Functions,
                           .emulated_functions = 120};
            state.phase = Phase::Idle;
            state.reason = Reason::None;
            state.seconds_left = -1;
            break;
        default:
            break;
        }
    }

    void Run(std::stop_token token) {
        while (!token.stop_requested()) {
            u64 changed{};
            Callback call;
            {
                std::unique_lock lock{mutex};
                condition.wait_for(lock, token, Step, [] { return false; });
                const auto runs = [](const auto& entry) {
                    const Phase phase = entry.second.state.phase;
                    return phase == Phase::Reading || phase == Phase::Building ||
                           phase == Phase::Writing;
                };
                auto it = std::ranges::find_if(games, runs);
                if (it == games.end()) {
                    it = std::ranges::find_if(games, [](const auto& entry) {
                        return entry.second.state.phase == Phase::Waiting;
                    });
                }
                if (it == games.end()) {
                    continue;
                }
                Work(it->second);
                changed = it->first;
                call = callback;
            }
            if (call) {
                call(changed);
            }
        }
    }

    const double seconds;
    mutable std::mutex mutex;
    std::condition_variable_any condition;
    std::map<u64, Game> games;
    Effort effort{Effort::Normal};
    Callback callback;
    std::jthread worker;
};

} // Anonymous namespace

std::unique_ptr<Manager> MakeStandIn(double seconds) {
    return std::make_unique<StandIn>(seconds);
}

} // namespace Core::GameBuild
