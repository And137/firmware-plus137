// fw+ 1377 flood guard, adapted from duraseb's NodeRateLimiter (see FloodGuard.h).
#include "FloodGuard.h"
#include "AdminKeys.h"
#include "SenderStats.h"
#include "NodeDB.h"
#include "configuration.h"
#include <Arduino.h>

FloodGuard floodGuard;

bool FloodGuard::enabled()
{
    return !moduleConfig.node_mod_admin.flood_guard_disabled;
}

FloodGuard::Bucket FloodGuard::bucketOf(const meshtastic_MeshPacket *p)
{
    if (p->which_payload_variant != meshtastic_MeshPacket_decoded_tag)
        return OTHER;
    switch (p->decoded.portnum) {
    case meshtastic_PortNum_TEXT_MESSAGE_APP:
    case meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP:
        return TEXT;
    case meshtastic_PortNum_ROUTING_APP:
    case meshtastic_PortNum_TRACEROUTE_APP:
        return ROUTING;
    default:
        return OTHER;
    }
}

uint32_t FloodGuard::limitOf(Bucket b)
{
    const auto &c = moduleConfig.node_mod_admin;
    switch (b) {
    case TEXT:
        return c.flood_guard_text_limit ? c.flood_guard_text_limit : DEFAULT_TEXT_LIMIT;
    case ROUTING:
        return c.flood_guard_routing_limit ? c.flood_guard_routing_limit : DEFAULT_ROUTING_LIMIT;
    default:
        return c.flood_guard_other_limit ? c.flood_guard_other_limit : DEFAULT_OTHER_LIMIT;
    }
}

bool FloodGuard::exempt(NodeNum from)
{
    if (from == 0 || from == NODENUM_BROADCAST || from == nodeDB->getNodeNum() ||
        nodeInfoLiteIsFavorite(nodeDB->getMeshNode(from)))
        return true;
    // fw+ 13725: a node whose public key is one of our admin keys is never limited either, even when nobody marked it as
    // a favorite. Only a key from NodeDB itself counts (hot or warm tier), not an unverified cached one.
    meshtastic_NodeInfoLite_public_key_t key = {};
    return nodeDB->copyPublicKeyAuthoritative(from, key) && key.size == 32 && AdminKeys::isAuthorized(key.bytes);
}

bool FloodGuard::stillPenalized(const Entry &e, uint32_t now)
{
    return e.penalized && (int32_t)(e.penaltyUntil - now) > 0;
}

void FloodGuard::expire(Entry &e, uint32_t now)
{
    if (e.penalized && !stillPenalized(e, now)) {
        e.penalized = false;
        e.penaltyEnded = now;
        e.windowStart = now;
        for (auto &c : e.count)
            c = 0;
        LOG_INFO("FloodGuard: penalty for 0x%08x ended", e.node);
    }
}

FloodGuard::Entry *FloodGuard::find(NodeNum node)
{
    for (auto &e : entries)
        if (e.node == node)
            return &e;
    return nullptr;
}

FloodGuard::Entry *FloodGuard::claim(NodeNum node, uint32_t now)
{
    Entry *slot = nullptr;
    for (auto &e : entries) {
        if (e.node == 0) {
            slot = &e;
            break;
        }
        expire(e, now);
        // Never push out a node that is serving a penalty; otherwise the least recently active one.
        if (!e.penalized && (!slot || (uint32_t)(now - e.lastSeen) > (uint32_t)(now - slot->lastSeen)))
            slot = &e;
    }
    if (!slot)
        return nullptr; // every slot holds a penalized node: count nothing new until one ends
    *slot = Entry{};
    slot->node = node;
    slot->windowStart = now;
    return slot;
}

bool FloodGuard::isPenalized(NodeNum from)
{
    if (!enabled() || from == 0)
        return false;
    Entry *e = find(from);
    if (!e || !e->penalized)
        return false;
    const uint32_t now = millis();
    expire(*e, now);
    if (!e->penalized)
        return false;
    if (exempt(from)) { // marked as favorite during the penalty
        e->penalized = false;
        e->penaltyEnded = now;
        return false;
    }
    dropped++;
    return true;
}

bool FloodGuard::noteUnique(const meshtastic_MeshPacket *p)
{
    senderStats.note(p); // fw+ 13720: every unique radio packet, whether or not the flood guard is on
    if (!enabled() || exempt(p->from))
        return false;

    const uint32_t now = millis();
    Entry *e = find(p->from);
    if (!e)
        e = claim(p->from, now);
    if (!e)
        return false;
    expire(*e, now);
    e->lastSeen = now;
    if (e->penalized) { // normally stopped earlier by isPenalized()
        dropped++;
        return true;
    }

    const auto &c = moduleConfig.node_mod_admin;
    const uint32_t windowMs = (c.flood_guard_window_secs ? c.flood_guard_window_secs : DEFAULT_WINDOW_SECS) * 1000u;
    if ((uint32_t)(now - e->windowStart) >= windowMs) {
        e->windowStart = now;
        for (auto &count : e->count)
            count = 0;
    }

    const Bucket b = bucketOf(p);
    if (e->count[b] < UINT16_MAX)
        e->count[b]++;
    if (e->count[b] <= limitOf(b))
        return false;

    // Over the limit: start a penalty, doubled for every recent repeat.
    if (e->strikes && (uint32_t)(now - e->penaltyEnded) >= STRIKE_RESET_MS)
        e->strikes = 0;
    if (e->strikes < UINT8_MAX)
        e->strikes++;
    uint32_t penaltyMs = (c.flood_guard_penalty_mins ? c.flood_guard_penalty_mins : DEFAULT_PENALTY_MINS) * 60u * 1000u;
    for (uint8_t i = 1; i < e->strikes && penaltyMs < MAX_PENALTY_MS; i++)
        penaltyMs *= 2;
    if (penaltyMs > MAX_PENALTY_MS)
        penaltyMs = MAX_PENALTY_MS;
    e->penalized = true;
    e->penaltyUntil = now + penaltyMs;
    dropped++;
    static const char *const names[BUCKETS] = {"text", "routing", "other"};
    LOG_WARN("FloodGuard: 0x%08x sent %u %s packets within %us, ignored for %u min (penalty %u)", p->from, e->count[b],
             names[b], windowMs / 1000u, penaltyMs / 60000u, e->strikes);
    return true;
}

uint8_t FloodGuard::activePenalties(Penalty *out, uint8_t max) const
{
    const uint32_t now = millis();
    uint8_t n = 0;
    for (const auto &e : entries) {
        if (n >= max)
            break;
        if (e.node && stillPenalized(e, now))
            out[n++] = {e.node, (e.penaltyUntil - now + 999u) / 1000u, e.strikes};
    }
    return n;
}

uint8_t FloodGuard::activeCount() const
{
    const uint32_t now = millis();
    uint8_t n = 0;
    for (const auto &e : entries)
        if (e.node && stillPenalized(e, now))
            n++;
    return n;
}
