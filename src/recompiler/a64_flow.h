// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"

namespace Recompiler {

/// How an A64 instruction goes on, and where to. Everything else is decoded by Dynarmic.
struct Flow {
    enum class Kind : u8 {
        Next,       ///< The next instruction
        Jump,       ///< B
        Condition,  ///< B.cond
        Zero,       ///< CBZ, CBNZ
        Bit,        ///< TBZ, TBNZ
        Call,       ///< BL
        CallReg,    ///< BLR
        JumpReg,    ///< BR
        Return,     ///< RET
        System,     ///< SVC
        Trap,       ///< BRK, HLT, UDF, and words that are no instruction this recompiler takes
    };

    Kind kind{Kind::Next};
    u8 reg{};
    s64 offset{}; ///< Of the target, from the instruction

    bool HasTarget() const {
        return kind == Kind::Jump || kind == Kind::Condition || kind == Kind::Zero ||
               kind == Kind::Bit || kind == Kind::Call;
    }
    bool FallsThrough() const {
        return kind != Kind::Jump && kind != Kind::JumpReg && kind != Kind::Return &&
               kind != Kind::Trap;
    }
    bool EndsBlock() const {
        return kind != Kind::Next && kind != Kind::Call && kind != Kind::CallReg &&
               kind != Kind::System;
    }
};

constexpr s64 SignExtend(u64 value, unsigned bits) {
    return static_cast<s64>(value << (64 - bits)) >> (64 - bits);
}

constexpr Flow DecodeFlow(u32 word) {
    using Kind = Flow::Kind;
    const u8 rn = (word >> 5) & 31;
    if ((word & 0x7C000000) == 0x14000000) {
        return {word >> 31 ? Kind::Call : Kind::Jump, 0, SignExtend(word & 0x3FFFFFF, 26) * 4};
    }
    if ((word & 0xFF000010) == 0x54000000) {
        const bool always = (word & 0xE) == 0xE;
        return {always ? Kind::Jump : Kind::Condition, 0, SignExtend((word >> 5) & 0x7FFFF, 19) * 4};
    }
    if ((word & 0x7E000000) == 0x34000000) {
        return {Kind::Zero, static_cast<u8>(word & 31), SignExtend((word >> 5) & 0x7FFFF, 19) * 4};
    }
    if ((word & 0x7E000000) == 0x36000000) {
        return {Kind::Bit, static_cast<u8>(word & 31), SignExtend((word >> 5) & 0x3FFF, 14) * 4};
    }
    // Lichii ignores pointer authentication, so the authenticated forms are the plain ones.
    if ((word & 0xFFFFFC1F) == 0xD61F0000 || (word & 0xFFFFF81F) == 0xD61F081F ||
        (word & 0xFFFFF800) == 0xD71F0800) {
        return {Kind::JumpReg, rn};
    }
    if ((word & 0xFFFFFC1F) == 0xD63F0000 || (word & 0xFFFFF81F) == 0xD63F081F ||
        (word & 0xFFFFF800) == 0xD73F0800) {
        return {Kind::CallReg, rn};
    }
    if ((word & 0xFFFFFC1F) == 0xD65F0000) {
        return {Kind::Return, rn};
    }
    if (word == 0xD65F0BFF || word == 0xD65F0FFF) {
        return {Kind::Return, 30};
    }
    if ((word & 0xFFE0001F) == 0xD4000001) {
        return {Kind::System};
    }
    if ((word & 0xFF000000) == 0xD4000000 || (word >> 16) == 0) {
        return {Kind::Trap};
    }
    return {};
}

constexpr bool IsAdrp(u32 word) {
    return (word & 0x9F000000) == 0x90000000;
}

constexpr bool IsAdr(u32 word) {
    return (word & 0x9F000000) == 0x10000000;
}

/// What an ADR or ADRP at `pc` gives, for any base of `pc` that is a multiple of a page.
constexpr s64 AdrTarget(u32 word, s64 pc) {
    const s64 immediate = SignExtend(((word >> 5) & 0x7FFFF) << 2 | ((word >> 29) & 3), 21);
    return IsAdrp(word) ? (pc & ~s64{0xFFF}) + immediate * 4096 : pc + immediate;
}

/// LDR (literal), LDRSW (literal) and PRFM (literal)
constexpr bool IsLoadLiteral(u32 word) {
    return (word & 0x3B000000) == 0x18000000;
}

/// ADD (immediate), 64 bits, no flags, not shifted
constexpr bool IsAddLow(u32 word) {
    return (word & 0xFFC00000) == 0x91000000;
}

/// A load or store with an unsigned scaled offset
constexpr bool IsMemoryLow(u32 word) {
    return (word & 0x3B000000) == 0x39000000;
}

/// The bytes one step of a scaled offset covers
constexpr unsigned MemoryScale(u32 word) {
    const bool quad = (word & 0x04800000) == 0x04800000 && (word >> 30) == 0;
    return quad ? 16 : 1u << (word >> 30);
}

} // namespace Recompiler
