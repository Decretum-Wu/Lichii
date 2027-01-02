// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "common/common_types.h"
#include "core/file_sys/vfs/vfs_types.h"

namespace Core {
class System;
}

/// A game's code built for this PC: what the app needs to offer, show and manage such builds.
namespace Core::GameBuild {

/// Why a game can't be built, or that it can.
enum class Availability {
    Available,
    NotInThisVersion, ///< This Lichii has no compiler (another system or processor family)
    Processor,        ///< This PC's processor lacks AVX2 or FMA
    Program32Bit,     ///< A 32-bit Switch 1 game
    Unreadable,       ///< The game's program can't be read: the file, or keys that are missing
    DiskSpace,        ///< Check::disk_needed is more than Check::disk_free
};

struct Check {
    Availability availability{Availability::NotInThisVersion};
    std::string version; ///< Of the game's program with the updates that are on
    u64 code_size{};     ///< Of its code in bytes: what Progress::code_total will be
    u64 disk_needed{};   ///< An upper estimate for the finished build in bytes, 0 without one
    u64 disk_free{};
};

enum class Phase {
    Idle,     ///< Nothing runs for this game
    Waiting,  ///< Another game's build comes first
    Reading,  ///< The program is read and its functions are found
    Building, ///< Functions are compiled: the long part
    Writing,  ///< The finished build is written
    Paused,   ///< Pause() or a closed Lichii; what was made is kept
    Failed,   ///< State::failure says why; what was made is kept
};

/// What one kind of work has done. Sizes are bytes of the game's code, or a number of shaders.
struct Progress {
    u64 done{};      ///< kept_size + made_size
    u64 total{};     ///< 0 until it is known
    u64 kept_size{}; ///< Taken from the earlier build: known, and part of done, once Reading ends
    u64 made_size{}; ///< Compiled now
    u32 kept{};      ///< The same in functions or shaders
    u32 made{};
    u32 left{}; ///< Functions or shaders still to compile

    float Fraction() const {
        return Of(done);
    }
    /// The rest is what an update makes again.
    float KeptFraction() const {
        return Of(kept_size);
    }

    float Of(u64 part) const {
        return total == 0 ? 0.0f : static_cast<float>(static_cast<double>(part) / total);
    }
};

/// The build that is on disk.
struct Build {
    bool exists{};
    bool complete{};          ///< Every function that can be built is
    bool current{};           ///< Made from the program the game has now, mods included
    std::string version;      ///< Of the game it was made from
    u64 size_on_disk{};       ///< Code, shaders and unfinished work in bytes
    s64 finished_at{};        ///< Unix time, 0 when it isn't complete
    u32 functions{};          ///< In the program
    u32 emulated_functions{}; ///< Of them, those emulation runs
};

/// Why a build is out of date or work started by itself
enum class Reason {
    None,
    FirstBuild,
    GameUpdate,   ///< The game's program changed
    CodeChange,   ///< A mod or a cheat changes the program
    LichiiUpdate, ///< Lichii's compiler changed
    FilesMissing, ///< Files of the build are gone or damaged: only those are made again
};

/// Why work stopped in Phase::Failed
enum class Failure {
    None,
    DiskFull,
    Unreadable, ///< The game's file is gone or can't be read
    Internal,   ///< A fault in Lichii: offer a report
};

struct State {
    Phase phase{Phase::Idle};
    Reason reason{Reason::None};
    Progress code;
    Progress shaders;       ///< total is 0 when shaders aren't part of this build
    s64 seconds_left{-1};   ///< From the speed so far, -1 until it can be told
    bool paused_by_user{};  ///< Pause() and not a closed Lichii: don't go on without being asked
    Failure failure{Failure::None};
    std::string error;      ///< For the log and a report; the app words its own message
    Build build;
};

/// How a game starts
enum class StartWith {
    Emulation,
    Build, ///< Parts that aren't built run with emulation; without any build the whole game does
};

/// How many cores the work may use
enum class Effort {
    Gentle, ///< One core, also while a game runs
    Normal, ///< Half of the cores, one or two while a game runs
    All,    ///< Every core, one or two while a game runs
};

/// What the last run of a game used
struct LastRun {
    bool used_build{};
    bool ended_badly{}; ///< It crashed or hung: offer emulation for the next start
    u32 emulated_functions_run{};
};

struct Stored {
    u64 title_id{};
    u64 size_on_disk{};
    bool complete{};
};

/// Every function may be called from the app's thread and returns at once, but Check, Remove and
/// List, which read the disk. Work runs on threads of its own and one game at a time.
class Manager {
public:
    /// Called on any thread after a game's state changed, at most ten times a second for progress.
    using Callback = std::function<void(u64 title_id)>;

    virtual ~Manager() = default;

    /// Whether this Lichii and this PC can build games at all. The app shows nothing otherwise.
    virtual bool Supported() const = 0;

    /// Reads the game's program and brings State::build up to date with it: call it off the app's
    /// thread.
    virtual Check CheckGame(u64 title_id, const FileSys::VirtualFile& game) = 0;

    /// Starts a build, goes on with a paused or failed one, or brings an old one up to date.
    virtual void Start(u64 title_id, const FileSys::VirtualFile& game, bool with_shaders) = 0;
    /// Stops the work after the functions it is in, within a few seconds. Nothing made is lost.
    virtual void Pause(u64 title_id) = 0;
    /// Stops the work and deletes what it made. An earlier complete build stays.
    virtual void Cancel(u64 title_id) = 0;
    /// Deletes the game's builds. A running game keeps its own until it ends.
    virtual void Remove(u64 title_id) = 0;

    virtual State GetState(u64 title_id) const = 0;
    virtual LastRun GetLastRun(u64 title_id) const = 0;
    virtual std::vector<Stored> List() const = 0;

    virtual StartWith GetStart(u64 title_id) const = 0;
    virtual void SetStart(u64 title_id, StartWith start) = 0;
    /// For the next start only, instead of the saved choice. It is never written to disk.
    virtual void SetStartOnce(u64 title_id, StartWith start) = 0;
    /// For the start of the game itself: the choice for this start, and forgets SetStartOnce's.
    virtual StartWith TakeStart(u64 title_id) = 0;
    /// Repeats the console's exact results for unusual numbers: slower, for a game that needs it.
    /// A change makes the whole build out of date.
    virtual bool GetExactMath(u64 title_id) const = 0;
    virtual void SetExactMath(u64 title_id, bool exact) = 0;

    virtual Effort GetEffort() const = 0;
    virtual void SetEffort(Effort effort) = 0;

    virtual void SetCallback(Callback callback) = 0;
};

/// The one the app uses.
std::unique_ptr<Manager> MakeManager(System& system);

/// One that builds nothing, for the app's tests and for looking at its screens: work advances with
/// time, `seconds` for a whole build, and nothing is written to disk.
std::unique_ptr<Manager> MakeStandIn(double seconds);

} // namespace Core::GameBuild
