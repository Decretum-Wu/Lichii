// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <utility>

#include "common/zstd_compression.h"
#include "video_core/shader_cache_v2/finished_shaders.h"
#include "video_core/shader_cache_v2/payload_io.h"
#include "video_core/shader_cache_v2/shader_interface.h"

namespace VideoCommon::ShaderCacheV2 {
namespace {

constexpr u32 PayloadVersion = 1;
constexpr u32 MaxStages = 8;

struct StoredStage {
    u32 index{};
    u64 description{};
    u64 spirv{}; ///< Hash, and the key of its FinishedModule record

    bool operator==(const StoredStage&) const = default;
};

struct StoredPipeline {
    u32 meanings{};
    u64 settings{};
    std::vector<StoredStage> stages;

    bool operator==(const StoredPipeline&) const = default;
};

std::vector<u8> Encode(const StoredPipeline& pipeline) {
    PayloadWriter out;
    out.Put(PayloadVersion);
    out.Put(pipeline.meanings);
    out.Put(pipeline.settings);
    out.Put(static_cast<u32>(pipeline.stages.size()));
    for (const StoredStage& stage : pipeline.stages) {
        out.Put(stage.index);
        out.Put(stage.description);
        out.Put(stage.spirv);
    }
    return out.Take();
}

std::optional<StoredPipeline> Decode(std::span<const u8> payload) {
    PayloadReader in{payload};
    StoredPipeline pipeline;
    u32 version{};
    u32 count{};
    if (!in.Get(version) || version != PayloadVersion || !in.Get(pipeline.meanings) ||
        !in.Get(pipeline.settings) || !in.Get(count) || count == 0 ||
        count > MaxStages) {
        return std::nullopt;
    }
    pipeline.stages.resize(count);
    for (StoredStage& stage : pipeline.stages) {
        if (!in.Get(stage.index) || !in.Get(stage.description) || !in.Get(stage.spirv)) {
            return std::nullopt;
        }
    }
    if (!in.AtEnd()) {
        return std::nullopt;
    }
    return pipeline;
}

RecordKind KindOf(bool compute) {
    return compute ? RecordKind::ComputeFinished : RecordKind::GraphicsFinished;
}

std::span<const u8> Bytes(std::span<const u32> spirv) {
    return {reinterpret_cast<const u8*>(spirv.data()), spirv.size_bytes()};
}

std::vector<StoredStage> Describe(std::span<const FinishedStage> stages) {
    std::vector<StoredStage> described;
    for (const FinishedStage& stage : stages) {
        described.push_back({
            .index = stage.index,
            .description = DescriptionHash(*stage.info),
            .spirv = Hash64(Bytes(stage.spirv)),
        });
    }
    return described;
}

} // Anonymous namespace

FinishedKey MakeFinishedKey(bool compute, u64 pipeline, u64 reads) {
    const std::array<u64, 2> words{pipeline, reads};
    return {.hash = Hash64({reinterpret_cast<const u8*>(words.data()), sizeof(words)}),
            .compute = compute};
}

DriverBlobOptions FinishedShaders::DefaultOptions() {
    return {
        .max_bytes = 128ULL << 20,
        .target_bytes = 96ULL << 20,
        .min_dead_bytes = 16ULL << 20,
        .ceiling_bytes = 256ULL << 20,
    };
}

FinishedShaders::FinishedShaders(std::filesystem::path file, const DeviceIdentity& identity,
                                 u64 settings_, const DriverBlobOptions& options)
    : settings{settings_}, blobs{std::move(file), identity, options} {}

std::optional<std::vector<u8>> FinishedShaders::FindRecord(RecordKind kind, u64 key) {
    {
        std::scoped_lock lock{mutex};
        if (const auto it = moved.find(key); it != moved.end()) {
            return it->second;
        }
    }
    return blobs.Find(kind, key);
}

std::optional<std::vector<u32>> FinishedShaders::FindModule(u64 hash) {
    const auto compressed = blobs.Find(RecordKind::FinishedModule, hash);
    if (!compressed) {
        return std::nullopt;
    }
    const std::vector<u8> bytes = Common::Compression::DecompressDataZSTD(*compressed);
    if (bytes.empty() || bytes.size() % sizeof(u32) != 0 || Hash64(bytes) != hash) {
        blobs.Reject(RecordKind::FinishedModule, hash);
        return std::nullopt;
    }
    std::vector<u32> spirv(bytes.size() / sizeof(u32));
    std::memcpy(spirv.data(), bytes.data(), bytes.size());
    return spirv;
}

FinishedShaders::Found FinishedShaders::Find(const FinishedKey& key,
                                             std::span<const FinishedStage> now) {
    const RecordKind kind = KindOf(key.compute);
    const auto payload = FindRecord(kind, key.hash);
    if (!payload) {
        return {};
    }
    const auto record = Decode(*payload);
    if (!record) {
        blobs.Reject(kind, key.hash);
        return {};
    }
    const std::vector<StoredStage> described = Describe(now);
    if (record->settings != settings ||
        !std::ranges::equal(record->stages, described, {}, &StoredStage::index,
                            &StoredStage::index)) {
        return {};
    }
    const auto use_record = [&] {
        blobs.Used(kind, key.hash);
        for (const StoredStage& stage : record->stages) {
            blobs.Used(RecordKind::FinishedModule, stage.spirv);
        }
    };
    if (std::ranges::equal(record->stages, described, {}, &StoredStage::spirv,
                           &StoredStage::spirv)) {
        use_record();
        same.fetch_add(1, std::memory_order_relaxed);
        return {.match = Match::Same};
    }
    if (!older_helps) {
        return {};
    }
    Found found{.match = Match::Older};
    for (size_t index = 0; index < now.size() && found.match == Match::Older; ++index) {
        const StoredStage& stage = record->stages[index];
        if (stage.spirv == described[index].spirv) {
            found.older.emplace_back(now[index].spirv.begin(), now[index].spirv.end());
            continue;
        }
        auto spirv = FindModule(stage.spirv);
        bool stands_in = spirv && record->meanings == HostValueMeanings &&
                         stage.description == described[index].description;
        if (stands_in) {
            const auto old_interface = ReadShaderInterface(*spirv);
            const auto new_interface = ReadShaderInterface(now[index].spirv);
            stands_in = old_interface && new_interface && CanStandIn(*old_interface, *new_interface);
        }
        if (!stands_in) {
            found = {};
            break;
        }
        found.older.push_back(std::move(*spirv));
    }
    if (found.match == Match::None) {
        unsafe.fetch_add(1, std::memory_order_relaxed);
        return found;
    }
    use_record();
    older.fetch_add(1, std::memory_order_relaxed);
    return found;
}

std::optional<FinishedShaders::Record> FinishedShaders::StoreModules(
    const FinishedKey& key, std::span<const FinishedStage> stages) {
    const StoredPipeline pipeline{
        .meanings = HostValueMeanings,
        .settings = settings,
        .stages = Describe(stages),
    };
    Record record{.kind = KindOf(key.compute), .key = key.hash, .payload = Encode(pipeline)};
    if (FindRecord(record.kind, record.key) == record.payload) {
        return std::nullopt;
    }
    for (size_t index = 0; index < stages.size(); ++index) {
        const u64 hash = pipeline.stages[index].spirv;
        if (blobs.Contains(RecordKind::FinishedModule, hash)) {
            blobs.Used(RecordKind::FinishedModule, hash);
            continue;
        }
        const auto bytes = Bytes(stages[index].spirv);
        blobs.Store(RecordKind::FinishedModule, hash,
                    Common::Compression::CompressDataZSTD(bytes.data(), bytes.size(), 1));
    }
    return record;
}

void FinishedShaders::StoreRecord(const Record& record) {
    if (blobs.Contains(record.kind, record.key)) {
        // Also when it was written in this session, which Store would leave as it is
        blobs.Reject(record.kind, record.key);
    }
    blobs.Store(record.kind, record.key, record.payload);
    stored.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lock{mutex};
    moved.erase(record.key);
}

void FinishedShaders::Store(const FinishedKey& key, std::span<const FinishedStage> stages) {
    if (const auto record = StoreModules(key, stages)) {
        StoreRecord(*record);
    }
}

void FinishedShaders::StoreReplacement(const FinishedKey& key,
                                       std::span<const FinishedStage> stages, bool until_saved) {
    replaced.fetch_add(1, std::memory_order_relaxed);
    auto record = StoreModules(key, stages);
    if (!record) {
        return;
    }
    if (!until_saved) {
        StoreRecord(*record);
        return;
    }
    std::scoped_lock lock{mutex};
    waiting.push_back(std::move(*record));
}

size_t FinishedShaders::WaitingForSave() const {
    std::scoped_lock lock{mutex};
    return waiting.size();
}

void FinishedShaders::StoreSaved(size_t count) {
    std::vector<Record> saved;
    {
        std::scoped_lock lock{mutex};
        const auto end = waiting.begin() + static_cast<std::ptrdiff_t>(std::min(count, waiting.size()));
        saved.assign(std::make_move_iterator(waiting.begin()), std::make_move_iterator(end));
        waiting.erase(waiting.begin(), end);
    }
    for (const Record& record : saved) {
        StoreRecord(record);
    }
}

void FinishedShaders::Move(const FinishedKey& from, const FinishedKey& to) {
    const RecordKind kind = KindOf(to.compute);
    auto payload = blobs.Find(kind, from.hash);
    if (!payload) {
        return;
    }
    blobs.Store(kind, to.hash, *payload);
    std::scoped_lock lock{mutex};
    moved.insert_or_assign(to.hash, std::move(*payload));
}

FinishedShaders::Counts FinishedShaders::GetCounts() const {
    return {
        .same = same.load(std::memory_order_relaxed),
        .older = older.load(std::memory_order_relaxed),
        .unsafe = unsafe.load(std::memory_order_relaxed),
        .stored = stored.load(std::memory_order_relaxed),
        .replaced = replaced.load(std::memory_order_relaxed),
        .refused = refused.load(std::memory_order_relaxed),
    };
}

} // namespace VideoCommon::ShaderCacheV2
