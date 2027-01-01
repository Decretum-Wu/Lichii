// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-FileCopyrightText: Copyright 2027 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Ported from Eglantine's src/core/file_sys/zstd_seek.h by snowstormxd (99cba11eff, 855b8767f0,
// fcfd62f422), without its sampled index and its saved index.

#pragma once

#include <array>
#include <condition_variable>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <stop_token>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace FileSys {

/// Reads one zstd frame at any offset without decoding what comes before it. The index holds
/// where each block lies and, for compressed blocks, the repeat offsets and the tables they
/// start with. Stored blocks are then read straight from the extent. A compressed block also
/// needs the earlier blocks it copies from, so a frame made mostly of them is Unsuitable.
class ZstdSeekReader {
public:
    /// Fills `out` from `position` of the extent. Called from several threads at once.
    using ReadFn = std::function<bool(u64 position, std::span<u8> out)>;

    enum class State : u8 {
        Indexing,
        Ready,
        Unsuitable,
        Stopped,
    };

    static constexpr std::size_t DefaultCacheBytes = 64 * 1024 * 1024;
    /// A frame of more blocks is Unsuitable, so the index stays small. Blocks of 8 KiB, the
    /// smallest zstd usually cuts, reach 32 GiB with this.
    static constexpr std::size_t MaxBlocks = 4 * 1024 * 1024;

    ZstdSeekReader(ReadFn read_, u64 extent_size_, u64 size_,
                   std::size_t cache_bytes_ = DefaultCacheBytes);
    ~ZstdSeekReader();

    /// Visits every block of the frame in turn, reading with `threads` threads. With
    /// `limit_compressed` it gives up once over a quarter of the extent is compressed blocks.
    State BuildIndex(std::stop_token stop, std::size_t threads, bool limit_compressed = true);

    /// Ends the index and the reads that wait for it.
    void Cancel();

    /// Waits until the index reaches the end of the read. Nothing if the frame is Unsuitable, the
    /// index was cancelled or the read failed.
    std::optional<std::size_t> Read(u64 offset, std::span<u8> out);

    State GetState() const;

    /// Changes how much decoded data is kept, and drops what is past that.
    void SetCacheBytes(std::size_t bytes);

    /// Bytes of the extent the index found in compressed blocks.
    u64 CompressedBytes() const;

private:
    enum class BlockType : u8 {
        Raw = 0,
        Rle = 1,
        Compressed = 2,
    };

    struct Block {
        u64 position{};
        u64 output{};
        u32 stored{};
        u32 size{};
        u32 compressed_index{};
        BlockType type{};
    };

    struct CompressedInfo {
        u32 block{};
        std::array<u32, 3> repeats{};
        std::array<u32, 4> tables{};
    };

    struct Tables;
    struct TableSet;
    struct Parsed;
    using Bytes = std::shared_ptr<const std::vector<u8>>;
    using LocalBlocks = std::unordered_map<u32, Bytes>;

    bool ParseFrameHeader();
    State Walk(std::stop_token stop, std::size_t threads, bool limit_compressed);
    bool AppendBlock(BlockType type, u64 position, u32 field, bool last,
                     std::span<const u8> payload);
    void Finish(State result);

    bool Parse(std::span<const u8> payload, const std::array<u32, 3>& repeats,
               const TableSet* inherited, Parsed& out, bool want_literals) const;
    std::shared_ptr<const Tables> GetTables(u32 compressed_index);
    bool ParseStored(u32 compressed_index, Parsed& out, bool want_literals);

    Block BlockAt(u32 index) const;
    CompressedInfo InfoAt(u32 index) const;
    u32 FindBlock(u64 output) const;

    Bytes CachedBlock(u32 index);
    void InsertBlock(u32 index, const Bytes& data);
    /// Needs cache_mutex.
    void EvictBlocks();
    Bytes GetBlock(u32 index);
    Bytes LoadPlain(u32 index);
    Bytes DecodeCompressed(u32 index, const LocalBlocks& local);

    ReadFn read;
    u64 extent_size;
    u64 size;
    std::size_t cache_bytes;

    u64 window_size{};
    u32 block_limit{};
    u32 header_size{};
    u32 trailer_size{};

    mutable std::shared_mutex index_mutex;
    std::condition_variable_any index_changed;
    std::vector<Block> blocks;
    std::vector<CompressedInfo> compressed;
    std::array<u32, 3> next_repeats{1, 4, 8};
    std::array<u32, 4> next_tables{};
    std::unique_ptr<TableSet> index_tables;
    u64 indexed{};
    u64 compressed_total{};
    State state{State::Indexing};

    std::mutex cache_mutex;
    std::list<std::pair<u32, Bytes>> lru;
    std::unordered_map<u32, std::list<std::pair<u32, Bytes>>::iterator> cached;
    std::size_t cached_bytes{};
    std::list<std::pair<u32, std::shared_ptr<const Tables>>> table_lru;
};

} // namespace FileSys
