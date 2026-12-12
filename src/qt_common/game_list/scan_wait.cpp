// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "qt_common/game_list/scan_wait.h"

#include <utility>

GameListScanWait::GameListScanWait(Busy busy, Resume resume, std::chrono::milliseconds tick)
    : m_busy{std::move(busy)}, m_resume{std::move(resume)}, m_tick{tick} {
    m_timer.setInterval(m_tick);
    QObject::connect(&m_timer, &QTimer::timeout, &m_timer, [this] { Poll(); });
}

void GameListScanWait::Start(std::chrono::milliseconds limit) {
    m_limit = limit;
    m_waited.start();
    m_waiting = true;
    m_timer.start();
}

void GameListScanWait::Poll() {
    if (!m_waiting) {
        return;
    }
    // The state first: a scan that finished just before the deadline is complete, not late.
    bool timed_out = false;
    if (m_busy()) {
        if (m_waited.elapsed() < m_limit.count()) {
            return;
        }
        timed_out = true;
    }

    // Clear the wait before resuming: the caller may park another launch from the resume.
    m_waiting = false;
    m_timer.stop();
    m_resume(timed_out);
}

void GameListScanWait::Cancel() {
    m_waiting = false;
    m_timer.stop();
}
