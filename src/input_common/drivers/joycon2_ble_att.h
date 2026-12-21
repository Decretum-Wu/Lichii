// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <span>
#include <string>
#include <string_view>

#include <poll.h>

#include "common/common_types.h"

namespace InputCommon {

class JoyCon2Att {
public:
    JoyCon2Att() = default;
    ~JoyCon2Att();
    JoyCon2Att(const JoyCon2Att&) = delete;
    JoyCon2Att& operator=(const JoyCon2Att&) = delete;

    enum class Stage {
        Waiting,
        Connecting,
        Mtu,
        Primary,
        Characteristics,
        ReplyDescriptor,
        InputDescriptor,
        EnableReplies,
        EnableInput,
        Ready,
    };

    enum class Event { None, Connected, Input, Reply };

    void Open(std::string_view local, std::string_view remote, std::string_view address_type);
    pollfd PollFd() const;
    Event Update(short events);
    bool WriteCommand(std::span<const u8> payload);

    Stage CurrentStage() const {
        return stage;
    }
    const char* StageName() const;
    const std::string& Error() const {
        return error;
    }
    std::span<const u8> Payload() const {
        return payload;
    }

private:
    using Clock = std::chrono::steady_clock;

    struct Notifier {
        u16 value{};
        u16 end{};
        u16 cccd{};
    };

    void SocketError(int code);
    bool Send(std::span<const u8> data);
    void Request(Stage next, u16 first, u16 last);
    void Enable(Stage next, u16 cccd);
    void ParseServices(std::span<const u8> packet);
    void ParseCharacteristics(std::span<const u8> packet);
    void FinishCharacteristics();
    void ParseDescriptors(std::span<const u8> packet);
    Event Receive(std::span<const u8> packet);

    static constexpr u16 MaxMtu = 512;
    int fd{-1};
    Stage stage{Stage::Waiting};
    Clock::time_point deadline{};
    std::string error;
    std::array<u8, MaxMtu> buffer{};
    std::span<const u8> payload;
    u16 mtu{23};
    u16 first_handle{};
    u16 last_handle{};
    u16 command{};
    Notifier input;
    Notifier reply;
};

} // namespace InputCommon
