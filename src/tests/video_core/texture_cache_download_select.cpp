// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/texture_cache/texture_cache_base.h"

namespace {

using VideoCommon::DownloadRange;
using VideoCommon::SupersedesDownload;

constexpr DownloadRange Range(DAddr addr, u64 size, u64 tick) {
    return DownloadRange{.cpu_addr = addr, .size = size, .tick = tick};
}

TEST_CASE("A re-sized image covers the older size's download", "[video_core][texture_cache][download]") {
    // MP4's Switch 2 Edition depth target: same address, a few pixels larger every frame.
    const DownloadRange older = Range(0x1000, 1024, 10);
    const DownloadRange newer = Range(0x1000, 1088, 11);
    CHECK(SupersedesDownload(newer, older));
    CHECK_FALSE(SupersedesDownload(older, newer));
}

TEST_CASE("The older image never covers the newer one's download", "[video_core][texture_cache][download]") {
    const DownloadRange older = Range(0x1000, 2048, 7);
    const DownloadRange newer = Range(0x1000, 1024, 8);
    CHECK_FALSE(SupersedesDownload(older, newer));
}

TEST_CASE("A partial cover leaves both downloads", "[video_core][texture_cache][download]") {
    const DownloadRange older = Range(0x1000, 1024, 10);
    const DownloadRange overlapping = Range(0x1200, 1024, 11);
    CHECK_FALSE(SupersedesDownload(overlapping, older));
    CHECK_FALSE(SupersedesDownload(older, overlapping));
}

TEST_CASE("One range is never superseded, whatever the tick", "[video_core][texture_cache][download]") {
    // Two registrations of one range hold different formats (a depth and a colour alias), so only
    // one of them can write the bytes a read wants: both are kept.
    CHECK_FALSE(SupersedesDownload(Range(0x1000, 1024, 11), Range(0x1000, 1024, 10)));
    CHECK_FALSE(SupersedesDownload(Range(0x1000, 1024, 10), Range(0x1000, 1024, 11)));
    CHECK_FALSE(SupersedesDownload(Range(0x1000, 1024, 10), Range(0x1000, 1024, 10)));
}

TEST_CASE("At one tick only the larger image covers", "[video_core][texture_cache][download]") {
    const DownloadRange smaller = Range(0x1000, 1024, 10);
    const DownloadRange larger = Range(0x1000, 2048, 10);
    CHECK(SupersedesDownload(larger, smaller));
    CHECK_FALSE(SupersedesDownload(smaller, larger));
}

TEST_CASE("Disjoint images leave both downloads", "[video_core][texture_cache][download]") {
    const DownloadRange first = Range(0x1000, 1024, 10);
    const DownloadRange second = Range(0x2000, 1024, 11);
    CHECK_FALSE(SupersedesDownload(second, first));
    CHECK_FALSE(SupersedesDownload(first, second));
}

TEST_CASE("A larger image from elsewhere still covers the range", "[video_core][texture_cache][download]") {
    // Coverage is judged in guest bytes, not by equal start addresses: an image mapped from a lower
    // address that spans the older one writes every byte that copy would write.
    const DownloadRange older = Range(0x1000, 1024, 10);
    const DownloadRange elsewhere = Range(0x0800, 4096, 11);
    CHECK(SupersedesDownload(elsewhere, older));
    CHECK_FALSE(SupersedesDownload(older, elsewhere));
}

} // Anonymous namespace
