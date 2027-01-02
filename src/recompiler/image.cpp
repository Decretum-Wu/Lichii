// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <charconv>
#include <cmath>
#include <cstring>

#include <fmt/format.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include "common/alignment.h"
#include "recompiler/image.h"

namespace Recompiler {
namespace {

struct FileHeader {
    std::array<u8, 16> ident;
    u16 type, machine;
    u32 version;
    u64 entry, program_offset, section_offset;
    u32 flags;
    u16 header_size, program_size, program_count, section_size, section_count, names;
};
struct Section {
    u32 name, type;
    u64 flags, address, offset, size;
    u32 link, info;
    u64 alignment, entry_size;
};
struct Symbol {
    u32 name;
    u8 info, other;
    u16 section;
    u64 value, size;
};
struct Relocation {
    u64 offset, info;
    s64 addend;
};
static_assert(sizeof(FileHeader) == 64 && sizeof(Section) == 64 && sizeof(Symbol) == 24 && sizeof(Relocation) == 24);

constexpr u32 TypeProgram = 1, TypeSymbols = 2, TypeRelocations = 4;
constexpr u64 FlagAllocate = 2, FlagExecute = 4;
constexpr u32 Absolute64 = 1, Relative32 = 2, Call32 = 4, Table32 = 9, TableCall32 = 41, TableMove32 = 42;

__attribute__((sysv_abi)) float RoundAway(float value) {
    return std::round(value);
}
__attribute__((sysv_abi)) double RoundAway64(double value) {
    return std::round(value);
}

struct Object {
    std::span<const u8> bytes;
    std::vector<Section> sections;
    std::vector<u64> places; ///< Of each section in the image, 0 for those not loaded
    std::span<const Symbol> symbols;
    const char* names{};
};

u8* Reserve(size_t size) {
#ifdef _WIN32
    return static_cast<u8*>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
    void* at = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return at == MAP_FAILED ? nullptr : static_cast<u8*>(at);
#endif
}

bool MakeExecutable(u8* memory, size_t text, size_t total) {
#ifdef _WIN32
    DWORD old{};
    return VirtualProtect(memory, text, PAGE_EXECUTE_READ, &old) &&
           (total == text || VirtualProtect(memory + text, total - text, PAGE_READONLY, &old));
#else
    return mprotect(memory, text, PROT_READ | PROT_EXEC) == 0 &&
           (total == text || mprotect(memory + text, total - text, PROT_READ) == 0);
#endif
}

} // Anonymous namespace

Image::Image(std::span<const std::span<const u8>> files, u64 guest_base) {
    std::vector<Object> objects;
    for (const auto file : files) {
        FileHeader header{};
        if (file.size() < sizeof(header)) {
            continue;
        }
        std::memcpy(&header, file.data(), sizeof(header));
        if (std::memcmp(header.ident.data(), "\177ELF", 4) != 0 || header.section_size != sizeof(Section) ||
            header.section_offset + u64{header.section_count} * sizeof(Section) > file.size()) {
            error = "not an object";
            return;
        }
        Object object;
        object.bytes = file;
        object.sections.resize(header.section_count);
        std::memcpy(object.sections.data(), file.data() + header.section_offset,
                    object.sections.size() * sizeof(Section));
        object.places.resize(object.sections.size());
        for (const Section& section : object.sections) {
            if (section.type != 8 && section.offset + section.size > file.size()) {
                error = "a section reaches past the object";
                return;
            }
            if (section.type == TypeSymbols) {
                object.symbols = {reinterpret_cast<const Symbol*>(file.data() + section.offset),
                                  section.size / sizeof(Symbol)};
                object.names = reinterpret_cast<const char*>(file.data() + object.sections.at(section.link).offset);
            }
        }
        objects.push_back(std::move(object));
    }

    // Code first, then what it reads, then the addresses it loads from a table
    constexpr size_t Page = 0x1000;
    size_t at = 0;
    for (const bool code : {true, false}) {
        for (Object& object : objects) {
            for (size_t i = 0; i < object.sections.size(); ++i) {
                const Section& section = object.sections[i];
                const bool loaded = section.type == TypeProgram && (section.flags & FlagAllocate) != 0 &&
                                    section.size != 0;
                if (loaded && ((section.flags & FlagExecute) != 0) == code) {
                    at = Common::AlignUp(at, std::max<u64>(section.alignment, 16));
                    object.places[i] = at + 1;
                    at += section.size;
                }
            }
        }
        at = Common::AlignUp(at, Page);
        if (code) {
            text_size = at;
        }
    }
    const size_t table_begin = at;
    std::unordered_map<std::string_view, u64> globals;
    std::unordered_map<std::string_view, u32> table;
    size_t uses = 0;
    for (const Object& object : objects) {
        for (const Symbol& symbol : object.symbols) {
            if ((symbol.info >> 4) != 0 && symbol.section == 0) {
                table.emplace(object.names + symbol.name, static_cast<u32>(table.size()));
            }
        }
        ++uses;
    }
    if (uses == 0) {
        return;
    }
    total_size = Common::AlignUp(table_begin + table.size() * 8 + 8, Page);
    memory = Reserve(total_size);
    if (!memory) {
        error = "no memory for the code";
        return;
    }
    const u64 base = reinterpret_cast<u64>(memory);
    for (const Object& object : objects) {
        for (size_t i = 0; i < object.sections.size(); ++i) {
            if (object.places[i] != 0) {
                std::memcpy(memory + object.places[i] - 1, object.bytes.data() + object.sections[i].offset,
                            object.sections[i].size);
            }
        }
        for (const Symbol& symbol : object.symbols) {
            if ((symbol.info >> 4) == 0 || symbol.section == 0 || symbol.section >= object.places.size() ||
                object.places[symbol.section] == 0) {
                continue;
            }
            const std::string_view name = object.names + symbol.name;
            const u64 place = base + object.places[symbol.section] - 1 + symbol.value;
            globals.emplace(name, place);
            u32 offset{};
            if (name.starts_with("f_") &&
                std::from_chars(name.data() + 2, name.data() + name.size(), offset, 16).ec == std::errc{}) {
                functions.emplace(offset, reinterpret_cast<Code>(place));
            }
        }
    }
    globals.emplace("guest_base", guest_base);
    globals.emplace("roundf", reinterpret_cast<u64>(&RoundAway));
    globals.emplace("round", reinterpret_cast<u64>(&RoundAway64));
    for (const auto& [name, index] : table) {
        if (const auto it = globals.find(name); it != globals.end()) {
            std::memcpy(memory + table_begin + index * 8, &it->second, 8);
        }
    }
    for (const Object& object : objects) {
        for (const Section& section : object.sections) {
            if (section.type != TypeRelocations || section.info >= object.places.size() ||
                object.places[section.info] == 0) {
                continue;
            }
            const std::span relocations{reinterpret_cast<const Relocation*>(object.bytes.data() + section.offset),
                                        section.size / sizeof(Relocation)};
            for (const Relocation& relocation : relocations) {
                const Symbol& symbol = object.symbols[relocation.info >> 32];
                const u32 kind = static_cast<u32>(relocation.info);
                const std::string_view name = object.names + symbol.name;
                u8* const to = memory + object.places[section.info] - 1 + relocation.offset;
                const u64 from = reinterpret_cast<u64>(to);
                u64 value{};
                if (kind == Table32 || kind == TableCall32 || kind == TableMove32) {
                    const auto slot = table.find(name);
                    if (slot == table.end()) {
                        error = fmt::format("no table entry for {}", name);
                        return;
                    }
                    value = base + table_begin + slot->second * 8;
                } else if (symbol.section != 0) {
                    value = base + object.places[symbol.section] - 1 + symbol.value;
                } else if (const auto it = globals.find(name); it != globals.end()) {
                    value = it->second;
                } else {
                    error = fmt::format("{} is missing", name);
                    return;
                }
                value += static_cast<u64>(relocation.addend);
                if (kind == Absolute64) {
                    std::memcpy(to, &value, 8);
                    continue;
                }
                const s64 distance = static_cast<s64>(value - from);
                if (distance != static_cast<s32>(distance) ||
                    (kind != Relative32 && kind != Call32 && kind != Table32 && kind != TableCall32 &&
                     kind != TableMove32)) {
                    error = fmt::format("relocation {} of {} doesn't fit", kind, name);
                    return;
                }
                const s32 near = static_cast<s32>(distance);
                std::memcpy(to, &near, 4);
            }
        }
    }
    if (!MakeExecutable(memory, text_size, total_size)) {
        error = "the code can't be made executable";
    }
}

Image::~Image() {
    if (memory) {
#ifdef _WIN32
        VirtualFree(memory, 0, MEM_RELEASE);
#else
        munmap(memory, total_size);
#endif
    }
}

Code Image::Find(u32 offset) const {
    const auto it = functions.find(offset);
    return it == functions.end() ? nullptr : it->second;
}

} // namespace Recompiler
