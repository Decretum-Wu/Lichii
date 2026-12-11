// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <functional>

#include <QElapsedTimer>
#include <QTimer>

/// Waits for a game-list scan to stop verifying the rows it shows, then resumes a launch parked on
/// it. A scan reports its end only when it reaches one: a scan that is stopped instead clears the
/// state without a signal, and one that never returns reports nothing, so the wait reads the state
/// on every tick and has a deadline that resumes the caller anyway.
class GameListScanWait {
public:
    /// Whether the scan is still busy.
    using Busy = std::function<bool()>;
    /// Runs once per Start, with timed_out set when the deadline passed before the scan was done.
    using Resume = std::function<void(bool timed_out)>;

    GameListScanWait(Busy busy, Resume resume,
                     std::chrono::milliseconds tick = std::chrono::milliseconds{200});

    /// Starts waiting. Restarts the deadline, so a launch parked while another was waiting (a game
    /// picked instead of the one that parked) waits on its own.
    void Start(std::chrono::milliseconds limit);
    /// Resumes the caller when the scan is done. Callers wake it on the scan's completion for an
    /// immediate resume; the tick calls it too, which is the only wake when none is delivered.
    void Poll();
    void Cancel();

private:
    Busy m_busy;
    Resume m_resume;
    QTimer m_timer;
    QElapsedTimer m_waited;
    std::chrono::milliseconds m_tick;
    std::chrono::milliseconds m_limit{};
    bool m_waiting = false;
};
