// -itlpeercache: IO80211's AWDL peer cache, done the way a real Mac's driver and chip take part in it.
//
// IO80211 counts the peers "cached in firmware" (IO80211P2PDataPathManager: sendIoctlToCachePeer raises the count on
// a successful APPLE80211_IOC_PEER_CACHE_CONTROL add, handlePeerDeleteIndication lowers it). The AWDL schedule and the
// Data/Infra priority choice read that count (getAwdlCachedPeerCount: "cached:0", "P2P-CPC 0",
// kAwdlScheduleStateInfraRealTimeNoCachedPeers*, isInfraRealtimePacketThresholdAllowed's cachedPeerCount). On a real
// Mac the first unicast packet to or from a peer starts the add (IO80211PeerManager::preQueuePacket and inputPacket
// call addPeerToFWCache for a peer not yet cached). This driver's AWDL data goes around both, so IO80211 never asked:
// ITLAWDLPeerCache read "on, no requests yet" and the count stayed 0 through every transfer (2026-11-28 log).
//
// So the driver does the two halves a real Mac's stack and chip do:
// 1. For each peer AWDL data went to or came from in the last 2 s, it calls the interface's cachePeer (IO80211's
//    IO80211VirtualInterface::cachePeer, the same addPeerToFWCache with all of IO80211's own checks: AWDL on, space,
//    the peer's HT/VHT, its 1 s throttle). At most once a second per peer, and no more once IO80211 says it is cached.
// 2. Like the chip, it answers each request IO80211 sent with the firmware's indication, event 51
//    (APPLE80211_M_PEER_CACHE_CONTROL, 0x33): opcode 1 after an add (handlePeerAddIndication moves the peer from
//    "being cached" to the firmware's list), 3 after a delete (handlePeerDeleteIndication lowers the count). On awdl0
//    IO80211AWDLPeerManager::reportDataPathEvents passes 0x33 to IO80211PeerManager's handler while AWDL is on
//    (26.7.2 jump table), so the count can fall again, which the earlier comment here said it could not.
// Indications are queued by the request and posted later from the driver's timer, never from inside IO80211's call.
// Everything here runs on the driver's work loop (IO80211's ioctls and the driver's timers share it).
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace ItlAWDL {

struct PeerCacheRequests {
    static constexpr unsigned kPeers = 12;          // the driver's AWDL peer slots
    static constexpr unsigned kIndications = 16;
    static constexpr uint64_t kAskIntervalUS = 1000000;
    static constexpr uint32_t kOpAdd = 0, kOpAddIndication = 1, kOpDelete = 2, kOpDeleteIndication = 3;

    struct Peer {
        uint8_t mac[6];
        bool used, cached;
        uint64_t askedUS;   // last cachePeer call, 0 = never
    };
    struct Indication {
        uint8_t mac[6];
        uint32_t opcode, version;
    };

    Peer peers[kPeers];
    Indication ring[kIndications];
    uint32_t head, tail;   // ring: written at head, read at tail
    uint32_t asks, alreadyCached, dropped, posted, forgotten;

    static bool same(const uint8_t *a, const uint8_t *b) { return !memcmp(a, b, 6); }

    Peer *find(const uint8_t *mac) {
        for (unsigned i = 0; i < kPeers; ++i)
            if (peers[i].used && same(peers[i].mac, mac))
                return &peers[i];
        return nullptr;
    }

    // From the peers AWDL data flows with now, the ones to ask IO80211 to cache, at most `max`. A peer no longer in
    // the list is forgotten (IO80211 keeps or drops it from its cache by its own rules).
    unsigned due(const uint8_t (*dataPeers)[6], unsigned count, uint64_t nowUS, uint8_t (*out)[6], unsigned max) {
        for (unsigned i = 0; i < kPeers; ++i) {
            if (!peers[i].used)
                continue;
            bool present = false;
            for (unsigned j = 0; j < count && !present; ++j)
                present = same(peers[i].mac, dataPeers[j]);
            if (!present) {
                peers[i].used = false;
                ++forgotten;
            }
        }
        unsigned n = 0;
        for (unsigned j = 0; j < count; ++j) {
            const uint8_t *mac = dataPeers[j];
            if ((mac[0] & 1) || !(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]))
                continue;   // group or empty address
            Peer *p = find(mac);
            if (!p) {
                for (unsigned i = 0; i < kPeers && !p; ++i)
                    if (!peers[i].used)
                        p = &peers[i];
                if (!p)
                    continue;
                memcpy(p->mac, mac, 6);
                p->used = true;
                p->cached = false;
                p->askedUS = 0;
            }
            if (p->cached || (p->askedUS && nowUS - p->askedUS < kAskIntervalUS) || n >= max)
                continue;
            p->askedUS = nowUS ? nowUS : 1;
            memcpy(out[n++], mac, 6);
            ++asks;
        }
        return n;
    }

    // cachePeer's answer: `already` 1 when IO80211 had the peer cached before the call.
    void answered(const uint8_t *mac, unsigned already) {
        Peer *p = find(mac);
        if (p && already) {
            p->cached = true;
            ++alreadyCached;
        }
    }

    // No room for another indication. The driver then refuses the request, so IO80211 doesn't count an add (or drop
    // a peer) that would never get its indication.
    bool full() const { return head - tail >= kIndications; }

    // A request IO80211 sent (opcode 0 add, 2 delete) and the driver accepted: queue the chip's indication.
    // Anything else is not queued. False when the queue is full (the indication is lost, counted).
    bool requested(uint32_t opcode, uint32_t version, const uint8_t *mac) {
        if (!mac || (opcode != kOpAdd && opcode != kOpDelete))
            return false;
        if (full()) {
            ++dropped;
            return false;
        }
        Indication &in = ring[head % kIndications];
        memcpy(in.mac, mac, 6);
        in.opcode = opcode == kOpAdd ? kOpAddIndication : kOpDeleteIndication;
        in.version = version;
        ++head;
        return true;
    }

    // The next indication to post, oldest first; it also updates what the driver knows of that peer.
    bool next(Indication *out) {
        if (!out || head == tail)
            return false;
        *out = ring[tail % kIndications];
        ++tail;
        if (Peer *p = find(out->mac)) {
            p->cached = out->opcode == kOpAddIndication;
            if (!p->cached)
                p->askedUS = 0;   // deleted while data still flows: ask again at the next tick
        }
        ++posted;
        return true;
    }

    // The 464-byte apple80211_peer_cache_control as IO80211 lays it out (version +0, opcode +4, peer +8).
    static constexpr size_t kControlBytes = 0x1d0;
    static void control(const Indication &in, uint8_t (&buffer)[kControlBytes]) {
        memset(buffer, 0, sizeof(buffer));
        memcpy(buffer, &in.version, 4);
        memcpy(buffer + 4, &in.opcode, 4);
        memcpy(buffer + 8, in.mac, 6);
    }
};

}   // namespace ItlAWDL
