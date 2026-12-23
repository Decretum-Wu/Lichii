// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include <memory>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/am/applet.h"
#include "core/hle/service/am/applet_data_broker.h"
#include "core/hle/service/am/frontend/applet_web_browser_types.h"
#include "core/hle/service/am/frontend/applets.h"
#include "core/hle/service/am/service/storage.h"
#include "tests/core/system_test_context.h"

// Kirby and the Forgotten Land - Nintendo Switch 2 Edition shows its agreement with this applet, and
// its SDK aborts with 2162-0001 when the reply is not a WebCommonReturnValue.
TEST_CASE("The Switch 2 web applet replies with a web result", "[core][am][applets]") {
    using namespace Service::AM;
    using namespace Service::AM::Frontend;

    ScopedSystemTestContext environment;
    const bool previous_disable = Settings::values.disable_web_applet.GetValue();
    Settings::values.disable_web_applet.SetValue(true);
    SCOPE_EXIT {
        Settings::values.disable_web_applet.SetValue(previous_disable);
    };

    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    FrontendAppletHolder holder{system};
    holder.SetDefaultAppletsIfMissing();

    const auto applet =
        std::make_shared<Applet>(system, std::make_unique<Service::Process>(system), false);
    const auto broker = std::make_shared<AppletDataBroker>(system);
    applet->caller_applet_broker = broker;

    const auto frontend = holder.GetApplet(applet, static_cast<AppletId>(0x1000032),
                                           LibraryAppletMode::AllForeground);
    REQUIRE(frontend != nullptr);

    const auto push = [&](const auto& value, std::size_t size) {
        std::vector<u8> data(size);
        std::memcpy(data.data(), &value, sizeof(value));
        broker->GetInData().Push(kernel, std::make_shared<IStorage>(system, std::move(data)));
    };
    push(CommonArguments{}, sizeof(CommonArguments));
    WebArgHeader header{};
    header.shim_kind = ShimKind::Offline;
    push(header, 0x2000);

    frontend->Initialize();
    frontend->Execute();

    std::shared_ptr<IStorage> reply;
    REQUIRE(broker->GetOutData().Pop(kernel, &reply).IsSuccess());
    const auto data = reply->GetData();
    REQUIRE(data.size() == sizeof(WebCommonReturnValue));
    WebCommonReturnValue result;
    std::memcpy(&result, data.data(), sizeof(result));
    CHECK(result.exit_reason == WebExitReason::EndButtonPressed);
    CHECK(result.last_url_size == 0);
    CHECK(broker->GetOutData().Pop(kernel, &reply).IsError());
    CHECK(applet->is_completed);
}
