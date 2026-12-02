#pragma once
// fw+ BLE -> UDP bridge (build flag FWPLUS_BLE_UDP_BRIDGE, *_bleudp variants only).
//
// An nRF52 node has no IP stack, so it cannot join Meshtastic's UDP multicast (239.0.0.69 / 224.0.0.69:4403) like an
// ESP32 node does. In the bridge variants the node offers a second BLE service that carries the same frames the
// ESP32 UdpMulticastHandler sends and receives: the encoded, still encrypted MeshPacket. A RecoveryGateway built with
// its BLE bridge connects to it as a central and puts the frames on the LAN multicast group (and its gateway relay).
// For the router these frames are UDP frames (transport MULTICAST_UDP), so the UDP rules apply unchanged.
//
// Service b1e5f000-1377-4f2a-8c3d-6d6573682b37: b1e5f001 to the node (write / write without response), b1e5f002
// from the node (notify). A frame is split into fragments: byte 0 = 0x80 first | 0x40 last | 6-bit message
// sequence, then up to MTU-4 bytes of the frame. Pairing follows the mesh service (fixed PIN or no PIN).
// The bridge follows the UDP switch of the network config (enabled_protocols UDP_BROADCAST), as UDP does on an ESP32
// node. Off, the service is not registered at all, so a gateway disconnects and skips the node; the UUID does not fit
// the advertising packet next to the mesh service, so the gateway finds nodes by the mesh service UUID.
#ifdef FWPLUS_BLE_UDP_BRIDGE
#include "mesh/generated/meshtastic/mesh.pb.h"
#include <bluefruit.h>
#include <stdint.h>

namespace BleUdpBridge
{
/// True when the network config enables UDP, i.e. the bridge runs (read before Bluefruit.begin()).
bool wanted();
/// Peripheral links to configure: the gateway gets a second one next to the phone while the bridge runs.
uint8_t peripheralLinks();
/// Adds the service and its characteristics when UDP is enabled; call after the mesh service, before advertising.
void setup(SecureMode_t secMode);
/// NRF52Bluetooth connect hook: true when connHandle is the gateway (central named "Mesh gateway"); that link
/// then stays out of the phone API.
bool claimConnection(uint16_t connHandle, const char *peerName);
/// True for the gateway's link: claimed by name, or subscribed to the bridge.
bool isGatewayConnection(uint16_t connHandle);
/// Router::send hook: a frame that goes out over LoRa also goes to the gateway, like udpHandler->onSend().
void onSend(const meshtastic_MeshPacket *p);
/// NRF52Bluetooth disconnect hook.
void onDisconnect(uint16_t connHandle);
} // namespace BleUdpBridge
#endif
