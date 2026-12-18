#pragma once

#include "MeshTypes.h"
#include "mesh/generated/meshtastic/mesh.pb.h"

/**
 * fw+ 1377 flood guard: per-node limits on the packets a node originates.
 *
 * Adapted from NodeRateLimiter by duraseb (github.com/duraseb/meshtastic_firmware, branch signal_based_routing,
 * commit aa1989e556), GPL-3.0 like this firmware.
 *
 * Each tracked node has three counters over a window (FW+ Configuration, node_mod_admin.flood_guard_*):
 *   - TEXT    : TEXT_MESSAGE_APP, TEXT_MESSAGE_COMPRESSED_APP
 *   - ROUTING : ROUTING_APP, TRACEROUTE_APP
 *   - OTHER   : everything else, including frames on channels we cannot decrypt
 * Only unique packets are counted (the caller passes them after duplicate filtering). When a counter goes over its
 * limit the node is penalized: until the penalty ends, Router treats it like an ignored node, so its packets are
 * neither relayed nor handled. The first penalty lasts flood_guard_penalty_mins; each repeat doubles it, up to
 * MAX_PENALTY_MS. A node that stays clean for STRIKE_RESET_MS after a penalty starts again from the first one.
 *
 * Favorites, nodes whose public key is one of our admin keys (13725), our own node and packets from our phone are never
 * limited. Fixed table, no heap: when it is full a new
 * node replaces the least recently active node that is not penalized.
 */
class FloodGuard
{
  public:
    struct Penalty {
        NodeNum node;
        uint32_t remainingSecs;
        uint8_t strikes;
    };

    /** True while [from] is penalized; counts the dropped packet. */
    bool isPenalized(NodeNum from);

    /**
     * Counts one unique packet heard from [p]->from over the radio. Returns true when this packet starts a penalty
     * (the caller drops it and cancels any queued relay of it).
     */
    bool noteUnique(const meshtastic_MeshPacket *p);

    /** Copies up to [max] active penalties into [out]; returns how many. */
    uint8_t activePenalties(Penalty *out, uint8_t max) const;
    uint8_t activeCount() const;
    uint32_t droppedCount() const { return dropped; }

    static constexpr uint8_t MAX_ENTRIES = 16;

  private:
    enum Bucket : uint8_t { TEXT = 0, ROUTING = 1, OTHER = 2, BUCKETS = 3 };

    static constexpr uint32_t DEFAULT_WINDOW_SECS = 60;
    static constexpr uint32_t DEFAULT_TEXT_LIMIT = 20;
    static constexpr uint32_t DEFAULT_ROUTING_LIMIT = 10;
    static constexpr uint32_t DEFAULT_OTHER_LIMIT = 12;
    static constexpr uint32_t DEFAULT_PENALTY_MINS = 5;
    static constexpr uint32_t MAX_PENALTY_MS = 60u * 60u * 1000u;
    static constexpr uint32_t STRIKE_RESET_MS = 6u * 60u * 60u * 1000u;

    struct Entry {
        NodeNum node = 0;
        uint32_t windowStart = 0;
        uint32_t lastSeen = 0;
        uint32_t penaltyUntil = 0; // millis(); meaningful while penalized
        uint32_t penaltyEnded = 0; // millis() the last penalty ended, for the strike reset
        uint16_t count[BUCKETS] = {};
        uint8_t strikes = 0;
        bool penalized = false;
    };

    Entry entries[MAX_ENTRIES];
    uint32_t dropped = 0;

    static bool enabled();
    static Bucket bucketOf(const meshtastic_MeshPacket *p);
    static uint32_t limitOf(Bucket b);
    static bool exempt(NodeNum from);
    static bool stillPenalized(const Entry &e, uint32_t now);

    Entry *find(NodeNum node);
    Entry *claim(NodeNum node, uint32_t now);
    void expire(Entry &e, uint32_t now);
};

extern FloodGuard floodGuard;
