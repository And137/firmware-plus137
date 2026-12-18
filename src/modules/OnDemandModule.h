#pragma once
#include "../mesh/generated/meshtastic/ondemand.pb.h"
#include "NodeDB.h"
#include "ProtobufModule.h"
class OnDemandModule : private concurrency::OSThread, public ProtobufModule<meshtastic_OnDemand>
{

    CallbackObserver<OnDemandModule, const meshtastic::Status *> nodeStatusObserver =
        CallbackObserver<OnDemandModule, const meshtastic::Status *>(this, &OnDemandModule::handleStatusUpdate);

  public:
    OnDemandModule()
        : concurrency::OSThread("OnDemand"),
          ProtobufModule("OnDemand", meshtastic_PortNum_ON_DEMAND_APP, &meshtastic_OnDemand_msg)
    {
        uptimeWrapCount = 0;
        uptimeLastMs = millis();
        refreshUptime();
    
        //nodeStatusObserver.observe(&nodeStatus->onNewStatus);
    }

    /// fw+ 13723: the answer to REQUEST_MANUAL_ROUTE_TEST (13724: and REQUEST_BACKUP_ROUTE_TEST, `backup`), sent when the
    /// trace is back or has timed out. `requester` is RX_SRC_LOCAL for our own phone. result: 0 the trace went through the
    /// main (manual) hop, 1 through another hop (altHop), 2 no reply, 3 no entry / no route.
    void sendManualRouteResult(NodeNum requester, uint8_t channel, NodeNum dest, NodeNum manualHop, uint8_t result,
                               NodeNum altHop, bool backup = false);
 
  protected:
    /** Called to handle a particular incoming message
    @return true if you've guaranteed you've handled this message and no other handlers should be considered for it
    */
    virtual bool handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_OnDemand *p) override;
    virtual meshtastic_MeshPacket *allocReply() override;
    virtual int32_t runOnce() override;

 
    /**
     * Get the uptime in seconds
     * Loses some accuracy after 49 days, but that's fine
     */
    uint32_t getUptimeSeconds() { return (0xFFFFFFFF / 1000) * uptimeWrapCount + (uptimeLastMs / 1000); }

    meshtastic_OnDemand prepareRxPacketHistory();
 
    void sendPacketToRequester(const meshtastic_OnDemand &demand_packet,const meshtastic_MeshPacket &mp, bool wantAck=true);

    bool fitsInPacket(const meshtastic_OnDemand &onDemand, size_t maxSize);
    std::vector<std::unique_ptr<meshtastic_OnDemand>> createSegmentedNodeList(bool directOnly = false);
    std::vector<std::unique_ptr<meshtastic_OnDemand>> createRecentNodeList();
    std::vector<std::unique_ptr<meshtastic_OnDemand>> createNodeIdLists();      // fw+ 13716
    std::vector<std::unique_ptr<meshtastic_OnDemand>> createSenderTable();      // fw+ 13720
    std::vector<std::unique_ptr<meshtastic_OnDemand>> packNodeList(const std::vector<meshtastic_NodeEntry> &entries,
                                                                   meshtastic_OnDemandType responseType);
    void fillNodeEntry(const meshtastic_NodeInfoLite *node, meshtastic_NodeEntry &entry);
    std::vector<std::vector<uint8_t>> createSegmentedRoutingTable();
    uint32_t sinceLastSeen(const meshtastic_NodeInfoLite *n);
    meshtastic_OnDemand preparePingResponse(const meshtastic_MeshPacket &mp);
    meshtastic_OnDemand prepareRxAvgTimeHistory();
    meshtastic_OnDemand preparePortCounterHistory();
    meshtastic_OnDemand preparePacketHistoryLog();
    meshtastic_OnDemand prepareAirActivityHistoryLog();
    meshtastic_OnDemand prepareNodeStats();
    meshtastic_OnDemand prepareFwPlusVersion();
    meshtastic_OnDemand prepareRoutingErrorResponse();
    meshtastic_OnDemand preparePingResponseAck(const meshtastic_MeshPacket &mp);
    //fw+ Broadcast Assist stats
    meshtastic_OnDemand prepareBroadcastAssistStats();
    meshtastic_OnDemand prepareNoiseFloorHistory();

  private:
    // fw+ 13711: a multi-packet reply waits here encoded (not as 1.2 KB OnDemand structs) and goes out a packet at a
    // time: to the phone only while its 8-slot queue is empty, to the mesh one per second.
    struct PendingReply {
        std::vector<std::vector<uint8_t>> segments;
        size_t next = 0;
        NodeNum to = 0;
        uint8_t channel = 0;
        bool toPhone = false;
    } pendingReply;
    static std::vector<uint8_t> encodeSegment(const meshtastic_OnDemand &onDemand);
    static std::vector<std::vector<uint8_t>> encodeAll(std::vector<std::unique_ptr<meshtastic_OnDemand>> &&packets);
    void queueReply(std::vector<std::vector<uint8_t>> &&segments, const meshtastic_MeshPacket &mp);
    bool sendNextSegments();

    uint32_t lastSentToMesh = 0;
    uint32_t lastSentStatsToPhone = 0;
    bool statsHaveBeenSent = false;

    void refreshUptime()
    {
        auto now = millis();
        // If we wrapped around (~49 days), increment the wrap count
        if (now < uptimeLastMs)
            uptimeWrapCount++;

        uptimeLastMs = now;
    }

    uint32_t uptimeWrapCount;
    uint32_t uptimeLastMs;
};

extern OnDemandModule *onDemandModule;