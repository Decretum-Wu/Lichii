// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/logging.h"
#include "network/room_enet.h"

namespace Network::RoomTrace {

inline void SamplePeers(const char* role, const ENetHost& host, enet_uint32& last) {
    const auto now = enet_time_get();
    if (now - last < 250) {
        return;
    }
    last = now;
    for (std::size_t i = 0; i < host.peerCount; ++i) {
        const auto& peer = host.peers[i];
        if (peer.state != ENET_PEER_STATE_CONNECTED &&
            peer.state != ENET_PEER_STATE_DISCONNECT_LATER) {
            continue;
        }
        const s64 ack_age = peer.lastReceiveTime ? now - peer.lastReceiveTime : -1LL;
        LOG_INFO(Network,
                 "room-trace enet {} peer={}/{} ack_ms={} rtt_ms={} sent={} lost={} "
                 "in_flight={} wire_tx={} wire_rx={} mtu={}",
                 role, peer.incomingPeerID, peer.outgoingPeerID, ack_age, peer.roundTripTime,
                 peer.packetsSent, peer.packetsLost, peer.reliableDataInTransit,
                 host.totalSentPackets, host.totalReceivedPackets, peer.mtu);
    }
}

} // namespace Network::RoomTrace
