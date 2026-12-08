// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstddef>
#include <deque>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "video_core/ocarina_capture_gates.h"

namespace {

// A FIFO model of unlent Ocarina draws (RomainROCH's fixture on #3190): GPUBack captures facts
// for each draw through the gates and posts it, GPURender plays draws and frame boundaries in
// order. Every eligible draw has a decodable camera on a target of its area and an actor pose.
// A failing draw is one GPURender does not record (ConfigureRender failed): its facts are not
// applied, and it reopens the gates (#3196, RomainROCH).

constexpr size_t Frames = 3;
constexpr size_t DrawsPerFrame = 2;
constexpr std::array<std::array<u64, DrawsPerFrame>, 3> AreaPatterns{{
    {100, 200}, // increasing
    {200, 100}, // decreasing
    {150, 150}, // equal
}};

enum class Reset {
    BackPost,   // the back, where it posts the boundary
    RenderPlay, // GPURender, where it plays the boundary (nx2 before this test)
};

struct Item {
    bool boundary{};
    u32 draw{};
    u64 area{};
};

struct Posted {
    bool boundary{};
    u32 draw{};
    u64 area{};
    bool camera{};
    bool actor{};
};

struct Applied {
    std::optional<u32> actor;
    std::vector<u32> cameras;
    bool operator==(const Applied&) const = default;
};

std::vector<Item> Stream(const std::array<size_t, Frames>& patterns) {
    std::vector<Item> items;
    u32 draw = 0;
    for (const size_t pattern : patterns) {
        for (const u64 area : AreaPatterns[pattern]) {
            items.push_back({.boundary = false, .draw = draw++, .area = area});
        }
        items.push_back({.boundary = true});
    }
    return items;
}

// GPURender's side: the first actor per frame, and a camera only for a larger target than the
// one sampled this frame (ApplyOcarinaFacts and OcarinaCameraTarget).
class Render {
public:
    void Play(const Posted& posted) {
        if (posted.boundary) {
            ++frame;
            return;
        }
        Applied& now = applied[frame];
        if (posted.actor && !now.actor) {
            now.actor = posted.draw;
        }
        if (posted.camera && (!sampled || posted.area > *sampled_area)) {
            sampled = true;
            sampled_area = posted.area;
            now.cameras.push_back(posted.draw);
        }
    }
    void Boundary() {
        sampled = false;
        sampled_area.reset();
    }

    std::array<Applied, Frames> applied{};
    size_t frame{};

private:
    bool sampled{};
    std::optional<u64> sampled_area;
};

using Failing = std::array<bool, Frames * DrawsPerFrame>;

std::array<Applied, Frames> Oracle(const std::vector<Item>& items, const Failing& failing = {}) {
    Render render;
    for (const Item& item : items) {
        if (!item.boundary && failing[item.draw]) {
            continue;
        }
        render.Play({.boundary = item.boundary,
                     .draw = item.draw,
                     .area = item.area,
                     .camera = !item.boundary,
                     .actor = !item.boundary});
        if (item.boundary) {
            render.Boundary();
        }
    }
    return render.applied;
}

struct Run {
    std::array<Applied, Frames> applied;
    size_t captures{};
};

// schedule[i] is true where the back posts its next item, false where GPURender plays one.
Run Play(const std::vector<Item>& items, const std::vector<bool>& schedule, Reset reset,
         const Failing& failing = {}) {
    VideoCommon::OcarinaCaptureGates gates;
    std::deque<Posted> fifo;
    Render render;
    size_t next = 0;
    size_t captures = 0;
    for (const bool post : schedule) {
        if (post) {
            const Item& item = items[next++];
            Posted posted{.boundary = item.boundary, .draw = item.draw, .area = item.area};
            if (item.boundary) {
                if (reset == Reset::BackPost) {
                    gates.FrameBoundary();
                }
            } else {
                gates.TakeReopen();
                if (gates.WantsCamera(item.area)) {
                    gates.CameraDecoded(item.area);
                    posted.camera = true;
                    ++captures;
                }
                if (gates.WantsActor()) {
                    gates.ActorCaptured();
                    posted.actor = true;
                    ++captures;
                }
            }
            fifo.push_back(posted);
            continue;
        }
        const Posted posted = fifo.front();
        fifo.pop_front();
        if (!posted.boundary && failing[posted.draw]) {
            gates.Reopen(posted.camera, posted.actor);
            continue;
        }
        render.Play(posted);
        if (posted.boundary) {
            render.Boundary();
            if (reset == Reset::RenderPlay) {
                gates.FrameBoundary();
            }
        }
    }
    return {render.applied, captures};
}

// Every interleaving in which GPURender never plays an item the back has not posted.
void ForEachSchedule(size_t count, auto&& visit) {
    std::vector<bool> schedule;
    const auto recurse = [&](auto& self, size_t posted, size_t played) -> void {
        if (played == count) {
            visit(schedule);
            return;
        }
        if (posted < count) {
            schedule.push_back(true);
            self(self, posted + 1, played);
            schedule.pop_back();
        }
        if (played < posted) {
            schedule.push_back(false);
            self(self, posted, played + 1);
            schedule.pop_back();
        }
    };
    recurse(recurse, 0, 0);
}

struct Tally {
    size_t runs{};
    size_t differ{};
    size_t captures{};
};

Tally Sweep(Reset reset) {
    Tally tally;
    std::array<size_t, Frames> patterns{};
    for (size_t combo = 0; combo < 27; ++combo) {
        for (size_t frame = 0, rest = combo; frame < Frames; ++frame, rest /= 3) {
            patterns[frame] = rest % 3;
        }
        const auto items = Stream(patterns);
        const auto oracle = Oracle(items);
        ForEachSchedule(items.size(), [&](const std::vector<bool>& schedule) {
            const Run run = Play(items, schedule, reset);
            ++tally.runs;
            tally.captures += run.captures;
            if (run.applied != oracle) {
                ++tally.differ;
            }
        });
    }
    return tally;
}

} // Anonymous namespace

TEST_CASE("Ocarina capture gates: a draw posted past an unplayed boundary keeps its facts",
          "[video_core][ocarina]") {
    // The back posts frame 0's two equal-area draws and its boundary, then frame 1's first draw,
    // before GPURender plays anything.
    const auto items = Stream({2, 2, 2});
    std::vector<bool> schedule{true, true, true, true};
    schedule.resize(schedule.size() + 4, false);
    for (size_t i = 4; i < items.size(); ++i) {
        schedule.push_back(true);
        schedule.push_back(false);
    }
    const Run run = Play(items, schedule, Reset::BackPost);
    const auto oracle = Oracle(items);
    REQUIRE(oracle[1].actor == 2U);
    REQUIRE(oracle[1].cameras == std::vector<u32>{2});
    REQUIRE(run.applied[1] == oracle[1]);
    REQUIRE(run.applied == oracle);
}

TEST_CASE("Ocarina capture gates: every FIFO schedule applies the per-frame facts",
          "[video_core][ocarina]") {
    const Tally tally = Sweep(Reset::BackPost);
    REQUIRE(tally.runs == 27U * 4862U);
    REQUIRE(tally.differ == 0U);
}

TEST_CASE("Ocarina capture gates: a reset where GPURender plays the boundary loses facts",
          "[video_core][ocarina]") {
    const Tally tally = Sweep(Reset::RenderPlay);
    REQUIRE(tally.runs == 27U * 4862U);
    REQUIRE(tally.differ != 0U);
}

TEST_CASE("Ocarina capture gates: a draw GPURender failed to record reopens them",
          "[video_core][ocarina]") {
    // Frame 0's first equal-area draw takes both facts and fails; GPURender plays it before the
    // back posts the second, which must carry both.
    const auto items = Stream({2, 2, 2});
    Failing failing{};
    failing[0] = true;
    std::vector<bool> schedule;
    for (size_t i = 0; i < items.size(); ++i) {
        schedule.push_back(true);
        schedule.push_back(false);
    }
    const Run run = Play(items, schedule, Reset::BackPost, failing);
    const auto oracle = Oracle(items, failing);
    REQUIRE(oracle[0].actor == 1U);
    REQUIRE(oracle[0].cameras == std::vector<u32>{1});
    REQUIRE(run.applied == oracle);
}

TEST_CASE("Ocarina capture gates: failed draws played before the next draw is posted lose nothing",
          "[video_core][ocarina]") {
    // Each subset of frames whose first draw fails, on every schedule in which GPURender plays
    // that draw before the back posts the frame's second one. Earlier, the second draw was
    // captured through the closed gates already.
    size_t runs = 0;
    for (u32 subset = 1; subset < (1U << Frames); ++subset) {
        Failing failing{};
        for (size_t frame = 0; frame < Frames; ++frame) {
            failing[frame * DrawsPerFrame] = ((subset >> frame) & 1) != 0;
        }
        std::array<size_t, Frames> patterns{};
        for (size_t combo = 0; combo < 27; ++combo) {
            for (size_t frame = 0, rest = combo; frame < Frames; ++frame, rest /= 3) {
                patterns[frame] = rest % 3;
            }
            const auto items = Stream(patterns);
            const auto oracle = Oracle(items, failing);
            ForEachSchedule(items.size(), [&](const std::vector<bool>& schedule) {
                std::vector<size_t> posted_at(items.size());
                std::vector<size_t> played_at(items.size());
                for (size_t step = 0, posted = 0, played = 0; step < schedule.size(); ++step) {
                    (schedule[step] ? posted_at[posted++] : played_at[played++]) = step;
                }
                for (size_t i = 0; i < items.size(); ++i) {
                    if (!items[i].boundary && failing[items[i].draw] &&
                        played_at[i] > posted_at[i + 1]) {
                        return;
                    }
                }
                ++runs;
                CHECK(Play(items, schedule, Reset::BackPost, failing).applied == oracle);
            });
        }
    }
    REQUIRE(runs != 0);
}
