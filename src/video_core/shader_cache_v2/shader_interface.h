// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <span>
#include <vector>

#include "common/common_types.h"

/// Whether a shader an earlier build of Lichii finished can stand in for the one this build makes
/// of the same program, until the driver has compiled the new one. Both are compared as they are
/// used: what the shader declares to the host, and what it does with the values the host gives it.
namespace Shader {
struct Info;
}

namespace VideoCommon::ShaderCacheV2 {

/// A hash of what the host reads about a translated shader (bindings, where their handles are,
/// what it writes). Fields at their default are left out and the others hashed by name, so that a
/// build which added a field agrees with one that lacked it wherever the field isn't set.
/// Info::uses_cooperative_matrix is left out: the SPIR-V backend sets it, and the capabilities
/// tell it.
[[nodiscard]] u64 DescriptionHash(const Shader::Info& info);

/// What a SPIR-V module asks of the host
struct ShaderInterface {
    u32 version{};
    /// Entry point, execution modes, and every interface variable with its set, binding, location,
    /// built-in, and type down to image formats and the offsets of block members
    u64 declared{};
    /// Every instruction that takes a push constant, or a value computed from one
    u64 host_values{};
    std::vector<u32> capabilities; ///< Sorted
    std::vector<u64> extensions;   ///< Hashes, sorted
};

enum class FollowedValues {
    PushConstants,
    EveryInput, ///< Also what is read from buffers, images and stage inputs, for tests
};

/// Nothing for a module that is damaged or has a form the comparison doesn't follow, which can't
/// stand in for another one.
[[nodiscard]] std::optional<ShaderInterface> ReadShaderInterface(
    std::span<const u32> spirv, FollowedValues followed = FollowedValues::PushConstants);

/// Whether a module with the interface `older` works wherever the host expects one with `now`: the
/// same declarations and use of host values, and no feature `now` doesn't need.
[[nodiscard]] bool CanStandIn(const ShaderInterface& older, const ShaderInterface& now);

} // namespace VideoCommon::ShaderCacheV2
