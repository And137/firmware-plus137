// fw+ BLE -> UDP bridge: see BleUdpBridge.h.
#ifdef FWPLUS_BLE_UDP_BRIDGE
#include "BleUdpBridge.h"
#include "configuration.h"
#include "main.h"
#include "mesh/MeshTypes.h"
#include "mesh/Router.h"
#include "mesh/mesh-pb-constants.h"
#include <string.h>

namespace
{
// b1e5f000-1377-4f2a-8c3d-6d6573682b37, little endian as Bluefruit wants it; byte 12 selects service / characteristic.
#define BRIDGE_UUID(n) {0x37, 0x2b, 0x68, 0x73, 0x65, 0x6d, 0x3d, 0x8c, 0x2a, 0x4f, 0x77, 0x13, (n), 0xf0, 0xe5, 0xb1}
const uint8_t SERVICE_UUID[16] = BRIDGE_UUID(0x00);
const uint8_t TO_NODE_UUID[16] = BRIDGE_UUID(0x01);
const uint8_t FROM_NODE_UUID[16] = BRIDGE_UUID(0x02);

constexpr uint8_t FRAG_FIRST = 0x80;
constexpr uint8_t FRAG_LAST = 0x40;
constexpr uint8_t FRAG_SEQ = 0x3f;
constexpr size_t MAX_FRAME = 512;    // larger than meshtastic_MeshPacket_size (456)
constexpr uint16_t MAX_CHUNK = 244;  // ATT MTU 247 (BANDWIDTH_MAX) - 3; fragments carry one header byte of it

BLEService service(SERVICE_UUID);
BLECharacteristic toNode(TO_NODE_UUID);
BLECharacteristic fromNode(FROM_NODE_UUID);

volatile uint16_t bridgeConn = BLE_CONN_HANDLE_INVALID;
volatile uint16_t gatewayConn = BLE_CONN_HANDLE_INVALID; // the link whose central named itself "Mesh gateway"
const char GATEWAY_NAME[] = "Mesh gateway";               // RecoveryGateway's GAP device name (ble_bridge.c)
bool active = false; // set once at boot: changing the network config reboots the node

// Reassembly; only touched from the BLE write callback.
uint8_t rxFrame[MAX_FRAME];
size_t rxLen = 0;
int rxSeq = -1;

uint8_t txSeq = 0; // Router::send runs on the main loop

uint32_t framesIn = 0, framesOut = 0, dropped = 0;

// Same checks as UdpMulticastHandler::onReceive: only encrypted frames, no spoofed local origin, sane hop counts.
void deliver(const uint8_t *data, size_t len)
{
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    if (!router || !pb_decode_from_bytes(data, len, &meshtastic_MeshPacket_msg, &mp)) {
        LOG_WARN("BLE bridge: frame of %u bytes does not decode, dropping", (unsigned)len);
        dropped++;
        return;
    }
    if (mp.which_payload_variant != meshtastic_MeshPacket_encrypted_tag) {
        LOG_WARN("BLE bridge: frame id=0x%08x is not encrypted, dropping", mp.id);
        dropped++;
        return;
    }
    if (isFromUs(&mp)) {
        LOG_WARN("BLE bridge: frame with spoofed local from=0x%08x, dropping", mp.from);
        dropped++;
        return;
    }
    if (mp.hop_limit > HOP_MAX || mp.hop_start > HOP_MAX) {
        LOG_WARN("BLE bridge: invalid hop_limit(%u) or hop_start(%u), dropping", mp.hop_limit, mp.hop_start);
        dropped++;
        return;
    }
    // A UDP frame for the router: MQTT privacy and relaying rules for UDP apply as on an ESP32 node.
    mp.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MULTICAST_UDP;
    mp.pki_encrypted = false;
    mp.public_key.size = 0;
    mp.tx_after = 0;
    mp.priority = meshtastic_MeshPacket_Priority_UNSET;
    UniquePacketPoolPacket p = packetPool.allocUniqueCopy(mp);
    if (!p) {
        LOG_WARN("BLE bridge: no memory for frame id=0x%08x, dropping", mp.id);
        dropped++;
        return;
    }
    p->rx_snr = 0;
    p->rx_rssi = 0;
    p->has_rx_rssi = false;
    framesIn++;
    LOG_DEBUG("BLE bridge: frame in, id=0x%08x len=%u", p->id, (unsigned)len);
    router->enqueueReceivedMessage(p.release());
}

void onWrite(uint16_t connHandle, BLECharacteristic *chr, uint8_t *data, uint16_t len)
{
    (void)chr;
    bridgeConn = connHandle;
    if (len < 1)
        return;
    const uint8_t hdr = data[0];
    if (hdr & FRAG_FIRST) {
        rxLen = 0;
        rxSeq = hdr & FRAG_SEQ;
    } else if (rxSeq < 0 || (hdr & FRAG_SEQ) != rxSeq) {
        LOG_WARN("BLE bridge: fragment 0x%02x without its start (expected seq %d), dropping", hdr, rxSeq);
        rxSeq = -1; // lost the start of this frame: wait for the next first fragment
        dropped++;
        return;
    }
    const size_t chunk = len - 1;
    if (rxLen + chunk > sizeof(rxFrame)) {
        LOG_WARN("BLE bridge: frame longer than %u bytes, dropping", (unsigned)sizeof(rxFrame));
        rxSeq = -1;
        dropped++;
        return;
    }
    memcpy(rxFrame + rxLen, data + 1, chunk);
    rxLen += chunk;
    if (hdr & FRAG_LAST) {
        rxSeq = -1;
        deliver(rxFrame, rxLen);
    }
}

void onCccd(uint16_t connHandle, BLECharacteristic *chr, uint16_t value)
{
    (void)chr;
    if (value & BLE_GATT_HVX_NOTIFICATION) {
        bridgeConn = connHandle;
        LOG_INFO("BLE bridge: gateway subscribed (conn %u)", connHandle);
    } else if (connHandle == bridgeConn) {
        bridgeConn = BLE_CONN_HANDLE_INVALID;
        LOG_INFO("BLE bridge: gateway unsubscribed");
    }
}
} // namespace

namespace BleUdpBridge
{
bool wanted()
{
    return (config.network.enabled_protocols & meshtastic_Config_NetworkConfig_ProtocolFlags_UDP_BROADCAST) != 0;
}

uint8_t peripheralLinks()
{
    return wanted() ? 2 : 1;
}

bool claimConnection(uint16_t connHandle, const char *peerName)
{
    if (!active || !peerName || strcmp(peerName, GATEWAY_NAME) != 0)
        return false;
    gatewayConn = connHandle;
    return true;
}

bool isGatewayConnection(uint16_t connHandle)
{
    // By name at connect, or by the subscription when the name read failed.
    return connHandle != BLE_CONN_HANDLE_INVALID && (connHandle == gatewayConn || connHandle == bridgeConn);
}

void setup(SecureMode_t secMode)
{
    active = wanted();
    if (!active) {
        LOG_INFO("BLE bridge: off (UDP disabled in the network config)");
        return;
    }
    service.begin();

    toNode.setProperties(CHR_PROPS_WRITE | CHR_PROPS_WRITE_WO_RESP);
    toNode.setPermission(SECMODE_NO_ACCESS, secMode);
    toNode.setFixedLen(0);
    toNode.setMaxLen(MAX_CHUNK);
    // Like toRadio: handled in the BLE event context, which only parses and queues the frame for the router.
    toNode.setWriteCallback(onWrite, false);
    toNode.begin();

    fromNode.setProperties(CHR_PROPS_NOTIFY);
    fromNode.setPermission(secMode, SECMODE_NO_ACCESS);
    fromNode.setFixedLen(0);
    fromNode.setMaxLen(MAX_CHUNK);
    fromNode.setCccdWriteCallback(onCccd, false);
    fromNode.begin();
    LOG_INFO("BLE bridge: service ready");
}

void onSend(const meshtastic_MeshPacket *p)
{
    const uint16_t conn = bridgeConn;
    if (!active || !p || conn == BLE_CONN_HANDLE_INVALID || !fromNode.notifyEnabled(conn))
        return;
    BLEConnection *link = Bluefruit.Connection(conn);
    if (!link)
        return;
    uint8_t frame[meshtastic_MeshPacket_size];
    const size_t len = pb_encode_to_bytes(frame, sizeof(frame), &meshtastic_MeshPacket_msg, p);
    if (len == 0)
        return;
    uint16_t mtu = link->getMtu();
    uint16_t room = (mtu > 4 ? mtu - 3 : 20);
    if (room > MAX_CHUNK)
        room = MAX_CHUNK;
    const size_t chunk = room - 1;
    const uint8_t seq = txSeq++ & FRAG_SEQ;
    uint8_t frag[MAX_CHUNK];
    for (size_t off = 0; off < len; off += chunk) {
        const size_t n = (len - off < chunk) ? len - off : chunk;
        frag[0] = seq | (off == 0 ? FRAG_FIRST : 0) | (off + n >= len ? FRAG_LAST : 0);
        memcpy(frag + 1, frame + off, n);
        if (!fromNode.notify(conn, frag, n + 1)) {
            dropped++;
            LOG_DEBUG("BLE bridge: notify failed, frame id=0x%08x dropped", p->id);
            return;
        }
    }
    framesOut++;
    LOG_DEBUG("BLE bridge: frame out, id=0x%08x len=%u", p->id, (unsigned)len);
}

void onDisconnect(uint16_t connHandle)
{
    if (connHandle == gatewayConn)
        gatewayConn = BLE_CONN_HANDLE_INVALID;
    if (connHandle == bridgeConn) {
        bridgeConn = BLE_CONN_HANDLE_INVALID;
        rxSeq = -1;
        LOG_INFO("BLE bridge: gateway disconnected (in %u, out %u, dropped %u)", (unsigned)framesIn, (unsigned)framesOut,
                 (unsigned)dropped);
    }
}
} // namespace BleUdpBridge
#endif
