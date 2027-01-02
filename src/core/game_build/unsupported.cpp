// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/game_build/game_build.h"

namespace Core::GameBuild {
namespace {

class Unsupported final : public Manager {
public:
    bool Supported() const override {
        return false;
    }
    Check CheckGame(u64, const FileSys::VirtualFile&) override {
        return {};
    }
    void Start(u64, const FileSys::VirtualFile&, bool) override {}
    void Pause(u64) override {}
    void Cancel(u64) override {}
    void Remove(u64) override {}
    State GetState(u64) const override {
        return {};
    }
    LastRun GetLastRun(u64) const override {
        return {};
    }
    std::vector<Stored> List() const override {
        return {};
    }
    StartWith GetStart(u64) const override {
        return StartWith::Emulation;
    }
    void SetStart(u64, StartWith) override {}
    void SetStartOnce(u64, StartWith) override {}
    StartWith TakeStart(u64) override {
        return StartWith::Emulation;
    }
    bool GetExactMath(u64) const override {
        return false;
    }
    void SetExactMath(u64, bool) override {}
    Effort GetEffort() const override {
        return Effort::Normal;
    }
    void SetEffort(Effort) override {}
    void SetCallback(Callback) override {}
};

} // Anonymous namespace

std::unique_ptr<Manager> MakeManager(System&) {
    return std::make_unique<Unsupported>();
}

} // namespace Core::GameBuild
