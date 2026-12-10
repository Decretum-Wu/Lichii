// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "video_core/nx2.h"

namespace {

constexpr u64 BlockSize = 4ULL << 20;
constexpr u64 TileSize = Tegra::Nx2SparseTileSize;

// A GPU-only pool the game backs with its own memory tile by tile (nx2:gpu 214 then 216).
constexpr u64 GpuOnlyPool = 0x8a00'0000'0000ULL;
constexpr u64 GpuOnlyPoolSize = BlockSize * 4;

} // namespace

TEST_CASE("A GPU-only pool the game tiles reports the tiles it maps as its data", "[nx2_sparse]") {
    SCOPE_EXIT { Tegra::Nx2SparseRegionDestroyed(GpuOnlyPool); };

    // Before 216 the pool is not a sparse region: the texture cache backs a whole image over it
    // from guest memory, which a lazily backed pool does not have (it reads zero).
    REQUIRE_FALSE(Tegra::Nx2InSparseRegion(GpuOnlyPool, GpuOnlyPoolSize));
    REQUIRE(Tegra::Nx2SparseDataRanges(GpuOnlyPool, GpuOnlyPoolSize).empty());

    // StartTiles registers the pool when the game first maps its own memory into it.
    Tegra::Nx2SparseRegionTiled(GpuOnlyPool, GpuOnlyPoolSize, BlockSize);
    REQUIRE(Tegra::Nx2InSparseRegion(GpuOnlyPool, GpuOnlyPoolSize));
    // Registered, nothing mapped yet: no part of it holds data.
    REQUIRE(Tegra::Nx2SparseDataRanges(GpuOnlyPool, GpuOnlyPoolSize).empty());

    // The game maps its own memory over two tiles and leaves the next one alone.
    Tegra::Nx2SparseTilesMapped(GpuOnlyPool, TileSize * 2, TileSize * 2, true);
    const auto ranges = Tegra::Nx2SparseDataRanges(GpuOnlyPool, GpuOnlyPoolSize);
    REQUIRE(ranges.size() == 1);
    REQUIRE(ranges[0].first == TileSize * 2);
    REQUIRE(ranges[0].second == TileSize * 2);

    // An unmap takes them out again, as the console drops writes outside the game's tiles.
    Tegra::Nx2SparseTilesMapped(GpuOnlyPool, TileSize * 2, TileSize, false);
    const auto after = Tegra::Nx2SparseDataRanges(GpuOnlyPool, GpuOnlyPoolSize);
    REQUIRE(after.size() == 1);
    REQUIRE(after[0].first == TileSize * 3);
    REQUIRE(after[0].second == TileSize);
}

TEST_CASE("Registering a pool for its tiles keeps what a sparse region already knows",
          "[nx2_sparse]") {
    SCOPE_EXIT { Tegra::Nx2SparseRegionDestroyed(GpuOnlyPool + 0x1000'0000'0000ULL); };
    constexpr u64 SparsePool = GpuOnlyPool + 0x1000'0000'0000ULL;

    // A pool created with the sparse flag is registered as the GPU writes it.
    Tegra::Nx2SparseRegionCreated(SparsePool, GpuOnlyPoolSize, BlockSize);
    Tegra::Nx2SparseBlockWritten(SparsePool, 1);
    REQUIRE_FALSE(Tegra::Nx2SparseBlockIsWritten(SparsePool, 0));

    // The game maps its own memory there later: the blocks it wrote first stay known.
    Tegra::Nx2SparseRegionTiled(SparsePool, GpuOnlyPoolSize, BlockSize);
    REQUIRE_FALSE(Tegra::Nx2SparseBlockIsWritten(SparsePool, 0));
    REQUIRE(Tegra::Nx2SparseBlockIsWritten(SparsePool, 1));
    // Its tiles, not its blocks, hold the data from then on.
    Tegra::Nx2SparseTilesMapped(SparsePool, 0, TileSize, true);
    const auto ranges = Tegra::Nx2SparseDataRanges(SparsePool, GpuOnlyPoolSize);
    REQUIRE(ranges.size() == 1);
    REQUIRE(ranges[0].first == 0);
    REQUIRE(ranges[0].second == TileSize);
}
