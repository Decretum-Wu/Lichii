// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "common/common_types.h"
#include "video_core/shader_cache_v2/driver_blobs.h"

namespace Shader {
struct Info;
}

/// The SPIR-V the driver last finished compiling for each pipeline, in a log of its own beside the
/// title's v2 log. After an update that changes shaders, a pipeline starts with what is stored here,
/// which the driver's cache still holds, and the new SPIR-V is compiled while the game runs. The
/// stored one stays until the driver finished the new one, so a session cut short loses nothing.
namespace VideoCommon::ShaderCacheV2 {

inline constexpr std::string_view FinishedFileName{"lichii-cache.v2.finished.bin"};

/// What the host puts into push constants, buffers, images and vertex inputs, beyond what the
/// shaders declare and do with push constants, which CanStandIn compares. Raise it when a shader of
/// the build before would misread what this build gives it: then none of them stands in for a new
/// one. The test "Finished shaders: what the host gives a shader" fails when the shaders read these
/// values in another way.
inline constexpr u32 HostValueMeanings = 1;

struct FinishedKey {
    u64 hash{};
    bool compute{};
};

/// `pipeline` is its key, `reads` what translating it read from the game besides the programs
/// (Shader::Environment::RecordedReads): another capture can give other shaders without an update.
[[nodiscard]] FinishedKey MakeFinishedKey(bool compute, u64 pipeline, u64 reads);

struct FinishedStage {
    u32 index{};
    std::span<const u32> spirv;
    const Shader::Info* info{};
};

class FinishedShaders {
public:
    enum class Match {
        None,  ///< Nothing stored that can be used: the new SPIR-V is compiled first
        Same,  ///< The driver finished this SPIR-V before
        Older, ///< An earlier build's SPIR-V can stand in for it
    };
    struct Found {
        Match match{};
        /// Match::Older: its SPIR-V, in the order of the stages asked for
        std::vector<std::vector<u32>> older;
    };
    struct Counts {
        u64 same{};
        u64 older{};
        u64 unsafe{}; ///< Changed, and the stored ones can't stand in for the new
        u64 stored{};
        u64 replaced{}; ///< Of `older`: the driver finished the new SPIR-V since
        u64 refused{};  ///< Of `older`: the driver refused it, so the older one stays

        /// What the background still compiles
        [[nodiscard]] u64 Left() const noexcept {
            return older - replaced - refused;
        }
    };

    /// `settings` identifies the settings that change the SPIR-V
    FinishedShaders(std::filesystem::path file, const DeviceIdentity& identity, u64 settings,
                    const DriverBlobOptions& options = DefaultOptions());

    [[nodiscard]] static DriverBlobOptions DefaultOptions();

    /// The driver's results are gone, so an older shader would take as long as the new one: Find
    /// gives none from now on. Call before the first Find.
    void DriverLostResults() noexcept {
        older_helps = false;
    }

    /// Compares what is stored with this build's translation of every stage of the pipeline.
    [[nodiscard]] Found Find(const FinishedKey& key, std::span<const FinishedStage> now);

    /// The driver finished a pipeline with these stages.
    void Store(const FinishedKey& key, std::span<const FinishedStage> stages);

    /// The same for SPIR-V that replaced what Find gave. Where the driver's results are kept in a
    /// cache file of ours (`until_saved`), the older one stays stored until StoreSaved: a session
    /// that ends before the file is written starts with it again.
    void StoreReplacement(const FinishedKey& key, std::span<const FinishedStage> stages,
                          bool until_saved);

    /// The driver refused the SPIR-V that was to replace what Find gave.
    void Refused() noexcept {
        refused.fetch_add(1, std::memory_order_relaxed);
    }

    /// How many replacements wait for the driver's cache file. Ask before reading that cache, and
    /// give StoreSaved the number once the file is written.
    [[nodiscard]] size_t WaitingForSave() const;
    void StoreSaved(size_t count);

    /// A program lowered again moved a pipeline to another key: what is stored for it follows.
    void Move(const FinishedKey& from, const FinishedKey& to);

    [[nodiscard]] Counts GetCounts() const;

    [[nodiscard]] DriverBlobCounts FileCounts() const {
        return blobs.Counts();
    }

private:
    struct Record {
        RecordKind kind;
        u64 key;
        std::vector<u8> payload;
    };
    /// Stores the SPIR-V modules, and gives the record that names them: none when it is there
    [[nodiscard]] std::optional<Record> StoreModules(const FinishedKey& key,
                                                     std::span<const FinishedStage> stages);
    void StoreRecord(const Record& record);
    [[nodiscard]] std::optional<std::vector<u8>> FindRecord(RecordKind kind, u64 key);
    [[nodiscard]] std::optional<std::vector<u32>> FindModule(u64 hash);

    const u64 settings;
    bool older_helps{true};
    DriverBlobStore blobs;
    mutable std::mutex mutex;
    /// Records moved in this session, which the file may not hold yet
    std::unordered_map<u64, std::vector<u8>> moved;
    std::vector<Record> waiting; ///< For StoreSaved, oldest first
    std::atomic<u64> same{};
    std::atomic<u64> older{};
    std::atomic<u64> unsafe{};
    std::atomic<u64> stored{};
    std::atomic<u64> replaced{};
    std::atomic<u64> refused{};
};

} // namespace VideoCommon::ShaderCacheV2
