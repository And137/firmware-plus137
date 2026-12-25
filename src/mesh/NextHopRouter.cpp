#include "NextHopRouter.h"
#include "Default.h"
#include "MeshTypes.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "meshUtils.h"
#if !MESHTASTIC_EXCLUDE_TRACEROUTE
#include "modules/TraceRouteModule.h"
#endif
#if HAS_TRAFFIC_MANAGEMENT
#include "modules/TrafficManagementModule.h"
#endif
#include "FloodGuard.h"
#include "NodeDB.h"
#include "memory/MemAudit.h"
#include "modules/RepeatScalingModule.h"

#if USERPREFS_EVENT_MODE
static void capEventRelayHops(meshtastic_MeshPacket *packet)
{
    if (packet->hop_limit <= Default::eventModeRelayHopLimit)
        return;

    const uint8_t reduction = packet->hop_limit - Default::eventModeRelayHopLimit;
    packet->hop_start = reduction <= packet->hop_start ? packet->hop_start - reduction : 0;
    packet->hop_limit = Default::eventModeRelayHopLimit;
}
#endif

NextHopRouter::NextHopRouter()
{
    // fw+ 13717: the route health table lives in PSRAM where there is some (it is far larger there).
#if defined(ARCH_ESP32) && defined(BOARD_HAS_PSRAM)
    routeHealth = static_cast<RouteHealth *>(ps_calloc(ROUTE_HEALTH_MAX, sizeof(RouteHealth)));
#endif
    if (!routeHealth)
        routeHealth = static_cast<RouteHealth *>(calloc(ROUTE_HEALTH_MAX, sizeof(RouteHealth)));
    clearAllRouteHealth();
    memaudit::set("routes", routeHealth ? ROUTE_HEALTH_MAX * sizeof(RouteHealth) : 0);
}

NextHopRouter::~NextHopRouter()
{
    free(routeHealth);
}

bool NextHopRouter::relayOpaquePacket(const meshtastic_MeshPacket *p)
{
    // Opaque traffic never reaches PacketHistory, NodeDB, modules, phone, or ACK handling (a PKI DM still
    // goes to MQTT). Relay only from the immutable outer routing header and let hop exhaustion bound it.
    const auto mode = config.device.rebroadcast_mode;
    if (!iface || isToUs(p) || isFromUs(p) || p->id == 0 || p->hop_limit == 0 || !isRebroadcaster() || owner.is_licensed ||
        !IS_ONE_OF(mode, meshtastic_Config_DeviceConfig_RebroadcastMode_ALL,
                   meshtastic_Config_DeviceConfig_RebroadcastMode_ALL_SKIP_DECODING,
                   meshtastic_Config_DeviceConfig_RebroadcastMode_CORE_PORTNUMS_ONLY,
                   meshtastic_Config_DeviceConfig_RebroadcastMode_LOCAL_ONLY,
                   meshtastic_Config_DeviceConfig_RebroadcastMode_KNOWN_ONLY) ||
        (p->next_hop != NO_NEXT_HOP_PREFERENCE && p->next_hop != nodeDB->getLastByteOfNodeNum(getNodeNum())))
        return false;

    // LOCAL_ONLY and KNOWN_ONLY gate on identity, and the only opaque frame carrying its parties in
    // the header is a PKI-shaped unicast: relay one just when a party is known, which is the rule
    // RoutingModule applied before opaque frames stopped reaching modules.
    if (IS_ONE_OF(mode, meshtastic_Config_DeviceConfig_RebroadcastMode_LOCAL_ONLY,
                  meshtastic_Config_DeviceConfig_RebroadcastMode_KNOWN_ONLY) &&
        !(p->channel == 0 && !isBroadcast(p->to) &&
          (nodeInfoLiteHasUser(nodeDB->getMeshNode(p->from)) || nodeInfoLiteHasUser(nodeDB->getMeshNode(p->to)))))
        return false;

    // Dedup opaque relays. Opaque frames deliberately never enter PacketHistory (so unauthenticated
    // traffic can't influence routing/ACK/next-hop) - but with NO dedup at all, a dense mesh re-relays
    // every copy of every frame, multiplying at each hop into an unbounded broadcast storm ("let hop
    // exhaustion bound it" caps depth, not count). Suppress duplicate opaque rebroadcasts with a small,
    // routing-isolated seen-set. Genuine originator (re)transmissions (hop_start == hop_limit) are
    // always relayed so reliable opaque unicast still propagates (mirrors FloodingRouter's isRepeated).
    const bool isOriginatorTx = p->hop_start > 0 && p->hop_start == p->hop_limit;
    const bool seen = opaqueWasSeenRecently(getFrom(p), p->id);
    if (seen && !isOriginatorTx) {
        LOG_TRACE("Drop duplicate opaque relay from 0x%08x id 0x%08x", getFrom(p), p->id);
        return false;
    }
    // fw+ 1377: frames on channels we cannot decrypt count against their originator too (once per frame)
    if (!seen && floodGuard.noteUnique(p))
        return false;

    meshtastic_MeshPacket *relay = packetPool.allocCopy(*p);
    if (!relay)
        return false;
    relay->hop_limit--;
#if USERPREFS_EVENT_MODE
    capEventRelayHops(relay);
#endif
    relay->relay_node = nodeDB->getLastByteOfNodeNum(getNodeNum());
    // A frame we cannot read gets no per-hop retry here, so it goes on as a flood, not along a route.
    // Left naming us, next_hop would make every relay after this one refuse it.
    relay->next_hop = NO_NEXT_HOP_PREFERENCE;
    // The interface declines some packets (NODENUM_BROADCAST_NO_LORA) with ERRNO_SHOULD_RELEASE,
    // which leaves the copy ours to free. Dropping it here would leak a pool slot per opaque frame.
    ErrorCode res = Router::send(relay);
    if (res == ERRNO_SHOULD_RELEASE)
        packetPool.release(relay);
    return res == ERRNO_OK;
}

// Isolated dedup for opaque relays (see relayOpaquePacket). Returns true if (from,id) is already in the
// ring; otherwise records it (round-robin eviction) and returns false. A separate table from
// PacketHistory on purpose: opaque frames must never influence routing/ACK/next-hop. No timestamps -
// a stale (from,id) can't false-match a later packet because ids are effectively random.
bool NextHopRouter::opaqueWasSeenRecently(NodeNum from, PacketId id)
{
    for (uint8_t i = 0; i < OPAQUE_SEEN_MAX; i++) {
        if (opaqueSeen[i].sender == from && opaqueSeen[i].id == id)
            return true;
    }
    // Not seen: record it, overwriting the oldest-written slot (FIFO). Empty slots hold id 0, which a
    // real entry never has (relayOpaquePacket drops id 0), so they simply never match above.
    opaqueSeen[opaqueSeenNext].sender = from;
    opaqueSeen[opaqueSeenNext].id = id;
    opaqueSeenNext = (uint8_t)((opaqueSeenNext + 1) % OPAQUE_SEEN_MAX);
    return false;
}

PendingPacket::PendingPacket(meshtastic_MeshPacket *p, uint8_t numRetransmissions)
{
    packet = p;
    this->numRetransmissions = numRetransmissions - 1; // We subtract one, because we assume the user just did the first send
    this->initialNumRetransmissions = this->numRetransmissions;
}

/**
 * Send a packet
 */
ErrorCode NextHopRouter::send(meshtastic_MeshPacket *p)
{
    nexthop_counter++;
    return sendWithNextHop(p, true);
}

ErrorCode NextHopRouter::sendWithNextHop(meshtastic_MeshPacket *p, bool trackRetransmission)
{
    // Add any messages _we_ send to the seen message list (so we will ignore all retransmissions we see)
    p->relay_node = nodeDB->getLastByteOfNodeNum(getNodeNum()); // First set the relayer to us
    wasSeenRecently(p);                                         // FIXME, move this to a sniffSent method

    p->next_hop = getNextHop(p->to, p->relay_node).value_or(NO_NEXT_HOP_PREFERENCE); // set the next hop
    LOG_TRACE("Set next hop for dest 0x%08x to 0x%x", p->to, p->next_hop);

    // If it's from us, ReliableRouter already handles retransmissions if want_ack is set. If a next hop is set and hop limit is
    // not 0 or want_ack is set, start retransmissions
    if (trackRetransmission && (!isFromUs(p) || !p->want_ack) && p->next_hop != NO_NEXT_HOP_PREFERENCE &&
        (p->hop_limit > 0 || p->want_ack)) {
        if (auto *copy = packetPool.allocCopy(*p))
            startRetransmission(copy); // start retransmission for relayed packet
    }

    return Router::send(p);
}

bool NextHopRouter::shouldFilterReceived(const meshtastic_MeshPacket *p)
{
    bool wasFallback = false;
    bool weWereNextHop = false;
    bool wasUpgraded = false;
    bool seenRecently = wasSeenRecently(p, true, &wasFallback, &weWereNextHop,
                                        &wasUpgraded); // Updates history; returns false when an upgrade is detected

    // Handle hop_limit upgrade scenario for rebroadcasters
    if (wasUpgraded && perhapsHandleUpgradedPacket(p)) {
        return true; // we handled it, so stop processing
    }

    if (seenRecently) {
        printPacket("Ignore dupe incoming msg", p);

        if (p->transport_mechanism == meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA) {
            rxDupe++;
            stopRetransmission(p->from, p->id);
        }

        // If it was a fallback to flooding, try to relay again
        if (wasFallback) {
            LOG_INFO("Fallback to flooding from relay_node=0x%x", p->relay_node);
            // Check if it's still in the Tx queue, if not, we have to relay it again
            if (!findInTxQueue(p->from, p->id)) {
                ReceivedFrameScope frame(*this, p, true); // reprocessPacket() decodes p in place
                if (reprocessPacket(p))
                    perhapsRebroadcast(p);
            }
        } else {
            bool isRepeated = getHopsAway(*p) == 0;
            // If repeated and not in Tx queue anymore, try relaying again, or if we are the destination, send the ACK again
            if (isRepeated) {
                if (!findInTxQueue(p->from, p->id)) {
                    ReceivedFrameScope frame(*this, p, true); // reprocessPacket() decodes p in place
                    if (reprocessPacket(p) && !isBlockedEventCoordinatePacket(p) && !perhapsRebroadcast(p) && isToUs(p) &&
                        p->want_ack) {
                        // A duplicate gets the answer the original got: the NAK if we refused it, else the ACK
                        sendAckNak(refusalFor(getFrom(p), p->id), getFrom(p), p->id, p->channel, 0);
                    }
                }
            } else if (!weWereNextHop) {
                perhapsCancelDupe(p); // If it's a dupe, cancel relay if we were not explicitly asked to relay
            }
        }
        return true;
    }

    return Router::shouldFilterReceived(p);
}

void NextHopRouter::sniffReceived(const meshtastic_MeshPacket *p, const meshtastic_Routing *c)
{
    NodeNum ourNodeNum = getNodeNum();
    uint8_t ourRelayID = nodeDB->getLastByteOfNodeNum(ourNodeNum);
    // Only request_id names the packet being answered; reply_id is chat threading
    bool isAckorReply = (p->which_payload_variant == meshtastic_MeshPacket_decoded_tag) && p->decoded.request_id != 0;
    if (isAckorReply) {
        // Update next-hop for the original transmitter of this successful transmission to the relay node, but ONLY if "from"
        // is not 0 (means implicit ACK) and original packet was also relayed by this node, or we sent it directly to the
        // destination
        if (p->from != 0) {
            meshtastic_NodeInfoLite *origTx = nodeDB->getMeshNode(p->from);
            // Either relayer of ACK was also a relayer of the packet, or we were the *only* relayer and the ACK came
            // directly from the destination. checkRelayers is read-only on PacketHistory and O(1), so we run it even
            // when origTx is absent - that lets us still capture the confirmed hop into the TMM overflow cache below.
            // Single lookup for both relayer checks on the same (request_id, to) pair
            bool wasAlreadyRelayer = false;
            bool weWereSoleRelayer = false;
            bool weWereRelayer = false;
            checkRelayers(p->relay_node, ourRelayID, p->decoded.request_id, p->to, &wasAlreadyRelayer, &weWereRelayer,
                          &weWereSoleRelayer);
            if ((weWereRelayer && wasAlreadyRelayer) || (getHopsAway(*p) == 0 && weWereSoleRelayer)) {
                // M1/M2: only learn a next hop whose last byte maps to a single plausible relay. On a dense
                // mesh the byte may be ambiguous; storing it would aim future DMs at the wrong node. This gate
                // now protects BOTH the hot-store route (NodeInfoLite.next_hop) AND the TMM overflow cache -
                // the overflow cache deliberately holds many more next-hop bytes (long-tail nodes), so it is
                // even more collision-prone and must never store an ambiguous byte either. Ambiguous/unknown
                // -> store nothing and keep flooding (safe).
                if (nodeDB->resolveUniqueLastByte(p->relay_node, /*requireDirectNeighbor=*/false)) {
                    const int8_t ackHops = getHopsAway(*p);
                    if (holdMainHop(p->from, p->relay_node, ackHops, Time::stampMillis())) {
                        // fw+ 13722: the main hop is healthy; this relay is a backup until it proves itself again.
                        LOG_DEBUG("Keep next hop of 0x%08x; 0x%x only a candidate", p->from, p->relay_node);
                    } else {
                        if (origTx && origTx->next_hop != p->relay_node) { // Not already set
                            LOG_INFO("Update next hop of 0x%08x to 0x%x from ACK/reply (was relayer %d we were sole %d)", p->from,
                                     p->relay_node, wasAlreadyRelayer, weWereSoleRelayer);
                            origTx->next_hop = p->relay_node;
                        }
                        noteRouteLearned(p->from, p->relay_node, Time::stampMillis()); // M3: anchor freshness (hot or overflow route)
                        if (RouteHealth *h = findRouteHealth(p->from))
                            h->mainHops = ackHops < 0 ? 0xFF : (uint8_t)ackHops;
#if HAS_TRAFFIC_MANAGEMENT
                        // Mirror the confirmed (and now unique-resolved) hop into the TMM overflow cache so it
                        // survives even when the source isn't (or is no longer) in the hot NodeDB.
                        if (trafficManagementModule)
                            trafficManagementModule->setNextHop(p->from, p->relay_node);
#endif
                    }
                } else {
                    LOG_DEBUG("Not learning next hop for 0x%08x: relay byte 0x%x ambiguous/unknown; keep flooding", p->from,
                              p->relay_node);
                }
            } else if (weWereRelayer && !wasAlreadyRelayer) {
                // fw+ 13717: the ACK/reply came back through a neighbor that did not carry the original (a flood
                // found another way). Not proof enough for the main hop, but that neighbor reaches p->from.
                // fw+ 13719: only an observation: it shows who we hear, not who hears us.
                observeBackupCandidate(p, /*confirmed=*/false);
            }
        }
        if (!isToUs(p))
            cancelRelayAnsweredBy(p);
    }

    // fw+ 13717: any packet from a node we hold a route to shows which neighbor can reach it.
    if (!isAckorReply)
        observeBackupCandidate(p, /*confirmed=*/false);

    perhapsRebroadcast(p);

    // handle the packet as normal
    Router::sniffReceived(p, c);
}

/* Check if we should be rebroadcasting this packet if so, do so. */
// fw+: telemetry limiter. Off by default. In auto mode it only applies above the channel-utilization threshold.
bool NextHopRouter::isTelemetryRebroadcastLimited(const meshtastic_MeshPacket *p)
{
    (void)p;
    const auto &admin = moduleConfig.node_mod_admin;
    if (!admin.telemetry_limiter_enabled)
        return false;
    if (admin.telemetry_limiter_auto_chanutil_enabled &&
        airTime->channelUtilizationPercent() < (float)admin.telemetry_limiter_auto_chanutil_threshold)
        return false;

    const uint32_t now = millis();
    if (now - telemetryWindowStartMs >= 60000UL) {
        telemetryWindowStartMs = now;
        telemetryPacketsInWindow = 0;
    }
    if (telemetryPacketsInWindow >= admin.telemetry_limiter_packets_per_minute) {
        LOG_DEBUG("Telemetry limiter: limit reached (%u/min)", admin.telemetry_limiter_packets_per_minute);
        return true;
    }
    telemetryPacketsInWindow++;
    return false;
}

void NextHopRouter::rememberForwardedPosition(NodeNum nodeId, int32_t latitudeI, int32_t longitudeI, uint32_t nowMs)
{
    if (forwardedPositionsCount == FORWARDED_POSITIONS) {
        // table full: drop the oldest entry
        for (size_t i = 1; i < FORWARDED_POSITIONS; i++)
            forwardedPositions[i - 1] = forwardedPositions[i];
        forwardedPositionsCount--;
    }
    forwardedPositions[forwardedPositionsCount++] = {nodeId, latitudeI, longitudeI, nowMs};
}

// fw+: position limiter. A node's unchanged position is relayed at most once per threshold.
// The fork also accepts a small distance tolerance; this port compares coordinates exactly.
bool NextHopRouter::isPositionRebroadcastAllowed(const meshtastic_MeshPacket *p)
{
    const auto &admin = moduleConfig.node_mod_admin;
    if (!admin.position_limiter_enabled || admin.position_limiter_time_minutes_threshold == 0)
        return true;

    meshtastic_Position pos = meshtastic_Position_init_default;
    if (!pb_decode_from_bytes(p->decoded.payload.bytes, p->decoded.payload.size, &meshtastic_Position_msg, &pos))
        return true; // cannot decode: fail open

    const uint32_t now = millis();
    const uint32_t thresholdMs = admin.position_limiter_time_minutes_threshold * 60000UL;
    for (size_t i = 0; i < forwardedPositionsCount; i++) {
        ForwardedPosition &entry = forwardedPositions[i];
        if (entry.nodeId != p->from)
            continue;
        const bool unchanged = entry.latitudeI == pos.latitude_i && entry.longitudeI == pos.longitude_i;
        if (unchanged && (now - entry.lastRelayMs) < thresholdMs)
            return false;
        entry.latitudeI = pos.latitude_i;
        entry.longitudeI = pos.longitude_i;
        entry.lastRelayMs = now;
        return true;
    }
    rememberForwardedPosition(p->from, pos.latitude_i, pos.longitude_i, now);
    return true;
}

bool NextHopRouter::perhapsRebroadcast(const meshtastic_MeshPacket *p)
{
#if USERPREFS_BLOCK_POSITION_ON_EVENT_CHANNEL
    // Never relay coordinate-bearing packets on the event ("everyone") channel.
    // Closes the reliable-retransmit-dupe path that runs before handleReceived().
    if (isBlockedEventCoordinatePacket(p)) {
        return false;
    }
#endif

    // Check if traffic management wants to exhaust this packet's hops
    bool exhaustHops = false;
#if HAS_TRAFFIC_MANAGEMENT
    if (trafficManagementModule && trafficManagementModule->shouldExhaustHops(*p)) {
        exhaustHops = true;
    }
#endif

    // fw+ limiters: only for decoded packets we would relay (someone else's, not to us, hop budget left)
    if (p->which_payload_variant == meshtastic_MeshPacket_decoded_tag && !isToUs(p) && !isFromUs(p) && p->hop_limit > 0) {
        if (p->decoded.portnum == meshtastic_PortNum_TELEMETRY_APP && isTelemetryRebroadcastLimited(p))
            return false;
        if (p->decoded.portnum == meshtastic_PortNum_POSITION_APP && isBroadcast(p->to) && !isPositionRebroadcastAllowed(p))
            return false;
    }

    if (p->to == NODENUM_BROADCAST_NO_LORA)
        return false;

    // Allow rebroadcast if hop_limit > 0 OR if we're exhausting hops (which sets hop_limit = 0 but still needs one relay)
    if (!isToUs(p) && !isFromUs(p) && (p->hop_limit > 0 || exhaustHops)) {
        if (p->id != 0) {
            if (isRebroadcaster()) {
                // NOTE: this is a self-identity match (is the addressed next_hop OUR last byte?), so it
                // cannot be hardened with resolveLastByte() - a remote node that legitimately shares our
                // last byte will also match here and rebroadcast. That residual collision needs a wider
                // on-wire field to fix. M1/M2 instead shrink the blast radius by reducing how often an
                // ambiguous next_hop byte is ever learned (sniffReceived) or originated (getNextHop).
                if (p->next_hop == NO_NEXT_HOP_PREFERENCE || p->next_hop == nodeDB->getLastByteOfNodeNum(getNodeNum())) {
                    meshtastic_MeshPacket *tosend = packetPool.allocCopy(*p); // keep a copy because we will be sending it
                    if (!tosend)
                        return true;
                    useReceivedPayload(tosend); // forward the ciphertext as received, without re-encoding it
                    LOG_INFO("Rebroadcast msg from %x", p->relay_node);

                    // If exhausting hops, force hop_limit = 0 regardless of other logic
                    if (exhaustHops) {
                        tosend->hop_limit = 0;
                        LOG_INFO("Traffic management: exhaust hops for 0x%08x, hop_limit=0", getFrom(p));
                    } else if (shouldDecrementHopLimit(p)) {
                        // Use shared logic to determine if hop_limit should be decremented
                        tosend->hop_limit--; // bump down the hop count
                    } else {
                        LOG_INFO("favorite-ROUTER/CLIENT_BASE-to-ROUTER/CLIENT_BASE rebroadcast: keep hop_limit");
                    }
#if USERPREFS_EVENT_MODE
                    capEventRelayHops(tosend);
#endif

                    // fw+ opportunistic flooding: a broadcast relay waits a computed delay, and cancels if it hears the relay first
                    if (isOpportunisticEnabled() && isBroadcast(tosend->to)) {
                        const uint32_t delayMs = computeOpportunisticDelayMs(p);
                        if (delayMs > 0)
                            tosend->tx_after = millis() + delayMs;
                        opportunistic_scheduled++;
                    }

                    ErrorCode res =
                        (p->next_hop == NO_NEXT_HOP_PREFERENCE) ? FloodingRouter::send(tosend) : NextHopRouter::send(tosend);
                    if (res == ERRNO_SHOULD_RELEASE)
                        packetPool.release(tosend);
                    // Duplicates arrive encrypted; keep the portnum, but only for a copy the queue took
                    else if (res == ERRNO_OK && repeatScalingModule)
                        repeatScalingModule->noteScheduled(p);

                    return true;
                }
            } else {
                LOG_DEBUG("No rebroadcast: Role = CLIENT_MUTE or Rebroadcast Mode = NONE");
            }
        } else {
            LOG_DEBUG("Ignore 0 id broadcast");
        }
    }

    return false;
}

/**
 * Get the next hop for a destination, given the relay node
 * @return the node number of the next hop, 0 if no preference (fallback to FloodingRouter)
 */
std::optional<uint8_t> NextHopRouter::getNextHop(NodeNum to, uint8_t relay_node)
{
    if (isBroadcast(to))
        return std::nullopt;

    // fw+ 13714: a permanent manual entry comes first, unless it rests after failing or the manual hop is the one
    // that handed us the packet. The user chose this hop, so its byte is not checked against the neighbor list.
    uint8_t manualHop = NO_NEXT_HOP_PREFERENCE;
    if (const auto *m = findPermanentManualRoute(to)) {
        manualHop = nodeDB->getLastByteOfNodeNum(m->next_hop);
        if (manualHop != relay_node && !isManualRouteResting(to, Time::stampMillis())) {
            LOG_DEBUG("Next hop for 0x%08x is 0x%x (manual)", to, manualHop);
            return manualHop;
        }
    }

    // Hot store first: a direct array hit on the live NodeDB entry.
    meshtastic_NodeInfoLite *node = nodeDB->getMeshNode(to);
    if (node && node->next_hop && node->next_hop != manualHop) {
        // M3: proactively decay a stale or repeatedly-failing route back to flooding, so a dead hop
        // isn't trusted on the next DM's first (and on dense meshes, slowest) attempt. We only act on
        // a health record that still matches the stored byte; a next_hop set by another path (e.g.
        // TraceRouteModule) with no matching record is left authoritative.
        const RouteHealth *h = findRouteHealth(to);
        if (h && h->lastNextHop == node->next_hop && isRouteStale(*h, Time::stampMillis())) {
            LOG_INFO("Next hop 0x%x for 0x%08x stale (age/fails); flood and clear", node->next_hop, to);
            node->next_hop = NO_NEXT_HOP_PREFERENCE; // clear persisted route
            retireRoute(to, Time::stampMillis());    // fw+ 13717: drop the hop, keep (or make) the backup
#if HAS_TRAFFIC_MANAGEMENT
            // The TMM cache mirrors this hop. Left there, the fallback below would hand it straight
            // back on the next lookup, with no health record left to age it.
            if (trafficManagementModule)
                trafficManagementModule->clearNextHop(to);
#endif
            return std::nullopt;
        }

        // We are careful not to return the relay node as the next hop
        if (node->next_hop != relay_node) {
            // M1/M2: only emit a stored next_hop if its last byte still maps to a UNIQUE, currently
            // reachable direct neighbor. On a dense mesh the last byte collides, so an ambiguous byte
            // would unicast a hint toward the wrong physical node; if the neighbor has gone away we'd
            // unicast into a void. In both cases flood instead (managed flooding still delivers).
            ResolvedNode r = nodeDB->resolveLastByte(node->next_hop, /*requireDirectNeighbor=*/true);
            if (r.status == LastByteResolution::Unique)
                return node->next_hop;
            LOG_WARN("Next hop 0x%x for 0x%08x %s; set no pref", node->next_hop, to,
                     r.status == LastByteResolution::Ambiguous ? "ambiguous among neighbors" : "not a known neighbor");
        } else
            LOG_WARN("Next hop for 0x%08x is 0x%x, same as relayer; set no pref", to, node->next_hop);
    }

#if HAS_TRAFFIC_MANAGEMENT
    // Fallback: TMM overflow cache holds confirmed hops for nodes that have aged out of the hot store.
    // It is the same byte source/confidence as NodeInfoLite.next_hop, so it gets the same M1/M2/M3
    // protection: decay a stale/failing route, then only emit a byte that still resolves to a unique
    // reachable neighbor. Without this the overflow cache (which holds MORE bytes for MORE nodes) would
    // reintroduce exactly the silent-misroute that M1/M2 closes on the hot path.
    if (trafficManagementModule) {
        uint8_t hint = trafficManagementModule->getNextHopHint(to);
        if (hint && hint != relay_node) {
            const RouteHealth *h = findRouteHealth(to);
            if (h && h->lastNextHop == hint && isRouteStale(*h, Time::stampMillis())) {
                LOG_INFO("TMM next hop 0x%x for 0x%08x stale (age/fails); flood and clear", hint, to);
                trafficManagementModule->clearNextHop(to); // clear overflow route (setNextHop won't store 0)
                retireRoute(to, Time::stampMillis());      // fw+ 13717: drop the hop, keep (or make) the backup
                return std::nullopt;
            }
            ResolvedNode r = nodeDB->resolveLastByte(hint, /*requireDirectNeighbor=*/true);
            if (r.status == LastByteResolution::Unique) {
                LOG_TRACE("Next hop for 0x%08x is 0x%x (TMM cache)", to, hint);
                return hint;
            }
            LOG_WARN("TMM next hop 0x%x for 0x%08x %s; set no pref", hint, to,
                     r.status == LastByteResolution::Ambiguous ? "ambiguous among neighbors" : "not a known neighbor");
        }
    }
#endif

    return std::nullopt;
}

PendingPacket *NextHopRouter::findPendingPacket(GlobalPacketId key)
{
    auto old = pending.find(key); // If we have an old record, someone messed up because id got reused
    if (old != pending.end()) {
        return &old->second;
    } else
        return NULL;
}

/**
 * Stop any retransmissions we are doing of the specified node/packet ID pair
 */
bool NextHopRouter::stopRetransmission(NodeNum from, PacketId id)
{
    auto key = GlobalPacketId(from, id);
    return stopRetransmission(key);
}

void NextHopRouter::cancelRelayAnsweredBy(const meshtastic_MeshPacket *reply)
{
    // Unauthenticated: a relay cannot check Routing.ack_proof (see AckProof.h), so anyone holding the channel key can
    // forge this. Requiring the original's recipient as sender holds a forgery to what a genuine reply could do.
    const NodeNum origFrom = reply->to, answeredBy = reply->from;
    const PacketId origId = reply->decoded.request_id;
    if (answeredBy == 0 || isBroadcast(answeredBy))
        return;

    PendingPacket *retry = findPendingPacket(origFrom, origId);
    if (retry && retry->packet->to == answeredBy)
        stopRetransmission(origFrom, origId);

    if (iface && iface->cancelSendingTo(origFrom, origId, answeredBy)) {
        LOG_DEBUG("Answered elsewhere, cancel rebroadcast of 0x%08x", origId);
        removeRelayer(nodeDB->getLastByteOfNodeNum(getNodeNum()), origId, origFrom);
    }
}

bool NextHopRouter::roleAllowsCancelingFromTxQueue(const meshtastic_MeshPacket *p)
{
    // Return true if we're allowed to cancel a packet in the txQueue (so we may never transmit it even once)

    // Return false for roles like ROUTER, ROUTER_LATE which should always transmit the packet at least once.

    return roleAllowsCancelingDupe(p); // same logic as FloodingRouter::roleAllowsCancelingDupe
}

bool NextHopRouter::stopRetransmission(GlobalPacketId key)
{
    auto old = findPendingPacket(key);
    if (old) {
        auto p = old->packet;
        /* Only when we already transmitted a packet via LoRa, we will cancel the packet in the Tx queue
          to avoid canceling a transmission if it was ACKed super fast via MQTT */
        if (old->numRetransmissions < old->initialNumRetransmissions) {
            // We only cancel it if we are the original sender or if we're not a router(_late)
            if (isFromUs(p) || roleAllowsCancelingFromTxQueue(p)) {
                // remove the 'original' (identified by originator and packet->id) from the txqueue and free it
                cancelSending(getFrom(p), p->id);
            }
        }

        // Regardless of whether or not we canceled this packet from the txQueue, remove it from our pending list so it
        // doesn't get scheduled again. (This is the core of stopRetransmission.)
        auto numErased = pending.erase(key);
        assert(numErased == 1);

        // When we remove an entry from pending, always be sure to release the copy of the packet that was allocated in the
        // call to startRetransmission.
        packetPool.release(p);

        return true;
    } else
        return false;
}

/**
 * Add p to the list of packets to retransmit occasionally.  We will free it once we stop retransmitting.
 */
PendingPacket *NextHopRouter::startRetransmission(meshtastic_MeshPacket *p, uint8_t numReTx)
{
    auto id = GlobalPacketId(p);
    auto rec = PendingPacket(p, numReTx);

    stopRetransmission(getFrom(p), p->id);

    setNextTx(&rec);
    pending[id] = rec;

    return &pending[id];
}

/**
 * Do any retransmissions that are scheduled (FIXME - for the time being called from loop)
 */
int32_t NextHopRouter::doRetransmissions()
{
    // Same clock Throttle reads, so setNextTx() deadlines and this test can't diverge under an
    // injected test clock.
    uint32_t now = Time::stampMillis();
    int32_t d = INT32_MAX;

    // FIXME, we should use a better datastructure rather than walking through this map.
    // for(auto el: pending) {
    for (auto it = pending.begin(), nextIt = it; it != pending.end(); it = nextIt) {
        ++nextIt; // we use this odd pattern because we might be deleting it...
        auto &p = it->second;

        bool stillValid = true; // assume we'll keep this record around

        // Judged against the snapshot above, so one pass sees one instant and the 49.7 day wrap
        // can't stall retransmission.
        if (Throttle::deadlinePassedAt(now, p.nextTxMsec)) {
            if (iface && iface->findInTxQueue(getFrom(p.packet), p.packet->id)) {
                // Previous attempt is still waiting in the radio TX queue; defer retry timer
                // without enqueuing a duplicate copy, burning a retry attempt, or penalizing route health.
                setNextTx(&p);
            } else if (p.numRetransmissions == 0) {
                if (isFromUs(p.packet)) {
                    LOG_DEBUG("Reliable send failed, return nak fr=0x%08x,to=0x%08x,id=0x%08x", p.packet->from, p.packet->to,
                              p.packet->id);
                    sendAckNak(meshtastic_Routing_Error_MAX_RETRANSMIT, getFrom(p.packet), p.packet->id, p.packet->channel);
                }
                // Note: we don't stop retransmission here, instead the Nak packet gets processed in sniffReceived
                stopRetransmission(it->first);
                stillValid = false; // just deleted it
            } else {
                LOG_DEBUG("Send retransmission fr=0x%08x,to=0x%08x,id=0x%08x, tries left=%d", p.packet->from, p.packet->to,
                          p.packet->id, p.numRetransmissions);

                if (!isBroadcast(p.packet->to)) {
                    if (p.numRetransmissions == 1 && (tryLearnedAfterManualHop(p) || tryBackupNextHop(p))) {
                        // fw+ 13714 / 13712: one extra directed try, via the learned hop after an un-ACKed manual
                        // hop, else via the route's backup. The flood stays the last resort, so the retry count is
                        // kept for the next round.
                        setNextTx(&p);
                        d = min((int32_t)(p.nextTxMsec - now), d);
                        continue;
                    } else if (p.numRetransmissions == 1) {
                        // Last retransmission: this directed delivery went un-ACKed. Record the failure
                        // (M3 - accumulates across DMs to age out a flapping/dead route) and reset
                        // next_hop so the final try falls back to FloodingRouter.
                        noteRouteFailure(p.packet->to);
                        p.packet->next_hop = NO_NEXT_HOP_PREFERENCE;
                        // Also reset it in the nodeDB
                        meshtastic_NodeInfoLite *sentTo = nodeDB->getMeshNode(p.packet->to);
                        if (sentTo) {
                            LOG_INFO("Reset next hop for dest 0x%08x", p.packet->to);
                            sentTo->next_hop = NO_NEXT_HOP_PREFERENCE;
                        }
#if HAS_TRAFFIC_MANAGEMENT
                        if (trafficManagementModule) {
                            trafficManagementModule->clearNextHop(p.packet->to);
                        }
#endif
                        if (auto *copy = packetPool.allocCopy(*p.packet)) {
                            if (FloodingRouter::send(copy) == ERRNO_SHOULD_RELEASE)
                                packetPool.release(copy);
                        }
                    } else {
#if NEXTHOP_EARLY_FLOOD_ON_UNVERIFIED
                        // M4 (gated): if the route isn't proven healthy, don't spend a second directed
                        // attempt - start flooding one retry sooner to cut recovery latency. A verified
                        // route (fresh, zero recent failures) keeps the unchanged directed-retry path so
                        // the sparse-mesh happy path is untouched.
                        RouteHealth *h = findRouteHealth(p.packet->to);
                        bool verified = h && h->consecutiveFailures == 0 && !isRouteStale(*h, now);
                        if (!verified) {
                            p.packet->next_hop = NO_NEXT_HOP_PREFERENCE;
                            meshtastic_NodeInfoLite *sentTo = nodeDB->getMeshNode(p.packet->to);
                            if (sentTo)
                                sentTo->next_hop = NO_NEXT_HOP_PREFERENCE;
                            if (auto *copy = packetPool.allocCopy(*p.packet)) {
                                if (FloodingRouter::send(copy) == ERRNO_SHOULD_RELEASE)
                                    packetPool.release(copy);
                            }
                        } else {
                            if (auto *copy = packetPool.allocCopy(*p.packet)) {
                                if (sendWithNextHop(copy, false) == ERRNO_SHOULD_RELEASE)
                                    packetPool.release(copy);
                            }
                        }
#else
                        if (auto *copy = packetPool.allocCopy(*p.packet)) {
                            if (sendWithNextHop(copy, false) == ERRNO_SHOULD_RELEASE)
                                packetPool.release(copy);
                        }
#endif
                    }
                } else {
                    // Note: we call the superclass version because we don't want to have our version of send() add a new
                    // retransmission record
                    if (auto *copy = packetPool.allocCopy(*p.packet)) {
                        if (FloodingRouter::send(copy) == ERRNO_SHOULD_RELEASE)
                            packetPool.release(copy);
                    }
                }

                // Queue again
                --p.numRetransmissions;
                setNextTx(&p);
            }
        }

        if (stillValid) {
            // Update our desired sleep delay
            int32_t t = p.nextTxMsec - now;

            d = min(t, d);
        }
    }

    return d;
}

void NextHopRouter::setNextTx(PendingPacket *pending)
{
    assert(iface);
    auto d = iface->getRetransmissionMsec(pending->packet);
    pending->nextTxMsec = Time::getMillis() + d;
    LOG_TRACE("Next retransmission in %u msecs", d);
    printPacket("", pending->packet);
    setReceivedMessage(); // Run ASAP, so we can figure out our correct sleep time
}

// ---------------------------------------------------------------------------
// M3: RAM route-health table. Bounded array with reuse-oldest eviction (same discipline as
// PacketHistory). All age comparisons use unsigned subtraction so they survive the 49.7-day millis()
// rollover. dest == 0 marks an empty slot; learnedAtMsec is normalized to 1 on write so an occupied
// slot is never read as infinitely old.
// ---------------------------------------------------------------------------

// fw+ 13717: a backup is always set together with its kind; clear them together too.
static void clearBackup(RouteHealth &h)
{
    h.backupNextHop = NO_NEXT_HOP_PREFERENCE;
    h.backupKind = BACKUP_NONE;
}

RouteHealth *NextHopRouter::findRouteHealth(NodeNum dest)
{
    if (dest == 0 || !routeHealth)
        return nullptr;
    for (uint16_t i = 0; i < ROUTE_HEALTH_MAX; i++)
        if (routeHealth[i].dest == dest)
            return &routeHealth[i];
    return nullptr;
}

RouteHealth *NextHopRouter::getOrAllocRouteHealth(NodeNum dest, uint32_t now)
{
    if (dest == 0 || !routeHealth)
        return nullptr;

    RouteHealth *oldest = &routeHealth[0];
    RouteHealth *freeSlot = nullptr;
    for (uint16_t i = 0; i < ROUTE_HEALTH_MAX; i++) {
        RouteHealth &h = routeHealth[i];
        if (h.dest == dest)
            return &h; // existing record
        if (h.dest == 0) {
            if (!freeSlot)
                freeSlot = &h; // remember the first free slot; prefer it over evicting
            continue;
        }
        // Track the oldest occupied slot in case the table is full (rollover-safe).
        if ((uint32_t)(now - h.learnedAtMsec) > (uint32_t)(now - oldest->learnedAtMsec))
            oldest = &h;
    }
    // Claim the free slot if there is one, else reuse the oldest. Reset before use and stamp the dest
    // so the record is findable.
    RouteHealth *slot = freeSlot ? freeSlot : oldest;
    *slot = RouteHealth{};
    slot->dest = dest;
    return slot;
}

void NextHopRouter::noteRouteLearned(NodeNum dest, uint8_t nextHop, uint32_t now)
{
    if (dest == 0 || nextHop == NO_NEXT_HOP_PREFERENCE)
        return;
    RouteHealth *h = getOrAllocRouteHealth(dest, now);
    if (!h)
        return;
    // A genuinely new next hop earns a clean slate; re-learning the SAME hop keeps the accumulated
    // failure count so an asymmetric reverse path that keeps re-teaching a dead forward hop still ages
    // out instead of resetting the counter every time.
    if (h->lastNextHop != nextHop) {
        // fw+ 13712: the hop we are replacing becomes the backup, unless it had already failed out.
        const uint8_t oldHop = h->lastNextHop;
        const bool oldHopUsable = oldHop != NO_NEXT_HOP_PREFERENCE && h->consecutiveFailures < ROUTE_FAILURE_THRESHOLD;
        if (h->backupNextHop == nextHop)
            clearBackup(*h); // the backup is the main hop now
        h->lastNextHop = nextHop;
        h->consecutiveFailures = 0;
        h->candidateHop = NO_NEXT_HOP_PREFERENCE; // fw+ 13722: a clean slate for the new main hop
        h->candidateCount = 0;
        h->mainHops = 0xFF;
        h->hopScore = 128;
        if (oldHopUsable)
            offerBackupNextHop(*h, oldHop, BACKUP_CONFIRMED, 0xFF, now);
    } else {
        // fw+ 13722: the same main hop confirmed again: a success, and no other relay is "in a row" any more.
        h->hopScore += (uint8_t)((255 - h->hopScore) >> 3);
        h->candidateHop = NO_NEXT_HOP_PREFERENCE;
        h->candidateCount = 0;
    }
    // `now` is a parameter, so guard at the store too: 0 is the empty-slot marker.
    h->learnedAtMsec = Time::skipZero(now);
}

bool NextHopRouter::holdMainHop(NodeNum dest, uint8_t newHop, int8_t hops, uint32_t now)
{
    RouteHealth *h = findRouteHealth(dest);
    meshtastic_NodeInfoLite *n = nodeDB ? nodeDB->getMeshNode(dest) : nullptr;
    // Only a main hop that is in force: a record, the stored hop agreeing with it, a different relay on the ACK.
    if (!h || !n || h->lastNextHop == NO_NEXT_HOP_PREFERENCE || n->next_hop != h->lastNextHop || h->lastNextHop == newHop ||
        findPermanentManualRoute(dest))
        return false;
    // Not proven healthy (failures, too old, an unreliable score): the new relay may take over at once.
    if (h->consecutiveFailures > 0 || isRouteStale(*h, now) || h->hopScore < MAIN_HOP_HEALTHY_SCORE)
        return false;
    // A shorter way is worth the change.
    if (hops >= 0 && h->mainHops != 0xFF && (uint8_t)hops < h->mainHops)
        return false;
    if (h->candidateHop != newHop) {
        h->candidateHop = newHop;
        h->candidateCount = 1;
    } else if (h->candidateCount < 255) {
        h->candidateCount++;
    }
    if (h->candidateCount >= MAIN_HOP_SWITCH_CONFIRMATIONS)
        return false; // the second ACK in a row through the same other relay: it takes over
    offerBackupNextHop(*h, newHop, BACKUP_CONFIRMED, hops < 0 ? 0xFF : (uint8_t)hops, now);
    return true;
}

void NextHopRouter::noteRouteLearnedElsewhere(NodeNum dest, uint8_t nextHop)
{
    noteRouteLearned(dest, nextHop, Time::stampMillis());
}

void NextHopRouter::noteRouteSuccess(NodeNum dest, uint32_t now)
{
    noteManualRouteSuccess(dest); // fw+ 13714
    RouteHealth *h = findRouteHealth(dest);
    if (!h)
        return; // only routes we actually learned have health to refresh
    h->consecutiveFailures = 0;
    h->hopScore += (uint8_t)((255 - h->hopScore) >> 3); // fw+ 13722
    h->learnedAtMsec = Time::skipZero(now); // a parameter, so guard at the store too
}

void NextHopRouter::noteRouteFailure(NodeNum dest)
{
    RouteHealth *h = findRouteHealth(dest);
    if (!h)
        return; // nothing to penalize (we were flooding, or never learned a route here)
    if (h->consecutiveFailures < 255)
        h->consecutiveFailures++;
    h->hopScore -= (uint8_t)(h->hopScore >> 2); // fw+ 13722
}

bool NextHopRouter::isRouteStale(const RouteHealth &h, uint32_t now) const
{
    if (h.consecutiveFailures >= ROUTE_FAILURE_THRESHOLD)
        return true;
    return (uint32_t)(now - h.learnedAtMsec) >= ROUTE_TTL_MSEC;
}

uint32_t NextHopRouter::resetRoutingTable()
{
    uint32_t cleared = 0;
    for (size_t i = 0; i < nodeDB->getNumMeshNodes(); i++) {
        meshtastic_NodeInfoLite *n = nodeDB->getMeshNodeByIndex(i);
        if (n && n->next_hop != NO_NEXT_HOP_PREFERENCE) {
            n->next_hop = NO_NEXT_HOP_PREFERENCE;
            cleared++;
        }
    }
    clearAllRouteHealth();
    for (auto &m : manualHealth) // fw+ 13714: manual entries stay, their failures are forgotten
        m = ManualRouteHealth{};
    return cleared;
}

void NextHopRouter::clearRouteHealth(NodeNum dest)
{
    RouteHealth *h = findRouteHealth(dest);
    if (h)
        *h = RouteHealth{};
}

void NextHopRouter::clearAllRouteHealth()
{
    if (!routeHealth)
        return;
    for (uint16_t i = 0; i < ROUTE_HEALTH_MAX; i++)
        routeHealth[i] = RouteHealth{};
}

void NextHopRouter::retireRoute(NodeNum dest, uint32_t now)
{
    RouteHealth *h = findRouteHealth(dest);
    if (!h)
        return;
    const uint8_t oldHop = h->lastNextHop;
    const bool agedOnly = h->consecutiveFailures < ROUTE_FAILURE_THRESHOLD;
    h->lastNextHop = NO_NEXT_HOP_PREFERENCE;
    h->consecutiveFailures = 0;
    // A hop that only went unconfirmed for a while may well still work; one that failed out does not. (The backup
    // is never the learned hop, so a failed hop leaves the backup as it is.)
    if (agedOnly)
        offerBackupNextHop(*h, oldHop, BACKUP_CONFIRMED, 0xFF, now);
}

void NextHopRouter::offerBackupNextHop(RouteHealth &h, uint8_t hop, uint8_t kind, uint8_t hops, uint32_t now)
{
    if (hop == NO_NEXT_HOP_PREFERENCE || hop == h.lastNextHop)
        return;
    now = Time::skipZero(now);
    if (hop == h.backupNextHop) {
        // Seen working again: refresh it, so a confirmed backup keeps its hold while its hop is alive.
        h.backupAtMsec = now;
        if (kind > h.backupKind)
            h.backupKind = kind;
        if (hops < h.backupHops)
            h.backupHops = hops;
        return;
    }
    if (kind < BACKUP_TRACED && h.backupKind == BACKUP_TRACED && h.backupNextHop != NO_NEXT_HOP_PREFERENCE &&
        (uint32_t)(now - h.backupAtMsec) < BACKUP_TRACED_HOLD_MSEC)
        return; // a hop our own traceroute went out through is not displaced by what we merely heard
    if (kind == BACKUP_OBSERVED && h.backupNextHop != NO_NEXT_HOP_PREFERENCE) {
        const uint32_t age = (uint32_t)(now - h.backupAtMsec);
        if (h.backupKind == BACKUP_CONFIRMED && age < BACKUP_CONFIRMED_HOLD_MSEC)
            return; // an observation does not displace a hop that carried traffic recently
        if (h.backupKind == BACKUP_OBSERVED && hops >= h.backupHops && age < BACKUP_OBSERVED_HOLD_MSEC)
            return; // no better and the current one is fresh: no flapping between neighbors
    }
    LOG_DEBUG("Backup next hop of 0x%08x: 0x%x (%s, %u hops)", h.dest, hop, kind == BACKUP_TRACED ? "traced" : kind == BACKUP_CONFIRMED ? "confirmed" : "observed",
              hops);
    h.backupNextHop = hop;
    h.backupKind = kind;
    h.backupHops = hops;
    h.backupAtMsec = now;
}

void NextHopRouter::observeBackupCandidate(const meshtastic_MeshPacket *p, bool confirmed)
{
    if (!p || !nodeDB || p->from == 0 || isFromUs(p) || isBroadcast(p->from))
        return;
    const uint8_t relay = p->relay_node;
    const uint8_t ourRelayID = nodeDB->getLastByteOfNodeNum(getNodeNum());
    if (relay == NO_RELAY_NODE || relay == ourRelayID)
        return;
    RouteHealth *h = findRouteHealth(p->from);
    const meshtastic_NodeInfoLite *n = nodeDB->getMeshNode(p->from);
    const uint8_t storedHop = n ? n->next_hop : NO_NEXT_HOP_PREFERENCE;
    const auto *m = findPermanentManualRoute(p->from);
    // Only for a node we route to already (a record, a stored hop or a permanent manual entry).
    if (!h && storedHop == NO_NEXT_HOP_PREFERENCE && !m)
        return;
    if ((h && relay == h->lastNextHop) || relay == storedHop || (m && relay == nodeDB->getLastByteOfNodeNum(m->next_hop)))
        return; // already the main or the manual hop
    // A neighbor that got this packet from us would only send traffic for p->from back to us.
    if (wasRelayer(ourRelayID, p->id, p->from))
        return;
    if (nodeDB->resolveLastByte(relay, /*requireDirectNeighbor=*/true).status != LastByteResolution::Unique)
        return;
    const uint32_t now = Time::stampMillis();
    if (!h) {
        // Its hop learned before the last reboot, or its record was evicted: claim a free slot, never evict a learned
        // route for this. lastNextHop stays unset, so the stored hop keeps the standing it had without a record (no
        // ageing out); it only gains a backup.
        for (uint16_t i = 0; routeHealth && i < ROUTE_HEALTH_MAX && !h; i++) {
            if (routeHealth[i].dest == 0) {
                h = &routeHealth[i];
                *h = RouteHealth{};
                h->dest = p->from;
                h->learnedAtMsec = Time::skipZero(now);
            }
        }
        if (!h)
            return;
    }
    const int8_t hops = getHopsAway(*p);
    offerBackupNextHop(*h, relay, confirmed ? BACKUP_CONFIRMED : BACKUP_OBSERVED, hops < 0 ? 0xFF : (uint8_t)hops, now);
}

void NextHopRouter::noteTracedBackup(NodeNum dest, uint8_t hopByte, uint8_t hops, NodeNum hopNode)
{
    if (!nodeDB || dest == 0 || isBroadcast(dest) || hopByte == NO_NEXT_HOP_PREFERENCE)
        return;
    if (hopByte == nodeDB->getLastByteOfNodeNum(getNodeNum()))
        return;
    RouteHealth *h = findRouteHealth(dest);
    meshtastic_NodeInfoLite *n = nodeDB->getMeshNode(dest);
    const auto *m = findPermanentManualRoute(dest);
    const uint8_t storedHop = n ? n->next_hop : NO_NEXT_HOP_PREFERENCE;
    // Only for a node we route to already, as for every other backup.
    if (!h && storedHop == NO_NEXT_HOP_PREFERENCE && !m) {
        LOG_INFO("Traced backup for 0x%08x not saved: no route to it", dest);
        return;
    }
    // The route array is unauthenticated, so the node it names must be one we know. fw+ 13722: the trace went out through
    // it, so it need not be a fresh direct neighbor in the NodeDB (we may hear it only through others), and its byte may
    // fit several neighbors; the full number from the trace settles which node it is.
    const meshtastic_NodeInfoLite *hopInfo = hopNode ? nodeDB->getMeshNode(hopNode) : nullptr;
    const bool hopKnown = hopInfo && !nodeInfoLiteIsIgnored(hopInfo) && nodeDB->getLastByteOfNodeNum(hopNode) == hopByte;
    if (!hopKnown && nodeDB->resolveLastByte(hopByte, /*requireDirectNeighbor=*/true).status == LastByteResolution::None) {
        LOG_INFO("Traced backup 0x%x for 0x%08x not saved: 0x%08x is not a node we know", hopByte, dest, hopNode);
        return;
    }
    const uint32_t now = Time::stampMillis();
    // fw+ 13723: a destination with a permanent manual entry: the refresh doubles as a test of it. The trace went out
    // through the first hop it names; when that is the manual hop, the manual route works (failures forgotten, rest ends).
    if (m) {
        if (hopByte == nodeDB->getLastByteOfNodeNum(m->next_hop)) {
            LOG_INFO("Manual next hop 0x%x of 0x%08x works: the traceroute went out and back through it", hopByte, dest);
            noteManualRouteSuccess(dest);
            noteManualAlternative(dest, NO_NEXT_HOP_PREFERENCE);
            return;
        }
        noteManualAlternative(dest, hopByte);
        LOG_INFO("Manual next hop 0x%x of 0x%08x not used by the traceroute (it went via 0x%x)",
                 nodeDB->getLastByteOfNodeNum(m->next_hop), dest, hopByte);
    }
    // The main hop expired (unconfirmed for too long, or failed out) and a trace has just shown a working way: that is
    // the main hop now (the expired one becomes the backup), not merely a backup. A permanent manual hop stays.
    if (!m && h && h->lastNextHop != NO_NEXT_HOP_PREFERENCE && isRouteStale(*h, now)) {
        LOG_INFO("Main next hop 0x%x of 0x%08x expired; traceroute shows 0x%x", h->lastNextHop, dest, hopByte);
        if (n)
            n->next_hop = hopByte;
        noteRouteLearned(dest, hopByte, now);
#if HAS_TRAFFIC_MANAGEMENT
        if (trafficManagementModule)
            trafficManagementModule->setNextHop(dest, hopByte);
#endif
        return;
    }
    if ((h && hopByte == h->lastNextHop) || hopByte == storedHop || (m && hopByte == nodeDB->getLastByteOfNodeNum(m->next_hop)))
        return; // already the main or the manual hop
    if (!h) {
        for (uint16_t i = 0; routeHealth && i < ROUTE_HEALTH_MAX && !h; i++) {
            if (routeHealth[i].dest == 0) {
                h = &routeHealth[i];
                *h = RouteHealth{};
                h->dest = dest;
                h->learnedAtMsec = Time::skipZero(now);
            }
        }
        if (!h)
            return;
    }
    offerBackupNextHop(*h, hopByte, BACKUP_TRACED, hops, now);
}

bool NextHopRouter::tryBackupNextHop(PendingPacket &pending)
{
    meshtastic_MeshPacket *pkt = pending.packet;
    RouteHealth *h = findRouteHealth(pkt->to);
    // fw+ 13717: only after a directed try went un-ACKed (a DM that is flooding already keeps flooding), and not for a
    // destination with a permanent manual entry: that one gets a single alternative, in tryLearnedAfterManualHop.
    if (!h || pkt->next_hop == NO_NEXT_HOP_PREFERENCE || h->backupNextHop == NO_NEXT_HOP_PREFERENCE ||
        h->backupNextHop == pkt->next_hop || findPermanentManualRoute(pkt->to))
        return false;
    // fw+ 13722: a backup that was only heard (never carried traffic or traced) and not seen for 30 minutes may be gone.
    if (h->backupKind == BACKUP_OBSERVED &&
        (uint32_t)(Time::stampMillis() - h->backupAtMsec) >= BACKUP_OBSERVED_USE_MAX_MSEC) {
        clearBackup(*h);
        return false;
    }
    const uint8_t backup = h->backupNextHop;
    const uint8_t backupKind = h->backupKind;
    // Use the backup only once per route, and only while its byte still names one reachable neighbor.
    clearBackup(*h);
    // fw+ 13722: a traced backup is a hop our own trace went out through: it need not be a fresh direct neighbor and its
    // byte may fit several nodes. The others need exactly one reachable direct neighbor.
    if (backupKind != BACKUP_TRACED &&
        nodeDB->resolveLastByte(backup, /*requireDirectNeighbor=*/true).status != LastByteResolution::Unique)
        return false;
    // A neighbor that already relayed this packet (often the one we got it from) would only send it back to us.
    if (wasRelayer(backup, pkt->id, getFrom(pkt)))
        return false;

    LOG_INFO("Next hop 0x%x for 0x%08x un-ACKed; try backup 0x%x before flooding", pkt->next_hop, pkt->to, backup);
    // Promote the backup: later packets go its way, and its own failures age it out like any learned hop.
    h->lastNextHop = backup;
    h->consecutiveFailures = 0;
    h->learnedAtMsec = Time::skipZero(Time::stampMillis());
    pkt->next_hop = backup;
    if (meshtastic_NodeInfoLite *sentTo = nodeDB->getMeshNode(pkt->to))
        sentTo->next_hop = backup;
#if HAS_TRAFFIC_MANAGEMENT
    if (trafficManagementModule)
        trafficManagementModule->setNextHop(pkt->to, backup);
#endif
    if (auto *copy = packetPool.allocCopy(*pkt)) {
        copy->relay_node = nodeDB->getLastByteOfNodeNum(getNodeNum());
        if (Router::send(copy) == ERRNO_SHOULD_RELEASE)
            packetPool.release(copy);
    }
    return true;
}

// fw+ 13719: the node a next-hop byte stands for, when exactly one direct neighbor has it; 0 otherwise (the byte alone
// is all that is stored for a learned hop).
uint32_t NextHopRouter::fullNodeOfHop(uint8_t hop)
{
    if (hop == NO_NEXT_HOP_PREFERENCE || !nodeDB)
        return 0;
    ResolvedNode r = nodeDB->resolveLastByte(hop, /*requireDirectNeighbor=*/true);
    return r.status == LastByteResolution::Unique ? r.num : 0;
}

std::vector<NextHopRouter::PublicRouteEntry> NextHopRouter::getRouteSnapshot()
{
    std::vector<PublicRouteEntry> out;
    if (!nodeDB)
        return out;
    const NodeNum self = nodeDB->getNodeNum();
    const uint32_t now = Time::stampMillis();
    // fw+ 13714: permanent manual entries first, with the learned hop (or the route's backup) as their backup
    if (moduleConfig.has_manual_routes) {
        const auto &cfg = moduleConfig.manual_routes;
        for (pb_size_t i = 0; i < cfg.routes_count; i++) {
            const auto &r = cfg.routes[i];
            if (!r.permanent)
                continue;
            PublicRouteEntry e{r.dest, nodeDB->getLastByteOfNodeNum(r.next_hop), NO_NEXT_HOP_PREFERENCE, 0, 0};
            e.manual = true;
            e.next_hop_node = r.next_hop; // the list keeps the full number
            const meshtastic_NodeInfoLite *n = nodeDB->getMeshNode(r.dest);
            const RouteHealth *h = findRouteHealth(r.dest);
            if (n && n->next_hop != NO_NEXT_HOP_PREFERENCE && n->next_hop != e.next_hop)
                e.backup_next_hop = n->next_hop;
            else if (h && h->backupNextHop != e.next_hop)
                e.backup_next_hop = h->backupNextHop;
            for (const auto &m : manualHealth)
                if (m.dest == r.dest)
                    e.consecutive_failures = m.failures;
            e.backup_next_hop_node = fullNodeOfHop(e.backup_next_hop);
            out.push_back(e);
        }
    }
    for (size_t i = 0; i < nodeDB->getNumMeshNodes(); ++i) {
        const meshtastic_NodeInfoLite *n = nodeDB->getMeshNodeByIndex(i);
        if (!n || n->num == self || n->next_hop == NO_NEXT_HOP_PREFERENCE || findPermanentManualRoute(n->num))
            continue;
        PublicRouteEntry e{n->num, n->next_hop, NO_NEXT_HOP_PREFERENCE, 0, 0};
        const RouteHealth *h = findRouteHealth(n->num);
        if (h && h->lastNextHop == n->next_hop) {
            e.backup_next_hop = h->backupNextHop;
            e.consecutive_failures = h->consecutiveFailures;
            e.age_secs = (uint32_t)(now - h->learnedAtMsec) / 1000;
        } else {
            e.age_secs = sinceLastSeen(n); // learned before the last reboot: no health record
            // fw+ 13717: a record holding only a backup (claimed by observeBackupCandidate)
            if (h && h->lastNextHop == NO_NEXT_HOP_PREFERENCE && h->backupNextHop != n->next_hop)
                e.backup_next_hop = h->backupNextHop;
        }
        e.next_hop_node = fullNodeOfHop(e.next_hop);
        e.backup_next_hop_node = fullNodeOfHop(e.backup_next_hop);
        out.push_back(e);
    }
    return out;
}

// ---------------------------------------------------------------------------
// fw+ 13714: manual next hops (moduleConfig.manual_routes, set from the app over admin).
// ---------------------------------------------------------------------------

void NextHopRouter::sanitizeManualRoutes(meshtastic_ModuleConfig_ManualRoutesConfig &cfg)
{
    const NodeNum self = nodeDB ? nodeDB->getNodeNum() : 0;
    pb_size_t kept = 0;
    for (pb_size_t i = 0; i < cfg.routes_count; i++) {
        const auto r = cfg.routes[i];
        if (r.dest == 0 || r.next_hop == 0 || isBroadcast(r.dest) || isBroadcast(r.next_hop) || r.dest == self ||
            r.next_hop == self)
            continue;
        pb_size_t j = 0;
        while (j < kept && cfg.routes[j].dest != r.dest)
            j++;
        cfg.routes[j] = r; // a later entry for the same destination replaces the earlier one
        if (j == kept)
            kept++;
    }
    cfg.routes_count = kept;
}

void NextHopRouter::fillManualRoutesPage(meshtastic_ModuleConfig_ManualRoutesConfig &out, uint32_t offset)
{
    out = meshtastic_ModuleConfig_ManualRoutesConfig_init_zero;
    const uint32_t total = moduleConfig.has_manual_routes ? moduleConfig.manual_routes.routes_count : 0;
    out.max_routes = MANUAL_ROUTES_MAX;
    out.total = total;
    out.offset = offset;
    for (uint32_t i = offset; i < total && out.routes_count < MANUAL_ROUTES_PAGE; i++)
        out.routes[out.routes_count++] = moduleConfig.manual_routes.routes[i];
}

NextHopRouter::ManualUpload NextHopRouter::receiveManualRoutes(const meshtastic_ModuleConfig_ManualRoutesConfig &chunk)
{
    const uint32_t now = Time::skipZero(Time::stampMillis());
    if (chunk.offset == 0) {
        manualUpload.clear(); // a new upload (or a whole list in one chunk)
    } else if (chunk.offset > manualUpload.size() || (uint32_t)(now - manualUploadAtMsec) > MANUAL_ROUTES_UPLOAD_TIMEOUT_MSEC) {
        LOG_WARN("Manual next hops: chunk at %u does not follow the %u collected; upload dropped", (unsigned)chunk.offset,
                 (unsigned)manualUpload.size());
        manualUpload.clear();
        manualUpload.shrink_to_fit();
        return ManualUpload::Dropped;
    } else {
        manualUpload.resize(chunk.offset); // a chunk sent again replaces the one collected from that offset on
    }
    for (pb_size_t i = 0; i < chunk.routes_count && manualUpload.size() < MANUAL_ROUTES_MAX; i++)
        manualUpload.push_back(chunk.routes[i]);
    manualUploadAtMsec = now;
    if (chunk.more)
        return ManualUpload::Collected;

    auto &cfg = moduleConfig.manual_routes;
    std::vector<NodeNum> removedCandidates; // fw+ 13723: the permanent entries of the list being replaced
    if (moduleConfig.has_manual_routes)
        for (pb_size_t i = 0; i < cfg.routes_count; i++)
            if (cfg.routes[i].permanent)
                removedCandidates.push_back(cfg.routes[i].dest);
    cfg = meshtastic_ModuleConfig_ManualRoutesConfig_init_zero; // the limit, total, offset and flag are never stored
    for (const auto &r : manualUpload)
        cfg.routes[cfg.routes_count++] = r;
    manualUpload.clear();
    manualUpload.shrink_to_fit();
    sanitizeManualRoutes(cfg);
    moduleConfig.has_manual_routes = true;
    LOG_INFO("Manual next hops: list replaced, %u entries", (unsigned)cfg.routes_count);
    for (NodeNum dest : removedCandidates)
        if (!findPermanentManualRoute(dest))
            promoteAfterManualRemoval(dest); // before applyManualRoutes forgets what the tests found
    applyManualRoutes();
    return ManualUpload::Applied;
}

void NextHopRouter::applyManualRoutes()
{
    for (auto &m : manualHealth)
        m = ManualRouteHealth{};
    if (!moduleConfig.has_manual_routes)
        return;
    const uint32_t now = Time::stampMillis();
    const auto &cfg = moduleConfig.manual_routes;
    for (pb_size_t i = 0; i < cfg.routes_count; i++) {
        const auto &r = cfg.routes[i];
        if (r.permanent)
            continue;
        // Not permanent: set it like a hop learned from an ACK; the usual rules may replace it later.
        meshtastic_NodeInfoLite *n = nodeDB->getMeshNode(r.dest);
        if (!n) {
            LOG_INFO("Manual next hop for 0x%08x not set: not in the NodeDB", r.dest);
            continue;
        }
        const uint8_t hop = nodeDB->getLastByteOfNodeNum(r.next_hop);
        n->next_hop = hop;
        noteRouteLearned(r.dest, hop, now);
#if HAS_TRAFFIC_MANAGEMENT
        if (trafficManagementModule)
            trafficManagementModule->setNextHop(r.dest, hop);
#endif
        LOG_INFO("Manual next hop for 0x%08x set to 0x%x (not permanent)", r.dest, hop);
    }
}

const meshtastic_ModuleConfig_ManualRoutesConfig_Route *NextHopRouter::findPermanentManualRoute(NodeNum dest) const
{
    if (!moduleConfig.has_manual_routes || dest == 0)
        return nullptr;
    const auto &cfg = moduleConfig.manual_routes;
    for (pb_size_t i = 0; i < cfg.routes_count; i++)
        if (cfg.routes[i].permanent && cfg.routes[i].dest == dest)
            return &cfg.routes[i];
    return nullptr;
}

bool NextHopRouter::isManualRouteResting(NodeNum dest, uint32_t now)
{
    for (auto &m : manualHealth) {
        if (m.dest != dest)
            continue;
        if (m.failures < ROUTE_FAILURE_THRESHOLD)
            return false;
        if ((uint32_t)(now - m.restingSinceMsec) < MANUAL_ROUTE_REST_MSEC)
            return true;
        // Rested long enough: one more chance, and back to resting after its next failure.
        m.failures = ROUTE_FAILURE_THRESHOLD - 1;
        LOG_INFO("Manual next hop for 0x%08x rested; try it again", dest);
        return false;
    }
    return false;
}

void NextHopRouter::noteManualRouteFailure(NodeNum dest, uint32_t now)
{
    ManualRouteHealth *slot = nullptr;
    for (auto &m : manualHealth) {
        if (m.dest == dest) {
            slot = &m;
            break;
        }
        if (!slot && m.dest == 0)
            slot = &m;
    }
    if (!slot)
        slot = &manualHealth[0]; // every slot names another destination (entries removed since): reuse one
    if (slot->dest != dest)
        *slot = ManualRouteHealth{};
    slot->dest = dest;
    if (slot->failures < 255)
        slot->failures++;
    if (slot->failures == ROUTE_FAILURE_THRESHOLD) {
        slot->restingSinceMsec = Time::skipZero(now);
        LOG_INFO("Manual next hop for 0x%08x failed %u times; use the learned hop for %u min", dest, slot->failures,
                 (unsigned)(MANUAL_ROUTE_REST_MSEC / 60000));
    }
}

NodeNum NextHopRouter::manualHopNode(NodeNum dest) const
{
    const auto *m = findPermanentManualRoute(dest);
    return m ? m->next_hop : 0;
}

NextHopRouter::ManualRouteHealth *NextHopRouter::manualHealthSlot(NodeNum dest)
{
    ManualRouteHealth *free = nullptr;
    for (auto &m : manualHealth) {
        if (m.dest == dest)
            return &m;
        if (!free && m.dest == 0)
            free = &m;
    }
    if (!free)
        free = &manualHealth[0]; // every slot names another destination (entries removed since): reuse one
    *free = ManualRouteHealth{};
    free->dest = dest;
    return free;
}

void NextHopRouter::noteManualAlternative(NodeNum dest, uint8_t altHop)
{
    if (!findPermanentManualRoute(dest))
        return;
    ManualRouteHealth *slot = manualHealthSlot(dest);
    slot->altHop = altHop;
    slot->altAtMsec = altHop == NO_NEXT_HOP_PREFERENCE ? 0 : Time::skipZero(Time::stampMillis());
}

void NextHopRouter::promoteAfterManualRemoval(NodeNum dest)
{
    const uint32_t now = Time::stampMillis();
    for (const auto &m : manualHealth) {
        if (m.dest != dest || m.altHop == NO_NEXT_HOP_PREFERENCE || m.altAtMsec == 0 ||
            (uint32_t)(now - m.altAtMsec) >= MANUAL_ALT_MAX_AGE_MSEC)
            continue;
        meshtastic_NodeInfoLite *n = nodeDB->getMeshNode(dest);
        if (!n)
            return;
        n->next_hop = m.altHop;
        noteRouteLearned(dest, m.altHop, now); // an ordinary learned hop from here on: it ages out and can be replaced
#if HAS_TRAFFIC_MANAGEMENT
        if (trafficManagementModule)
            trafficManagementModule->setNextHop(dest, m.altHop);
#endif
        LOG_INFO("Manual next hop of 0x%08x removed; 0x%x, which a test found working, is its next hop now", dest, m.altHop);
        return;
    }
}

void NextHopRouter::noteManualRouteSuccess(NodeNum dest)
{
    for (auto &m : manualHealth)
        if (m.dest == dest && m.failures < ROUTE_FAILURE_THRESHOLD)
            m.failures = 0; // a resting manual hop keeps resting: this ACK came another way
}

bool NextHopRouter::tryLearnedAfterManualHop(PendingPacket &pending)
{
    meshtastic_MeshPacket *pkt = pending.packet;
    const auto *m = findPermanentManualRoute(pkt->to);
    if (!m)
        return false;
    const uint8_t manualHop = nodeDB->getLastByteOfNodeNum(m->next_hop);
    if (pkt->next_hop != manualHop)
        return false;
    noteManualRouteFailure(pkt->to, Time::stampMillis());

    uint8_t alt = NO_NEXT_HOP_PREFERENCE;
    const meshtastic_NodeInfoLite *n = nodeDB->getMeshNode(pkt->to);
    if (n && n->next_hop != NO_NEXT_HOP_PREFERENCE && n->next_hop != manualHop)
        alt = n->next_hop;
    else if (const RouteHealth *h = findRouteHealth(pkt->to))
        if (h->backupNextHop != NO_NEXT_HOP_PREFERENCE && h->backupNextHop != manualHop)
            alt = h->backupNextHop;
    if (alt == NO_NEXT_HOP_PREFERENCE)
        return false;
    if (nodeDB->resolveLastByte(alt, /*requireDirectNeighbor=*/true).status != LastByteResolution::Unique)
        return false;
    if (wasRelayer(alt, pkt->id, getFrom(pkt)))
        return false;

    LOG_INFO("Manual next hop 0x%x for 0x%08x un-ACKed; try learned hop 0x%x", manualHop, pkt->to, alt);
    pkt->next_hop = alt; // the next round of this packet floods (fw+ 13717: no extra backup try after this one)
    if (auto *copy = packetPool.allocCopy(*pkt)) {
        copy->relay_node = nodeDB->getLastByteOfNodeNum(getNodeNum());
        if (Router::send(copy) == ERRNO_SHOULD_RELEASE)
            packetPool.release(copy);
    }
    return true;
}
