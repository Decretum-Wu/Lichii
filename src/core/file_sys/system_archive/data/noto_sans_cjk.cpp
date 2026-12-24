// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/file_sys/system_archive/data/noto_sans_cjk.h"

#if defined(_MSC_VER) && !defined(__clang__)
#error "The built-in fonts are embedded with .incbin: build with clang-cl"
#endif

#if defined(__APPLE__)
#define FONT_SECTION ".section __TEXT,__const\n"
#elif defined(_WIN32)
#define FONT_SECTION ".section .rdata,\"dr\"\n"
#else
#define FONT_SECTION ".section .rodata\n"
#endif

// CMake defines the path and size of each file.
#define EMBED_FONT(symbol, path, size)                                                             \
    asm(FONT_SECTION ".balign 16\n"                                                                \
                     ".globl " #symbol "\n" #symbol ":\n"                                          \
                     ".incbin \"" path "\"\n"                                                      \
                     ".text\n");                                                                   \
    extern "C" const u8 symbol[size] asm(#symbol)

EMBED_FONT(lichii_noto_sans_jp, NOTO_SANS_JP_PATH, NOTO_SANS_JP_SIZE);
EMBED_FONT(lichii_noto_sans_sc, NOTO_SANS_SC_PATH, NOTO_SANS_SC_SIZE);
EMBED_FONT(lichii_noto_sans_tc, NOTO_SANS_TC_PATH, NOTO_SANS_TC_SIZE);
EMBED_FONT(lichii_noto_sans_kr, NOTO_SANS_KR_PATH, NOTO_SANS_KR_SIZE);

namespace FileSys::SystemArchive::SharedFontData {

std::span<const u8> NotoSansJP() {
    return lichii_noto_sans_jp;
}

std::span<const u8> NotoSansSC() {
    return lichii_noto_sans_sc;
}

std::span<const u8> NotoSansTC() {
    return lichii_noto_sans_tc;
}

std::span<const u8> NotoSansKR() {
    return lichii_noto_sans_kr;
}

} // namespace FileSys::SystemArchive::SharedFontData
