// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "common/common_funcs.h"
#include "common/scope_exit.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/service/friend/friend.h"
#include "core/hle/service/friend/friend_interface.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/service.h"
#include "tests/audio_core/sysmix_test_context.h"
#include "tests/core/lobby_test_context.h"

#ifdef SendMessage
#undef SendMessage
#endif

namespace {

using Words = std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH>;

void WithFriendService(SysmixTests::Context& context, const auto& check) {
    auto& kernel = context.system.Kernel();
    auto& handles = context.process->GetHandleTable();
    REQUIRE(handles.Initialize(kernel, 16).IsSuccess());
    SCOPE_EXIT {
        handles.Finalize(kernel);
    };
    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(context.system, &client, &*context.process)
                .IsSuccess());
    SCOPE_EXIT {
        context.process->UnregisterThread(kernel, &client);
        context.process->Close(kernel);
        kernel.UnregisterKernelObject(&client);
    };

    Service::ServerManager server{context.system};
    server.SkipLoop();
    const auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);
    auto friends = std::make_shared<Service::Friend::Friend>(
        std::make_shared<Service::Friend::Module>(), context.system, "friend:u");
    manager->SetSessionHandler(std::shared_ptr<Service::ServiceFrameworkBase>{friends});
    manager->ConvertToDomain();

    const auto call = [&](u32 command, std::span<const u32> raw, const auto& invoke, u32 input = 0,
                          u32 output = 0) {
        Words words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.data_size.Assign(12 + static_cast<u32>(raw.size()));
        const u32 offset = output ? 8 : 4;
        if (output) {
            header.num_buf_a_descriptors.Assign(1);
            header.num_buf_b_descriptors.Assign(1);
            words[2] = input;
            words[3] = SysmixTests::Context::Base;
            words[5] = output;
            words[6] = SysmixTests::Context::Base + 0x100;
        }
        std::memcpy(words.data(), &header, sizeof(header));
        IPC::DomainMessageHeader domain{};
        domain.command.Assign(IPC::DomainMessageHeader::CommandType::SendMessage);
        domain.size.Assign(16 + static_cast<u32>(raw.size() * sizeof(u32)));
        domain.object_id = command == 0 ? 1 : 2;
        std::memcpy(words.data() + offset, &domain, sizeof(domain));
        words[offset + 4] = Common::MakeMagic('S', 'F', 'C', 'I');
        words[offset + 6] = command;
        std::copy(raw.begin(), raw.end(), words.begin() + offset + 8);

        Service::HLERequestContext request{kernel, context.Memory(), nullptr, &client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        invoke(request);
        REQUIRE(request.WriteToOutgoingCommandBuffer().IsSuccess());
        Words reply{};
        std::copy_n(request.CommandBuffer(), reply.size(), reply.begin());
        REQUIRE(reply[8] == Common::MakeMagic('S', 'F', 'C', 'O'));
        REQUIRE(reply[10] == ResultSuccess.raw);
        return reply;
    };
    call(0, {}, [&](Service::HLERequestContext& request) { friends->CreateFriendService(request); });
    REQUIRE(manager->DomainHandlerCount() == 2);
    const auto service =
        std::static_pointer_cast<Service::ServiceFrameworkBase>(manager->DomainHandler(1).lock());
    check(call, service);
}

} // namespace

// Worms W.M.D aborted in nnSdk's CMIF domain client on command 11000's reply until it carried the
// Url and declared a size that fits the message buffer (#3327).
TEST_CASE("friend GetProfileImageUrl answers with a sized Url", "[core][friend]") {
    SysmixTests::Context context;
    WithFriendService(context, [&](const auto& call, const auto& service) {
        constexpr std::size_t UrlWords = 0xA0 / sizeof(u32);
        const auto image_url = [&](u32 command, std::string_view url, s32 image_size) {
            std::array<u32, UrlWords + 1> raw{};
            std::memcpy(raw.data(), url.data(), url.size());
            raw[UrlWords] = static_cast<u32>(image_size);
            const Words reply = call(command, raw, [&](Service::HLERequestContext& request) {
                service->InvokeRequest(request);
            });
            IPC::CommandHeader header{};
            std::memcpy(&header, reply.data(), sizeof(header));
            // Padding, domain header, CMIF header and the Url, within the message buffer.
            REQUIRE(header.data_size == 12 + UrlWords);
            std::array<char, 0xA0> out{};
            std::memcpy(out.data(), reply.data() + 12, out.size());
            CHECK(out.back() == '\0');
            return std::string{out.data()};
        };

        const std::string profile =
            "https://cdn-image-e0d67c509fb203858ebcb2fe3f88c2aa.baas.nintendo.com/1/"
            "fr_0123456789abcdef?pid=42";
        CHECK(image_url(11000, profile, 128) == profile + "&size=128");
        CHECK(image_url(11001, profile, 64) == profile + "&size=64");
        CHECK(image_url(11000, "https://example.com/1/a", 256) ==
              "https://example.com/1/a?size=256");
        CHECK(image_url(11000, "", 256).empty());
        const std::string full(0x9A, 'a');
        CHECK(image_url(11000, full, 256) == full);
    });
}

TEST_CASE("Lobby friend IPC returns only the temporary ID, name, presence and local image",
          "[core][friend][lobby]") {
    LobbyTestContext lobby;
    const auto roster = lobby.Start();
    const auto id = roster.peers.front().id;
    const std::string prefix(30, 'a');
    Network::GetRoomMember().lock()->SetLobbyNames({{"Guest", prefix + "猫"}});
    SysmixTests::Context context;
    auto& kernel = context.system.Kernel();
    Kernel::Svc::CreateProcessParameter params{};
    params.program_id = lobby.game.id;
    REQUIRE(context.process->Initialize(kernel, params, kernel.GetSystemResourceLimit(), false)
                .IsSuccess());
    kernel.SetApplicationProcess(&*context.process);
    SCOPE_EXIT {
        kernel.SetApplicationProcess(nullptr);
        kernel.GetSystemResourceLimit()->Close(kernel);
    };
    WithFriendService(context, [&](const auto& call, const auto& service) {
        auto* out = context.backing + 0x100;
        const auto query = [&](u32 command, u32 output, u32 input = 0) {
            std::fill_n(out, output, u8{0xa5});
            const std::array<u32, 10> raw{};
            return call(
                command, raw, [&](auto& request) { service->InvokeRequest(request); }, input,
                output);
        };
        const auto read_id = [&](size_t offset) {
            u64 value{};
            std::memcpy(&value, out + offset, sizeof(value));
            return value;
        };
        REQUIRE(query(10100, 16)[12] == 1);
        CHECK(read_id(0) == id);
        REQUIRE(query(10101, 0x200)[12] == 1);
        CHECK(read_id(0x10) == id);
        CHECK(std::string_view(reinterpret_cast<char*>(out + 0x18), 30) == prefix);
        CHECK(out[0x18 + 30] == 0);
        CHECK(read_id(0x40) == lobby.game.id);
        CHECK(out[0x58] == 2);
        CHECK(out[0x5c] == 1);
        const std::array<u64, 3> ids{id, roster.self.id, 0};
        std::memcpy(context.backing, ids.data(), sizeof(ids));
        REQUIRE(query(10500, 0x300, sizeof(ids))[12] == 2);
        CHECK(read_id(0) == id);
        CHECK(read_id(0x100) == roster.self.id);
        CHECK(out[0x30] == 0);
        CHECK(out[0xd0] == 1);
        CHECK(out[0x2d0] == 0);
        for (const u32 command : {10110, 10111}) {
            const auto size = query(command, 0x1000)[12];
            REQUIRE(size > 4);
            REQUIRE(size <= 0x1000);
            CHECK(out[0] == 0xff);
            CHECK(out[1] == 0xd8);
            CHECK(out[size - 1] == 0xd9);
        }
        for (const u32 command : {20600, 20601}) {
            query(command, 0xe0);
            CHECK(out[0xdf] == 0);
        }
        Network::GetRoomMember().lock()->Leave();
        CHECK(query(10100, 16)[12] == 0);
        CHECK(query(10500, 0x300, sizeof(ids))[12] == 0);
    });
}
