// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <utility>
#include <QObject>
#include <QTimer>
#include "common/common_types.h"

class NczCacheNotice final : public QObject {
public:
    void Queue(u64 size, std::function<void(u64)> show) {
        if (size && !shown) {
            QTimer::singleShot(0, this, [this, size, show = std::move(show)] {
                if (!std::exchange(shown, true)) {
                    show(size);
                }
            });
        }
    }

    void BeforeShutdown(u64 size) {
        size_at_stop = size;
    }

    u64 TakeAfterJoin() {
        return std::exchange(shown, true) ? 0 : size_at_stop;
    }

private:
    bool shown{};
    u64 size_at_stop{};
};
