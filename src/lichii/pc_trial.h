// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string_view>
#include "common/common_types.h"

namespace PcTrial {

enum class Stage { Global, PerGame, BeforeLoad };

[[nodiscard]] bool Check(Stage stage, std::string_view filename = {}, u64 title = 0);

} // namespace PcTrial
