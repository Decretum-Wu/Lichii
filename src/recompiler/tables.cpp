// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>

#include "recompiler/program.h"

namespace Recompiler {
namespace {

template <typename T>
T Read(std::span<const u8> image, u64 offset) {
    T value{};
    if (offset <= image.size() && image.size() - offset >= sizeof(T)) {
        std::memcpy(&value, image.data() + offset, sizeof(T));
    }
    return value;
}

} // Anonymous namespace

void ReadTables(Module& module) {
    const auto image = module.image;
    const auto add = [&](u64 address) {
        if (address < image.size() && module.InText(static_cast<s64>(address))) {
            module.entries.push_back(static_cast<u32>(address));
        }
    };
    add(module.text_begin);
    const u64 header = Read<u32>(image, 4);
    if (Read<u32>(image, header) != 0x30444F4D) { // MOD0
        return;
    }
    std::array<u64, 64> tags{};
    const u64 dynamic = header + static_cast<s64>(Read<s32>(image, header + 4));
    for (u64 at = dynamic; at + 16 <= image.size(); at += 16) {
        const u64 tag = Read<u64>(image, at);
        if (tag == 0) {
            break;
        }
        if (tag < tags.size()) {
            tags[tag] = Read<u64>(image, at + 8);
        }
    }
    add(tags[12]); // DT_INIT, DT_FINI
    add(tags[13]);
    for (const auto& [table, size] : {std::pair{tags[7], tags[8]}, std::pair{tags[23], tags[2]}}) {
        for (u64 at = table; table != 0 && at + 24 <= table + size && at + 24 <= image.size(); at += 24) {
            if (Read<u32>(image, at + 8) == 1027) { // R_AARCH64_RELATIVE
                add(Read<u64>(image, at + 16));
            }
        }
    }
    const auto relative_word = [&](u64 at) { add(Read<u64>(image, at)); };
    for (u64 at = tags[36], where = 0; tags[36] != 0 && at + 8 <= tags[36] + tags[35]; at += 8) { // DT_RELR
        u64 bits = Read<u64>(image, at);
        if ((bits & 1) == 0) {
            relative_word(bits);
            where = bits + 8;
            continue;
        }
        for (u64 word = where; (bits >>= 1) != 0; word += 8) {
            if (bits & 1) {
                relative_word(word);
            }
        }
        where += 63 * 8;
    }
    const u64 symbols = tags[6];
    const u64 count = tags[4] != 0 ? Read<u32>(image, tags[4] + 4)
                                   : tags[5] > symbols ? (tags[5] - symbols) / 24 : 0;
    for (u64 i = 0; symbols != 0 && i < count && symbols + (i + 1) * 24 <= image.size(); ++i) {
        const u64 at = symbols + i * 24;
        if ((Read<u8>(image, at + 4) & 15) == 2 && Read<u16>(image, at + 6) != 0) {
            add(Read<u64>(image, at + 8));
        }
    }
    const u64 unwind = header + static_cast<s64>(Read<s32>(image, header + 16));
    if (Read<u32>(image, unwind) == 0x3B031B01) { // eh_frame_hdr: a sorted table of 4-byte distances
        const u32 functions = Read<u32>(image, unwind + 8);
        for (u64 i = 0; i < functions && unwind + 12 + (i + 1) * 8 <= image.size(); ++i) {
            const u64 address = unwind + static_cast<s64>(Read<s32>(image, unwind + 12 + i * 8));
            if (address < image.size() && module.InText(static_cast<s64>(address))) {
                module.functions.push_back(static_cast<u32>(address));
            }
        }
    }
    std::ranges::sort(module.functions);
}

} // namespace Recompiler
