#include "OnDemandModule.h"
#include "../mesh/generated/meshtastic/ondemand.pb.h"
#include "Default.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "RTC.h"
#include "RadioLibInterface.h"
#include "Router.h"
#include "NextHopRouter.h"
#include "configuration.h"
#include "main.h"
#include <meshUtils.h>
#include <algorithm>
#include <pb_encode.h>
#include "ProtobufModule.h"
#include "SPILock.h"
#include "FSCommon.h"
#include "StoreForwardModule.h"
#include "BroadcastAssistModule.h"
#include "FwPlusVersion.h"
#include "TraceRouteModule.h"
#include "FloodGuard.h"
#include "SenderStats.h"
#include "AdminKeys.h"


OnDemandModule *onDemandModule;
static const int MAX_NODES_PER_PACKET = 10;
static const int MAX_PACKET_SIZE = 190;
// fw+ 13711: gaps between the packets of a multi-packet reply
static const int32_t ON_DEMAND_PHONE_PACE_MS = 50;
static const int32_t ON_DEMAND_MESH_PACE_MS = 1000;
#define NUM_ONLINE_SECS (60 * 60 * 2) 
// fw+ 1373: REQUEST_NODES_ONLINE returns only the most recently heard nodes, in one packet
#define NUM_RECENT_NODES 10
// fw+ 1377: at most this many entries in the ignored and favorite lists
#define MAGIC_USB_BATTERY_LEVEL 101

int32_t OnDemandModule::runOnce()
{
    if (sendNextSegments())
        return pendingReply.toPhone ? ON_DEMAND_PHONE_PACE_MS : ON_DEMAND_MESH_PACE_MS;
    return default_broadcast_interval_secs;
}

// fw+ 1374: answer each (requester, request type) at most once per cooldown, so one client cannot load the mesh with
// repeated statistics requests. fw+ 13721: requests signed with one of our admin keys wait 55 s (fw+ 13722: the
// multi-packet lists too, were 115 s); anyone else waits 295 s, 595 s for the lists (each 5 s under the app's 1 / 2 / 5 / 10 minutes, so
// mesh delays never drop an allowed repeat). Requests from our own phone are not limited.
// Static table, least recently answered entry replaced: no heap use.
namespace
{
constexpr uint8_t ON_DEMAND_LIMIT_ENTRIES = 16;
constexpr uint32_t ON_DEMAND_COOLDOWN_MS = 55 * 1000;
constexpr uint32_t ON_DEMAND_LIST_COOLDOWN_MS = 55 * 1000;
constexpr uint32_t ON_DEMAND_NON_ADMIN_COOLDOWN_MS = 295 * 1000;
constexpr uint32_t ON_DEMAND_NON_ADMIN_LIST_COOLDOWN_MS = 595 * 1000;

struct OnDemandAnswered {
    NodeNum from;
    uint16_t type;
    uint32_t atMs;
};
OnDemandAnswered onDemandAnswered[ON_DEMAND_LIMIT_ENTRIES] = {};

uint32_t onDemandCooldownMs(uint32_t type, bool fromAdmin)
{
    switch (type) {
    case meshtastic_OnDemandType_REQUEST_NODES_DIRECT_ONLINE:
    case meshtastic_OnDemandType_REQUEST_ROUTING_TABLE:
    case meshtastic_OnDemandType_REQUEST_PACKET_EXCHANGE_HISTORY:
    case meshtastic_OnDemandType_REQUEST_NODE_ID_LISTS:
    case meshtastic_OnDemandType_REQUEST_SENDER_TABLE: // fw+ 13720: open to everyone, a list like the others
        return fromAdmin ? ON_DEMAND_LIST_COOLDOWN_MS : ON_DEMAND_NON_ADMIN_LIST_COOLDOWN_MS;
    case meshtastic_OnDemandType_REQUEST_BACKUP_TRACE:
    case meshtastic_OnDemandType_REQUEST_MANUAL_ROUTE_TEST: // fw+ 13723
    case meshtastic_OnDemandType_REQUEST_BACKUP_ROUTE_TEST: // fw+ 13724
        return 0; // fw+ 13719: needs an admin key, and the trace queue spaces the traceroutes itself
    default:
        return fromAdmin ? ON_DEMAND_COOLDOWN_MS : ON_DEMAND_NON_ADMIN_COOLDOWN_MS;
    }
}

/** True when [from] got an answer to [type] within its cooldown; otherwise records this answer and returns false. */
bool onDemandRateLimited(NodeNum from, uint32_t type, bool fromAdmin)
{
    const uint32_t now = millis();
    OnDemandAnswered *slot = &onDemandAnswered[0];
    for (auto &entry : onDemandAnswered) {
        if (entry.from == from && entry.type == type) {
            if (now - entry.atMs < onDemandCooldownMs(type, fromAdmin)) {
                return true;
            }
            slot = &entry;
            break;
        }
        if (entry.from == 0 || (slot->from != 0 && now - entry.atMs > now - slot->atMs)) {
            slot = &entry; // free slot, else the oldest answer
        }
    }
    *slot = {from, (uint16_t)type, now};
    return false;
}

/**
 * fw+ 13711: the routing table goes out in several packets, so another node gets it only when its request came
 * PKI-encrypted with a key from our admin keys, as for remote admin. Our own phone always gets it.
 * fw+ 13713: the same for routing errors, the packet exchange log and Broadcast Assist stats.
 */
bool onDemandNeedsAdminKey(uint32_t type)
{
    switch (type) {
    case meshtastic_OnDemandType_REQUEST_ROUTING_TABLE:
    case meshtastic_OnDemandType_REQUEST_ROUTING_ERRORS:
    case meshtastic_OnDemandType_REQUEST_PACKET_EXCHANGE_HISTORY:
    case meshtastic_OnDemandType_REQUEST_BROADCAST_ASSIST_STATS:
    case meshtastic_OnDemandType_REQUEST_NODE_ID_LISTS: // fw+ 13716
    case meshtastic_OnDemandType_REQUEST_BACKUP_TRACE:  // fw+ 13719
    case meshtastic_OnDemandType_REQUEST_MANUAL_ROUTE_TEST: // fw+ 13723
    case meshtastic_OnDemandType_REQUEST_BACKUP_ROUTE_TEST: // fw+ 13724
        return true;
    default:
        return false;
    }
}

bool onDemandFromAdmin(const meshtastic_MeshPacket &mp)
{
    return mp.pki_encrypted && mp.public_key.size == 32 && AdminKeys::isAuthorized(mp.public_key.bytes);
}
} // namespace

bool OnDemandModule::handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_OnDemand *t)
{
    if (t->which_variant == meshtastic_OnDemand_request_tag) 
    {
        //only answer if request is for us or originated locally (phone)
        if (mp.from != RX_SRC_LOCAL && mp.to != nodeDB->getNodeNum()) {
            return false; // not our request; let it route
        }
        const bool remote = mp.from != RX_SRC_LOCAL && mp.from != nodeDB->getNodeNum();
        const bool fromAdmin = onDemandFromAdmin(mp);
        if (remote && onDemandRateLimited(mp.from, t->variant.request.request_type, fromAdmin)) {
            LOG_DEBUG("OnDemand: request %u from 0x%08x within cooldown, not answered", t->variant.request.request_type, mp.from);
            return true; // handled: no answer
        }
        if (remote && onDemandNeedsAdminKey(t->variant.request.request_type) && !fromAdmin) {
            LOG_INFO("OnDemand: request %u from 0x%08x needs an admin key, refused", t->variant.request.request_type, mp.from);
            meshtastic_OnDemand refused = meshtastic_OnDemand_init_zero;
            refused.which_variant = meshtastic_OnDemand_response_tag;
            refused.variant.response.response_type = meshtastic_OnDemandType_RESPONSE_NOT_AUTHORIZED;
            refused.variant.response.refused_request = t->variant.request.request_type;
            sendPacketToRequester(refused, mp);
            return true; // handled: one short refusal instead of the answer
        }
        
        switch(t->variant.request.request_type) 
        {
            case meshtastic_OnDemandType_REQUEST_FW_PLUS_VERSION: {
                sendPacketToRequester(prepareFwPlusVersion(), mp);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_NODE_STATS: {
                sendPacketToRequester(prepareNodeStats(), mp);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_AIR_ACTIVITY_HISTORY: {
                sendPacketToRequester(prepareAirActivityHistoryLog(), mp);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_PACKET_EXCHANGE_HISTORY: {
                sendPacketToRequester(preparePacketHistoryLog(), mp);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_PORT_COUNTER_HISTORY: {
                sendPacketToRequester(preparePortCounterHistory(), mp);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_PACKET_RX_HISTORY: {
                sendPacketToRequester(prepareRxPacketHistory(), mp);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_RX_AVG_TIME: {
                sendPacketToRequester(prepareRxAvgTimeHistory(), mp);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_NODES_ONLINE: {
                queueReply(encodeAll(createRecentNodeList()), mp);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_NODES_DIRECT_ONLINE: {
                queueReply(encodeAll(createSegmentedNodeList(true)), mp);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_NODE_ID_LISTS: {
                queueReply(encodeAll(createNodeIdLists()), mp);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_SENDER_TABLE: {
                queueReply(encodeAll(createSenderTable()), mp);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_BACKUP_TRACE: {
                // fw+ 13719: no answer; the traceroute reply refreshes the backup next hop when it arrives
                if (traceRouteModule)
                    traceRouteModule->queueBackupTrace(t->variant.request.target_node);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_MANUAL_ROUTE_TEST: {
                // fw+ 13723: the answer follows from the traceroute reply (or its timeout), see TraceRouteModule
                if (traceRouteModule)
                    traceRouteModule->queueManualTest(t->variant.request.target_node, mp.from, mp.channel);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_BACKUP_ROUTE_TEST: {
                // fw+ 13724: the same queue and answer as the manual test, for the backup next hop of any route
                if (traceRouteModule)
                    traceRouteModule->queueManualTest(t->variant.request.target_node, mp.from, mp.channel, true);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_PING: {
                sendPacketToRequester(preparePingResponse(mp), mp, false);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_PING_ACK: {
                sendPacketToRequester(preparePingResponseAck(mp), mp, true);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_ROUTING_ERRORS: {
                sendPacketToRequester(prepareRoutingErrorResponse(), mp, true);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_ROUTING_TABLE: {
                queueReply(createSegmentedRoutingTable(), mp);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_BROADCAST_ASSIST_STATS: {
                sendPacketToRequester(prepareBroadcastAssistStats(), mp);
                break;
            }
            case meshtastic_OnDemandType_REQUEST_NOISE_FLOOR_HISTORY: {
                sendPacketToRequester(prepareNoiseFloorHistory(), mp);
                break;
            }
            default:
                meshtastic_OnDemand unknown_ondemand = meshtastic_OnDemand_init_zero;
                unknown_ondemand.which_variant = meshtastic_OnDemand_response_tag;
                unknown_ondemand.variant.response.response_type = meshtastic_OnDemandType_UNKNOWN_TYPE;
                sendPacketToRequester(unknown_ondemand, mp);
                break;
          }
    }

    return false; // Let others look at this message also if they want
}

bool OnDemandModule::fitsInPacket(const meshtastic_OnDemand &onDemand, size_t maxSize)
{
    // temp buff
    uint8_t buffer[512];

    pb_ostream_t stream = pb_ostream_from_buffer(buffer, sizeof(buffer));

    if (!pb_encode(&stream, meshtastic_OnDemand_fields, &onDemand))
    {
        return false;
    }

    return (stream.bytes_written <= maxSize);
}

/// Given a node, return how many seconds in the past (vs now) that we last heard from it
uint32_t OnDemandModule::sinceLastSeen(const meshtastic_NodeInfoLite *n)
{
    uint32_t now = getTime();

    int delta = (int)(now - n->last_heard);
    if (delta < 0)
        delta = 0;

    return delta;
}

void OnDemandModule::fillNodeEntry(const meshtastic_NodeInfoLite *node, meshtastic_NodeEntry &entry)
{
    entry.node_id = node->num;
    entry.last_heard = sinceLastSeen(node);
    entry.snr = 0;
    entry.hops = node->hops_away;

    if (node->hops_away == 0) {
        entry.snr = node->snr;
    }
    // hydra: RSSI only for direct neighbours (NodeDB keeps last_rssi at 0 for relayed nodes); 0 = unknown
    entry.rx_rssi = (node->has_hops_away && node->hops_away == 0) ? node->last_rssi : 0;

    strncpy(entry.long_name, node->long_name, sizeof(entry.long_name) - 1);
    strncpy(entry.short_name, node->short_name, sizeof(entry.short_name) - 1);

    // Populate optional integer latitude/longitude if available
    meshtastic_PositionLite nodePos = meshtastic_PositionLite_init_zero;
    if (nodeDB->hasValidPosition(node) && nodeDB->copyNodePosition(node->num, nodePos)) {
        entry.has_latitude_i = true;
        entry.latitude_i = nodePos.latitude_i;
        entry.has_longitude_i = true;
        entry.longitude_i = nodePos.longitude_i;
    }
}

// fw+ 1373: the full 2 h list went out as many packets on a large mesh for every request. Now the NUM_RECENT_NODES most
// recently heard nodes (within the same 2 h window, never our own node), newest first; from 1375 split over as many
// packets as they need. Same request/response types, so older apps keep working.
std::vector<std::unique_ptr<meshtastic_OnDemand>> OnDemandModule::createRecentNodeList()
{
    // Keep the NUM_RECENT_NODES freshest nodes in a small array ordered by age (insertion), instead of collecting and
    // sorting every node: no heap, and much less code on the nRF52 boards whose flash is nearly full.
    uint32_t recentAge[NUM_RECENT_NODES];
    int recentIndex[NUM_RECENT_NODES];
    size_t keep = 0;
    int totalNodes = nodeDB->getNumMeshNodes();
    for (int i = 0; i < totalNodes; i++) {
        meshtastic_NodeInfoLite *node = nodeDB->getMeshNodeByIndex(i);
        if (!node || node->num == myNodeInfo.my_node_num)
            continue;
        uint32_t age = sinceLastSeen(node);
        if (age >= NUM_ONLINE_SECS || (keep == NUM_RECENT_NODES && age >= recentAge[keep - 1]))
            continue;
        size_t pos = (keep < NUM_RECENT_NODES) ? keep++ : keep - 1; // drop the oldest when full
        while (pos > 0 && recentAge[pos - 1] > age) {
            recentAge[pos] = recentAge[pos - 1];
            recentIndex[pos] = recentIndex[pos - 1];
            pos--;
        }
        recentAge[pos] = age;
        recentIndex[pos] = i;
    }

    std::vector<meshtastic_NodeEntry> entries(keep, meshtastic_NodeEntry(meshtastic_NodeEntry_init_zero));
    for (size_t i = 0; i < keep; i++)
        fillNodeEntry(nodeDB->getMeshNodeByIndex(recentIndex[i]), entries[i]);
    return packNodeList(entries, meshtastic_OnDemandType_RESPONSE_NODES_ONLINE);
}

// fw+ 13716: the whole favorite and ignored lists as node numbers (about 40 per packet) and the flood guard penalties,
// for the app's favorites and ignored screen. Our own node is left out of the favorites. Each packet carries what fits
// of the favorites, then the ignored nodes, then the penalties; the app joins the packets. An empty answer is one packet.
std::vector<std::unique_ptr<meshtastic_OnDemand>> OnDemandModule::createNodeIdLists()
{
    std::vector<uint32_t> favorites;
    std::vector<uint32_t> ignored;
    auto addIgnored = [&ignored](uint32_t num) {
        if (num != 0 && std::find(ignored.begin(), ignored.end(), num) == ignored.end())
            ignored.push_back(num);
    };
    int totalNodes = nodeDB->getNumMeshNodes();
    for (int i = 0; i < totalNodes; i++) {
        meshtastic_NodeInfoLite *node = nodeDB->getMeshNodeByIndex(i);
        if (!node)
            continue;
        if (nodeInfoLiteIsFavorite(node) && node->num != myNodeInfo.my_node_num)
            favorites.push_back(node->num);
        if (nodeInfoLiteIsIgnored(node))
            addIgnored(node->num);
    }
    for (pb_size_t i = 0; i < config.lora.ignore_incoming_count; i++)
        addIgnored(config.lora.ignore_incoming[i]);
    FloodGuard::Penalty penalties[FloodGuard::MAX_ENTRIES];
    const uint8_t penalized = floodGuard.activePenalties(penalties, FloodGuard::MAX_ENTRIES);

    std::vector<std::unique_ptr<meshtastic_OnDemand>> packets;
    auto newPacket = [&packets]() -> meshtastic_NodeIdLists & {
        std::unique_ptr<meshtastic_OnDemand> onDemand(new meshtastic_OnDemand);
        *onDemand = meshtastic_OnDemand_init_zero;
        onDemand->which_variant = meshtastic_OnDemand_response_tag;
        onDemand->variant.response.response_type = meshtastic_OnDemandType_RESPONSE_NODE_ID_LISTS;
        onDemand->variant.response.which_response_data = meshtastic_OnDemandResponse_node_id_lists_tag;
        onDemand->has_packet_index = true;
        onDemand->packet_index = packets.size() + 1;
        onDemand->has_packet_total = true;
        packets.push_back(std::move(onDemand));
        return packets.back()->variant.response.response_data.node_id_lists;
    };
    meshtastic_NodeIdLists *lists = &newPacket();
    // Adds one item with [put] (false when its array is full) to the current packet, or to a new packet when it does not
    // fit there; [undo] takes back an item that made the packet too large.
    auto add = [&](auto put, auto undo) {
        if (put(*lists)) {
            if (fitsInPacket(*packets.back(), MAX_PACKET_SIZE))
                return;
            undo(*lists);
        }
        if (lists->favorite_ids_count + lists->ignored_ids_count + lists->flood_penalties_count == 0)
            return; // larger than an empty packet: cannot happen for these small items, but never loop
        lists = &newPacket();
        put(*lists);
    };
    const pb_size_t idCap = sizeof(lists->favorite_ids) / sizeof(lists->favorite_ids[0]);
    const pb_size_t penaltyCap = sizeof(lists->flood_penalties) / sizeof(lists->flood_penalties[0]);
    for (uint32_t num : favorites) {
        add(
            [num, idCap](meshtastic_NodeIdLists &l) {
                if (l.favorite_ids_count >= idCap)
                    return false;
                l.favorite_ids[l.favorite_ids_count++] = num;
                return true;
            },
            [](meshtastic_NodeIdLists &l) { l.favorite_ids_count--; });
    }
    for (uint32_t num : ignored) {
        add(
            [num, idCap](meshtastic_NodeIdLists &l) {
                if (l.ignored_ids_count >= idCap)
                    return false;
                l.ignored_ids[l.ignored_ids_count++] = num;
                return true;
            },
            [](meshtastic_NodeIdLists &l) { l.ignored_ids_count--; });
    }
    for (uint8_t i = 0; i < penalized; i++) {
        meshtastic_FloodPenalty penalty = meshtastic_FloodPenalty_init_zero;
        penalty.node_id = penalties[i].node;
        penalty.penalty_secs = penalties[i].remainingSecs;
        penalty.strikes = penalties[i].strikes;
        add(
            [penalty, penaltyCap](meshtastic_NodeIdLists &l) {
                if (l.flood_penalties_count >= penaltyCap)
                    return false;
                l.flood_penalties[l.flood_penalties_count++] = penalty;
                return true;
            },
            [](meshtastic_NodeIdLists &l) { l.flood_penalties_count--; });
    }
    for (auto &pkt : packets)
        pkt->packet_total = packets.size();
    return packets;
}

// fw+ 13720: the loudest senders of the last two hours per kind of packet (SenderStats). Each packet carries as many groups as
// fit, with the collected window; the app joins the packets by group number. Groups nobody sent anything in are left out.
std::vector<std::unique_ptr<meshtastic_OnDemand>> OnDemandModule::createSenderTable()
{
    std::vector<std::unique_ptr<meshtastic_OnDemand>> packets;
    auto newPacket = [&packets]() -> meshtastic_SenderTable & {
        std::unique_ptr<meshtastic_OnDemand> onDemand(new meshtastic_OnDemand);
        *onDemand = meshtastic_OnDemand_init_zero;
        onDemand->which_variant = meshtastic_OnDemand_response_tag;
        onDemand->variant.response.response_type = meshtastic_OnDemandType_RESPONSE_SENDER_TABLE;
        onDemand->variant.response.which_response_data = meshtastic_OnDemandResponse_sender_table_tag;
        onDemand->variant.response.response_data.sender_table.window_secs = senderStats.windowSecs();
        onDemand->has_packet_index = true;
        onDemand->packet_index = packets.size() + 1;
        onDemand->has_packet_total = true;
        packets.push_back(std::move(onDemand));
        return packets.back()->variant.response.response_data.sender_table;
    };
    meshtastic_SenderTable *table = &newPacket();
    for (uint8_t g = 0; g < SenderStats::GROUPS; g++) {
        const uint32_t total = senderStats.total((SenderStats::Group)g);
        const uint32_t own = senderStats.ownTotal((SenderStats::Group)g);
        if (total == 0 && own == 0)
            continue;
        meshtastic_SenderGroup group = meshtastic_SenderGroup_init_zero;
        group.group = g;
        group.total = total > UINT16_MAX ? UINT16_MAX : total;
        group.own = own > UINT16_MAX ? UINT16_MAX : own;
        SenderStats::Top top[SenderStats::TOP];
        const uint8_t n = senderStats.top((SenderStats::Group)g, top);
        for (uint8_t i = 0; i < n; i++) {
            group.top[i].node_id = top[i].node;
            group.top[i].count = top[i].count;
        }
        group.top_count = n;
        table->groups[table->groups_count++] = group;
        if (!fitsInPacket(*packets.back(), MAX_PACKET_SIZE)) {
            table->groups_count--;
            if (table->groups_count == 0)
                continue; // a single group always fits an empty packet; never loop
            table = &newPacket();
            table->groups[table->groups_count++] = group;
        }
    }
    // The nodes the flood guard punishes right now ride along, so one request shows who talks most and who was stopped.
    FloodGuard::Penalty penalties[FloodGuard::MAX_ENTRIES];
    const uint8_t penalized = floodGuard.activePenalties(penalties, FloodGuard::MAX_ENTRIES);
    const pb_size_t penaltyCap = sizeof(table->flood_penalties) / sizeof(table->flood_penalties[0]);
    // Adds [penalty] to [t] (the table of the newest packet) unless the array is full or the packet would grow too big.
    auto addPenalty = [&](meshtastic_SenderTable &t, const meshtastic_FloodPenalty &penalty) {
        if (t.flood_penalties_count >= penaltyCap)
            return false;
        t.flood_penalties[t.flood_penalties_count++] = penalty;
        if (fitsInPacket(*packets.back(), MAX_PACKET_SIZE))
            return true;
        t.flood_penalties_count--;
        return false;
    };
    for (uint8_t i = 0; i < penalized; i++) {
        meshtastic_FloodPenalty penalty = meshtastic_FloodPenalty_init_zero;
        penalty.node_id = penalties[i].node;
        penalty.penalty_secs = penalties[i].remainingSecs;
        penalty.strikes = penalties[i].strikes;
        if (!addPenalty(*table, penalty)) {
            table = &newPacket();
            if (!addPenalty(*table, penalty))
                break; // a single penalty always fits an empty packet; never loop
        }
    }
    for (auto &pkt : packets)
        pkt->packet_total = packets.size();
    return packets;
}

// fw+ 1375: one 190-byte packet held only 3-4 entries (long name, position, SNR and RSSI per node), so the rest of a list
// was dropped. The entries continue in further packets (packet_index / packet_total). An empty list is one packet.
std::vector<std::unique_ptr<meshtastic_OnDemand>>
OnDemandModule::packNodeList(const std::vector<meshtastic_NodeEntry> &entries, meshtastic_OnDemandType responseType)
{
    std::vector<std::unique_ptr<meshtastic_OnDemand>> packets;
    auto newPacket = [&packets, responseType]() -> meshtastic_NodesList & {
        std::unique_ptr<meshtastic_OnDemand> onDemand(new meshtastic_OnDemand);
        *onDemand = meshtastic_OnDemand_init_zero;
        onDemand->which_variant = meshtastic_OnDemand_response_tag;
        onDemand->variant.response.response_type = responseType;
        onDemand->variant.response.which_response_data = meshtastic_OnDemandResponse_node_list_tag;
        onDemand->has_packet_index = true;
        onDemand->packet_index = packets.size() + 1;
        onDemand->has_packet_total = true;
        packets.push_back(std::move(onDemand));
        return packets.back()->variant.response.response_data.node_list;
    };

    meshtastic_NodesList *listRef = &newPacket();
    const size_t cap = sizeof(listRef->node_list) / sizeof(listRef->node_list[0]);
    for (const auto &entry : entries) {
        if (listRef->node_list_count >= (pb_size_t)cap)
            listRef = &newPacket();
        listRef->node_list[listRef->node_list_count++] = entry;
        if (!fitsInPacket(*packets.back(), MAX_PACKET_SIZE)) {
            listRef->node_list_count--;
            if (listRef->node_list_count == 0)
                continue; // a single entry larger than a packet: skip it rather than loop
            listRef = &newPacket();
            listRef->node_list[listRef->node_list_count++] = entry;
            if (!fitsInPacket(*packets.back(), MAX_PACKET_SIZE))
                listRef->node_list_count--;
        }
    }
    if (packets.size() > 1 && packets.back()->variant.response.response_data.node_list.node_list_count == 0)
        packets.pop_back();
    for (auto &pkt : packets)
        pkt->packet_total = packets.size();
    return packets;
}

std::vector<std::unique_ptr<meshtastic_OnDemand>> OnDemandModule::createSegmentedNodeList(bool directOnly)
{
    std::vector<std::unique_ptr<meshtastic_OnDemand>> packets;

    int totalNodes = nodeDB->getNumMeshNodes();
    int currentIndex = 0;
    int packetIndex = 1;

    while (currentIndex < totalNodes)
    {
        std::unique_ptr<meshtastic_OnDemand> onDemand(new meshtastic_OnDemand);
        *onDemand = meshtastic_OnDemand_init_zero;

        onDemand->which_variant = meshtastic_OnDemand_response_tag;
        onDemand->variant.response.response_type = meshtastic_OnDemandType_RESPONSE_NODES_ONLINE; // payload type unchanged
        onDemand->variant.response.which_response_data = meshtastic_OnDemandResponse_node_list_tag;

        onDemand->has_packet_index=true;
        onDemand->has_packet_total=true;

        onDemand->packet_index = packetIndex;
        meshtastic_NodesList &listRef = onDemand->variant.response.response_data.node_list;
        listRef.node_list_count = 0;

        while (currentIndex < totalNodes)
        {
            meshtastic_NodeInfoLite *node = nodeDB->getMeshNodeByIndex(currentIndex);
            // filter: direct only if requested (hop==0 and not via mqtt)
            if (directOnly) {
                if (!(node->hops_away == 0 && !nodeInfoLiteViaMqtt(node))) {
                    currentIndex++;
                    continue;
                }
            }

            meshtastic_NodeEntry entry = meshtastic_NodeEntry_init_zero;

             if (sinceLastSeen(node) >= NUM_ONLINE_SECS){
                currentIndex++;
                continue;
             }

             if(node->num == myNodeInfo.my_node_num){
                currentIndex++;
                continue;
             }
               
            fillNodeEntry(node, entry);

            // capacity guard for nanopb repeated field
            const size_t cap = sizeof(listRef.node_list) / sizeof(listRef.node_list[0]);
            if (listRef.node_list_count >= (pb_size_t)cap) {
                // this packet is full; try in next segment
                break;
            }
            int pos = listRef.node_list_count;
            listRef.node_list[pos] = entry;
            listRef.node_list_count++;

            if (!fitsInPacket(*onDemand, MAX_PACKET_SIZE))
            {
                listRef.node_list_count--;
                // if nothing fits into this segment, advance index to avoid infinite loop on this entry
                if (listRef.node_list_count == 0) {
                    currentIndex++;
                }
                break;
            }
            currentIndex++;
        }

        packets.push_back(std::move(onDemand));

        packetIndex++;
    }

    uint32_t totalPackets = packetIndex - 1;
    for (auto &pkt : packets)
    {
        pkt->packet_total = totalPackets;
    }

    return packets;
}

meshtastic_OnDemand OnDemandModule::prepareRoutingErrorResponse()
{
    meshtastic_OnDemand onDemand = meshtastic_OnDemand_init_zero;
    onDemand.which_variant = meshtastic_OnDemand_response_tag;

    onDemand.variant.response.response_type = meshtastic_OnDemandType_RESPONSE_ROUTING_ERRORS;
    onDemand.variant.response.which_response_data = meshtastic_OnDemandResponse_routing_errors_tag;

    auto &re = onDemand.variant.response.response_data.routing_errors;
    const size_t cap = sizeof(re.routing_errors) / sizeof(re.routing_errors[0]);
    size_t fill = 38; // currently we fill 0..37
    if (fill > cap) fill = cap;
    re.routing_errors_count = (pb_size_t)fill;
    for (size_t i = 0; i < fill; i++) {
        re.routing_errors[i].num = (uint32_t)i;
        re.routing_errors[i].counter = router->packetErrorCounters[i];
    }
    return onDemand;
}

meshtastic_OnDemand OnDemandModule::preparePingResponse(const meshtastic_MeshPacket &mp)
{   
    meshtastic_OnDemand onDemand = meshtastic_OnDemand_init_zero;
    onDemand.which_variant = meshtastic_OnDemand_response_tag;

    onDemand.variant.response.response_type = meshtastic_OnDemandType_RESPONSE_PING;
    onDemand.variant.response.which_response_data = meshtastic_OnDemandResponse_ping_tag;

    if(mp.from != 0x0 && mp.from != nodeDB->getNodeNum()){
        int hopLimit = mp.hop_limit;
        int hopStart = mp.hop_start;

        if (hopLimit == hopStart)
        {
            onDemand.variant.response.response_data.ping.has_rx_rssi=true;
            onDemand.variant.response.response_data.ping.has_snr=true;

            onDemand.variant.response.response_data.ping.rx_rssi = mp.rx_rssi;
            onDemand.variant.response.response_data.ping.snr = mp.rx_snr;
        }
    }

    return onDemand;
}

meshtastic_OnDemand OnDemandModule::preparePingResponseAck(const meshtastic_MeshPacket &mp)
{
    meshtastic_OnDemand onDemand = meshtastic_OnDemand_init_zero;
    onDemand.which_variant = meshtastic_OnDemand_response_tag;

    onDemand.variant.response.response_type = meshtastic_OnDemandType_RESPONSE_PING_ACK;
    onDemand.variant.response.which_response_data = meshtastic_OnDemandResponse_ping_tag;

    if(mp.from != 0x0 && mp.from != nodeDB->getNodeNum()){
        int hopLimit = mp.hop_limit;
        int hopStart = mp.hop_start;

        if (hopLimit == hopStart)
        {
            onDemand.variant.response.response_data.ping.has_rx_rssi = true;
            onDemand.variant.response.response_data.ping.has_snr = true;

            onDemand.variant.response.response_data.ping.rx_rssi = mp.rx_rssi;
            onDemand.variant.response.response_data.ping.snr = mp.rx_snr;
        }
    }

    return onDemand;
}

meshtastic_OnDemand OnDemandModule::prepareRxAvgTimeHistory()
{   
    meshtastic_OnDemand onDemand = meshtastic_OnDemand_init_zero;
    onDemand.which_variant = meshtastic_OnDemand_response_tag;

    onDemand.variant.response.response_type = meshtastic_OnDemandType_RESPONSE_RX_AVG_TIME;
    onDemand.variant.response.which_response_data = meshtastic_OnDemandResponse_rx_avg_time_history_tag;
    auto &hist = onDemand.variant.response.response_data.rx_avg_time_history;
    const size_t cap = sizeof(hist.rx_avg_history) / sizeof(hist.rx_avg_history[0]);
    size_t count = 40;
    if (count > cap) count = cap;
    hist.rx_avg_history_count = (pb_size_t)count;
    airTime->rxWindowAverageHistory(hist.rx_avg_history, count);

    return onDemand;
}

meshtastic_OnDemand OnDemandModule::prepareFwPlusVersion()
{   
    meshtastic_OnDemand onDemand = meshtastic_OnDemand_init_zero;
    onDemand.which_variant = meshtastic_OnDemand_response_tag;
    onDemand.variant.response.response_type = meshtastic_OnDemandType_RESPONSE_FW_PLUS_VERSION;
    onDemand.variant.response.which_response_data = meshtastic_OnDemandResponse_fw_plus_version_tag;
    onDemand.variant.response.response_data.fw_plus_version.version_number = FW_PLUS_VERSION;
    return onDemand;
}

meshtastic_OnDemand OnDemandModule::prepareBroadcastAssistStats()
{
    meshtastic_OnDemand onDemand = meshtastic_OnDemand_init_zero;
    onDemand.which_variant = meshtastic_OnDemand_response_tag;
    onDemand.variant.response.response_type = meshtastic_OnDemandType_RESPONSE_BROADCAST_ASSIST_STATS;
    onDemand.variant.response.which_response_data = meshtastic_OnDemandResponse_broadcast_assist_stats_tag;

    auto &dst = onDemand.variant.response.response_data.broadcast_assist_stats;
    BaStatsSnapshot s{};
    if (broadcastAssistModule) broadcastAssistModule->getStatsSnapshot(s);
    dst.has_enabled = true; dst.enabled = s.enabled;
    dst.has_reflood_attempts = true; dst.reflood_attempts = s.refloodAttempts;
    dst.has_reflood_sent = true; dst.reflood_sent = s.refloodSent;
    dst.has_suppressed_dup = true; dst.suppressed_dup = s.suppressedDup;
    dst.has_suppressed_degree = true; dst.suppressed_degree = s.suppressedDegree;
    dst.has_suppressed_airtime = true; dst.suppressed_airtime = s.suppressedAirtime;
    dst.has_last_reflood_age_secs = true; dst.last_reflood_age_secs = s.lastRefloodAgeSecs;
    return onDemand;
}

meshtastic_OnDemand OnDemandModule::prepareNoiseFloorHistory()
{
    meshtastic_OnDemand onDemand = meshtastic_OnDemand_init_zero;
    onDemand.which_variant = meshtastic_OnDemand_response_tag;
    onDemand.variant.response.response_type = meshtastic_OnDemandType_RESPONSE_NOISE_FLOOR_HISTORY;
    onDemand.variant.response.which_response_data = meshtastic_OnDemandResponse_noise_floor_history_tag;

    auto &dst = onDemand.variant.response.response_data.noise_floor_history;
    const uint8_t cap = sizeof(dst.noise_floor) / sizeof(dst.noise_floor[0]);
    int32_t dbm[cap];
    uint32_t ages[cap];
    // no radio, or fewer than 20 samples so far: an empty list
    const uint8_t n = RadioLibInterface::instance ? RadioLibInterface::instance->getNoiseFloorHistory(dbm, ages, cap) : 0;
    for (uint8_t i = 0; i < n; i++) {
        dst.noise_floor[i] = (int8_t)dbm[i];
        dst.age_secs[i] = ages[i];
    }
    dst.noise_floor_count = n;
    dst.age_secs_count = n;
    return onDemand;
}

meshtastic_OnDemand OnDemandModule::prepareNodeStats()
{
    refreshUptime();
    meshtastic_OnDemand onDemand = meshtastic_OnDemand_init_zero;
    onDemand.which_variant = meshtastic_OnDemand_response_tag;
    onDemand.variant.response.response_type = meshtastic_OnDemandType_RESPONSE_NODE_STATS;
    onDemand.variant.response.which_response_data = meshtastic_OnDemandResponse_node_stats_tag;

    onDemand.variant.response.response_data.node_stats.has_battery_level = true;
    onDemand.variant.response.response_data.node_stats.has_voltage = true;
    onDemand.variant.response.response_data.node_stats.has_channel_utilization= true;
    onDemand.variant.response.response_data.node_stats.has_air_util_tx= true;
    onDemand.variant.response.response_data.node_stats.has_uptime_seconds = true;
    onDemand.variant.response.response_data.node_stats.has_num_packets_tx = true;
    onDemand.variant.response.response_data.node_stats.has_num_packets_rx= true;
    onDemand.variant.response.response_data.node_stats.has_num_packets_rx_bad = true;
    onDemand.variant.response.response_data.node_stats.has_num_online_nodes = true;
    onDemand.variant.response.response_data.node_stats.has_num_total_nodes = true;
    onDemand.variant.response.response_data.node_stats.has_num_rx_dupe = true;
    onDemand.variant.response.response_data.node_stats.has_num_tx_relay_canceled = true;
    onDemand.variant.response.response_data.node_stats.has_num_tx_relay = true;
    onDemand.variant.response.response_data.node_stats.has_reboots = true;
    onDemand.variant.response.response_data.node_stats.has_memory_free_cheap = true;
    onDemand.variant.response.response_data.node_stats.has_memory_total = true;
    onDemand.variant.response.response_data.node_stats.has_cpu_usage_percent = true;
    onDemand.variant.response.response_data.node_stats.has_flood_counter = true;
    onDemand.variant.response.response_data.node_stats.has_nexthop_counter = true;
    onDemand.variant.response.response_data.node_stats.has_firmware_version = true;
    onDemand.variant.response.response_data.node_stats.has_blocked_by_hoplimit = true;
    onDemand.variant.response.response_data.node_stats.has_firmware_version = true;

    // hydra: no radio (missing or failed init) leaves instance null; report zero counters instead of crashing
    RadioLibInterface *radio = RadioLibInterface::instance;
    onDemand.variant.response.response_data.node_stats.battery_level = (!powerStatus->getHasBattery() || powerStatus->getIsCharging()) ? MAGIC_USB_BATTERY_LEVEL : powerStatus->getBatteryChargePercent();
    onDemand.variant.response.response_data.node_stats.voltage = powerStatus->getBatteryVoltageMv() / 1000.0;
    onDemand.variant.response.response_data.node_stats.channel_utilization = airTime->channelUtilizationPercent();
    onDemand.variant.response.response_data.node_stats.has_noise_floor = true; // hydra: szum radia (OnDemand, bez local_stats przez mesh)
    onDemand.variant.response.response_data.node_stats.noise_floor = radio ? radio->getAverageNoiseFloor() : 0;
    onDemand.variant.response.response_data.node_stats.air_util_tx = airTime->utilizationTXPercent();
    onDemand.variant.response.response_data.node_stats.uptime_seconds = getUptimeSeconds();
    onDemand.variant.response.response_data.node_stats.num_packets_tx = radio ? radio->txGood : 0;
    onDemand.variant.response.response_data.node_stats.num_packets_rx = radio ? radio->rxGood + radio->rxBad : 0;
    onDemand.variant.response.response_data.node_stats.num_packets_rx_bad = radio ? radio->rxBad : 0;
    onDemand.variant.response.response_data.node_stats.num_online_nodes = nodeDB->getNumOnlineMeshNodes(true);
    onDemand.variant.response.response_data.node_stats.num_total_nodes = nodeDB->getNumMeshNodes();
    onDemand.variant.response.response_data.node_stats.num_rx_dupe = router->rxDupe;
    onDemand.variant.response.response_data.node_stats.num_tx_relay_canceled = router->txRelayCanceled;
    // Use the radio interface relay counter (not Router)
#ifdef ARCH_PORTDUINO
    onDemand.variant.response.response_data.node_stats.num_tx_relay = SimRadio::instance->txRelay;
#else
    onDemand.variant.response.response_data.node_stats.num_tx_relay = radio ? radio->txRelay : 0;
#endif
    onDemand.variant.response.response_data.node_stats.reboots = myNodeInfo.reboot_count;
    onDemand.variant.response.response_data.node_stats.memory_free_cheap = memGet.getFreeHeap();
    onDemand.variant.response.response_data.node_stats.memory_total = memGet.getHeapSize();
    onDemand.variant.response.response_data.node_stats.cpu_usage_percent = CpuHwUsagePercent;
    onDemand.variant.response.response_data.node_stats.flood_counter = router->flood_counter;
    onDemand.variant.response.response_data.node_stats.nexthop_counter = router->nexthop_counter;
    onDemand.variant.response.response_data.node_stats.blocked_by_hoplimit = router->blocked_by_hoplimit;
    onDemand.variant.response.response_data.node_stats.fw_plus_version = FW_PLUS_VERSION;
    onDemand.variant.response.response_data.node_stats.rebroadcast_mode = config.device.rebroadcast_mode;
    // hydra: byte counters already kept by RadioLibInterface (same source as local_stats_extended)
    onDemand.variant.response.response_data.node_stats.has_rx_total_bytes = true;
    onDemand.variant.response.response_data.node_stats.rx_total_bytes = radio ? radio->rxTotalBytes : 0;
    onDemand.variant.response.response_data.node_stats.has_tx_total_bytes = true;
    onDemand.variant.response.response_data.node_stats.tx_total_bytes = radio ? radio->txTotalBytes : 0;
    // Ensure null-terminated firmware_version to avoid nanopb string overflow
    strncpy(onDemand.variant.response.response_data.node_stats.firmware_version,
            optstr(APP_VERSION_SHORT),
            sizeof(onDemand.variant.response.response_data.node_stats.firmware_version) - 1);
    onDemand.variant.response.response_data.node_stats.firmware_version[
        sizeof(onDemand.variant.response.response_data.node_stats.firmware_version) - 1] = '\0';
    onDemand.variant.response.response_data.node_stats.has_opportunistic_enabled = true;
    onDemand.variant.response.response_data.node_stats.opportunistic_enabled =  router->getOpportunisticEnabled();
    onDemand.variant.response.response_data.node_stats.has_opportunistic_mode = true;
    onDemand.variant.response.response_data.node_stats.opportunistic_mode = router->getOpportunisticProfile();


    bool valid = false;
    meshtastic_Telemetry m = meshtastic_Telemetry_init_zero;
    m.time = getTime();
    m.which_variant = meshtastic_Telemetry_power_metrics_tag;
    m.variant.power_metrics = meshtastic_PowerMetrics_init_zero;

    // hydra: take metrics from the first sensor that returns valid data; a later failed sensor must not overwrite it.
    if (!valid && ina219Sensor.hasSensor())
        valid = ina219Sensor.getMetrics(&m);
    if (!valid && ina226Sensor.hasSensor())
        valid = ina226Sensor.getMetrics(&m);
    if (!valid && ina260Sensor.hasSensor())
        valid = ina260Sensor.getMetrics(&m);
    if (!valid && ina3221Sensor.hasSensor())
        valid = ina3221Sensor.getMetrics(&m);
    if (!valid && max17048Sensor.hasSensor())
        valid = max17048Sensor.getMetrics(&m);

    if(valid){
        if(m.variant.power_metrics.ch1_voltage != 0){
            onDemand.variant.response.response_data.node_stats.has_ch1_voltage = true;
            onDemand.variant.response.response_data.node_stats.has_ch1_current = true;
            onDemand.variant.response.response_data.node_stats.ch1_voltage = m.variant.power_metrics.ch1_voltage;
            onDemand.variant.response.response_data.node_stats.ch1_current = m.variant.power_metrics.ch1_current;
        }
    
        if(m.variant.power_metrics.ch2_voltage != 0){
            onDemand.variant.response.response_data.node_stats.has_ch2_voltage = true;
            onDemand.variant.response.response_data.node_stats.has_ch2_current = true;
            onDemand.variant.response.response_data.node_stats.ch2_voltage = m.variant.power_metrics.ch2_voltage;
            onDemand.variant.response.response_data.node_stats.ch2_current = m.variant.power_metrics.ch2_current;
        }
    
        if(m.variant.power_metrics.ch3_voltage != 0){
            onDemand.variant.response.response_data.node_stats.has_ch3_voltage = true;
            onDemand.variant.response.response_data.node_stats.has_ch3_current = true;
            onDemand.variant.response.response_data.node_stats.ch3_voltage = m.variant.power_metrics.ch3_voltage;
            onDemand.variant.response.response_data.node_stats.ch3_current = m.variant.power_metrics.ch3_current;
        }  
    }

#if defined(ARCH_ESP32)
    onDemand.variant.response.response_data.node_stats.has_flash_used_bytes = true;
    onDemand.variant.response.response_data.node_stats.has_flash_total_bytes = true;
    onDemand.variant.response.response_data.node_stats.has_memory_psram_free = true;
    onDemand.variant.response.response_data.node_stats.has_memory_psram_total = true;

    spiLock->lock();
    onDemand.variant.response.response_data.node_stats.flash_used_bytes = FSCom.usedBytes();
    onDemand.variant.response.response_data.node_stats.flash_total_bytes = FSCom.totalBytes(); 
    spiLock->unlock();

    onDemand.variant.response.response_data.node_stats.memory_psram_free = memGet.getFreePsram();
    onDemand.variant.response.response_data.node_stats.memory_psram_total = memGet.getPsramSize();     
#endif

#if defined(ARCH_NRF52)
    onDemand.variant.response.response_data.node_stats.has_flash_used_bytes = true;
    onDemand.variant.response.response_data.node_stats.has_flash_total_bytes = true;
    // fw+: littlefs v1 has no usedBytes(); FSCommon counts blocks with lfs_traverse()
    onDemand.variant.response.response_data.node_stats.flash_used_bytes = fsUsedBytes();
    onDemand.variant.response.response_data.node_stats.flash_total_bytes = fsTotalBytes();
#endif
        
    // fw+ 1377 flood guard
    onDemand.variant.response.response_data.node_stats.has_flood_guard_active = true;
    onDemand.variant.response.response_data.node_stats.flood_guard_active = floodGuard.activeCount();
    onDemand.variant.response.response_data.node_stats.has_flood_guard_dropped = true;
    onDemand.variant.response.response_data.node_stats.flood_guard_dropped = floodGuard.droppedCount();
    // fw+ 13719: how far the node's clock can be trusted, and what it reads (0 when it has none)
    onDemand.variant.response.response_data.node_stats.has_rtc_quality = true;
    onDemand.variant.response.response_data.node_stats.rtc_quality = (uint32_t)getRTCQuality();
    onDemand.variant.response.response_data.node_stats.has_device_time = true;
    onDemand.variant.response.response_data.node_stats.device_time = getValidTime(RTCQualityDevice);

    // Safety: if this NodeStats payload would exceed radio MTU, drop non-essential fields
    if (!fitsInPacket(onDemand, MAX_PACKET_SIZE))
    {
        auto &ns = onDemand.variant.response.response_data.node_stats;
        // Trim optional, nice-to-have fields first
        ns.firmware_version[0] = '\0';
        ns.has_memory_total = false;
        ns.has_memory_free_cheap = false;
        ns.has_cpu_usage_percent = false;
        if (!fitsInPacket(onDemand, MAX_PACKET_SIZE))
        {
            ns.has_num_tx_relay = false;
            ns.has_num_tx_relay_canceled = false;
            ns.has_num_rx_dupe = false;
            ns.has_flood_counter = false;
            ns.has_nexthop_counter = false;
        }
    }

    return onDemand;
}

meshtastic_OnDemand OnDemandModule::prepareAirActivityHistoryLog()
{   
    meshtastic_OnDemand onDemand = meshtastic_OnDemand_init_zero;
    onDemand.which_variant = meshtastic_OnDemand_response_tag;
    onDemand.variant.response.response_type = meshtastic_OnDemandType_RESPONSE_AIR_ACTIVITY_HISTORY;
    onDemand.variant.response.which_response_data = meshtastic_OnDemandResponse_air_activity_history_tag;

    ActivityTime history[10];
    airTime->activityWindowHistory(history, 10);
    onDemand.variant.response.response_data.air_activity_history.air_activity_history_count=10;
    for (uint16_t i = 0; i < 10; i++) {
            onDemand.variant.response.response_data.air_activity_history.air_activity_history[i].rx_time = history[i].rx_time;
            onDemand.variant.response.response_data.air_activity_history.air_activity_history[i].tx_time = history[i].tx_time;
            onDemand.variant.response.response_data.air_activity_history.air_activity_history[i].rxBad_time = history[i].rx_bad_time;
    }
    return onDemand;
}

meshtastic_OnDemand OnDemandModule::preparePacketHistoryLog()
{   
    meshtastic_OnDemand onDemand = meshtastic_OnDemand_init_zero;
    onDemand.which_variant = meshtastic_OnDemand_response_tag;
    onDemand.variant.response.response_type = meshtastic_OnDemandType_RESPONSE_PACKET_EXCHANGE_HISTORY;
    onDemand.variant.response.which_response_data = meshtastic_OnDemandResponse_exchange_packet_log_tag;

    auto &elog = onDemand.variant.response.response_data.exchange_packet_log;
    const size_t capE = sizeof(elog.exchange_list) / sizeof(elog.exchange_list[0]);
    size_t countE = 12;
    if (countE > capE) countE = capE;
    elog.exchange_list_count = (pb_size_t)countE;
    for (size_t i = 0; i < countE; i++) {
        elog.exchange_list[i].port_num = router->m_packetCounter.packetHistoryLog.entries[i].port_num;
        elog.exchange_list[i].from_node = router->m_packetCounter.packetHistoryLog.entries[i].from_node;
        elog.exchange_list[i].to_node = router->m_packetCounter.packetHistoryLog.entries[i].to_node;
    }
    return onDemand;
}

meshtastic_OnDemand OnDemandModule::preparePortCounterHistory()
{   
    meshtastic_OnDemand onDemand = meshtastic_OnDemand_init_zero;
    onDemand.which_variant = meshtastic_OnDemand_response_tag;
    onDemand.variant.response.response_type = meshtastic_OnDemandType_RESPONSE_PORT_COUNTER_HISTORY;
    onDemand.variant.response.which_response_data = meshtastic_OnDemandResponse_port_counter_history_tag;

    auto &pch = onDemand.variant.response.response_data.port_counter_history;
    const size_t cap = sizeof(pch.port_counter_history) / sizeof(pch.port_counter_history[0]);
    uint8_t entryCount = 0;
    for (uint16_t i = 0; i < MAX_PORTS && entryCount < cap; i++) {
        if (portCounters[i] > 0) 
        {
            pch.port_counter_history[entryCount].port = i;
            pch.port_counter_history[entryCount].count = portCounters[i];
            entryCount++;
        }
    }
 
    pch.port_counter_history_count = entryCount;

    return onDemand;
}

meshtastic_OnDemand OnDemandModule::prepareRxPacketHistory()
{   
    meshtastic_OnDemand onDemand = meshtastic_OnDemand_init_zero;
    onDemand.which_variant = meshtastic_OnDemand_response_tag;

    onDemand.variant.response.response_type = meshtastic_OnDemandType_RESPONSE_PACKET_RX_HISTORY;
    onDemand.variant.response.which_response_data = meshtastic_OnDemandResponse_rx_packet_history_tag;
    auto &rxh = onDemand.variant.response.response_data.rx_packet_history;
    const size_t cap = sizeof(rxh.rx_packet_history) / sizeof(rxh.rx_packet_history[0]);
    // Align with LocalStatsExtended: index 0 = in-progress 10-min bucket, then completed buckets.
    rxh.rx_packet_history[0] = router->m_packetCounter.rxPacketBucketPartial;
    size_t n = 1;
    for (; n < cap && (n - 1) < (size_t)RXTXALL_ACTIVITY_COUNT; n++) {
        rxh.rx_packet_history[n] = router->m_packetCounter.rxTxAllActivities[n - 1].rxTxAll_counter;
    }
    rxh.rx_packet_history_count = (pb_size_t)n;

    return onDemand;
}

void OnDemandModule::sendPacketToRequester(const meshtastic_OnDemand &demand_packet,const meshtastic_MeshPacket &mp, bool wantAck){

    meshtastic_MeshPacket *p = allocDataProtobuf(demand_packet);
    p->to = mp.from;
    p->decoded.want_response = false;
    p->want_ack = wantAck;
    p->channel = mp.channel;
    p->priority = meshtastic_MeshPacket_Priority_BACKGROUND;
 
    if(mp.from == RX_SRC_LOCAL){ 
        p->to = myNodeInfo.my_node_num;
        service->sendToPhone(p);
    }else{
        service->sendToMesh(p, RX_SRC_LOCAL, false);
    }
}

void OnDemandModule::sendManualRouteResult(NodeNum requester, uint8_t channel, NodeNum dest, NodeNum manualHop, uint8_t result,
                                           NodeNum altHop, bool backup)
{
    std::unique_ptr<meshtastic_OnDemand> answer(new meshtastic_OnDemand);
    *answer = meshtastic_OnDemand_init_zero;
    answer->which_variant = meshtastic_OnDemand_response_tag;
    answer->variant.response.response_type =
        backup ? meshtastic_OnDemandType_RESPONSE_BACKUP_ROUTE_TEST : meshtastic_OnDemandType_RESPONSE_MANUAL_ROUTE_TEST;
    answer->variant.response.which_response_data = meshtastic_OnDemandResponse_routing_table_tag;
    meshtastic_RoutingTable &list = answer->variant.response.response_data.routing_table;
    meshtastic_RoutingTableEntry &e = list.routes[0];
    e = meshtastic_RoutingTableEntry_init_zero;
    e.dest = dest;
    e.next_hop = manualHop ? nodeDB->getLastByteOfNodeNum(manualHop) : 0;
    e.next_hop_node = manualHop;
    e.backup_next_hop_node = altHop;
    e.backup_next_hop = altHop ? nodeDB->getLastByteOfNodeNum(altHop) : 0;
    e.confidence = result;
    e.manual = true;
    list.routes_count = 1;
    meshtastic_MeshPacket to = meshtastic_MeshPacket_init_zero;
    to.from = requester;
    to.channel = channel;
    sendPacketToRequester(*answer, to);
}

std::vector<std::vector<uint8_t>> OnDemandModule::createSegmentedRoutingTable()
{
    // fw+ 13711: collect the entries compactly, then pack them with one OnDemand struct reused for every packet. The
    // old code kept a 1.2 KB struct per packet alive at once, which on nRF52 left too little heap for Bluetooth.
    // fw+ 13712: one entry per node with a next hop (develop has no DV-ETX table, so no cost and no source). The old
    // code listed every node twice, as DV-ETX and as LEGACY, with an age that was always 0.
    std::vector<meshtastic_RoutingTableEntry> entries;
    if (router) {
        auto nh = static_cast<NextHopRouter *>(router);
        for (const auto &e : nh->getRouteSnapshot()) {
            meshtastic_RoutingTableEntry entry = meshtastic_RoutingTableEntry_init_zero;
            entry.dest = e.dest;
            entry.next_hop = e.next_hop;
            entry.age_secs = e.age_secs;
            if (e.backup_next_hop != NO_NEXT_HOP_PREFERENCE)
                entry.backup_next_hop = e.backup_next_hop;
            entry.manual = e.manual; // fw+ 13714
            entry.next_hop_node = e.next_hop_node;               // fw+ 13719: full numbers, 0 when unknown
            entry.backup_next_hop_node = e.backup_next_hop_node;
            entries.push_back(entry);
        }
    }

    std::unique_ptr<meshtastic_OnDemand> onDemand(new meshtastic_OnDemand);
    // Fills onDemand with the entries from [from] that fit one packet; returns the index after the last one taken.
    auto fill = [&](size_t from, uint32_t index, uint32_t total) -> size_t {
        *onDemand = meshtastic_OnDemand_init_zero;
        onDemand->which_variant = meshtastic_OnDemand_response_tag;
        onDemand->variant.response.response_type = meshtastic_OnDemandType_RESPONSE_ROUTING_TABLE;
        onDemand->variant.response.which_response_data = meshtastic_OnDemandResponse_routing_table_tag;
        onDemand->has_packet_index = true;
        onDemand->has_packet_total = true;
        onDemand->packet_index = index;
        onDemand->packet_total = total;
        meshtastic_RoutingTable &list = onDemand->variant.response.response_data.routing_table;
        const size_t cap = sizeof(list.routes) / sizeof(list.routes[0]);
        size_t i = from;
        while (i < entries.size() && list.routes_count < (pb_size_t)cap) {
            list.routes[list.routes_count++] = entries[i];
            if (!fitsInPacket(*onDemand, MAX_PACKET_SIZE)) {
                list.routes_count--;
                if (list.routes_count == 0)
                    i++; // a single entry larger than a packet: skip it rather than loop
                break;
            }
            i++;
        }
        return i;
    };

    // First pass finds where each packet starts (127 stands in for the total: same one-byte varint), the second
    // encodes them with the real total.
    std::vector<uint16_t> starts;
    size_t i = 0;
    do {
        starts.push_back(i);
        i = fill(i, starts.size(), 127);
    } while (i < entries.size());

    std::vector<std::vector<uint8_t>> segments;
    segments.reserve(starts.size());
    for (size_t k = 0; k < starts.size(); k++) {
        fill(starts[k], k + 1, starts.size());
        segments.push_back(encodeSegment(*onDemand));
    }
    return segments;
}

std::vector<uint8_t> OnDemandModule::encodeSegment(const meshtastic_OnDemand &onDemand)
{
    uint8_t buffer[meshtastic_Constants_DATA_PAYLOAD_LEN];
    pb_ostream_t stream = pb_ostream_from_buffer(buffer, sizeof(buffer));
    if (!pb_encode(&stream, meshtastic_OnDemand_fields, &onDemand))
        return {};
    return std::vector<uint8_t>(buffer, buffer + stream.bytes_written);
}

std::vector<std::vector<uint8_t>> OnDemandModule::encodeAll(std::vector<std::unique_ptr<meshtastic_OnDemand>> &&packets)
{
    std::vector<std::vector<uint8_t>> segments;
    segments.reserve(packets.size());
    for (auto &pkt : packets) {
        segments.push_back(encodeSegment(*pkt));
        pkt.reset(); // free each struct as soon as it is encoded
    }
    return segments;
}

void OnDemandModule::queueReply(std::vector<std::vector<uint8_t>> &&segments, const meshtastic_MeshPacket &mp)
{
    // A newer list request replaces an unfinished one: the app has given up on the old one by then.
    pendingReply.segments = std::move(segments);
    pendingReply.next = 0;
    pendingReply.toPhone = mp.from == RX_SRC_LOCAL;
    pendingReply.to = pendingReply.toPhone ? myNodeInfo.my_node_num : mp.from;
    pendingReply.channel = mp.channel;
    if (sendNextSegments())
        setIntervalFromNow(pendingReply.toPhone ? ON_DEMAND_PHONE_PACE_MS : ON_DEMAND_MESH_PACE_MS);
}

/** Sends what the pacing allows now; true while packets remain. */
bool OnDemandModule::sendNextSegments()
{
    auto &r = pendingReply;
    // The phone queue holds 8 packets and drops what does not fit, so fill it only when it is empty, a few at a time.
    int budget = r.toPhone ? (service->isToPhoneQueueEmpty() ? 3 : 0) : 1;
    while (r.next < r.segments.size() && budget-- > 0) {
        if (r.segments[r.next].empty() || r.segments[r.next].size() > meshtastic_Constants_DATA_PAYLOAD_LEN) {
            r.next++;
            continue;
        }
        meshtastic_MeshPacket *p = allocDataPacket();
        if (!p)
            break; // packet pool exhausted: try again on the next run
        std::vector<uint8_t> seg;
        seg.swap(r.segments[r.next++]); // frees the stored copy once sent
        memcpy(p->decoded.payload.bytes, seg.data(), seg.size());
        p->decoded.payload.size = seg.size();
        p->to = r.to;
        p->channel = r.channel;
        p->priority = meshtastic_MeshPacket_Priority_BACKGROUND;
        if (r.toPhone) {
            service->sendToPhone(p);
        } else {
            p->want_ack = true;
            service->sendToMesh(p, RX_SRC_LOCAL, false);
        }
    }
    if (r.next < r.segments.size())
        return true;
    std::vector<std::vector<uint8_t>>().swap(r.segments);
    r.next = 0;
    return false;
}

meshtastic_MeshPacket *OnDemandModule::allocReply()
{
    return NULL;
}