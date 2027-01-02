// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <utility>

#include "common/common_types.h"

namespace VideoCommon {

/// The 4 KiB device pages a cache has ever registered objects on. Bits are never cleared, so a
/// clear bit proves the cache holds nothing there and an invalidation of those pages does nothing.
/// Ranges past the 36-bit space aren't tracked: Any reports them as possibly holding objects
/// (such as stand-in addresses of images without CPU backing).
class PageFilter {
public:
    PageFilter() : words{std::make_unique<std::atomic<u64>[]>(NumWords)} {}

    /// Records that the cache holds objects on [address, address + size).
    void Mark(u64 address, u64 size) {
        (void)MarkAdded(address, size);
    }

    /// Records [address, address + size) and returns true if any previously clear page bit was set.
    [[nodiscard]] bool MarkAdded(u64 address, u64 size) {
        if (size == 0) {
            return false;
        }
        const u64 first = address >> PageBits;
        const u64 last = (address + size - 1) >> PageBits;
        if (last >= NumWords * 64) {
            return true;
        }
        bool added = false;
        for (u64 page = first; page <= last;) {
            const u64 bit = page % 64;
            const u64 count = (std::min<u64>)(64 - bit, last - page + 1);
            const u64 mask = (count == 64 ? ~u64{0} : (u64{1} << count) - 1) << bit;
            auto& word = words[page / 64];
            if ((word.load(std::memory_order_relaxed) & mask) != mask) {
                if ((word.fetch_or(mask, std::memory_order_release) & mask) != mask) {
                    added = true;
                }
            }
            page += count;
        }
        if (added) {
            generation.fetch_add(1, std::memory_order_release);
        }
        return added;
    }

    /// Monotonically incremented whenever Mark sets at least one previously clear page bit.
    [[nodiscard]] u64 Generation() const {
        return generation.load(std::memory_order_acquire);
    }

    /// Whether the cache may hold objects on [address, address + size).
    [[nodiscard]] bool Any(u64 address, u64 size) const {
        if (size == 0) {
            return false;
        }
        const u64 first = address >> PageBits;
        const u64 last = (address + size - 1) >> PageBits;
        if (last >= NumWords * 64) {
            return true;
        }
        if (generation.load(std::memory_order_relaxed) == 0) {
            return false;
        }
        for (u64 page = first; page <= last;) {
            const u64 bit = page % 64;
            const u64 count = (std::min<u64>)(64 - bit, last - page + 1);
            const u64 mask = (count == 64 ? ~u64{0} : (u64{1} << count) - 1) << bit;
            if (words[page / 64].load(std::memory_order_relaxed) & mask) {
                return true;
            }
            page += count;
        }
        return false;
    }

    /// Whether every page of [address, address + size) has been registered in the cache.
    [[nodiscard]] bool All(u64 address, u64 size) const {
        if (size == 0) {
            return true;
        }
        const u64 first = address >> PageBits;
        const u64 last = (address + size - 1) >> PageBits;
        if (last >= NumWords * 64) {
            return false;
        }
        if (generation.load(std::memory_order_acquire) == 0) {
            return false;
        }
        for (u64 page = first; page <= last;) {
            const u64 bit = page % 64;
            const u64 count = (std::min<u64>)(64 - bit, last - page + 1);
            const u64 mask = (count == 64 ? ~u64{0} : (u64{1} << count) - 1) << bit;
            if ((words[page / 64].load(std::memory_order_acquire) & mask) != mask) {
                return false;
            }
            page += count;
        }
        return true;
    }

private:
    static constexpr u64 PageBits = 12;
    static constexpr u64 NumWords = (u64{1} << (36 - PageBits)) / 64; // 2 MiB of bits
    std::unique_ptr<std::atomic<u64>[]> words;
    std::atomic<u64> generation{};
};

/// Single-threaded non-atomic 4 KiB device page bitmap (2 MiB) for GPUBack-only tracking.
class FastPageBitmap {
public:
    FastPageBitmap() : words{std::make_unique<u64[]>(NumWords)} {}

    [[nodiscard]] bool Any(u64 address, u64 size) const noexcept {
        if (size == 0) {
            return false;
        }
        const u64 first = address >> PageBits;
        const u64 last = (address + size - 1) >> PageBits;
        if (last >= NumPages) [[unlikely]] {
            return true;
        }
        if (first == last) [[likely]] {
            return ((words[first >> 6] >> (first & 63)) & 1ULL) != 0;
        }
        for (u64 page = first; page <= last;) {
            const u64 bit = page & 63;
            const u64 count = (std::min<u64>)(64 - bit, last - page + 1);
            const u64 mask = (count == 64 ? ~u64{0} : (u64{1} << count) - 1) << bit;
            if ((words[page >> 6] & mask) != 0) {
                return true;
            }
            page += count;
        }
        return false;
    }

#if defined(_MSC_VER)
    __forceinline
#elif defined(__GNUC__) || defined(__clang__)
    [[gnu::always_inline]]
#endif
    void Mark(u64 address, u64 size) noexcept {
        if (size == 0) [[unlikely]] {
            return;
        }
        const u64 first = address >> PageBits;
        const u64 last = (address + size - 1) >> PageBits;
        if (first == last) [[likely]] {
            if (first == last_marked_page) [[likely]] {
                return;
            }
            if (first < NumPages) [[likely]] {
                const u64 bit = u64{1} << (first & 63);
                u64& w = words[first >> 6];
                if ((w & bit) == 0) [[unlikely]] {
                    w |= bit;
                }
                last_marked_page = first;
            }
            return;
        }
        MarkMultiPage(first, last);
    }

#if defined(_MSC_VER)
    __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
    [[gnu::noinline]]
#endif
    void MarkMultiPage(u64 first, u64 last) noexcept {
        if (last >= NumPages) [[unlikely]] {
            return;
        }
        const size_t exact_idx = static_cast<size_t>(
            ((first ^ (last * 0x9E3779B97F4A7C15ULL)) * 0xBF58476D1CE4E5B9ULL) >> 58);
        auto& exact = exact_ranges[exact_idx];
        if (exact.first == first && exact.second == last) [[likely]] {
            return;
        }
        for (const auto& [r_first, r_last] : recent_ranges) {
            if (first >= r_first && last <= r_last) [[likely]] {
                exact = {first, last};
                return;
            }
        }
        const u64 first_word = first >> 6;
        const u64 last_word = last >> 6;
        if (first_word == last_word) {
            const u64 bit = first & 63;
            const u64 count = last - first + 1;
            const u64 mask = (count == 64 ? ~u64{0} : (u64{1} << count) - 1) << bit;
            if ((words[first_word] & mask) != mask) {
                words[first_word] |= mask;
            }
        } else {
            const u64 head_mask = ~u64{0} << (first & 63);
            if ((words[first_word] & head_mask) != head_mask) {
                words[first_word] |= head_mask;
            }
            for (u64 w = first_word + 1; w < last_word; ++w) {
                if (words[w] != ~u64{0}) {
                    words[w] = ~u64{0};
                }
            }
            const u64 tail_bits = (last & 63) + 1;
            const u64 tail_mask = tail_bits == 64 ? ~u64{0} : (u64{1} << tail_bits) - 1;
            if ((words[last_word] & tail_mask) != tail_mask) {
                words[last_word] |= tail_mask;
            }
        }
        exact = {first, last};
        recent_ranges[recent_cursor++ & (RecentRangeCount - 1)] = {first, last};
    }

    [[nodiscard]] bool MarkAdded(u64 address, u64 size) noexcept {
        if (size == 0) {
            return false;
        }
        const u64 first = address >> PageBits;
        const u64 last = (address + size - 1) >> PageBits;
        if (first == last) [[likely]] {
            if (first == last_marked_page) [[likely]] {
                return false;
            }
            if (first >= NumPages) [[unlikely]] {
                return true;
            }
            const u64 bit = u64{1} << (first & 63);
            u64& w = words[first >> 6];
            last_marked_page = first;
            if ((w & bit) != 0) [[likely]] {
                return false;
            }
            w |= bit;
            return true;
        }
        if (last >= NumPages) [[unlikely]] {
            return true;
        }
        bool added = false;
        for (u64 page = first; page <= last;) {
            const u64 bit = page & 63;
            const u64 count = (std::min<u64>)(64 - bit, last - page + 1);
            const u64 mask = (count == 64 ? ~u64{0} : (u64{1} << count) - 1) << bit;
            u64& w = words[page >> 6];
            if ((w & mask) != mask) {
                w |= mask;
                added = true;
            }
            page += count;
        }
        return added;
    }

private:
    static constexpr u64 PageBits = 12;
    static constexpr u64 NumWords = (u64{1} << (36 - PageBits)) / 64; // 2 MiB of bits
    static constexpr u64 NumPages = NumWords * 64;
    static constexpr size_t RecentRangeCount = 8;
    static constexpr size_t ExactRangeCount = 64;
    std::unique_ptr<u64[]> words;
    u64 last_marked_page{~u64{0}};
    std::array<std::pair<u64, u64>, ExactRangeCount> exact_ranges{[] {
        std::array<std::pair<u64, u64>, ExactRangeCount> a;
        a.fill({~u64{0}, 0});
        return a;
    }()};
    std::array<std::pair<u64, u64>, RecentRangeCount> recent_ranges{[] {
        std::array<std::pair<u64, u64>, RecentRangeCount> a;
        a.fill({~u64{0}, 0});
        return a;
    }()};
    u32 recent_cursor{};
};

/// Monotonic lock-free hashed bitmap of 64 KiB GPU virtual address granules keyed by address
/// space id. Bits are never cleared: a clear bit proves no image has ever been registered on
/// that (as_id, 64 KiB granule), so GPU-unmap calls can skip GPURender lends safely.
class GpuPageFilter {
public:
    GpuPageFilter() : words{std::make_unique<std::atomic<u64>[]>(NumWords)} {}

    void Mark(size_t as_id, u64 gpu_addr, u64 size) noexcept {
        if (size == 0) {
            return;
        }
        const u64 end = size > (~u64{0} - gpu_addr) ? ~u64{0} : gpu_addr + size;
        const u64 first = gpu_addr >> GranuleBits;
        const u64 last = (end - 1) >> GranuleBits;
        if (last - first >= MaxMarkGranules) [[unlikely]] {
            overflowed.store(true, std::memory_order_release);
            generation.fetch_add(1, std::memory_order_release);
            return;
        }
        bool added = false;
        for (u64 g = first; g <= last; ++g) {
            const u64 bit_idx = HashBit(as_id, g);
            const u64 mask = u64{1} << (bit_idx & 63);
            auto& word = words[bit_idx >> 6];
            if ((word.load(std::memory_order_relaxed) & mask) == 0) {
                if ((word.fetch_or(mask, std::memory_order_release) & mask) == 0) {
                    added = true;
                }
            }
        }
        if (added) {
            generation.fetch_add(1, std::memory_order_release);
        }
    }

    [[nodiscard]] bool Any(size_t as_id, u64 gpu_addr, u64 size) const noexcept {
        if (size == 0) {
            return false;
        }
        if (generation.load(std::memory_order_acquire) == 0) {
            return false;
        }
        if (overflowed.load(std::memory_order_acquire)) [[unlikely]] {
            return true;
        }
        const u64 end = size > (~u64{0} - gpu_addr) ? ~u64{0} : gpu_addr + size;
        const u64 first = gpu_addr >> GranuleBits;
        const u64 last = (end - 1) >> GranuleBits;
        if (last - first >= MaxQueryGranules) [[unlikely]] {
            return true;
        }
        for (u64 g = first; g <= last; ++g) {
            const u64 bit_idx = HashBit(as_id, g);
            const u64 mask = u64{1} << (bit_idx & 63);
            if ((words[bit_idx >> 6].load(std::memory_order_relaxed) & mask) != 0) {
                return true;
            }
        }
        return false;
    }

private:
    static constexpr u64 GranuleBits = 16; // 64 KiB granules
    static constexpr size_t NumWords = 8192; // 524,288 bits = 64 KiB
    static constexpr u64 NumBits = NumWords * 64;
    static constexpr u64 MaxMarkGranules = 65536;  // 4 GiB single image
    static constexpr u64 MaxQueryGranules = 4096;  // 256 MiB single unmap

    [[nodiscard]] static constexpr u64 HashBit(size_t as_id, u64 granule) noexcept {
        u64 h = (granule ^ (static_cast<u64>(as_id) * 0x9E3779B97F4A7C15ULL)) *
                0xBF58476D1CE4E5B9ULL;
        h ^= h >> 27;
        return h & (NumBits - 1);
    }

    std::unique_ptr<std::atomic<u64>[]> words;
    std::atomic<u64> generation{};
    std::atomic<bool> overflowed{};
};

} // namespace VideoCommon
