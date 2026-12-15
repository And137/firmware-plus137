// fw+ 13720: heavy-hitters table of the loudest senders per kind of packet (see SenderStats.h).
#include "SenderStats.h"
#include "NodeDB.h"
#include "configuration.h"
#include <Arduino.h>
#include <string.h>

SenderStats senderStats;

SenderStats::Group SenderStats::groupOf(const meshtastic_MeshPacket *p)
{
    if (p->which_payload_variant != meshtastic_MeshPacket_decoded_tag)
        return UNKNOWN;
    switch (p->decoded.portnum) {
    case meshtastic_PortNum_TEXT_MESSAGE_APP:
    case meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP:
        return TEXT;
    case meshtastic_PortNum_POSITION_APP:
        return POSITION;
    case meshtastic_PortNum_NODEINFO_APP:
        return NODEINFO;
    case meshtastic_PortNum_TELEMETRY_APP:
        return TELEMETRY;
    case meshtastic_PortNum_ROUTING_APP:
    case meshtastic_PortNum_TRACEROUTE_APP:
        return ROUTING;
    default:
        return OTHER;
    }
}

void SenderStats::advance(uint32_t now)
{
    if (!started) {
        started = true;
        binStart = firstSeen = now;
        return;
    }
    // A long silence skips whole bins; clearing at most BINS of them empties the table.
    for (uint8_t i = 0; i < BINS && (uint32_t)(now - binStart) >= BIN_MS; i++) {
        current = (current + 1) % BINS;
        bins[current] = Bin();
        binStart += BIN_MS;
    }
    if ((uint32_t)(now - binStart) >= BIN_MS)
        binStart = now;
}

void SenderStats::note(const meshtastic_MeshPacket *p)
{
    const NodeNum from = p->from;
    if (from == 0 || from == NODENUM_BROADCAST || (nodeDB && from == nodeDB->getNodeNum()))
        return;
    advance(millis());
    Bin &bin = bins[current];
    const Group g = groupOf(p);
    if (bin.total[g] < UINT16_MAX)
        bin.total[g]++;

    Slot *row = bin.slots[g];
    Slot *free = nullptr, *lowest = &row[0];
    for (uint8_t i = 0; i < SLOTS; i++) {
        if (row[i].node == from) {
            if (row[i].count < UINT16_MAX)
                row[i].count++;
            return;
        }
        if (row[i].node == 0 && !free)
            free = &row[i];
        if (row[i].count < lowest->count)
            lowest = &row[i];
    }
    if (free) {
        free->node = from;
        free->count = 1;
    } else {
        // Space-Saving: the newcomer takes over the smallest entry and inherits its count (an upper bound).
        lowest->node = from;
        if (lowest->count < UINT16_MAX)
            lowest->count++;
    }
}

void SenderStats::noteOwn(const meshtastic_MeshPacket *p)
{
    advance(millis());
    uint16_t &own = bins[current].own[groupOf(p)];
    if (own < UINT16_MAX)
        own++;
}

uint32_t SenderStats::ownTotal(Group group) const
{
    uint32_t sum = 0;
    for (const Bin &bin : bins)
        sum += bin.own[group];
    return sum;
}

uint32_t SenderStats::windowSecs() const
{
    if (!started)
        return 0;
    const uint32_t secs = (uint32_t)(millis() - firstSeen) / 1000u;
    const uint32_t maxSecs = BINS * BIN_MS / 1000u;
    return secs > maxSecs ? maxSecs : secs;
}

uint32_t SenderStats::total(Group group) const
{
    uint32_t sum = 0;
    for (const Bin &bin : bins)
        sum += bin.total[group];
    return sum;
}

uint8_t SenderStats::top(Group group, Top *out) const
{
    // Sum the same sender over the bins (at most BINS * SLOTS different ones), then pick the loudest few.
    Top merged[BINS * SLOTS];
    uint8_t n = 0;
    for (const Bin &bin : bins) {
        for (const Slot &slot : bin.slots[group]) {
            if (slot.node == 0)
                continue;
            uint8_t i = 0;
            while (i < n && merged[i].node != slot.node)
                i++;
            if (i == n)
                merged[n++] = {slot.node, 0};
            merged[i].count += slot.count;
        }
    }
    uint8_t picked = 0;
    for (; picked < TOP && picked < n; picked++) {
        uint8_t best = picked;
        for (uint8_t i = picked + 1; i < n; i++)
            if (merged[i].count > merged[best].count)
                best = i;
        const Top t = merged[best];
        merged[best] = merged[picked];
        merged[picked] = t;
        out[picked] = t;
    }
    return picked;
}
