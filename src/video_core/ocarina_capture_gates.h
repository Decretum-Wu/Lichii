// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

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

private:
    u64 camera_area{};
    bool actor_captured{};
};

} // namespace VideoCommon
