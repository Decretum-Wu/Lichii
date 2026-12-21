// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string_view>

#include "common/common_types.h"
#include "common/logging.h"

namespace Common {

class JoyCon2OpticalTrace {
    using Clock = std::chrono::steady_clock;

    struct Window {
        u32 reports{};
        u32 accepted{};
        u32 contact{};
        u32 blank{};
        u32 sentinel{};
        u32 moved{};
        u32 trigger{};
        u16 min_quality{0xffff};
        u16 max_quality{};
        u16 min_distance{0xffff};
        u16 max_distance{};
        s64 max_gap_ms{};
        u64 max_imu_us{};
        u32 slow_imu{};
        u32 fresh{};
        u32 down{};
    };

    struct Hand {
        bool requested{};
        bool mask_reply{};
        bool enable_reply{};
        Clock::time_point last{};
        u16 x{};
        u16 y{};
        Window window{};
    };

public:
    static JoyCon2OpticalTrace* Get() {
        static const bool enabled = [] {
            const auto* value = std::getenv("LICHII_JOYCON2_OPTICAL_TRACE");
            return value && std::string_view{value} == "1";
        }();
        if (!enabled) {
            return nullptr;
        }
        static JoyCon2OpticalTrace trace;
        return trace.finished.load(std::memory_order_relaxed) ? nullptr : &trace;
    }

    void Request(std::size_t side, bool enabled) {
        std::scoped_lock lock{mutex};
        auto& hand = hands[side];
        hand.requested = enabled;
        if (enabled) {
            hand.mask_reply = hand.enable_reply = false;
            hand.last = {};
            if (start == Clock::time_point{}) {
                start = Clock::now();
            }
        }
    }

    void Reply(std::size_t side, bool mask) {
        std::scoped_lock lock{mutex};
        auto& hand = hands[side];
        (mask ? hand.mask_reply : hand.enable_reply) = true;
    }

    void Report(std::size_t side, u16 x, u16 y, u16 quality, u16 distance, bool on_surface,
                bool accepted, bool trigger, u64 imu_us) {
        std::scoped_lock lock{mutex};
        auto& hand = hands[side];
        auto& w = hand.window;
        const auto now = Clock::now();
        if (hand.last != Clock::time_point{}) {
            w.moved += x != hand.x || y != hand.y;
            const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - hand.last);
            w.max_gap_ms = std::max<s64>(w.max_gap_ms, gap.count());
        }
        hand.last = now;
        hand.x = x;
        hand.y = y;
        ++w.reports;
        w.max_imu_us = std::max(w.max_imu_us, imu_us);
        w.slow_imu += imu_us > 100'000;
        w.accepted += accepted;
        w.contact += on_surface;
        w.blank += quality == 0 && distance == 0;
        w.sentinel += quality == 0 && distance == 0xff;
        w.trigger += trigger;
        w.min_quality = std::min(w.min_quality, quality);
        w.max_quality = std::max(w.max_quality, quality);
        w.min_distance = std::min(w.min_distance, distance);
        w.max_distance = std::max(w.max_distance, distance);
    }

    void Pose(float left_x, float right_x, float left_zx, float right_zx) {
        std::scoped_lock lock{mutex};
        if (start == Clock::time_point{}) {
            return;
        }
        ++poses;
        gravity = {left_x, right_x};
        orientation = {left_zx, right_zx};
    }

    void Guest(const std::array<u64, 2>& cursors, bool left, bool right, s64 overlap_ms) {
        std::scoped_lock lock{mutex};
        if (start == Clock::time_point{} || windows >= 180) {
            return;
        }
        ++samples;
        both += left && right;
        longest_ms = std::max(longest_ms, overlap_ms);
        hands[0].window.down += left;
        hands[1].window.down += right;
        for (std::size_t i = 0; i < hands.size(); ++i) {
            hands[i].window.fresh += cursors[i] != 0;
        }
        const auto now = Clock::now();
        if (now - start < std::chrono::seconds{1}) {
            return;
        }
        ++windows;
        for (std::size_t i = 0; i < hands.size(); ++i) {
            auto& h = hands[i];
            auto& w = h.window;
            LOG_INFO(
                Input,
                "Joy-Con 2 optical trace #{} hand={} requested={} mask_reply={} enable_reply={} "
                "reports={} accepted={} contact={} blank={} sentinel={} moved={} trigger={} "
                "quality={}-{} distance={}-{} max_gap_ms={} fresh={} down={} "
                "max_imu_us={} slow_imu={}",
                windows, i, h.requested, h.mask_reply, h.enable_reply, w.reports, w.accepted,
                w.contact, w.blank, w.sentinel, w.moved, w.trigger, w.reports ? w.min_quality : 0,
                w.max_quality, w.reports ? w.min_distance : 0, w.max_distance, w.max_gap_ms,
                w.fresh, w.down, w.max_imu_us, w.slow_imu);
            w = {};
        }
        LOG_INFO(Input,
                 "Joy-Con 2 optical trace #{} JCMS samples={} both={} longest_ms={} poses={} "
                 "gravity_x=({:.2f},{:.2f}) orientation_zx=({:.2f},{:.2f})",
                 windows, samples, both, longest_ms, poses, gravity[0], gravity[1], orientation[0],
                 orientation[1]);
        start = now;
        samples = both = poses = 0;
        longest_ms = 0;
        if (windows == 180) {
            finished.store(true, std::memory_order_relaxed);
        }
    }

private:
    std::mutex mutex;
    std::atomic_bool finished{};
    std::array<Hand, 2> hands{};
    Clock::time_point start{};
    u32 windows{};
    u32 samples{};
    u32 both{};
    s64 longest_ms{};
    u32 poses{};
    std::array<float, 2> gravity{};
    std::array<float, 2> orientation{};
};

} // namespace Common
