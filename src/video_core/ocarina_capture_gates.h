// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

#include "common/common_types.h"

namespace VideoCommon {

/// Which Ocarina facts the back still captures for unlent draws in the current frame: the
/// camera of a larger target than the last one decoded, and one actor pose. GPURender applies
/// them at its own frame boundaries, so the back resets the gates where it posts every place a
/// present can play (FrameBoundary), never from GPURender: draws posted after a boundary belong
/// to the next frame however far GPURender lags.
class OcarinaCaptureGates {
public:
    [[nodiscard]] bool WantsCamera(u64 area) const {
        return area > camera_area;
    }
    void CameraDecoded(u64 area) {
        camera_area = area;
    }
    [[nodiscard]] bool WantsActor() const {
        return !actor_captured;
    }
    void ActorCaptured() {
        actor_captured = true;
    }
    void FrameBoundary() {
        camera_area = 0;
        actor_captured = false;
    }

    /// GPURender: a draw that carried these facts was not recorded, so they were never applied.
    /// The back reopens the gates at its next capture (TakeReopen); a reopen only adds captures.
    void Reopen(bool camera, bool actor) {
        const u8 bits = (camera ? ReopenCamera : 0) | (actor ? ReopenActor : 0);
        if (bits != 0) {
            reopen.fetch_or(bits, std::memory_order_release);
        }
    }
    /// The back, before it captures a draw's facts.
    void TakeReopen() {
        if (reopen.load(std::memory_order_relaxed) == 0) {
            return;
        }
        const u8 bits = reopen.exchange(0, std::memory_order_acquire);
        if ((bits & ReopenCamera) != 0) {
            camera_area = 0;
        }
        if ((bits & ReopenActor) != 0) {
            actor_captured = false;
        }
    }

private:
    static constexpr u8 ReopenCamera = 1;
    static constexpr u8 ReopenActor = 2;

    u64 camera_area{};
    bool actor_captured{};
    std::atomic<u8> reopen{};
};

} // namespace VideoCommon
