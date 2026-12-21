// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace InputCommon {

enum class WinRtConnectionPhase {
    Connecting,
    NotifyingConnected,
    Connected,
    Retired,
};

enum class WinRtNotification {
    None,
    ConnectFailed,
    Disconnected,
};

struct WinRtDisconnectResult {
    bool retired{false};
    WinRtNotification notification{WinRtNotification::None};
};

/// Single-owner lifecycle state for one active WinRT BLE connection entry.
/// Every transition runs while holding the transport's active-connection mutex so
/// retirement ownership and callback delivery are decided atomically.
class WinRtConnectionLifecycle {
public:
    /// Explicit cancellation (Disconnect() or transport destruction).
    /// Always retires silently so racing worker failures or status callbacks stay silent.
    bool ExplicitCancel() {
        if (phase == WinRtConnectionPhase::Retired) {
            return false;
        }
        phase = WinRtConnectionPhase::Retired;
        deferred_disconnect = false;
        return true;
    }

    /// Connect worker hit an error, early stop, or post-subscription link drop.
    /// Reports ConnectFailed iff this call owns retirement from Connecting.
    WinRtNotification WorkerFail() {
        if (phase != WinRtConnectionPhase::Connecting) {
            return WinRtNotification::None;
        }
        phase = WinRtConnectionPhase::Retired;
        deferred_disconnect = false;
        return WinRtNotification::ConnectFailed;
    }

    /// Connect worker finished GATT setup and is about to invoke on_connected outside the lock.
    bool BeginConnectedNotification() {
        if (phase != WinRtConnectionPhase::Connecting) {
            return false;
        }
        phase = WinRtConnectionPhase::NotifyingConnected;
        return true;
    }

    /// Connect worker returned from on_connected.
    /// Advances to Connected unless a remote disconnect arrived during on_connected, in which case
    /// emits Disconnected strictly after on_connected unless the transport is destroying or the
    /// handle has already been replaced by a newer connection.
    WinRtNotification FinishConnectedNotification(bool suppress_deferred) {
        if (phase == WinRtConnectionPhase::NotifyingConnected) {
            phase = WinRtConnectionPhase::Connected;
            return WinRtNotification::None;
        }
        if (deferred_disconnect) {
            deferred_disconnect = false;
            return suppress_deferred ? WinRtNotification::None : WinRtNotification::Disconnected;
        }
        return WinRtNotification::None;
    }

    /// Remote ConnectionStatusChanged(Disconnected) callback.
    WinRtDisconnectResult StatusDisconnected() {
        switch (phase) {
        case WinRtConnectionPhase::Connecting:
            phase = WinRtConnectionPhase::Retired;
            return {true, WinRtNotification::ConnectFailed};
        case WinRtConnectionPhase::NotifyingConnected:
            phase = WinRtConnectionPhase::Retired;
            deferred_disconnect = true;
            return {true, WinRtNotification::None};
        case WinRtConnectionPhase::Connected:
            phase = WinRtConnectionPhase::Retired;
            return {true, WinRtNotification::Disconnected};
        case WinRtConnectionPhase::Retired:
            return {false, WinRtNotification::None};
        }
        return {false, WinRtNotification::None};
    }

    [[nodiscard]] WinRtConnectionPhase Phase() const {
        return phase;
    }

private:
    WinRtConnectionPhase phase{WinRtConnectionPhase::Connecting};
    bool deferred_disconnect{false};
};

} // namespace InputCommon
