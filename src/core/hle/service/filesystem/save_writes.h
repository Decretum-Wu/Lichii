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

    /// Before a change. False once CloseWhenDone closed all saves: then nothing may change.
    [[nodiscard]] bool Begin();
    /// The game committed its changes.
    void Done();

    /// For a game that is about to be ended: waits until no save is half written and refuses
    /// changes from then on. False when the time ran out or `stop` was requested first.
    static bool CloseWhenDone(std::chrono::milliseconds timeout, std::stop_token stop);
    /// For the next game.
    static void Reopen();

private:
    bool changing{};
};

} // namespace Service::FileSystem
