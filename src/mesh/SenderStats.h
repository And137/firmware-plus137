#pragma once

#include "MeshTypes.h"
#include "mesh/generated/meshtastic/mesh.pb.h"
#include <stdint.h>

/**
 * fw+ 13720: who sent the most packets of each kind that this node heard over the radio in the last two hours.
 *
 * The caller passes every unique radio packet once (after duplicate filtering, never our own). The originator is counted
 * in a small heavy-hitters table (Space-Saving) per kind of packet, so the memory is fixed and does not grow with the
 * number of nodes: a sender that has more than 1/SLOTS of the packets of a kind in a bin is always in the table. The window
 * is BINS bins of BIN_MS; the oldest bin is cleared when a new one starts, so the window is between 1 h 30 min and 2 h.
 * Counts live in RAM only and start from zero after a reboot (see windowSecs()). About 1 KB, no heap.
 */
class SenderStats
{
  public:
    enum Group : uint8_t { TEXT = 0, POSITION, NODEINFO, TELEMETRY, ROUTING, UNKNOWN, OTHER, GROUPS };

    static constexpr uint8_t SLOTS = 5;
    static constexpr uint8_t BINS = 4;
    static constexpr uint32_t BIN_MS = 30u * 60u * 1000u;
    static constexpr uint8_t TOP = 3;

    struct Top {
        NodeNum node;
        uint32_t count;
    };

    /** Counts one unique packet heard over the radio from [p]->from. */
    void note(const meshtastic_MeshPacket *p);

    /** Counts one packet our own node originates for the radio (once per packet id; retries do not come here). */
    void noteOwn(const meshtastic_MeshPacket *p);

    /** Our own originated packets of [group] in the window. */
    uint32_t ownTotal(Group group) const;

    /** Seconds of the window collected so far (up to BINS * BIN_MS / 1000, less right after a reboot). */
    uint32_t windowSecs() const;

    /** All unique packets of [group] in the window. */
    uint32_t total(Group group) const;

    /** Fills [out] (TOP entries) with the loudest senders of [group], loudest first; returns how many are set. */
    uint8_t top(Group group, Top *out) const;

    static Group groupOf(const meshtastic_MeshPacket *p);

  private:
    struct Slot {
        NodeNum node = 0;
        uint16_t count = 0;
    };
    struct Bin {
        Slot slots[GROUPS][SLOTS];
        uint16_t total[GROUPS] = {};
        uint16_t own[GROUPS] = {};
    };

    Bin bins[BINS];
    uint8_t current = 0;
    uint32_t binStart = 0;
    uint32_t firstSeen = 0;
    bool started = false;

    void advance(uint32_t now);
};

extern SenderStats senderStats;
