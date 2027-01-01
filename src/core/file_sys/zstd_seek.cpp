// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-FileCopyrightText: Copyright 2027 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Ported from Eglantine's src/core/file_sys/zstd_seek.cpp by snowstormxd (99cba11eff, 855b8767f0,
// fcfd62f422), without its sampled index and its saved index.

#include "core/file_sys/zstd_seek.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <set>
#include <thread>

namespace FileSys {

namespace {

constexpr u32 FrameMagic = 0xFD2FB528;
constexpr u32 BlockHeaderSize = 3;
constexpr u32 MaxBlockSize = 128 * 1024;
constexpr u32 NoTable = 0xFFFFFFFF;
constexpr std::size_t TableCacheEntries = 32;
constexpr std::size_t WindowMargin = 96;
constexpr std::size_t WindowBytes = 8192 + 2 * WindowMargin + 64;
constexpr std::size_t FirstWindowBatch = 8;
constexpr std::size_t WindowBatch = 64;
constexpr std::size_t FirstStreamBytes = 32 * 1024;
constexpr std::size_t StreamBytes = 1024 * 1024;
constexpr u32 MaxSingles = 2;
constexpr std::size_t MergedReadBytes = 1024 * 1024;
constexpr u64 CompressedAllowance = 16 * 1024 * 1024;
constexpr u32 FrameChecksumFlag = 0x04;
constexpr u32 FrameChecksumSize = 4;
/// The window cap of every NUP decoder (NupZstdWindowLogMax).
constexpr u64 MaxWindowSize = u64{1} << 27;
/// Blocks one read may have to decode for the block it wants, 512 MiB of output at most.
constexpr std::size_t MaxClosure = 4096;

enum TableKind : std::size_t {
    Huffman = 0,
    LiteralLengths = 1,
    Offsets = 2,
    MatchLengths = 3,
};

constexpr std::array<u32, 36> LiteralBase{
    0,  1,  2,  3,  4,  5,  6,  7,  8,   9,   10,  11,   12,   13,   14,   15,    16,    18,
    20, 22, 24, 28, 32, 40, 48, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536};
constexpr std::array<u8, 36> LiteralBits{0, 0, 0, 0, 0, 0,  0,  0,  0,  0,  0,  0,
                                         0, 0, 0, 0, 1, 1,  1,  1,  2,  2,  3,  3,
                                         4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
constexpr std::array<u32, 53> MatchBase{
    3,  4,  5,  6,  7,  8,  9,  10,  11,  12,  13,   14,   15,   16,   17,    18,    19,   20,
    21, 22, 23, 24, 25, 26, 27, 28,  29,  30,  31,   32,   33,   34,   35,    37,    39,   41,
    43, 47, 51, 59, 67, 83, 99, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 65539};
constexpr std::array<u8, 53> MatchBits{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0,  0,  0,  0, 0,
                                       0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0,  1,  1,  1, 1,
                                       2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

constexpr std::array<s16, 36> DefaultLiteral{4, 3, 2, 2, 2, 2, 2, 2, 2,  2,  2,  2,
                                             2, 1, 1, 1, 2, 2, 2, 2, 2,  2,  2,  2,
                                             2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1};
constexpr std::array<s16, 29> DefaultOffset{1, 1, 1, 1, 1, 1, 2, 2, 2, 1,  1,  1,  1,  1, 1,
                                            1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1};
constexpr std::array<s16, 53> DefaultMatch{
    1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,  1,  1,  1,  1,  1,  1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1};

u32 ReadU24(const u8* data) {
    return data[0] | (static_cast<u32>(data[1]) << 8) | (static_cast<u32>(data[2]) << 16);
}

class BackwardBits {
public:
    bool Open(std::span<const u8> data_) {
        data = data_;
        if (data.empty() || data.back() == 0) {
            return false;
        }
        left = static_cast<s64>(data.size()) * 8 - std::countl_zero(data.back()) - 1;
        return true;
    }

    u64 Peek(u32 count) const {
        if (count == 0) {
            return 0;
        }
        const s64 low = left - static_cast<s64>(count);
        if (low >= 0) {
            return Load(static_cast<u64>(low)) & ((u64{1} << count) - 1);
        }
        if (left <= 0) {
            return 0;
        }
        const u64 value = Load(0) & ((u64{1} << left) - 1);
        return value << (-low);
    }

    void Skip(u32 count) {
        left -= count;
    }

    u64 Take(u32 count) {
        const u64 value = Peek(count);
        left -= count;
        return value;
    }

    s64 Left() const {
        return left;
    }

private:
    u64 Load(u64 bit) const {
        const std::size_t byte = static_cast<std::size_t>(bit >> 3);
        u64 value = 0;
        if (byte + 8 <= data.size()) {
            std::memcpy(&value, data.data() + byte, 8);
        } else {
            for (std::size_t i = byte; i < data.size(); ++i) {
                value |= static_cast<u64>(data[i]) << ((i - byte) * 8);
            }
        }
        return value >> (bit & 7);
    }

    std::span<const u8> data;
    s64 left{};
};

struct FseTable {
    struct Entry {
        u16 base;
        u8 symbol;
        u8 bits;
    };

    std::array<Entry, 512> entries;
    u32 log{};

    bool Build(std::span<const s16> counts, u32 log_) {
        log = log_;
        const u32 count = 1u << log;
        std::array<u16, 256> next{};
        u32 high = count;
        for (std::size_t s = 0; s < counts.size(); ++s) {
            if (counts[s] == -1) {
                if (high == 0) {
                    return false;
                }
                entries[--high].symbol = static_cast<u8>(s);
                next[s] = 1;
            } else {
                next[s] = static_cast<u16>(counts[s]);
            }
        }
        const u32 step = (count >> 1) + (count >> 3) + 3;
        u32 position = 0;
        for (std::size_t s = 0; s < counts.size(); ++s) {
            for (s32 i = 0; i < counts[s]; ++i) {
                entries[position].symbol = static_cast<u8>(s);
                do {
                    position = (position + step) & (count - 1);
                } while (position >= high);
            }
        }
        if (position != 0) {
            return false;
        }
        for (u32 i = 0; i < count; ++i) {
            const u32 value = next[entries[i].symbol]++;
            if (value == 0) {
                return false;
            }
            const u32 bits = log - (std::bit_width(value) - 1);
            entries[i].bits = static_cast<u8>(bits);
            entries[i].base = static_cast<u16>((value << bits) - count);
        }
        return true;
    }

    void BuildSingle(u8 symbol) {
        log = 0;
        entries[0] = {0, symbol, 0};
    }
};

std::optional<std::size_t> ReadCounts(std::span<const u8> data, u32 max_log,
                                      std::size_t max_symbols, std::vector<s16>& counts, u32& log) {
    u64 bit = 0;
    const auto peek = [&](u32 count) {
        u32 value = 0;
        const std::size_t byte = static_cast<std::size_t>(bit >> 3);
        for (std::size_t i = 0; i < 4 && byte + i < data.size(); ++i) {
            value |= static_cast<u32>(data[byte + i]) << (i * 8);
        }
        return (value >> (bit & 7)) & ((1u << count) - 1);
    };
    counts.clear();
    log = peek(4) + 5;
    bit += 4;
    if (log > max_log) {
        return std::nullopt;
    }
    s32 remaining = 1 << log;
    while (remaining > 0) {
        if (counts.size() >= max_symbols || bit > data.size() * 8) {
            return std::nullopt;
        }
        const u32 width = std::bit_width(static_cast<u32>(remaining + 1));
        u32 value = peek(width);
        const u32 lower = (1u << (width - 1)) - 1;
        const u32 threshold = (1u << width) - 1 - static_cast<u32>(remaining + 1);
        if ((value & lower) < threshold) {
            bit += width - 1;
            value &= lower;
        } else {
            bit += width;
            if (value > lower) {
                value -= threshold;
            }
        }
        const s32 probability = static_cast<s32>(value) - 1;
        remaining -= probability < 0 ? 1 : probability;
        counts.push_back(static_cast<s16>(probability));
        if (probability == 0) {
            u32 repeat = 0;
            do {
                repeat = peek(2);
                bit += 2;
                if (counts.size() + repeat > max_symbols || bit > data.size() * 8) {
                    return std::nullopt;
                }
                counts.insert(counts.end(), repeat, s16{0});
            } while (repeat == 3);
        }
    }
    const std::size_t used = static_cast<std::size_t>((bit + 7) / 8);
    if (remaining != 0 || used > data.size()) {
        return std::nullopt;
    }
    return used;
}

struct HuffmanTable {
    struct Entry {
        u8 symbol;
        u8 bits;
    };

    std::array<Entry, 2048> entries;
    u32 log{};

    std::optional<std::size_t> Read(std::span<const u8> data) {
        if (data.empty()) {
            return std::nullopt;
        }
        std::array<u8, 256> weights{};
        std::size_t count = 0;
        std::size_t used = 1;
        if (data[0] >= 128) {
            count = data[0] - 127u;
            used += (count + 1) / 2;
            if (used > data.size()) {
                return std::nullopt;
            }
            for (std::size_t i = 0; i < count; ++i) {
                const u8 pair = data[1 + i / 2];
                weights[i] = (i & 1) != 0 ? pair & 15 : pair >> 4;
            }
        } else {
            const std::size_t length = data[0];
            used += length;
            if (used > data.size()) {
                return std::nullopt;
            }
            std::vector<s16> counts;
            u32 table_log = 0;
            const auto header = ReadCounts(data.subspan(1, length), 6, 256, counts, table_log);
            FseTable table;
            BackwardBits bits;
            if (!header || !table.Build(counts, table_log) ||
                !bits.Open(data.subspan(1 + *header, length - *header))) {
                return std::nullopt;
            }
            std::array<u32, 2> states{static_cast<u32>(bits.Take(table_log)),
                                      static_cast<u32>(bits.Take(table_log))};
            if (bits.Left() < 0) {
                return std::nullopt;
            }
            for (std::size_t turn = 0;; turn ^= 1) {
                if (count >= 254) {
                    return std::nullopt;
                }
                const auto& entry = table.entries[states[turn]];
                weights[count++] = entry.symbol;
                states[turn] = entry.base + static_cast<u32>(bits.Take(entry.bits));
                if (bits.Left() < 0) {
                    weights[count++] = table.entries[states[turn ^ 1]].symbol;
                    break;
                }
            }
        }

        u32 total = 0;
        for (std::size_t i = 0; i < count; ++i) {
            if (weights[i] > 11) {
                return std::nullopt;
            }
            total += weights[i] != 0 ? 1u << (weights[i] - 1) : 0;
        }
        if (total == 0) {
            return std::nullopt;
        }
        log = std::bit_width(total);
        const u32 rest = (1u << log) - total;
        if (log > 11 || !std::has_single_bit(rest)) {
            return std::nullopt;
        }
        weights[count++] = static_cast<u8>(std::bit_width(rest));
        u32 position = 0;
        for (u32 weight = 1; weight <= log; ++weight) {
            for (std::size_t s = 0; s < count; ++s) {
                if (weights[s] != weight) {
                    continue;
                }
                const Entry entry{static_cast<u8>(s), static_cast<u8>(log + 1 - weight)};
                std::fill_n(entries.begin() + position, 1u << (weight - 1), entry);
                position += 1u << (weight - 1);
            }
        }
        return used;
    }

    bool Decode(std::span<const u8> data, std::span<u8> out) const {
        BackwardBits bits;
        if (!bits.Open(data)) {
            return false;
        }
        for (u8& value : out) {
            const Entry entry = entries[bits.Peek(log)];
            bits.Skip(entry.bits);
            value = entry.symbol;
        }
        return bits.Left() == 0;
    }
};

struct Sequence {
    u32 literals;
    u32 match;
    u32 offset;
};

class WindowReader {
public:
    WindowReader(const ZstdSeekReader::ReadFn& read_, std::size_t threads) : read{read_} {
        for (std::size_t i = 1; i < threads; ++i) {
            workers.emplace_back([this](std::stop_token stop) { Work(stop); });
        }
    }

    ~WindowReader() {
        for (auto& worker : workers) {
            worker.request_stop();
        }
        wake.notify_all();
    }

    struct Range {
        u64 position{};
        std::vector<u8> data;
        bool valid{};
    };

    void Fetch(std::span<Range> ranges_) {
        if (workers.empty()) {
            for (auto& range : ranges_) {
                range.valid = read(range.position, range.data);
            }
            return;
        }
        {
            std::scoped_lock lock{mutex};
            ranges = ranges_;
            next = 0;
            finished = 0;
        }
        wake.notify_all();
        Drain();
        std::unique_lock lock{mutex};
        done.wait(lock, [this] { return finished == ranges.size(); });
        ranges = {};
    }

private:
    void Drain() {
        std::unique_lock lock{mutex};
        while (next < ranges.size()) {
            Range& range = ranges[next++];
            lock.unlock();
            range.valid = read(range.position, range.data);
            lock.lock();
            if (++finished == ranges.size()) {
                done.notify_all();
            }
        }
    }

    void Work(std::stop_token stop) {
        while (!stop.stop_requested()) {
            {
                std::unique_lock lock{mutex};
                if (!wake.wait(lock, stop, [this] { return next < ranges.size(); })) {
                    return;
                }
            }
            Drain();
        }
    }

    const ZstdSeekReader::ReadFn& read;
    std::mutex mutex;
    std::condition_variable_any wake;
    std::condition_variable done;
    std::span<Range> ranges;
    std::size_t next{};
    std::size_t finished{};
    std::vector<std::jthread> workers;
};

} // namespace

struct ZstdSeekReader::Tables {
    std::shared_ptr<const HuffmanTable> huffman;
    std::array<std::shared_ptr<const FseTable>, 3> sequences;
};

struct ZstdSeekReader::TableSet {
    std::shared_ptr<const HuffmanTable> huffman;
    std::array<std::shared_ptr<const FseTable>, 3> sequences;
};

struct ZstdSeekReader::Parsed {
    std::vector<u8> literals;
    std::vector<Sequence> sequences;
    Tables defined;
    std::array<u32, 3> repeats{};
    u32 size{};
};

ZstdSeekReader::ZstdSeekReader(ReadFn read_, u64 extent_size_, u64 size_, std::size_t cache_bytes_)
    : read{std::move(read_)}, extent_size{extent_size_}, size{size_}, cache_bytes{cache_bytes_},
      index_tables{std::make_unique<TableSet>()} {
    next_tables.fill(NoTable);
}

ZstdSeekReader::~ZstdSeekReader() = default;

bool ZstdSeekReader::ParseFrameHeader() {
    std::array<u8, 18> header{};
    const auto length = static_cast<std::size_t>(std::min<u64>(header.size(), extent_size));
    if (length < 6 || !read(0, std::span{header}.first(length))) {
        return false;
    }
    u32 magic;
    std::memcpy(&magic, header.data(), sizeof(magic));
    const u8 descriptor = header[4];
    const bool single = (descriptor & 0x20) != 0;
    if (magic != FrameMagic || (descriptor & 0x0B) != 0) {
        return false;
    }
    std::size_t position = 5;
    if (!single) {
        const u32 exponent = header[position] >> 3;
        const u64 base = u64{1} << (10 + exponent);
        window_size = base + (base >> 3) * (header[position] & 7);
        ++position;
    }
    static constexpr std::array<std::size_t, 4> SizeBytes{0, 2, 4, 8};
    const u32 size_flag = descriptor >> 6;
    const std::size_t size_bytes = size_flag == 0 && single ? 1 : SizeBytes[size_flag];
    if (position + size_bytes > length) {
        return false;
    }
    if (size_bytes != 0) {
        u64 content = 0;
        std::memcpy(&content, header.data() + position, size_bytes);
        content += size_bytes == 2 ? 256 : 0;
        if (content != size) {
            return false;
        }
        window_size = single ? content : window_size;
    }
    position += size_bytes;
    if (window_size > MaxWindowSize) {
        return false;
    }
    header_size = static_cast<u32>(position);
    trailer_size = (descriptor & FrameChecksumFlag) != 0 ? FrameChecksumSize : 0;
    block_limit = static_cast<u32>(std::min<u64>(window_size, MaxBlockSize));
    return true;
}

bool ZstdSeekReader::Parse(std::span<const u8> payload, const std::array<u32, 3>& repeats,
                           const TableSet* inherited, Parsed& out, bool want_literals) const {
    if (payload.empty()) {
        return false;
    }
    const u32 type = payload[0] & 3;
    const u32 format = (payload[0] >> 2) & 3;
    std::size_t position;
    u32 regenerated;
    if (type < 2) {
        position = (format & 1) == 0 ? 1 : format == 1 ? 2 : 3;
        if (payload.size() < position) {
            return false;
        }
        u32 value = 0;
        std::memcpy(&value, payload.data(), position);
        regenerated = value >> ((format & 1) == 0 ? 3 : 4);
        if (regenerated > block_limit) {
            return false;
        }
        const std::size_t stored = type == 0 ? regenerated : 1;
        if (payload.size() - position < stored) {
            return false;
        }
        if (want_literals) {
            if (type == 0) {
                out.literals.assign(payload.begin() + position,
                                    payload.begin() + position + stored);
            } else {
                out.literals.assign(regenerated, payload[position]);
            }
        }
        position += stored;
    } else {
        position = format < 2 ? 3 : format + 2;
        if (payload.size() < position) {
            return false;
        }
        const u32 width = format < 2 ? 10 : format == 2 ? 14 : 18;
        u64 value = 0;
        std::memcpy(&value, payload.data(), position);
        regenerated = static_cast<u32>((value >> 4) & ((1u << width) - 1));
        std::size_t stored = static_cast<std::size_t>((value >> (4 + width)) & ((1u << width) - 1));
        if (regenerated > block_limit || payload.size() - position < stored) {
            return false;
        }
        auto stream = payload.subspan(position, stored);
        position += stored;
        const HuffmanTable* table = inherited != nullptr ? inherited->huffman.get() : nullptr;
        if (type == 2) {
            auto fresh = std::make_shared<HuffmanTable>();
            const auto used = fresh->Read(stream);
            if (!used) {
                return false;
            }
            stream = stream.subspan(*used);
            out.defined.huffman = fresh;
            table = fresh.get();
        }
        if (want_literals) {
            if (table == nullptr) {
                return false;
            }
            out.literals.resize(regenerated);
            const std::span<u8> target{out.literals};
            if (format == 0) {
                if (!table->Decode(stream, target)) {
                    return false;
                }
            } else {
                const std::size_t part = (regenerated + 3) / 4;
                if (stream.size() < 6 || part * 3 > regenerated) {
                    return false;
                }
                std::size_t start = 6;
                for (std::size_t i = 0; i < 4; ++i) {
                    const std::size_t bytes =
                        i < 3 ? stream[i * 2] | (static_cast<std::size_t>(stream[i * 2 + 1]) << 8)
                              : stream.size() - start;
                    if (bytes > stream.size() - start ||
                        !table->Decode(stream.subspan(start, bytes),
                                       i < 3 ? target.subspan(part * i, part)
                                             : target.subspan(part * 3))) {
                        return false;
                    }
                    start += bytes;
                }
            }
        }
    }
    out.repeats = repeats;

    if (position >= payload.size()) {
        return false;
    }
    u32 count = payload[position++];
    if (count == 0) {
        out.size = regenerated;
        return position == payload.size();
    }
    if (count >= 128) {
        const std::size_t extra = count == 255 ? 2 : 1;
        if (payload.size() - position < extra) {
            return false;
        }
        count = count == 255 ? payload[position] + (payload[position + 1] << 8) + 0x7F00
                             : ((count - 128) << 8) + payload[position];
        position += extra;
    }
    if (position >= payload.size()) {
        return false;
    }
    const u8 modes = payload[position++];
    if ((modes & 3) != 0) {
        return false;
    }
    struct Kind {
        std::span<const s16> defaults;
        u32 default_log;
        u32 max_log;
        std::size_t symbols;
    };
    static const std::array<Kind, 3> kinds{
        {{DefaultLiteral, 6, 9, 36}, {DefaultOffset, 5, 8, 32}, {DefaultMatch, 6, 9, 53}}};
    static const auto defaults = [] {
        std::array<std::shared_ptr<const FseTable>, 3> tables;
        for (std::size_t i = 0; i < tables.size(); ++i) {
            auto table = std::make_shared<FseTable>();
            table->Build(kinds[i].defaults, kinds[i].default_log);
            tables[i] = std::move(table);
        }
        return tables;
    }();
    std::array<const FseTable*, 3> tables{};
    for (std::size_t i = 0; i < tables.size(); ++i) {
        const u32 mode = (modes >> (6 - i * 2)) & 3;
        if (mode == 0) {
            out.defined.sequences[i] = defaults[i];
        } else if (mode == 1) {
            if (position >= payload.size() || payload[position] >= kinds[i].symbols) {
                return false;
            }
            auto table = std::make_shared<FseTable>();
            table->BuildSingle(payload[position++]);
            out.defined.sequences[i] = std::move(table);
        } else if (mode == 2) {
            std::vector<s16> counts;
            u32 log = 0;
            const auto used = ReadCounts(payload.subspan(position), kinds[i].max_log,
                                         kinds[i].symbols, counts, log);
            auto table = std::make_shared<FseTable>();
            if (!used || !table->Build(counts, log)) {
                return false;
            }
            position += *used;
            out.defined.sequences[i] = std::move(table);
        }
        tables[i] = mode != 3              ? out.defined.sequences[i].get()
                    : inherited != nullptr ? inherited->sequences[i].get()
                                           : nullptr;
    }
    if (std::ranges::find(tables, nullptr) != tables.end()) {
        return false;
    }

    BackwardBits bits;
    if (!bits.Open(payload.subspan(position))) {
        return false;
    }
    std::array<u32, 3> states;
    for (std::size_t i = 0; i < states.size(); ++i) {
        states[i] = static_cast<u32>(bits.Take(tables[i]->log));
    }
    out.sequences.resize(count);
    auto& rep = out.repeats;
    u64 literals = 0;
    u64 matches = 0;
    for (u32 i = 0; i < count; ++i) {
        const auto literal = tables[0]->entries[states[0]];
        const auto offset = tables[1]->entries[states[1]];
        const auto match = tables[2]->entries[states[2]];
        const u64 value = (u64{1} << offset.symbol) + bits.Take(offset.symbol);
        const u32 match_length =
            MatchBase[match.symbol] + static_cast<u32>(bits.Take(MatchBits[match.symbol]));
        const u32 literal_length =
            LiteralBase[literal.symbol] + static_cast<u32>(bits.Take(LiteralBits[literal.symbol]));
        u32 distance;
        if (value > 3) {
            distance = static_cast<u32>(value - 3);
            rep = {distance, rep[0], rep[1]};
        } else {
            const u64 choice = value - 1 + (literal_length == 0 ? 1 : 0);
            distance = choice == 3 ? rep[0] - 1 : rep[choice];
            if (choice >= 2) {
                rep = {distance, rep[0], rep[1]};
            } else if (choice == 1) {
                rep = {distance, rep[0], rep[2]};
            }
        }
        if (distance == 0 || bits.Left() < 0) {
            return false;
        }
        out.sequences[i] = {literal_length, match_length, distance};
        literals += literal_length;
        matches += match_length;
        if (i + 1 < count) {
            states[0] = literal.base + static_cast<u32>(bits.Take(literal.bits));
            states[2] = match.base + static_cast<u32>(bits.Take(match.bits));
            states[1] = offset.base + static_cast<u32>(bits.Take(offset.bits));
        }
    }
    if (bits.Left() != 0 || literals > regenerated || regenerated + matches > block_limit) {
        return false;
    }
    out.size = static_cast<u32>(regenerated + matches);
    return true;
}

bool ZstdSeekReader::AppendBlock(BlockType type, u64 position, u32 field, bool last,
                                 std::span<const u8> payload) {
    Block block{};
    block.position = position + BlockHeaderSize;
    block.type = type;
    block.stored = type == BlockType::Rle ? 1 : field;
    block.size = field;
    CompressedInfo info{};
    Parsed parsed;
    if (type == BlockType::Compressed) {
        if (!Parse(payload, next_repeats, index_tables.get(), parsed, false)) {
            return false;
        }
        block.size = parsed.size;
        info.repeats = next_repeats;
        info.tables = next_tables;
        const u32 self = static_cast<u32>(compressed.size());
        if (parsed.defined.huffman) {
            index_tables->huffman = parsed.defined.huffman;
            info.tables[Huffman] = self;
        }
        for (std::size_t i = 0; i < parsed.defined.sequences.size(); ++i) {
            if (parsed.defined.sequences[i]) {
                index_tables->sequences[i] = parsed.defined.sequences[i];
                info.tables[LiteralLengths + i] = self;
            }
        }
        next_tables = info.tables;
        next_repeats = parsed.repeats;
    }
    if (block.size > block_limit || block.size > size - indexed || blocks.size() == MaxBlocks) {
        return false;
    }
    {
        std::unique_lock lock{index_mutex};
        block.output = indexed;
        if (type == BlockType::Compressed) {
            block.compressed_index = static_cast<u32>(compressed.size());
            info.block = static_cast<u32>(blocks.size());
            compressed.push_back(info);
            compressed_total += block.stored;
        }
        blocks.push_back(block);
        indexed += block.size;
    }
    if (last || blocks.size() % 64 == 0) {
        index_changed.notify_all();
    }
    return true;
}

void ZstdSeekReader::Finish(State result) {
    {
        std::unique_lock lock{index_mutex};
        if (state == State::Indexing) {
            state = result;
        }
    }
    index_changed.notify_all();
}

void ZstdSeekReader::Cancel() {
    {
        std::unique_lock lock{index_mutex};
        state = State::Stopped;
    }
    index_changed.notify_all();
}

ZstdSeekReader::State ZstdSeekReader::Walk(std::stop_token stop, std::size_t threads,
                                           bool limit_compressed) {
    WindowReader reader{read, threads};
    std::vector<WindowReader::Range> ranges;
    std::array<WindowReader::Range, 1> single;
    std::size_t current = 0;
    const auto find = [&](u64 from, std::size_t length) -> const u8* {
        if (single[0].valid && from >= single[0].position &&
            from + length <= single[0].position + single[0].data.size()) {
            return single[0].data.data() + (from - single[0].position);
        }
        for (std::size_t i = current; i < ranges.size(); ++i) {
            const auto& range = ranges[i];
            if (from < range.position) {
                break;
            }
            if (range.valid && from + length <= range.position + range.data.size()) {
                current = i;
                return range.data.data() + (from - range.position);
            }
        }
        return nullptr;
    };
    // Compressed blocks are parsed whole, so around them the extent is read as a stream.
    std::size_t stream_bytes = StreamBytes;
    const auto stream = [&](u64 from, std::size_t minimum) {
        ranges.resize(1);
        current = 0;
        ranges[0].position = from;
        ranges[0].data.resize(static_cast<std::size_t>(
            std::min<u64>(std::max(minimum, stream_bytes), extent_size - from)));
        stream_bytes = std::min(stream_bytes * 2, StreamBytes);
        reader.Fetch(ranges);
    };
    // In a run of stored blocks only the headers are read, several ahead: each 128 KiB of output
    // usually takes as many bytes as the last. Every header is still visited in turn, so a wrong
    // guess only costs another read.
    std::size_t batch = FirstWindowBatch;
    const auto predict = [&](u64 from, u64 stride) {
        ranges.clear();
        current = 0;
        for (std::size_t i = 0; i < batch; ++i) {
            const u64 at = from + i * stride;
            if (at >= extent_size) {
                break;
            }
            const u64 begin = i == 0 ? at : at - WindowMargin;
            auto& range = ranges.emplace_back();
            range.position = begin;
            range.data.resize(
                static_cast<std::size_t>(std::min<u64>(WindowBytes, extent_size - begin)));
        }
        reader.Fetch(ranges);
        stream_bytes = FirstStreamBytes;
        batch = std::min(batch * 2, WindowBatch);
    };

    u64 position = header_size;
    u64 stride = MaxBlockSize + BlockHeaderSize;
    u64 chunk_start = position;
    u64 chunk_bytes = 0;
    bool last = false;
    bool streaming = true;
    u32 stored_run = 0;
    u32 singles = 0;
    while (!last) {
        if (stop.stop_requested() || GetState() == State::Stopped) {
            return State::Stopped;
        }
        if (extent_size - position < BlockHeaderSize) {
            return State::Unsuitable;
        }
        const u8* header = find(position, BlockHeaderSize);
        if (header == nullptr) {
            // Inside 128 KiB of output a few headers are read one by one. zstd also cuts some data
            // into blocks of 8 KiB, where streaming is faster.
            if (chunk_bytes == 0) {
                singles = 0;
            }
            if (streaming || singles == MaxSingles) {
                stream(position, BlockHeaderSize);
            } else if (chunk_bytes != 0) {
                ++singles;
                single[0].position = position;
                single[0].data.resize(
                    static_cast<std::size_t>(std::min<u64>(WindowBytes, extent_size - position)));
                reader.Fetch(single);
            } else {
                predict(position, stride);
            }
            header = find(position, BlockHeaderSize);
        }
        if (header == nullptr) {
            return State::Unsuitable;
        }
        const u32 word = ReadU24(header);
        last = (word & 1) != 0;
        const auto type = static_cast<BlockType>((word >> 1) & 3);
        const u32 field = word >> 3;
        const u32 stored = type == BlockType::Rle ? 1 : field;
        if (type > BlockType::Compressed || field > block_limit ||
            stored > extent_size - position - BlockHeaderSize) {
            return State::Unsuitable;
        }
        std::span<const u8> payload;
        if (type == BlockType::Compressed) {
            const u8* data = find(position + BlockHeaderSize, stored);
            if (data == nullptr) {
                stream(position, BlockHeaderSize + stored);
                data = find(position + BlockHeaderSize, stored);
            }
            if (data == nullptr) {
                return State::Unsuitable;
            }
            payload = {data, stored};
            streaming = true;
            batch = FirstWindowBatch;
            stored_run = 0;
        } else if (++stored_run >= 2) {
            streaming = false;
        }
        if (!AppendBlock(type, position, field, last, payload)) {
            return State::Unsuitable;
        }
        position += BlockHeaderSize + stored;
        if (type == BlockType::Compressed) {
            chunk_start = position;
            chunk_bytes = 0;
        } else if (chunk_bytes += field; chunk_bytes >= MaxBlockSize) {
            const u64 length = position - chunk_start;
            if (chunk_bytes == MaxBlockSize && length > WindowBytes) {
                stride = length;
            }
            chunk_start = position;
            chunk_bytes = 0;
        }
        if (limit_compressed && compressed_total > CompressedAllowance &&
            compressed_total > extent_size / 4) {
            return State::Unsuitable;
        }
    }
    return indexed == size && extent_size - position == trailer_size ? State::Ready
                                                                     : State::Unsuitable;
}

ZstdSeekReader::State ZstdSeekReader::BuildIndex(std::stop_token stop, std::size_t threads,
                                                 bool limit_compressed) {
    if (GetState() == State::Indexing) {
        Finish(ParseFrameHeader() ? Walk(stop, threads, limit_compressed) : State::Unsuitable);
    }
    return GetState();
}

ZstdSeekReader::State ZstdSeekReader::GetState() const {
    std::shared_lock lock{index_mutex};
    return state;
}

u64 ZstdSeekReader::CompressedBytes() const {
    std::shared_lock lock{index_mutex};
    return compressed_total;
}

ZstdSeekReader::Block ZstdSeekReader::BlockAt(u32 index) const {
    std::shared_lock lock{index_mutex};
    return blocks[index];
}

ZstdSeekReader::CompressedInfo ZstdSeekReader::InfoAt(u32 index) const {
    std::shared_lock lock{index_mutex};
    return compressed[index];
}

u32 ZstdSeekReader::FindBlock(u64 output) const {
    std::shared_lock lock{index_mutex};
    const auto it = std::ranges::upper_bound(blocks, output, {}, &Block::output);
    return static_cast<u32>(it - blocks.begin() - 1);
}

ZstdSeekReader::Bytes ZstdSeekReader::CachedBlock(u32 index) {
    std::scoped_lock lock{cache_mutex};
    const auto it = cached.find(index);
    if (it == cached.end()) {
        return nullptr;
    }
    lru.splice(lru.begin(), lru, it->second);
    return it->second->second;
}

void ZstdSeekReader::InsertBlock(u32 index, const Bytes& data) {
    std::scoped_lock lock{cache_mutex};
    if (cached.contains(index)) {
        return;
    }
    lru.emplace_front(index, data);
    cached.emplace(index, lru.begin());
    cached_bytes += data->size();
    EvictBlocks();
}

void ZstdSeekReader::SetCacheBytes(std::size_t bytes) {
    std::scoped_lock lock{cache_mutex};
    cache_bytes = bytes;
    EvictBlocks();
}

void ZstdSeekReader::EvictBlocks() {
    while (cached_bytes > cache_bytes && !lru.empty()) {
        cached_bytes -= lru.back().second->size();
        cached.erase(lru.back().first);
        lru.pop_back();
    }
}

std::shared_ptr<const ZstdSeekReader::Tables> ZstdSeekReader::GetTables(u32 compressed_index) {
    {
        std::scoped_lock lock{cache_mutex};
        const auto it = std::ranges::find(table_lru, compressed_index,
                                          &std::pair<u32, std::shared_ptr<const Tables>>::first);
        if (it != table_lru.end()) {
            table_lru.splice(table_lru.begin(), table_lru, it);
            return it->second;
        }
    }
    const auto info = InfoAt(compressed_index);
    const auto block = BlockAt(info.block);
    std::vector<u8> payload(block.stored);
    if (!read(block.position, payload)) {
        return nullptr;
    }
    Parsed parsed;
    Parse(payload, info.repeats, nullptr, parsed, false);
    auto tables = std::make_shared<const Tables>(std::move(parsed.defined));
    std::scoped_lock lock{cache_mutex};
    table_lru.emplace_front(compressed_index, tables);
    if (table_lru.size() > TableCacheEntries) {
        table_lru.pop_back();
    }
    return tables;
}

bool ZstdSeekReader::ParseStored(u32 compressed_index, Parsed& out, bool want_literals) {
    const auto info = InfoAt(compressed_index);
    const auto block = BlockAt(info.block);
    TableSet inherited;
    for (std::size_t i = 0; i < info.tables.size(); ++i) {
        const u32 source = info.tables[i];
        if (source == NoTable || source == compressed_index) {
            continue;
        }
        const auto tables = GetTables(source);
        if (!tables) {
            return false;
        }
        if (i == Huffman) {
            inherited.huffman = tables->huffman;
        } else {
            inherited.sequences[i - LiteralLengths] = tables->sequences[i - LiteralLengths];
        }
    }
    std::vector<u8> payload(block.stored);
    return read(block.position, payload) &&
           Parse(payload, info.repeats, &inherited, out, want_literals) && out.size == block.size;
}

ZstdSeekReader::Bytes ZstdSeekReader::LoadPlain(u32 index) {
    const auto block = BlockAt(index);
    auto data = std::make_shared<std::vector<u8>>(block.size);
    if (block.type == BlockType::Raw) {
        if (!read(block.position, *data)) {
            return nullptr;
        }
    } else {
        std::array<u8, 1> value{};
        if (!read(block.position, value)) {
            return nullptr;
        }
        std::ranges::fill(*data, value[0]);
    }
    return data;
}

ZstdSeekReader::Bytes ZstdSeekReader::DecodeCompressed(u32 index, const LocalBlocks& local) {
    const auto block = BlockAt(index);
    Parsed parsed;
    if (!ParseStored(block.compressed_index, parsed, true)) {
        return nullptr;
    }
    auto data = std::make_shared<std::vector<u8>>(block.size);
    u8* const out = data->data();
    std::size_t written = 0;
    std::size_t literal = 0;
    u32 source_index = index;
    Block source{};
    const u8* source_data = nullptr;
    for (const auto& sequence : parsed.sequences) {
        if (sequence.literals != 0) {
            std::memcpy(out + written, parsed.literals.data() + literal, sequence.literals);
        }
        written += sequence.literals;
        literal += sequence.literals;
        const u64 from = block.output + written;
        if (sequence.offset > from || sequence.offset > window_size) {
            return nullptr;
        }
        u64 position = from - sequence.offset;
        std::size_t left = sequence.match;
        while (left != 0 && position < block.output) {
            if (source_data == nullptr || position < source.output ||
                position >= source.output + source.size) {
                source_index = FindBlock(position);
                source = BlockAt(source_index);
                const auto it = local.find(source_index);
                if (it == local.end()) {
                    return nullptr;
                }
                source_data = it->second->data();
            }
            const std::size_t part = static_cast<std::size_t>(
                std::min<u64>(left, source.output + source.size - position));
            std::memcpy(out + written, source_data + (position - source.output), part);
            written += part;
            position += part;
            left -= part;
        }
        if (left != 0) {
            const std::size_t start = static_cast<std::size_t>(position - block.output);
            if (written - start >= left) {
                std::memcpy(out + written, out + start, left);
            } else {
                for (std::size_t i = 0; i < left; ++i) {
                    out[written + i] = out[start + i];
                }
            }
            written += left;
        }
    }
    if (literal < parsed.literals.size()) {
        std::memcpy(out + written, parsed.literals.data() + literal,
                    parsed.literals.size() - literal);
    }
    return data;
}

ZstdSeekReader::Bytes ZstdSeekReader::GetBlock(u32 index) {
    if (auto data = CachedBlock(index)) {
        return data;
    }
    std::set<u32> pending{index};
    std::set<u32, std::greater<>> open{index};
    LocalBlocks local;
    while (!open.empty()) {
        const u32 current = *open.begin();
        open.erase(open.begin());
        const auto block = BlockAt(current);
        if (block.type != BlockType::Compressed) {
            continue;
        }
        Parsed parsed;
        if (!ParseStored(block.compressed_index, parsed, false)) {
            return nullptr;
        }
        u64 position = block.output;
        u32 known = 0;
        Block known_block{};
        for (const auto& sequence : parsed.sequences) {
            position += sequence.literals;
            if (sequence.offset > position) {
                return nullptr;
            }
            u64 from = position - sequence.offset;
            const u64 end = std::min(from + sequence.match, block.output);
            while (from < end) {
                if (known_block.size == 0 || from < known_block.output ||
                    from >= known_block.output + known_block.size) {
                    known = FindBlock(from);
                    known_block = BlockAt(known);
                    if (!local.contains(known) && !pending.contains(known)) {
                        if (auto data = CachedBlock(known)) {
                            local.emplace(known, std::move(data));
                        } else {
                            if (pending.size() == MaxClosure) {
                                return nullptr;
                            }
                            pending.insert(known);
                            open.insert(known);
                        }
                    }
                }
                from = known_block.output + known_block.size;
            }
            position += sequence.match;
        }
    }
    Bytes result;
    for (const u32 current : pending) {
        const auto block = BlockAt(current);
        result = block.type == BlockType::Compressed ? DecodeCompressed(current, local)
                                                     : LoadPlain(current);
        if (!result) {
            return nullptr;
        }
        InsertBlock(current, result);
        local.insert_or_assign(current, result);
        std::erase_if(local, [&](const auto& entry) {
            const auto old = BlockAt(entry.first);
            return old.output + old.size + window_size < block.output;
        });
    }
    return result;
}

std::optional<std::size_t> ZstdSeekReader::Read(u64 offset, std::span<u8> out) {
    if (offset >= size || out.empty()) {
        return 0;
    }
    const auto length = static_cast<std::size_t>(std::min<u64>(out.size(), size - offset));
    const u64 end = offset + length;
    {
        std::unique_lock lock{index_mutex};
        index_changed.wait(lock, [&] { return state != State::Indexing || indexed >= end; });
        if (state == State::Unsuitable || state == State::Stopped || indexed < end) {
            return std::nullopt;
        }
    }
    std::size_t done = 0;
    u32 index = FindBlock(offset);
    std::vector<u8> merged;
    while (done < length) {
        const u64 position = offset + done;
        const auto block = BlockAt(index);
        const std::size_t skip = static_cast<std::size_t>(position - block.output);
        const std::size_t part = std::min<std::size_t>(block.size - skip, length - done);
        if (block.type != BlockType::Raw) {
            const auto data = GetBlock(index);
            if (!data) {
                return std::nullopt;
            }
            std::memcpy(out.data() + done, data->data() + skip, part);
            done += part;
            ++index;
            continue;
        }
        std::vector<std::pair<std::size_t, std::size_t>> parts{{0, part}};
        const u64 start = block.position + skip;
        std::size_t covered = part;
        std::size_t span_bytes = part;
        ++index;
        while (done + covered < length) {
            const auto next = BlockAt(index);
            const std::size_t bytes = std::min<std::size_t>(next.size, length - done - covered);
            const std::size_t at = static_cast<std::size_t>(next.position - start);
            if (next.type != BlockType::Raw || at + bytes > MergedReadBytes) {
                break;
            }
            parts.emplace_back(at, bytes);
            covered += bytes;
            span_bytes = at + bytes;
            ++index;
        }
        if (parts.size() == 1) {
            if (!read(start, out.subspan(done, part))) {
                return std::nullopt;
            }
        } else {
            merged.resize(span_bytes);
            if (!read(start, merged)) {
                return std::nullopt;
            }
            std::size_t target = done;
            for (const auto& [at, bytes] : parts) {
                std::memcpy(out.data() + target, merged.data() + at, bytes);
                target += bytes;
            }
        }
        done += covered;
    }
    return length;
}

} // namespace FileSys
