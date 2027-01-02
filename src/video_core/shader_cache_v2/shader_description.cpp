// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <bitset>
#include <optional>
#include <ranges>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include <boost/pfr/core.hpp>
#include <boost/pfr/core_name.hpp>
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include "shader_recompiler/shader_info.h"
#include "video_core/shader_cache_v2/cache_format.h"
#include "video_core/shader_cache_v2/shader_interface.h"

namespace VideoCommon::ShaderCacheV2 {
namespace {

using Words = std::vector<u64>;

template <typename T>
struct IsBitset : std::false_type {};
template <size_t Size>
struct IsBitset<std::bitset<Size>> : std::true_type {};

template <typename T>
struct IsOptional : std::false_type {};
template <typename T>
struct IsOptional<std::optional<T>> : std::true_type {};

template <typename T>
struct IsPair : std::false_type {};
template <typename A, typename B>
struct IsPair<std::pair<A, B>> : std::true_type {};

u64 HashName(std::string_view name) {
    return Hash64({reinterpret_cast<const u8*>(name.data()), name.size()});
}

template <typename T>
void Add(Words& words, const T& value) {
    if constexpr (std::is_enum_v<T>) {
        words.push_back(static_cast<u64>(static_cast<std::underlying_type_t<T>>(value)));
    } else if constexpr (std::is_integral_v<T>) {
        words.push_back(static_cast<u64>(value));
    } else if constexpr (IsBitset<T>::value) {
        for (size_t bit = 0; bit < value.size(); ++bit) {
            if (value[bit]) {
                words.push_back(bit);
            }
        }
        words.push_back(~u64{});
    } else if constexpr (IsOptional<T>::value) {
        words.push_back(value.has_value());
        if (value) {
            Add(words, *value);
        }
    } else if constexpr (IsPair<T>::value) {
        Add(words, value.first);
        Add(words, value.second);
    } else if constexpr (std::ranges::range<T>) {
        words.push_back(static_cast<u64>(std::ranges::distance(value)));
        for (const auto& element : value) {
            Add(words, element);
        }
    } else {
        static_assert(std::is_aggregate_v<T>, "No hash for a field of this type");
        static const T defaults{};
        constexpr auto names = boost::pfr::names_as_array<T>();
        boost::pfr::for_each_field(
            value, [&]<typename Field, size_t Index>(const Field& field,
                                                     std::integral_constant<size_t, Index>) {
                if (field == boost::pfr::get<Index>(defaults) ||
                    (std::is_same_v<T, Shader::Info> &&
                     names[Index] == std::string_view{"uses_cooperative_matrix"})) {
                    return;
                }
                static const u64 name = HashName(names[Index]);
                words.push_back(name);
                Add(words, field);
            });
        words.push_back(~u64{});
    }
}

} // Anonymous namespace

u64 DescriptionHash(const Shader::Info& info) {
    Words words;
    words.reserve(256);
    Add(words, info);
    return Hash64({reinterpret_cast<const u8*>(words.data()), words.size() * sizeof(u64)});
}

} // namespace VideoCommon::ShaderCacheV2
