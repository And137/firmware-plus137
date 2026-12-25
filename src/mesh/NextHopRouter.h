#pragma once

#include "FloodingRouter.h"
#include "meshtastic/module_config.pb.h"
#include <map>
#include <optional>
#include <vector>

/**
 * An identifier for a globally unique message - a pair of the sending nodenum and the packet id assigned
 * to that message
 */
struct GlobalPacketId {
    NodeNum node;
    PacketId id;

    bool operator==(const GlobalPacketId &p) const { return node == p.node && id == p.id; }
    bool operator<(const GlobalPacketId &p) const { return node != p.node ? node < p.node : id < p.id; }

    explicit GlobalPacketId(const meshtastic_MeshPacket *p)
    {
        node = getFrom(p);
        id = p->id;
    }

    GlobalPacketId(NodeNum _from, PacketId _id)
    {
        node = _from;
        id = _id;
    }
};

/**
 * A packet queued for retransmission
 */
struct PendingPacket {
    meshtastic_MeshPacket *packet;

    /** The next time we should try to retransmit this packet */
    uint32_t nextTxMsec = 0;

    /** Starts at NUM_RETRANSMISSIONS -1 and counts down.  Once zero it will be removed from the list */
    uint8_t numRetransmissions = 0;

    /** Initial remaining retry count, used to detect whether a retry has fired. */
    uint8_t initialNumRetransmissions = 0;

    PendingPacket() {}
    explicit PendingPacket(meshtastic_MeshPacket *p, uint8_t numRetransmissions);
};

/**
 * RAM-only per-destination route health. Tracks how fresh a learned next_hop is and how many
 * consecutive directed deliveries to it have failed, so getNextHop() can proactively decay a stale or
 * repeatedly-failing route back to flooding instead of trusting a dead hop on the next (and on dense
 * meshes, slowest) attempt. Not persisted: the learned next_hop itself lives in NodeInfoLite; this is
 * just freshness/failure metadata.
 */
struct RouteHealth {
    NodeNum dest = 0;                             ///< destination this record describes; 0 == empty slot
    uint32_t learnedAtMsec = 0;                   ///< millis() when next_hop was last (re)learned (rollover-aware)
    uint8_t consecutiveFailures = 0;              ///< directed deliveries to `dest` that went un-ACKed
    uint8_t lastNextHop = NO_NEXT_HOP_PREFERENCE; ///< the relay byte this health refers to
    /// fw+ 13712: the previous working relay byte, tried once before the final flood when lastNextHop fails.
    uint8_t backupNextHop = NO_NEXT_HOP_PREFERENCE;
    /// fw+ 13717: where the backup came from (BackupKind). A confirmed one carried traffic for `dest`; an observed
    /// one only relayed a packet from `dest` to us.
    uint8_t backupKind = 0;
    /// fw+ 13717: hops the packet that showed the backup had taken from `dest` (0xFF unknown).
    uint8_t backupHops = 0xFF;
    /// fw+ 13722: a different relay that brought an ACK while the main hop was healthy, and how many such ACKs came in a
    /// row; the main hop is replaced only on the second one (or a shorter way, or when it stops being healthy).
    uint8_t candidateHop = NO_NEXT_HOP_PREFERENCE;
    uint8_t candidateCount = 0;
    /// fw+ 13722: hops the ACK that last confirmed the main hop had taken (0xFF unknown); a shorter way replaces it at once.
    uint8_t mainHops = 0xFF;
    /// fw+ 13722: moving average of deliveries over the main hop (0 bad .. 255 good); a hop that keeps failing between
    /// successes is not defended against a candidate.
    uint8_t hopScore = 128;
    /// fw+ 13717: millis() when the backup was set or last seen working again.
    uint32_t backupAtMsec = 0;
};

/// fw+ 13717: RouteHealth::backupKind values, weakest first.
// fw+ 13719: BACKUP_TRACED is a hop our own traceroute went out through: our transmission reached it, which is the
// direction that matters (what we merely hear a neighbor relay says nothing about whether it hears us).
enum BackupKind : uint8_t { BACKUP_NONE = 0, BACKUP_OBSERVED = 1, BACKUP_CONFIRMED = 2, BACKUP_TRACED = 3 };

// M4 (optional, off by default): when a route is not proven healthy, fall back to flooding one retry
// earlier instead of spending a second directed attempt. Trades airtime for recovery latency on dense
// meshes; leaves the sparse-mesh happy path (fresh, verified routes) unchanged. Measure on the
// simulator before enabling broadly.
#ifndef NEXTHOP_EARLY_FLOOD_ON_UNVERIFIED
#define NEXTHOP_EARLY_FLOOD_ON_UNVERIFIED 0
#endif

/*
  Router for direct messages, which only relays if it is the next hop for a packet. The next hop is set by the current
  relayer of a packet, which bases this on information from a previous successful delivery to the destination via flooding.
  Namely, in the PacketHistory, we keep track of (up to 3) relayers of a packet. When the ACK is delivered back to us via a node
  that also relayed the original packet, we use that node as next hop for the destination from then on. This makes sure that only
  when there’s a two-way connection, we assign a next hop. Both the ReliableRouter and NextHopRouter will do retransmissions (the
  NextHopRouter only a small number of times). For the final retry, if no one actually relayed the packet, it will reset the next
  hop in order to fall back to the FloodingRouter again. Intermediate hops also do bounded retransmissions if the intended
  next-hop didn’t relay, in order to fix changes in the middle of the route.
*/
class NextHopRouter : public FloodingRouter
{
  public:
    /**
     * Constructor
     *
     */
    NextHopRouter();
    ~NextHopRouter();

    /// fw+ 1377: forget every learned next hop (NodeDB next_hop and RAM route health). Returns how many nodes had one.
    /// The caller saves the NodeDB.
    uint32_t resetRoutingTable();

    /// fw+: one next-hop entry for OnDemand route snapshots.
    struct PublicRouteEntry {
        uint32_t dest;
        uint8_t next_hop;
        uint8_t backup_next_hop;     ///< fw+ 13712: NO_NEXT_HOP_PREFERENCE when there is none
        uint8_t consecutive_failures; ///< un-ACKed directed deliveries in a row (0 when not tracked)
        uint32_t age_secs;           ///< since the route was learned or confirmed; else since dest was last heard
        bool manual = false;          ///< fw+ 13714: next_hop is a permanent manual entry, backup the learned hop
        uint32_t next_hop_node = 0;        ///< fw+ 13719: full node number of next_hop, 0 when it cannot be told from the byte
        uint32_t backup_next_hop_node = 0; ///< fw+ 13719: the same for the backup hop
    };

    /// fw+ 13718: how many manual next hops the node keeps. The list lives in the nanopb array of
    /// moduleConfig.manual_routes; the encoded FromRadio (512 bytes at most) would not hold more than 34, and 32 leaves it
    /// at its old size. Reported to the app as `max_routes`.
    constexpr static uint8_t MANUAL_ROUTES_MAX = 32;
    static_assert(sizeof(meshtastic_ModuleConfig_ManualRoutesConfig::routes) / sizeof(meshtastic_ModuleConfig_ManualRoutesConfig_Route) ==
                      MANUAL_ROUTES_MAX,
                  "ManualRoutesConfig.routes max_count in module_config.options differs from MANUAL_ROUTES_MAX");
    /// fw+ 13718: entries per page of a reply and per chunk of an upload: one admin message holds 233 bytes (14 per entry).
    constexpr static uint8_t MANUAL_ROUTES_PAGE = 12;
    /// fw+ 13718: a get_module_config_request of this value + n asks for the page of the manual next hops that starts at
    /// entry n (the plain MANUAL_ROUTES_CONFIG request is page 0).
    constexpr static uint32_t MANUAL_ROUTES_PAGE_BASE = 1000;
    /// fw+ 13718: an upload that waits longer than this for its next chunk is dropped.
    constexpr static uint32_t MANUAL_ROUTES_UPLOAD_TIMEOUT_MSEC = 60UL * 1000;

    /// fw+ 13718: fills `out` with the page of the manual next hops that starts at entry `offset`, with the limit and
    /// the number of entries the node holds.
    static void fillManualRoutesPage(meshtastic_ModuleConfig_ManualRoutesConfig &out, uint32_t offset);

    /// fw+ 13718: what receiveManualRoutes did with a chunk.
    enum class ManualUpload : uint8_t {
        Dropped,   ///< it does not follow the chunks collected (or they waited too long): the upload is gone
        Collected, ///< kept for later; the list is unchanged
        Applied,   ///< it was the last one: the list is replaced and in use (the caller saves it)
    };
    /// fw+ 13718: takes one set_module_config chunk of the manual next hops. A chunk with `more` set is only collected;
    /// the chunk without it (a single chunk at offset 0 is a whole list) replaces the list, which is cleaned and applied
    /// at once. A chunk that does not follow the ones collected drops the upload.
    ManualUpload receiveManualRoutes(const meshtastic_ModuleConfig_ManualRoutesConfig &chunk);

    /// fw+ 13714: cleans a manual route list from the app in place: drops entries without a destination or next hop,
    /// broadcast addresses and ourselves, and keeps the last entry per destination.
    static void sanitizeManualRoutes(meshtastic_ModuleConfig_ManualRoutesConfig &cfg);

    /// fw+ 13714: call after moduleConfig.manual_routes changed. Sets every non-permanent entry as the learned next
    /// hop of its destination (when the destination is in the NodeDB) and forgets the manual route failures.
    void applyManualRoutes();

    /// fw+ 13717: a next hop learned outside the router (traceroute) goes through the same route health as one learned
    /// from an ACK: it gets a record and ages out, and the working hop it replaces becomes the backup.
    void noteRouteLearnedElsewhere(NodeNum dest, uint8_t nextHop);
    /// fw+ 13717: a reply from `p.from` reached us through `p.relay_node`, which the reply's own route did not name.
    /// fw+ 13719: that only shows who we hear (a neighbor may transmit strongly and receive poorly), so it is just an
    /// observed backup; the outgoing direction is proven by noteTracedBackup.
    void noteReplyRelayedElsewhere(const meshtastic_MeshPacket &p) { observeBackupCandidate(&p, /*confirmed=*/false); }
    /// fw+ 13719: a traceroute we sent to `dest` was answered and its forward path left through `hopByte` (hops =
    /// intermediate nodes). That neighbor received our packet, so it becomes the (traced) backup of `dest`, replacing
    /// whatever was heard passively. The main and the manual hop are left alone.
    /// fw+ 13722: `hopNode` is the full number the trace names (0 when unknown); a node we know under that number is
    /// accepted even when it is not a fresh direct neighbor in the NodeDB (the trace went out through it).
    void noteTracedBackup(NodeNum dest, uint8_t hopByte, uint8_t hops, NodeNum hopNode = 0);
    /// fw+ 13723: the full number of the permanent manual next hop of `dest`, 0 when it has none.
    NodeNum manualHopNode(NodeNum dest) const;
    /// fw+ 13723: a manual-route test of `dest` found that `altHop` worked instead of the manual hop (NO_NEXT_HOP_PREFERENCE
    /// clears it). When the entry is removed within MANUAL_ALT_MAX_AGE_MSEC, that hop becomes the ordinary next hop.
    void noteManualAlternative(NodeNum dest, uint8_t altHop);

    /// fw+: next-hop snapshot: permanent manual entries, then every node with a next hop in the NodeDB. Age and backup
    /// come from the RAM route health when it still matches the hop.
    std::vector<PublicRouteEntry> getRouteSnapshot();

    /// fw+ 13719: full node number of the one direct neighbor whose last byte is [hop]; 0 when none or ambiguous.
    uint32_t fullNodeOfHop(uint8_t hop);

    /**
     * Send a packet
     * @return an error code
     */
    virtual ErrorCode send(meshtastic_MeshPacket *p) override;

    /** Do our retransmission handling */
    virtual int32_t runOnce() override
    {
        // Note: We must doRetransmissions FIRST, because it might queue up work for the base class runOnce implementation
        doRetransmissions();

        int32_t r = FloodingRouter::runOnce();

        // Also after calling runOnce there might be new packets to retransmit
        auto d = doRetransmissions();
        return min(d, r);
    }

    // Total attempts for directed hop-level delivery, including the initial send.
    constexpr static uint8_t NUM_INTERMEDIATE_RETX = 3;
    // Existing reliable broadcast budget, including the initial send.
    constexpr static uint8_t NUM_RELIABLE_RETX = 3;
    // Total attempts for acknowledged unicast from the originating node.
    constexpr static uint8_t NUM_RELIABLE_UNICAST_ATTEMPTS = 5;

    // M3: bounded RAM route-health table (reuse-oldest eviction, like PacketHistory)
    // fw+ 13717: boards with PSRAM keep far more records (they live in PSRAM); the rest keep 32 (~20B/slot -> ~640B).
#if (defined(ARCH_ESP32) && defined(BOARD_HAS_PSRAM)) || defined(ARCH_PORTDUINO)
    constexpr static uint16_t ROUTE_HEALTH_MAX = 256;
#else
    constexpr static uint16_t ROUTE_HEALTH_MAX = 32;
#endif
    // fw+ 13717: a passively observed backup never replaces a confirmed one younger than this...
    constexpr static uint32_t BACKUP_CONFIRMED_HOLD_MSEC = 30UL * 60 * 1000;
    // ...and replaces another observed one only over fewer hops, or once that one is older than this.
    constexpr static uint32_t BACKUP_OBSERVED_HOLD_MSEC = 5UL * 60 * 1000;
    // fw+ 13719: only another traceroute replaces a traced backup younger than this.
    constexpr static uint32_t BACKUP_TRACED_HOLD_MSEC = 6UL * 60 * 60 * 1000;
    // fw+ 13722: a healthy main hop is replaced only after this many ACKs in a row through the same other relay...
    constexpr static uint8_t MAIN_HOP_SWITCH_CONFIRMATIONS = 2;
    // ...and is "healthy" while no delivery failed since the last success and its score is at least this.
    constexpr static uint8_t MAIN_HOP_HEALTHY_SCORE = 96;
    // fw+ 13722: a backup that was only observed, and not seen for this long, is not tried; the packet floods instead.
    constexpr static uint32_t BACKUP_OBSERVED_USE_MAX_MSEC = 30UL * 60 * 1000;
    constexpr static uint32_t ROUTE_TTL_MSEC = 30UL * 60 * 1000; // re-discover a route unconfirmed for 30 min
    constexpr static uint8_t ROUTE_FAILURE_THRESHOLD = 3;        // consecutive un-ACKed directed deliveries -> dead

    constexpr static uint8_t OPAQUE_SEEN_MAX = 32; // opaque-relay dedup slots (see relayOpaquePacket); ~8B/slot -> ~256B

  protected:
    /**
     * Pending retransmissions
     */
    std::map<GlobalPacketId, PendingPacket> pending; // std::map keeps the libstdc++ hashtable out of small images

    /**
     * Per-destination route health (M3). Bounded array, reuse-oldest eviction. RAM-only (PSRAM where there is
     * some, fw+ 13717); ROUTE_HEALTH_MAX records, allocated in the constructor.
     */
    RouteHealth *routeHealth = nullptr;

    /**
     * Recently-seen opaque (undecryptable) frames, keyed on the outer (from,id) header. A second,
     * isolated PacketHistory-style dedup: it bounds broadcast amplification of frames we can't decrypt
     * WITHOUT admitting them to the real PacketHistory/NodeDB, so unauthenticated traffic can never
     * influence routing / ACK / next-hop decisions. Fixed-size ring, round-robin (FIFO) eviction, no
     * timestamps (a stale (from,id) can't false-match: packet ids are effectively random, and a real
     * entry never has id 0 - relayOpaquePacket drops id 0 before this). RAM-only.
     */
    struct OpaqueSeen {
        NodeNum sender = 0;
        PacketId id = 0; // 0 == empty/unused slot
    };
    OpaqueSeen opaqueSeen[OPAQUE_SEEN_MAX] = {};
    uint8_t opaqueSeenNext = 0; // ring write cursor (round-robin eviction)

    /**
     * Should this incoming filter be dropped?
     *
     * Called immediately on reception, before any further processing.
     * @return true to abandon the packet
     */
    virtual bool shouldFilterReceived(const meshtastic_MeshPacket *p) override;
    bool relayOpaquePacket(const meshtastic_MeshPacket *p) override;
    // Dedup helper for relayOpaquePacket: true if (from,id) is already recorded; otherwise records it
    // (round-robin eviction) and returns false. Pure function of the table - no clock.
    bool opaqueWasSeenRecently(NodeNum from, PacketId id);

    /**
     * Look for packets we need to relay
     */
    virtual void sniffReceived(const meshtastic_MeshPacket *p, const meshtastic_Routing *c) override;

    /**
     * Try to find the pending packet record for this ID (or NULL if not found)
     */
    PendingPacket *findPendingPacket(NodeNum from, PacketId id) { return findPendingPacket(GlobalPacketId(from, id)); }
    PendingPacket *findPendingPacket(GlobalPacketId p);

    /**
     * Add p to the list of packets to retransmit occasionally.  We will free it once we stop retransmitting.
     */
    PendingPacket *startRetransmission(meshtastic_MeshPacket *p, uint8_t numReTx = NUM_INTERMEDIATE_RETX);

    ErrorCode sendWithNextHop(meshtastic_MeshPacket *p, bool trackRetransmission);

    // Return true if we're allowed to cancel a packet in the txQueue (so we may never transmit it even once)
    bool roleAllowsCancelingFromTxQueue(const meshtastic_MeshPacket *p);

    /** Overheard someone else's ACK/reply: stop relaying and retrying the request it answers */
    void cancelRelayAnsweredBy(const meshtastic_MeshPacket *reply);

    /**
     * Stop any retransmissions we are doing of the specified node/packet ID pair
     *
     * @return true if we found and removed a transmission with this ID
     */
    bool stopRetransmission(NodeNum from, PacketId id);
    bool stopRetransmission(GlobalPacketId p);

    /**
     * Do any retransmissions that are scheduled (FIXME - for the time being called from loop)
     *
     * @return the number of msecs until our next retransmission or MAXINT if none scheduled
     */
    int32_t doRetransmissions();

    void setNextTx(PendingPacket *pending);

    // --- M3 route-health helpers (RAM-only). Protected so ReliableRouter (a subclass) can record
    // delivery success, and so the unit-test shim can reach them via `using`. All take `now` where
    // time matters so the decay logic is pure and testable without a clock mock. ---

    /// @return the health record for `dest`, or nullptr if we hold none.
    RouteHealth *findRouteHealth(NodeNum dest);
    /// @return an existing record for `dest`, else a freshly claimed slot (reuse-oldest on overflow).
    RouteHealth *getOrAllocRouteHealth(NodeNum dest, uint32_t now);
    /// Record that we (re)learned `nextHop` for `dest`. Resets the failure count only when the hop
    /// changed (so a flapping reverse-path re-learn of the same dead hop still ages out).
    void noteRouteLearned(NodeNum dest, uint8_t nextHop, uint32_t now);
    /// fw+ 13722: true when an ACK through `newHop` should not replace the healthy main hop of `dest` yet; the hop is then
    /// kept as a confirmed backup and counted as a candidate.
    bool holdMainHop(NodeNum dest, uint8_t newHop, int8_t hops, uint32_t now);
    /// Record an end-to-end delivery success to `dest` (clears failures, refreshes freshness).
    void noteRouteSuccess(NodeNum dest, uint32_t now);
    /// Record that a directed delivery to `dest` went un-ACKed (no-op if we hold no record).
    void noteRouteFailure(NodeNum dest);
    /// @return true if the route is too old (TTL) or has failed too many times in a row.
    bool isRouteStale(const RouteHealth &h, uint32_t now) const;
    /// Forget any health record for `dest`.
    void clearRouteHealth(NodeNum dest);
    /// Forget every health record.
    void clearAllRouteHealth();
    /// fw+ 13717: the learned hop of `dest` aged out or failed out; drop it but keep the record's backup. A hop that
    /// only aged out (no failures past the threshold) becomes the confirmed backup.
    void retireRoute(NodeNum dest, uint32_t now);
    /// fw+ 13717: offer `hop` as the backup of `h` under the backup priority rules.
    void offerBackupNextHop(RouteHealth &h, uint8_t hop, uint8_t kind, uint8_t hops, uint32_t now);
    /// fw+ 13717: a packet from `p->from` reached us through the direct neighbor `p->relay_node`: offer that neighbor
    /// as an observed backup, for a node we route to already (a record for it is claimed only in a free slot). ACK/replies relayed by a neighbor that did not carry the original are offered as
    /// confirmed instead (they came back after a flood).
    void observeBackupCandidate(const meshtastic_MeshPacket *p, bool confirmed);
    /// fw+ 13712: on the final retry, send once via the route's backup hop (and promote it) before flooding.
    /// @return true if the backup try was sent; false leaves the normal flood fallback to run.
    bool tryBackupNextHop(PendingPacket &pending);

    // --- fw+ 13714 manual next hops (moduleConfig.manual_routes). A permanent entry is the first choice for its
    // destination. After ROUTE_FAILURE_THRESHOLD un-ACKed deliveries in a row it rests for MANUAL_ROUTE_REST_MSEC,
    // and the learned next hop (or flooding) carries the traffic meanwhile; then it gets one more chance. ---
    constexpr static uint32_t MANUAL_ROUTE_REST_MSEC = 10UL * 60 * 1000;
    struct ManualRouteHealth {
        NodeNum dest = 0; ///< 0 == empty slot
        uint8_t failures = 0;
        uint32_t restingSinceMsec = 0;
        uint8_t altHop = NO_NEXT_HOP_PREFERENCE; ///< fw+ 13723: the hop a test found working instead of the manual one
        uint32_t altAtMsec = 0;
    };
    constexpr static uint32_t MANUAL_ALT_MAX_AGE_MSEC = 15UL * 60 * 1000;
    ManualRouteHealth *manualHealthSlot(NodeNum dest);
    /// fw+ 13723: a permanent entry was removed from the list: the hop a test found working instead becomes the next hop.
    void promoteAfterManualRemoval(NodeNum dest);
    ManualRouteHealth manualHealth[MANUAL_ROUTES_MAX] = {};
    /// fw+ 13718: the chunks of an upload in progress, and when the last one arrived. Empty (and freed) otherwise.
    std::vector<meshtastic_ModuleConfig_ManualRoutesConfig_Route> manualUpload;
    uint32_t manualUploadAtMsec = 0;
    /// @return the permanent manual entry for `dest`, or nullptr.
    const meshtastic_ModuleConfig_ManualRoutesConfig_Route *findPermanentManualRoute(NodeNum dest) const;
    /// @return true while the permanent manual hop of `dest` rests after failing.
    bool isManualRouteResting(NodeNum dest, uint32_t now);
    void noteManualRouteFailure(NodeNum dest, uint32_t now);
    void noteManualRouteSuccess(NodeNum dest);
    /// On the final retry of a packet sent over a permanent manual hop: count the failure and send once via the
    /// learned (or backup) hop. @return true if that try was sent.
    bool tryLearnedAfterManualHop(PendingPacket &pending);

#ifdef PIO_UNIT_TESTING
  public: // expose getNextHop to the test shim without widening production visibility
#else
  private:
#endif
    /**
     * Get the next hop for a destination, given the relay node
     * @return the node number of the next hop, 0 if no preference (fallback to FloodingRouter)
     */
    std::optional<uint8_t> getNextHop(NodeNum to, uint8_t relay_node);

#ifdef PIO_UNIT_TESTING
  public: // expose perhapsRebroadcast to the test shim
#else
  private:
#endif
    /** Check if we should be rebroadcasting this packet if so, do so.
     *  @return true if we did rebroadcast */
    bool perhapsRebroadcast(const meshtastic_MeshPacket *p) override;

    // fw+ limiters, both off by default (node_mod_admin). Telemetry: at most N relayed packets a minute.
    // Position: a node's unchanged position is relayed at most once per threshold.
    bool isTelemetryRebroadcastLimited(const meshtastic_MeshPacket *p);
    bool isPositionRebroadcastAllowed(const meshtastic_MeshPacket *p);
    uint32_t telemetryWindowStartMs = 0;
    uint16_t telemetryPacketsInWindow = 0;
    struct ForwardedPosition {
        NodeNum nodeId;
        int32_t latitudeI;
        int32_t longitudeI;
        uint32_t lastRelayMs;
    };
    static const size_t FORWARDED_POSITIONS = 32;
    ForwardedPosition forwardedPositions[FORWARDED_POSITIONS] = {};
    size_t forwardedPositionsCount = 0;
    void rememberForwardedPosition(NodeNum nodeId, int32_t latitudeI, int32_t longitudeI, uint32_t nowMs);
};
