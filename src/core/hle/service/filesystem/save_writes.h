// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <stop_token>

namespace Service::FileSystem {

/// Whether a game is in the middle of changing one mounted save. Its files are written in place, so
/// a game that ends between its first change and its commit leaves the save half written.
class SaveWrites {
public:
    SaveWrites() = default;
    ~SaveWrites();

    SaveWrites(const SaveWrites&) = delete;
    SaveWrites& operator=(const SaveWrites&) = delete;

    /// Before a change. False once CloseWhenDone closed all saves and this one has no changes yet.
    [[nodiscard]] bool Begin();
    /// The game's changes are committed.
    void Done();

    /// For a game that is about to be ended: waits until no save is half written. From then on, or
    /// when the time runs out, refuses changes to saves that have none yet. False when the time ran
    /// out or `stop` was requested first; `stop` refuses nothing.
    static bool CloseWhenDone(std::chrono::milliseconds timeout, std::stop_token stop);
    /// For the next game.
    static void Reopen();

private:
    bool changing{};
};

} // namespace Service::FileSystem
