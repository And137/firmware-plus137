#pragma once
#include "ProtobufModule.h"
#include "concurrency/OSThread.h"
#include "graphics/Screen.h"
#include "graphics/SharedUIDisplay.h"
#include "input/InputBroker.h"
#if HAS_SCREEN
#include "OLEDDisplayUi.h"
#endif
#include <vector>

#define ROUTE_SIZE sizeof(((meshtastic_RouteDiscovery *)0)->route) / sizeof(((meshtastic_RouteDiscovery *)0)->route[0])

/**
 * A module that traces the route to a certain destination node
 */
enum TraceRouteRunState { TRACEROUTE_STATE_IDLE, TRACEROUTE_STATE_TRACKING, TRACEROUTE_STATE_RESULT, TRACEROUTE_STATE_COOLDOWN };

class TraceRouteModule : public ProtobufModule<meshtastic_RouteDiscovery>,
                         public Observable<const UIFrameEvent *>,
                         private concurrency::OSThread
{
  public:
    TraceRouteModule();

    bool startTraceRoute(NodeNum node);
    void launch(NodeNum node);
    /// fw+ 13719: queue a traceroute whose reply refreshes the backup next hop of `node` (see updateNextHops).
    void queueBackupTrace(NodeNum node);
    /// fw+ 13723: test the permanent manual next hop of `dest` with a traceroute and answer `requester` (RX_SRC_LOCAL for
    /// our phone) once the reply is back or has timed out (see OnDemandModule::sendManualRouteResult).
    void queueManualTest(NodeNum dest, NodeNum requester, uint8_t channel, bool backup = false);
    void handleTraceRouteResult(const String &result);
    bool shouldDraw();
#if HAS_SCREEN
    virtual void drawFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y) override;
#endif

    const char *getNodeName(NodeNum node);

    virtual bool wantUIFrame() override { return shouldDraw(); }
    virtual Observable<const UIFrameEvent *> *getUIFrameObservable() override { return this; }

    /* Add this node's hop to a RouteDiscovery payload in place, before the packet is dispatched to modules or relayed.
       Traceroute is the one module allowed to rewrite a relayed payload: the protocol needs each hop to add itself.
       Called by the Router; a no-op for anything but a decoded TRACEROUTE_APP packet. */
    void updateRoute(meshtastic_MeshPacket &p);

  protected:
    bool handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_RouteDiscovery *r) override;

    virtual meshtastic_MeshPacket *allocReply() override;

    virtual int32_t runOnce() override;

    /* Update the route array of a decoded RouteDiscovery with this node's hop and re-encode it into p */
    void updateRoute(meshtastic_MeshPacket &p, meshtastic_RouteDiscovery *r);

  private:
    bool sendTraceRequest(NodeNum node);
    int32_t serviceBackupTraces();
    int32_t serviceBackupQueue();
    void expireManualTests(uint32_t now);
    void completeManualTest(NodeNum dest, NodeNum firstHop);
    void setResultText(const String &text);
    void clearResultLines();
#if HAS_SCREEN
    void rebuildResultLines(OLEDDisplay *display);
#endif
    // Call to add unknown hops (e.g. when a node couldn't decrypt it) to the route based on hopStart and current hopLimit
    void insertUnknownHops(meshtastic_MeshPacket &p, meshtastic_RouteDiscovery *r, bool isTowardsDestination);

    // Call to add your ID to the route array of a RouteDiscovery message
    void appendMyIDandSNR(meshtastic_RouteDiscovery *r, float snr, bool isTowardsDestination, bool SNRonly);

    // Update next-hops in the routing table based on the returned route
    void updateNextHops(const meshtastic_MeshPacket &p, meshtastic_RouteDiscovery *r);

    // Helper to update next-hop for a single node
    void maybeSetNextHop(NodeNum target, uint8_t nextHopByte);

    /* Call to print the route array of a RouteDiscovery message.
       Set origin to where the request came from.
       Set dest to the ID of its destination, or NODENUM_BROADCAST if it has not yet arrived there. */
    void printRoute(meshtastic_RouteDiscovery *r, uint32_t origin, uint32_t dest, bool isTowardsDestination);

    TraceRouteRunState runState = TRACEROUTE_STATE_IDLE;
    unsigned long lastTraceRouteTime = 0;
    unsigned long resultShowTime = 0;
    unsigned long cooldownMs = 10000; // hydra: 10 s (upstream 30 s)
    unsigned long resultDisplayMs = 10000;
    unsigned long trackingTimeoutMs = 10000;
    String bannerText;
    String resultText;
    std::vector<String> resultLines;
    bool resultLinesDirty = false;
    NodeNum tracingNode = 0;
    bool initialized = false;
    // fw+ 13719: backup next hop refresh
    constexpr static uint32_t BACKUP_TRACE_SPACING_MSEC = 15000;      // 13724: between two traces of a series
    constexpr static uint32_t BACKUP_TRACE_IDLE_MSEC = 10UL * 60 * 1000; // how often an idle module looks at its setting
    constexpr static size_t BACKUP_TRACE_QUEUE_MAX = 32;
    std::vector<NodeNum> backupQueue;
    uint32_t lastBackupSendMs = 0;
    // fw+ 13723: route tests waiting for their trace (queuedAtMs) or its reply (sentAtMs != 0). 13724: one list for both
    // the test of a manual next hop and the test of a backup next hop (`backup`); they share the trace queue, the timeouts
    // and the answer.
    struct ManualTest {
        NodeNum dest;
        NodeNum requester;
        uint8_t channel;
        uint32_t queuedAtMs;
        uint32_t sentAtMs;
        bool backup;   ///< the test of the backup next hop (REQUEST_BACKUP_ROUTE_TEST), not of the manual hop
        bool answered; ///< "no reply" was sent already; a late reply still gets its own answer, which replaces that one
    };
    constexpr static uint32_t MANUAL_TEST_REPLY_MSEC = 90UL * 1000;       // from sending the trace
    constexpr static uint32_t MANUAL_TEST_QUEUE_MSEC = 5UL * 60 * 1000;   // from queueing, when the trace never went out
    constexpr static uint32_t MANUAL_TEST_LATE_MSEC = 10UL * 60 * 1000;   // a late reply is still answered this long after sending
    constexpr static uint32_t MANUAL_TEST_CHECK_MSEC = 5000;
    std::vector<ManualTest> manualTests;
};

extern TraceRouteModule *traceRouteModule;
