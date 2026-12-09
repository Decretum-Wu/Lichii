// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/hle/service/kernel_helpers.h"
#include "hid_core/hidbus/ringcon.h"
#include "tests/core/system_test_context.h"

// RingController::SetCommand copies a SaveCalData struct out of the command buffer. A short
// buffer must be rejected before the copy, not read past.

TEST_CASE("HID ringcon rejects a short SaveCalData command", "[core]") {
    ScopedSystemTestContext environment;
    Core::System system{};
    Service::KernelHelpers::ServiceContext service_context{system, "ringcon-test"};
    Service::HID::RingController ring{system, service_context};

    // SaveCalData command id followed by too little data for the struct.
    std::vector<u8> short_command(8, 0);
    const u32 command_id{0x10011A04};
    std::memcpy(short_command.data(), &command_id, sizeof(command_id));

    REQUIRE_FALSE(ring.SetCommand(short_command));
}
