// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/os/multi_wait.h"
#include "core/hle/service/os/multi_wait_holder.h"
#include "tests/core/system_test_context.h"

TEST_CASE("MultiWait waits on at most the kernel argument handle count", "[core][os]") {
    ScopedSystemTestContext environment;
    Core::System system;

    Service::MultiWait multi_wait;
    std::vector<Kernel::KEvent*> events;
    std::vector<std::unique_ptr<Service::MultiWaitHolder>> holders;

    // One more than the kernel wait's ArgumentHandleCountMax of 64.
    constexpr int NumHolders = 70;
    for (int i = 0; i < NumHolders; i++) {
        auto* event = Kernel::KEvent::Create(system.Kernel());
        event->Initialize(system.Kernel(), nullptr);
        Kernel::KEvent::Register(system.Kernel(), event);
        events.push_back(event);
        auto holder = std::make_unique<Service::MultiWaitHolder>(
            std::addressof(event->GetReadableEvent()));
        holder->LinkToMultiWait(&multi_wait);
        holders.push_back(std::move(holder));
    }

    // Nothing signaled: the wait comes back empty without overrunning the
    // fixed 64-entry staging arrays.
    CHECK(multi_wait.TryWaitAny(system.Kernel()) == nullptr);

    // A holder inside the first 64 is still found.
    events.front()->GetReadableEvent().Signal(system.Kernel());
    CHECK(multi_wait.TryWaitAny(system.Kernel()) == holders.front().get());
    events.front()->GetReadableEvent().Clear(system.Kernel());

    for (auto& holder : holders) {
        holder->UnlinkFromMultiWait();
    }
}
