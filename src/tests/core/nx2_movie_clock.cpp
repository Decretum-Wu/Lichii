// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <deque>
#include <optional>
#include <set>

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/nx2_movie_clock.h"

namespace {
constexpr s64 Frame = 16667;
constexpr s64 Start = 5'000'000;
} // namespace

TEST_CASE("NX2 movie clock ignores frames acquired ahead of it", "[nx2_movie_clock]") {
    // A player with two output images that takes each frame as soon as it is written, a frame
    // ahead of when it shows it.
    Service::Nx2MovieClock clock;
    clock.Acquired(Start, 0, 0, 0);
    for (s64 frame = 1; frame < 600; ++frame) {
        CAPTURE(frame);
        const s64 now = Start + (frame - 1) * Frame + 500;
        clock.Acquired(now, static_cast<u64>(frame * Frame), 0, static_cast<u64>(frame));
        REQUIRE(clock.Due(now, 0) == static_cast<u64>(now - Start));
    }
}

TEST_CASE("NX2 movie clock runs on while a slow client falls behind", "[nx2_movie_clock]") {
    // Ocarina of Time: one 60 fps movie frame per frame drawn, at 48 fps.
    Service::Nx2MovieClock clock;
    for (s64 frame = 0; frame < 120; ++frame) {
        const s64 now = Start + frame * 20833;
        clock.Acquired(now, static_cast<u64>(frame * Frame), 0, static_cast<u64>(frame));
        REQUIRE(clock.Due(now, 0) == static_cast<u64>(now - Start));
    }
}

TEST_CASE("NX2 movie clock restarts after a pause, a loop or a long lag", "[nx2_movie_clock]") {
    using Clock = Service::Nx2MovieClock;
    Clock clock;
    REQUIRE_FALSE(clock.Due(Start, 0));
    clock.Acquired(Start, 0, 0, 0);
    clock.Acquired(Start + Frame, Frame, 0, 0);

    // No acquire for over a second: no due pts until the next acquire restarts the clock.
    s64 now = Start + Frame + Clock::PauseGap + 1;
    REQUIRE_FALSE(clock.Due(now, 0));
    clock.Acquired(now, 2 * Frame, 0, 0);
    REQUIRE(clock.Due(now + 1000, 0) == static_cast<u64>(2 * Frame + 1000));

    // Emulation paused and resumed since the last acquire.
    const s64 resumed = now + 2000;
    REQUIRE_FALSE(clock.Due(now + 3000, resumed));
    now += 4000;
    clock.Acquired(now, 3 * Frame, resumed, 0);
    REQUIRE(clock.Due(now, resumed) == static_cast<u64>(3 * Frame));

    // The movie loops back to its start.
    now += Frame;
    clock.Acquired(now, 0, resumed, 0);
    REQUIRE(clock.Due(now, resumed) == 0U);

    // The client takes a frame every half second: once it lags by more than MaxCatchUp, the
    // clock restarts from its frame.
    const s64 loop = now;
    for (s64 step = 1; step <= 7; ++step) {
        now = loop + step * Clock::PauseGap / 2;
        clock.Acquired(now, static_cast<u64>(step * Frame), resumed, 0);
        const s64 lag = (now - loop) - step * Frame;
        CAPTURE(step, lag);
        REQUIRE(clock.Due(now, resumed) ==
                static_cast<u64>(lag > Clock::MaxCatchUp ? step * Frame : now - loop));
    }

    clock.Reset();
    REQUIRE_FALSE(clock.Due(now, resumed));
}

TEST_CASE("NX2 movie clock moves to a frame the client held until it showed it", "[nx2_movie_clock]") {
    // Kirby Air Riders takes frames 0 and 1 at once, starts its own clock 0.6 s later when frame
    // 0 shows, and gives frame 0's image back when frame 1 shows.
    constexpr s64 Delay = 600'000;
    constexpr u64 Present = 100;
    Service::Nx2MovieClock clock;
    clock.Acquired(Start, 0, 0, Present);
    clock.Acquired(Start + 1400, Frame, 0, Present);
    REQUIRE(clock.Due(Start + Delay + Frame, 0) == static_cast<u64>(Delay + Frame));
    const u64 shown_present = Present + Delay / Frame + 1;
    clock.Released(Start + Delay + Frame, shown_present, false, Frame);
    REQUIRE(clock.Due(Start + Delay + Frame, 0) == static_cast<u64>(Frame));

    // From there each frame is taken a present before it shows: the clock stays with the client.
    for (s64 frame = 2; frame < 600; ++frame) {
        CAPTURE(frame);
        const s64 shown = Start + Delay + frame * Frame;
        const u64 present = shown_present + static_cast<u64>(frame - 1);
        clock.Acquired(shown - Frame + 3000, static_cast<u64>(frame * Frame), 0, present - 1);
        clock.Released(shown, present, false, Frame);
        REQUIRE(clock.Due(shown, 0) == static_cast<u64>(frame * Frame));
    }
}

TEST_CASE("NX2 movie clock doesn't follow a client that shows frames as it gets them",
          "[nx2_movie_clock]") {
    // Ocarina of Time at 48 fps gives the older image back in the frame it takes the next one.
    Service::Nx2MovieClock clock;
    for (s64 frame = 0; frame < 120; ++frame) {
        const s64 now = Start + frame * 20833;
        const u64 present = static_cast<u64>(frame);
        clock.Acquired(now, static_cast<u64>(frame * Frame), 0, present);
        clock.Released(now + 500, present + 1, false, Frame);
        REQUIRE(clock.Due(now + 500, 0) == static_cast<u64>(now + 500 - Start));
    }
}

TEST_CASE("NX2 movie clock moves to the frame a one-image client held until it showed it",
          "[nx2_movie_clock]") {
    // Xenoblade Chronicles 3's movie player (nn::movie) has one output image. Its render thread
    // holds each 30 fps frame until the movie's audio clock reaches it, then gives that same image
    // back. Its clock started 422 ms after the first acquire; anchored on that acquire, the
    // decoder clock stayed 422 ms ahead, so each frame written was ~13 frames ahead of the player.
    constexpr s64 Movie = 33333;
    constexpr s64 Present = 18'000; // the game draws at ~55 fps during the movie
    s64 audio_start = Start + 422'000;
    const auto presents = [](s64 t) { return static_cast<u64>((t - Start) / Present); };
    Service::Nx2MovieClock clock;
    clock.Acquired(Start, 0, 0, presents(Start));
    clock.Released(audio_start, presents(audio_start), true, Movie);
    REQUIRE(clock.Due(audio_start, 0) == 0U);

    // From there the player takes each frame as the last one goes back and shows it when its audio
    // reaches it, ~a frame interval later: the clock stays with it. When its audio stalls (200 ms,
    // then one frame interval), it holds the frame that much longer, and the clock moves with it.
    s64 now = audio_start;
    for (s64 frame = 1; frame < 300; ++frame) {
        CAPTURE(frame);
        const s64 taken = now + 1000;
        clock.Acquired(taken, static_cast<u64>(frame * Movie), 0, presents(taken));
        audio_start += frame == 100 ? 200'000 : frame == 200 ? Movie : 0;
        now = audio_start + frame * Movie;
        clock.Released(now, presents(now), true, Movie);
        REQUIRE(clock.Due(now, 0) == static_cast<u64>(frame * Movie));
    }
}

TEST_CASE("NX2 movie clock doesn't follow a one-image client that shows frames as it gets them",
          "[nx2_movie_clock]") {
    // One image and a 30 fps movie: each frame is shown when taken and given back when the next
    // one is wanted, after a frame interval but never within two presents. Followed, the clock
    // would lose the client's delay on every frame and fall behind the audio, at 144 fps (5
    // presents, 34 ms), 60 fps (2 presents, 34 ms) or a slow 30 or 20 fps (2 presents, 68 or
    // 101 ms).
    constexpr s64 Movie = 33333;
    for (const s64 present : {6944, 16667, 33333, 50000}) {
        const s64 held = std::max<s64>(2, (Movie + present - 1) / present);
        Service::Nx2MovieClock clock;
        for (s64 frame = 0; frame < 40; ++frame) {
            CAPTURE(present, frame);
            const s64 taken = Start + frame * (held * present + 1000);
            clock.Acquired(taken, static_cast<u64>(frame * Movie), 0,
                           static_cast<u64>(frame * held));
            const s64 released = taken + held * present + 1000;
            clock.Released(released, static_cast<u64>((frame + 1) * held), true, Movie);
            REQUIRE(clock.Due(released, 0) == static_cast<u64>(released - Start));
        }
    }
}

TEST_CASE("NX2 movie clock follows a release only while the client holds its last frame",
          "[nx2_movie_clock]") {
    using Clock = Service::Nx2MovieClock;
    struct Output {
        u32 image;
    };
    const std::set<u32> registered{3U, 4U};
    const std::deque<u32> no_free;
    const std::deque<Output> no_outputs;
    REQUIRE_FALSE(Clock::HeldRelease(std::nullopt, 3U, registered, no_free, no_outputs));
    // Xenoblade Chronicles 3: one image, and the frame's own image given back.
    REQUIRE(Clock::HeldRelease(3U, 3U, std::set<u32>{3U}, no_free, no_outputs) == true);
    // Kirby Air Riders: an older image given back while it holds the newer one.
    REQUIRE(Clock::HeldRelease(4U, 3U, registered, no_free, no_outputs) == false);
    // The last frame's image is back already (free, or written again), or no longer registered.
    REQUIRE_FALSE(Clock::HeldRelease(3U, 3U, registered, std::deque<u32>{3U}, no_outputs));
    REQUIRE_FALSE(Clock::HeldRelease(3U, 4U, registered, no_free, std::deque<Output>{{3U}}));
    REQUIRE_FALSE(Clock::HeldRelease(5U, 5U, registered, no_free, no_outputs));
}

TEST_CASE("NX2 movie clock uses the acquired frame's interval when decode-ahead changes it",
          "[nx2_movie_clock]") {
    // Frame 0 (PTS 0) has a 33333 us interval (next frame PTS 33333). While the client holds
    // frame 0, decode-ahead decodes PTS 50000 and changes m_frame_interval to 16667 us.
    // Releasing frame 0 after 35 ms and 5 presents must be judged against 33333 us (threshold
    // ~50 ms), not 16667 us (threshold 25 ms), so the clock must not re-anchor.
    constexpr s64 Movie30 = 33333;
    constexpr s64 Movie60 = 16667;
    {
        Service::Nx2MovieClock clock;
        clock.Acquired(Start, 0, 0, 0, Movie30);
        clock.SetFrameInterval(33333, Movie60); // decode-ahead for a later frame must not override
        clock.Released(Start + 35'000, 5, true, Movie60);
        REQUIRE(clock.Due(Start + 35'000, 0) == 35'000U);

        // A genuinely long hold (>= 1.5 * 33333 us) still re-anchors.
        clock.Released(Start + 50'000, 5, true, Movie60);
        REQUIRE(clock.Due(Start + 50'000, 0) == 0U);
    }

    // Same scenario when PTS 0 was acquired before PTS 33333 was decoded: the first interval
    // recorded for PTS 0 is kept, and a later decode-ahead interval (PTS 50000) does not overwrite.
    {
        Service::Nx2MovieClock clock;
        clock.Acquired(Start, 0, 0, 0);
        clock.SetFrameInterval(0, Movie30);
        clock.SetFrameInterval(0, Movie60);     // already set for PTS 0
        clock.SetFrameInterval(33333, Movie60); // different PTS
        clock.Released(Start + 35'000, 5, true, Movie60);
        REQUIRE(clock.Due(Start + 35'000, 0) == 35'000U);
    }

    // Without any valid interval (neither acquired nor fallback), own-image release does not
    // re-anchor.
    {
        Service::Nx2MovieClock clock;
        clock.Acquired(Start, 0, 0, 0, 0);
        clock.Released(Start + 50'000, 5, true, 0);
        REQUIRE(clock.Due(Start + 50'000, 0) == 50'000U);
        clock.Released(Start + 60'000, 6, true, -1);
        REQUIRE(clock.Due(Start + 60'000, 0) == 60'000U);
    }

    // Next acquire and Reset() do not leak the previous frame's interval.
    {
        Service::Nx2MovieClock clock;
        clock.Acquired(Start, 0, 0, 0, Movie30);
        clock.Acquired(Start + 35'000, 33333, 0, 5, Movie60);
        clock.Released(Start + 70'000, 10, true, Movie30);
        REQUIRE(clock.Due(Start + 70'000, 0) == 33333U);

        // After Reset(), a frame with no acquired interval uses the Released fallback.
        clock.Reset();
        clock.Acquired(Start + 100'000, 0, 0, 10);
        clock.Released(Start + 135'000, 15, true, Movie60);
        REQUIRE(clock.Due(Start + 135'000, 0) == 0U);
    }
}

namespace {

struct LateFrame {
    std::optional<int> picture;
    u64 pts;
    bool end;
};

struct Playback {
    u32 shown{};
    s64 longest_gap{};
    s64 worst_late{};
    s64 last_late{};
};

// Ocarina of Time's session in DecodeLoop's order: a 60 fps movie, decode_us per picture, and a
// client that gives an image back every client_us. The first picture is first_late behind the audio.
Playback Play(s64 decode_us, s64 client_us, s64 first_late, s64 seconds) {
    constexpr s64 WriteUs = 1500;
    const s64 end = seconds * 1'000'000;
    Service::Nx2LateFrames late;
    std::deque<LateFrame> decoded;
    Playback result;
    u64 dropped{};
    s64 now{}, decoded_until{}, image_free{}, last_shown{};
    while (now < end) {
        const u64 due = static_cast<u64>(now + first_late);
        if (!decoded.empty() && now >= image_free &&
            !late.Drop(decoded, now, due, Frame, true, dropped)) {
            late.Reset();
            now += WriteUs;
            result.last_late = now + first_late - static_cast<s64>(decoded.front().pts);
            result.worst_late = (std::max)(result.worst_late, result.last_late);
            result.longest_gap = (std::max)(result.longest_gap, now - last_shown);
            last_shown = now;
            decoded.pop_front();
            ++result.shown;
            image_free = (std::max)(now, image_free + client_us);
            continue;
        }
        if (decoded.size() >= 2) {
            now = image_free;
            continue;
        }
        now += decode_us;
        decoded.push_back({0, static_cast<u64>(decoded_until), false});
        decoded_until += Frame;
    }
    return result;
}

} // namespace

TEST_CASE("NX2 movie keeps moving while its decoder only just keeps up", "[nx2_movie_clock]") {
    // The title movie of Ocarina of Time on a 6-core CPU: one picture per frame interval, always
    // late. Two frames a second were shown.
    const Playback playback = Play(Frame, Frame, 40'000, 4);
    CHECK(playback.shown >= 4 * 12);
    CHECK(playback.longest_gap <= 100'000);
}

TEST_CASE("NX2 movie shows no frame much later than the audio to stay smooth",
          "[nx2_movie_clock]") {
    // Too slow for the movie: beyond MaxShownLate, frames are skipped as before.
    Service::Nx2LateFrames late;
    u64 dropped{};
    std::deque<LateFrame> decoded{{0, 0, false}};
    constexpr u64 Due = Service::Nx2LateFrames::MaxShownLate + 1;
    REQUIRE(late.Drop(decoded, Start, Due, Frame, true, dropped));
    REQUIRE(late.Drop(decoded, Start + 10 * Frame, Due, Frame, true, dropped));
    REQUIRE_FALSE(late.Drop(decoded, Start + 10 * Frame, Due - 1, Frame, true, dropped));
    REQUIRE(dropped == 0);
}

TEST_CASE("NX2 movie stays in sync while the game draws slower than the movie",
          "[nx2_movie_clock]") {
    // 48, 30 and 15 fps games with a decoder that has time to spare: frames are skipped to follow
    // the audio.
    for (const s64 client_us : {20'833, 33'333, 66'667}) {
        CAPTURE(client_us);
        const Playback playback = Play(4'000, client_us, 0, 10);
        CHECK(playback.worst_late <= 3 * Frame);
        CHECK(playback.shown >= static_cast<u32>(10'000'000 / client_us - 2));
    }
}

TEST_CASE("NX2 movie stays in sync while its decoder is catching up", "[nx2_movie_clock]") {
    // A 10 fps game leaves 100 ms to catch up on after each frame, and a decoder that outruns the
    // movie by a quarter gets there.
    const Playback playback = Play(12'000, 100'000, 0, 10);
    CHECK(playback.worst_late <= 3 * Frame);
}

TEST_CASE("NX2 movie decodes on past a short run of late frames", "[nx2_movie_clock]") {
    // Caught up within CatchUpIntervals: the late frames in between are skipped.
    Service::Nx2LateFrames late;
    u64 dropped{};
    std::deque<LateFrame> decoded{{0, 0, false}};
    s64 now = Start;
    u64 due = 3 * Frame;
    REQUIRE(late.Drop(decoded, now, due, Frame, true, dropped));
    decoded.push_back({0, Frame, false});
    now += 3'000;
    due += 3'000;
    REQUIRE(late.Drop(decoded, now, due, Frame, true, dropped));
    decoded.push_back({0, 2 * Frame, false});
    now += 3'000;
    due += 3'000;
    REQUIRE(late.Drop(decoded, now, due, Frame, true, dropped));
    decoded.push_back({0, 3 * Frame, false});
    REQUIRE_FALSE(late.Drop(decoded, now, due, Frame, true, dropped));
    REQUIRE(dropped == 3);
    REQUIRE(decoded.front().pts == 3 * Frame);

    // The end of the stream is never skipped.
    std::deque<LateFrame> end{{std::nullopt, 0, true}};
    REQUIRE_FALSE(late.Drop(end, now, due, Frame, true, dropped));
}
