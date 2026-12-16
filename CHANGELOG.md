# FW+137 change log

Changes per build of FW+137 (firmware-plus137), newest first. Boards, version string, flashing and the Hydra
configuration are described in [README.md](README.md). Builds up to 40 used the old numbering; from 1371 the version is
`2.8.3.137<build>`.

## Build 13721 (2026-12-16)
- The version string (`2.8.3.137<build>`) no longer depends on git: a build from a copy of the tree without `.git` used to end up as a plain `2.8.3`, and the app then took the node for an old firmware and hid the FW+ screens.
- Two settings are now on for every board through `userprefs.ini` (they were Hydra only): the router telemetry floor of 4 hours (`ROUTER_MIN_TELEMETRY_INTERVAL_SECS=14400`, stock 12 h; it applies to ROUTER and ROUTER_LATE) and NeighborInfo over LoRa on the default channel (`NEIGHBORINFO_ALLOW_DEFAULT_CHANNEL=1`, already the default in code since 13719).
- The default Wi-Fi TX power flag `HYDRA_WIFI_TX_POWER_QDBM` is now `ESP32_WIFI_TX_POWER_QDBM` (every ESP32, not only Hydra; offered in `userprefs.ini`). Change the name in a local build setting if you had set the old one.
- Build settings for every board: new `userprefs.ini` (all off, in git) and `userprefs.local.ini` (private: Wi-Fi and admin keys, ignored by git; template in `userprefs.local.ini.example`). They are added to every environment through `[env]`, so ESP32, nRF52 and RP2040 builds can all use node name, role, TX power, router telemetry floor, NeighborInfo, fixed position, Wi-Fi and admin keys. The admin key script now runs on every board. Hydra keeps its own values in `[hydra_userprefs]`; its node name, fixed position, Wi-Fi and admin key lines moved to the new files.
- Local stats and extended local stats over the mesh (both off by default): the shared send cycle is now a fixed 4 hours instead of one hour. It is not scaled with the number of online nodes like telemetry (the node database is capped, so a small node never counts a big mesh). The airtime and role gates are unchanged.
- OnDemand cooldowns changed (per requester and request type): a request signed with one of our admin keys is answered again after 55 s (was 25 s), the multi-packet lists and the sender table after 115 s (was 55 s); anyone else waits 295 s and 595 s (was 75 s and 165 s, the sender table 600 s). The Mesh+ 137 app waits 1 / 2 / 5 / 10 minutes. Requests from our own phone are still not limited.
- Sender table: the window is now two hours instead of one, to match the app's other statistics: the same 4 bins, now of 30 minutes instead of 15, so the window is 1 h 30 min to 2 h. The memory does not change (about 1 KB of RAM). Nothing else changes; the app shows the collected time from `window_secs`.

## Build 13720 (2026-12-15)
- Sender table: the node counts who sent the most packets of each kind that it heard over the radio in the last hour (originator of each unique packet; duplicates, our own packets and our phone's are not counted). Seven kinds: text, position, node info, telemetry, routing and traceroute, unknown (frames on channels we cannot decrypt) and other. Always on, no setting. Per kind a small heavy-hitters table (5 slots, Space-Saving) in 4 bins of 15 minutes, so the window is 45 to 60 minutes and the memory is fixed (about 1 KB of RAM, no heap); a sender with more than a fifth of the packets of a kind in a bin is always in it, the counts of small senders can be a little too high. The counts start from zero after a reboot.
- OnDemand `REQUEST_SENDER_TABLE` (35) is answered with `RESPONSE_SENDER_TABLE` (36) and `SenderTable` (`OnDemandResponse` field 17): the collected seconds and, for each kind with packets, the total and the three loudest senders. It can span several packets; an app joins them by `group`. Open to every node: a node with one of our admin keys may ask again after 55 s, any other node after 10 minutes. It also carries the nodes the flood guard punishes right now (`flood_penalties`, field 3: node, seconds left, strikes; at most 8).
- Sender table, own packets: the node also counts the packets it originates for the radio itself (phone and modules, once per packet id; relays and retries are not counted), per kind in the same bins, as a plain counter (2 bytes per kind and bin, about 56 bytes of RAM). They are sent as `own` (`SenderGroup` field 4) and are not part of `total` or `top`; the app ranks the node among the senders. Older apps ignore the field.

## Build 13719 (2026-12-14)
- Release files: every board now ships only what is needed, all named `firmware-<env>-2.8.3.<build>.<ext>` (no board suffix; the env says which board it is, and the version string inside the image keeps the suffix). ESP32: `.factory.bin` (full image with the OTA loader, flash at `0x0` with esptool) and `.bin` (app image for updates from the Mesh+ 137 app); the `-ota` / `-noota` pair is gone. nRF52: `.uf2` (USB) and `-ota.zip` (Bluetooth DFU). RP2040: `.uf2`.
- New build `nrf52_promicro_diy_bmnode` for the BM-NODE with the nRF Pro Micro adapter, made like FW+ 2.7.14, which ran on that board: pin P0.17 is held high from the start of the radio init instead of being switched as RXEN, the RF95 and LR2021 drivers are left out, and a failed radio init is repeated (3 times, 5 s apart; `LORA_INIT_RETRIES`, `LORA_INIT_RETRY_MS`) because the BM-NODE restarter can still hold the radio in reset when the node has booted. Reported: the plain Pro Micro build ends with "no radio interface" on that board, with an E22P and with an HT-RA62. Untested on the board.
- Backup next hops can be refreshed by traceroute, one destination at a time (the node keeps a queue, 10.5 s apart, held back while the channel or airtime is busy): on demand with the OnDemand request `REQUEST_BACKUP_TRACE` (32, `target_node` field 2 of `OnDemandRequest`; a remote node needs an admin key, the app's own node does not), and automatically with `manual_routes.auto_trace_hours` (field 6 of `ManualRoutesConfig`, 0 = off, the default): every that many hours (3 to 168; a shorter or longer value is clamped) the node traces the destinations of its manual next hop list whose main or backup hop is older than that period minus 30 minutes, or that have no backup yet (a fresh route is skipped). Both use the same code path as the app's own traceroute.
- Backup next hop: a traceroute we send now sets the backup of its destination from its forward path (the neighbor that received our packet), as a "traced" backup that passive observations do not replace for 6 h. A reply that came back through another neighbor or an ACK relayed elsewhere now only gives an observed backup: it shows who we hear, not who hears us.
- Neighbor info over LoRa (`transmit_over_lora`) is allowed on the default channel on every board, not only hydra (stock blocks it there).
- The boot screen's "+" is centred vertically, like in the app icon.
- OnDemand node statistics (`NodeStats`) report the node's clock: `rtc_quality` (field 43: 0 none, 1 device, 2 from the mesh, 3 NTP or phone, 4 GPS) and `device_time` (field 44: seconds since 1970, 0 when the node has no valid time). Both are optional; older apps ignore them.
- OnDemand routing table: every entry can carry the full node number of its next hop and of its backup (`RoutingTableEntry` fields 9 and 10, `fixed32`), 0 when unknown. Only the last byte goes on air and is stored for a learned hop, so the node fills the number in for a hop set by hand (the list keeps it) and for a learned or backup hop that exactly one direct neighbor matches. Apps show the exact node name instead of guessing from the byte; older apps ignore the fields. Entries are about 10 bytes larger, so a table takes more packets.

## Build 13718 (2026-12-11)
- The boot screen shows a smaller "M+" mark instead of the Meshtastic logo, which overlapped the top line of text; it now sits centred between that line and the title.
- Manual next hops: up to 32 entries (was 10), the same on every board. The module config section `manual_routes` reports how many entries the build keeps (`max_routes`, field 2) and how many it holds (`total`, field 3) in every answer; both are ignored when saving. One admin message holds only 233 bytes, so lists longer than 12 entries travel in parts:
  - read: `get_module_config` with the raw type 1000 + n returns the page that starts at entry n (12 entries per page, `offset` field 4 says where it starts); type 137 is page 0;
  - write: the app sends chunks of 12 with `offset` and `more` (fields 4 and 5); the node collects them and applies and saves the whole list with the last chunk. A chunk that does not follow the previous one, or a collection abandoned for 60 seconds, is dropped and answered with an error.
- A list of up to 12 entries is still one plain message, so apps from builds 13714-13717 keep working with it; with a longer list they see and save only the first page. Update the app to Mesh+ 137 from 2.8.5-137.27.
- The limit is the same on boards with and without PSRAM: the node's FromRadio message must stay under 512 bytes, which a bigger static list would break.

## Build 13717 (2026-12-08)
- Backup next hops are found far more often. Up to 13716 a route got a backup only when an ACK taught a different next hop while the old one still worked, which a settled route almost never does, and a route that aged out or failed lost its backup with it. Now:
  - a packet from a node we hold a route to, relayed to us by a direct neighbor other than the next hop, offers that neighbor as an observed backup (only when its last byte names one neighbor, and not when it got the packet from us);
  - an ACK or reply that comes back through a neighbor that did not carry the original (after a flood) offers that neighbor as a confirmed backup;
  - a next hop that ages out (30 minutes unconfirmed, no failures past the limit) stays as the confirmed backup instead of being forgotten; a hop that failed 3 times does not, and an existing backup survives it.
- Backup priority: a confirmed backup (one that carried traffic for the destination) is not replaced by an observed one for 30 minutes, and each packet relayed by it again restarts those 30 minutes. An observed backup gives way to another only over fewer hops, or after 5 minutes. A confirmed one always replaces an observed one. The main next hop is still learned from ACKs only.
- Observation never claims a record by eviction: it uses a free slot, and only for nodes that already have a next hop (or a permanent manual entry). The backup hop is tried only after a directed try went un-ACKed, not for a DM that is already flooding.
- A permanent manual entry gets one alternative only: after the manual hop goes un-ACKed, one try via the learned hop (or the backup when there is none), then the flood. Up to 13716 a third directed try via the backup could follow, which the routing table did not show.
- Traceroute uses the same route records: a next hop it learns now gets an age, ages out after 30 minutes unconfirmed like any other, and the working hop it replaces becomes the backup (up to 13716 traceroute wrote the next hop past the route records, so the routing table showed no age or backup for it and a replaced hop was lost). A reply whose relayer does not match the reply's own route still never sets the main hop, but that relayer becomes a confirmed backup for the node that answered.
- Route records: 256 on ESP32 boards with PSRAM (kept in PSRAM, about 5 KB) and on native; 32 on nRF52 and ESP32 boards without PSRAM, as before. The table shows under `routes` in the memory audit.

## Build 13716 (2026-12-07)
- OnDemand `REQUEST_NODE_ID_LISTS` (30) is answered with `RESPONSE_NODE_ID_LISTS` (31) and the new `NodeIdLists` (`OnDemandResponse` field 16): the whole favorite list (our own node left out) and the whole ignored list (NodeDB ignore flag plus `lora.ignore_incoming`) as node numbers only, about 40 per packet over as many packets as needed, with the flood guard penalties (`FloodPenalty`: node, seconds left, strikes) alongside. Another node gets the lists only when its request is signed with one of our admin keys (otherwise `RESPONSE_NOT_AUTHORIZED`); our own phone always gets them. The Mesh+ 137 app (from 2.8.5-137.23) shows them on its new Favorites and ignored screen, which also adds and removes nodes.
- The 20-node favorite and ignored lists of build 1377 (request types 30–33 with `NodeEntry` fields 10–12) are removed; their numbers now belong to the new lists.

## Build 13715 (2026-12-06)
- nRF52 nodes report their bootloader version in `DeviceMetadata` field 19 `bootloader_version` (packed `major << 16 | minor << 8 | patch`, read by the Adafruit core from `NRF_TIMER2->CC[0]` where the bootloader leaves it), the same field as upstream Meshtastic. Meshtastic nRF52 Bootloader releases before 2.6.0 and stock Adafruit 0.9.2 report 0.9.2; other boards report 0. With it the Mesh+ 137 app (from 2.8.5-137.21) shows the installed bootloader and offers the bootloader update over Bluetooth on boards it has a verified package for.
- Airtime limits as in stock Meshtastic by default: the FW+ extra allowances `additional_txutil` (was +5 on top of the region duty cycle) and `additional_chutil` (was 10) default to 0. Nodes keep the values they already have; set them to 0 in the app to return to the stock limits.
- `additional_chutil` now works: it adds percentage points to the non-polite channel utilization gate (stock 40%, at most 100%), which node info and, in tracker and sensor roles, position and telemetry check before sending. The polite gate (25%) is unchanged. Up to 13714 the value was stored but not used.
- Broadcast Assist defaults, the values musznik's FW+ uses: off, degree threshold 0 (automatic), duplicate threshold 1, window 600 ms, max extra hops 1, jitter 400 ms, airtime guard on. Up to 13714 the section stayed all zero (the module read the zeros as 1 / 600 ms / 400 ms internally, but the app showed zeros and the airtime guard was off). At boot a never-configured section gets these defaults (the on/off switch stays as it was); a configured one only has its zero values filled with the numbers the module already used.

## Build 13714 (2026-12-06)
- Manual next hops: up to 10 entries (destination, next hop, permanent) in the new module config section `manual_routes` (`ModuleConfig` / `LocalModuleConfig` field 137, `ModuleConfigType` `MANUAL_ROUTES_CONFIG` = 137), read with `get_module_config` and saved with `set_module_config` without a reboot, locally or over remote admin. The node stores full node numbers; only the last byte of the next hop goes on air.
- A permanent entry is the first choice for its destination (also when this node relays a DM towards it). When a delivery over it stays un-ACKed up to the final retry, the node sends once via the hop it learned by itself (or the route's backup), then floods as before. After 3 failures in a row the manual hop rests for 10 minutes while the learned hop carries the traffic, then it gets another chance; it never leaves the list by itself.
- An entry that is not permanent is set once, when the list is saved, like a next hop learned from an ACK (only for destinations in the NodeDB); the usual rules may replace it later.
- OnDemand routing table: permanent manual entries are listed with the new `RoutingTableEntry` field 8 `manual` and their learned hop as the backup. The Mesh+ 137 app (from 2.8.5-137.20) edits the list in FW+ Configuration.
- The config dump to the phone stops after `BROADCAST_ASSIST_CONFIG` instead of `_MAX`, which the new value 137 would have stretched by 114 empty steps.

## Build 13713 (not released on its own; included in 13714)
- OnDemand routing errors (`REQUEST_ROUTING_ERRORS`), packet exchange log (`REQUEST_PACKET_EXCHANGE_HISTORY`) and Broadcast Assist stats (`REQUEST_BROADCAST_ASSIST_STATS`) only for admins, like the routing table since 13711: another node gets them only when its request arrives PKI-encrypted with a public key from the node's admin keys; others get `RESPONSE_NOT_AUTHORIZED`. The node's own phone always gets them.
- `RESPONSE_NOT_AUTHORIZED` names the refused request in the new `OnDemandResponse` field 15 `refused_request`, so the app matches the refusal to the right button when several requests wait.
- OnDemand cooldown per requester and request type: 25 s (55 s for multi-packet lists) only for requests signed with one of the node's admin keys; any other node waits three times as long (75 s / 165 s). Requests from the node's own phone are not limited. The Mesh+ 137 app (from 2.8.5-137.20) waits 90 s / 180 s before it repeats a request to a node that has not shown it holds our admin key.
- FW+ defaults for nodes flashed over upstream Meshtastic or an older firmware without a full erase: such a node kept a saved module config without the FW+ section, so every FW+ switch loaded as off, including "private messages not sent over MQTT". At boot the node now installs the FW+ defaults (the same as on a fresh node) once and saves them. Nodes that already have FW+ settings keep them.

## Build 13712 (2026-12-05)
- Backup next hop: when a node learns a new next hop for a destination, the previous one (unless it had already failed out) is kept as a backup. When a directed delivery stays un-ACKed up to the final retry, the node sends once more via the backup and makes it the next hop; only if that also stays un-ACKed does it flood, as before. The backup is used only while its last byte names exactly one reachable direct neighbor, and once per route.
- OnDemand routing table: one entry per node (it used to list every node twice, as DV-ETX and as Legacy, so the answer took twice as many packets). The age is the time since the route was learned or last confirmed by an ACK (since the destination was last heard for routes learned before a reboot); it was always 0. The entry carries the backup next hop (new `RoutingTableEntry` field 7) and no longer sends `source`. Cost stays 0: this firmware has no DV-ETX cost. The Mesh+ 137 app (from 2.8.5-137.18) shows a Backup column instead of Source.
- `RoutingTable.routes` max_count 40 -> 20 (a packet holds about 13 entries), so the OnDemand buffer is smaller.

## Build 13711 (2026-12-03)
- OnDemand routing table (`REQUEST_ROUTING_TABLE`) only for admins: another node gets it only when its request arrives PKI-encrypted with a public key from the node's admin keys (`config.security.admin_key`, the same check as remote admin). Other nodes get one short `RESPONSE_NOT_AUTHORIZED` (new `OnDemandType` 34) instead of the table, which takes several packets. The node's own phone always gets the table. The Mesh+ 137 app (from 2.8.5-137.12) shows a key next to the button and explains the refusal.
- Multi-packet OnDemand answers (routing table, node lists: online, direct, ignored, favorite) go out one packet at a time: to the phone only while its 8-packet queue is empty (three at a time, every 50 ms), to the mesh one packet a second. Before, all packets were built at once (about 1.2 KB of heap each) and queued together; on nRF52 a large routing table could break the Bluetooth link, and packets beyond the phone queue were dropped. The routing table is now packed with one reused buffer.

## Build 13710 (2026-12-02)
- `_bleudp` builds: the RecoveryGateway's link may use the phone API while no phone is connected, so the gateway (from `3.1.0-mr10`) can pass the Meshtastic app's TCP connection (port 4403) to the node over Bluetooth. The gateway's first `toRadio` write or `fromRadio` read opens a phone API session for its link; while a phone is connected the gateway's reads are refused with an authorization error. A phone that connects takes the phone API over from the gateway at once (the gateway's session is closed). The UDP bridge on the same link is not affected.

## Build 1379 (2026-12-02)
- `_bleudp` builds: a phone can connect over Bluetooth while the RecoveryGateway is connected. With the bridge on, Bluefruit starts with two peripheral links (`Bluefruit.begin(2, 0)`), and new linker scripts `nrf52840_s140_v6_2links.ld` / `nrf52840_s140_v7_2links.ld` move the application RAM to `0x20006000` for the larger SoftDevice configuration (about 6 KB less heap). With the bridge off the node keeps one link.
- The gateway's link is recognised by its device name "Mesh gateway" (read again up to three times if the first read comes back empty) or by its subscription to the bridge characteristic, and is kept out of the phone API: `toRadio` writes and `fromRadio` reads from it are ignored, and `fromNum` and log notifications go only to the phone's link. One phone at a time; a second named phone is disconnected.
- Advertising goes on while one link is free: it restarts after the first connection and after either link drops, since Bluefruit restarts it by itself only when no link is left.

## Build 1378 (2026-12-01)
- Bluetooth -> UDP bridge for nRF52 nodes (`src/platform/nrf52/BleUdpBridge.*`, build flag `FWPLUS_BLE_UDP_BRIDGE`), in four new builds: `nrf52_promicro_diy_tcxo_bleudp` (`BnF`), `rak4631_bleudp` (`BRak`), `seeed_xiao_nrf52840_kit_bleudp` (`BXn`) and `rak_killer_v2_bleudp` (`BRK2`). An nRF52 node has no IP stack; in these builds it offers a second Bluetooth service (`b1e5f000-1377-4f2a-8c3d-6d6573682b37`: `...f001` written by the gateway, `...f002` notified by the node) carrying the same frames an ESP32 node sends and receives over UDP multicast: the encoded, still encrypted `MeshPacket`, split into fragments with a one-byte header (first / last / 6-bit sequence). The BLE image of [RecoveryGateway](https://github.com/And137/RecoveryGateway) (from `3.1.0-mr9`) connects as a central and puts the frames on the gateway's UDP multicast groups and its relay to other gateways.
- For the router the bridge frames are UDP frames (`TRANSPORT_MULTICAST_UDP`, same checks as `UdpMulticastHandler`: encrypted only, no spoofed local origin, sane hop counts); outgoing frames are taken in `Router::send()` next to `udpHandler->onSend()`.
- The bridge follows the network config's UDP switch (`network.enabled_protocols` `UDP_BROADCAST`, off by default), as UDP does on an ESP32 node. Off, the service is not registered at all and the gateway skips the node. Set it from the Mesh+ 137 app (Settings -> Bluetooth -> UDP over Bluetooth gateway) or with `meshtastic --set network.enabled_protocols 1`; saving restarts the node.
- Pairing follows the mesh service: fixed PIN (the gateway types it) or no PIN. While the gateway is connected, a phone cannot connect to that node over Bluetooth (from build 1379 it can).

## Build 1377 (2026-11-30)
- Flood guard (`src/mesh/FloodGuard.*`, adapted from `NodeRateLimiter` by [duraseb](https://github.com/duraseb/meshtastic_firmware), GPL-3.0): each node's own unique packets are counted per window in three buckets - text, routing + traceroute, everything else (including frames on channels this node cannot decrypt). A node over a limit is treated as ignored for a penalty time: `Router::perhapsHandleReceived()` drops its packets, so they are neither relayed nor handled, and the packet that crossed the limit is cancelled in `dispatchReceived()`. Defaults: 60 s window, 20 texts, 10 routing, 12 other; the first penalty is 5 min and each repeat within 6 h doubles it, up to 60 min. Favorites, the node itself and its phone are never limited. 16-entry static table, no heap.
- On by default, also on nodes that keep their settings: new NodeModAdmin fields `flood_guard_disabled` (50), `flood_guard_window_secs` (51), `flood_guard_text_limit` (52), `flood_guard_routing_limit` (53), `flood_guard_other_limit` (54), `flood_guard_penalty_mins` (55); 0 = default. Set from the Mesh+ 137 app (FW+ Configuration -> Flood guard).
- OnDemand `REQUEST_NODES_IGNORED` (30, answer 31) lists the flood guard penalties (seconds left, strikes) and the nodes ignored in NodeDB or `lora.ignore_incoming`; `REQUEST_NODES_FAVORITE` (32, answer 33) lists favorites. Up to 20 nodes, over as many packets as needed, 55 s cooldown per requester. New `NodeEntry` fields `flood_penalty_secs` (10), `flood_strikes` (11), `manually_ignored` (12); `NodeStats` adds `flood_guard_active` (41) and `flood_guard_dropped` (42).
- Admin command `fwplus_reset_routing_table` (AdminMessage field 137): forgets every learned next hop (NodeDB `next_hop` and the RAM route health) and saves the NodeDB, without a reboot. Sent from the Mesh+ 137 app (Settings -> Administration -> Reset routing table).

## Build 1376 (2026-11-28)
- Local stats over the mesh are off by default: NodeModAdmin `local_stats_over_mesh_enabled` and `local_stats_extended_over_mesh_enabled` default to false (airtime), and the send cycle shared by both is once per hour instead of every 5 minutes (`sendLocalStatsExtendedIntervalMs`). Nodes that saved the old settings keep them.
- Hydra RX copies on UDP port 4404 (every LoRa reception to the RPi collector) are off by default: new NodeModAdmin field `hydra_udp_rx_copy_enabled` (49) gates `udpHandler->sendRxCopy()` in `Router::perhapsHandleReceived()`. It still needs UDP broadcast in `network.enabled_protocols`. Set from the Mesh+ 137 app (FW+ Configuration → General). After the upgrade, RX copies stop until the switch is turned on.

## Build 1375 (2026-11-23)
- ShortSlow is the default modem preset after a clean flash or factory reset (`USERPREFS_LORACONFIG_MODEM_PRESET` in `userPrefs.jsonc`).
- Default MQTT server `loranet.pl`: root `msh/PL`, encryption on, TLS off, no login (`USERPREFS_MQTT_*`). MQTT itself stays off until enabled.
- OnDemand "Nodes list (10 recent active)" really returns up to 10 nodes: one 190-byte packet held only 3-4 entries, so the list now continues in further packets (`packet_index` / `packet_total`).
- Heltec V4 (`FWPLUS_LOW_BATT_WAKE`, patch by [rpc](https://github.com/rpce)): low-battery sleep at the third-lowest OCV point (~3.42 V, ~20 %) instead of the empty point, and a timer wake-up after Power -> Super deep sleep duration (`sds_secs`).
- Heltec WSL V3: `HAS_HARDWARE_WATCHDOG` on GPIO35 (the LED), a 1 ms pulse every second plus one at the start of `setup()`, for an external watchdog. The LED heartbeat stopped while charging, so the watchdog reset the board; the LED no longer shows charging.
- New builds: `tbeam` (`Tb`), `tlora-v2-1-1_6` (`TL16`), `tbeam-s3-core` (`TbS3`), `heltec-wireless-paper` (`HeWP`), `station-g2` (`SG2`), `t-deck` (`TD`) - all six with the OTA loader -, `t-echo` (`TE`), `heltec-mesh-node-t114` (`T114`), `heltec-mesh-node-t096` (`T96`), `tracker-t1000-e` (`T1k`), `heltec-mesh-pocket-5000-inkhud` (`MP5`), `heltec-mesh-pocket-10000-inkhud` (`MP10`), `rak_killer_v2` (`RK2`, new variant from musznik/firmware, PRIVATE_HW), `rp2040-lora` (`R24`), `picow` (`PiW`) and `native` (`Lx`, meshtasticd for Linux x86_64 / arm64, built in Debian 12).
- Description: firmware+ for Meshtastic devices in any role, not only routers.

## Build 1374 (2026-11-20)
- Zero-hop between routers: new NodeModAdmin fields `zero_hop_routers` (46, off by default), `zero_hop_max_chutil` (47, percent, 0 = 25) and `zero_hop_direct_only` (48). When on, `Router::shouldDecrementHopLimit()` keeps the hop limit for a packet relayed by any router-role node (ROUTER, ROUTER_LATE, CLIENT_BASE) that the relay byte resolves to unambiguously, without the favorites list, as long as channel utilization is below the threshold; with `zero_hop_direct_only` only for relays heard directly. The first hop always decrements, as before. Set from the Mesh+ 137 app (FW+ Configuration → Zero-hop between routers).
- OnDemand rate limit: each requester gets at most one answer per request type every 25 s (55 s for `REQUEST_NODES_DIRECT_ONLINE`, `REQUEST_ROUTING_TABLE` and `REQUEST_PACKET_EXCHANGE_HISTORY`); repeats are dropped without an answer. Requests from the node's own phone are not limited. Static 16-entry table, no heap use.
- ESP32-S3 boards (`heltec-v3`, `heltec-v4`, `heltec-wsl-v3`, `seeed-xiao-s3`) bundle the Meshtastic OTA loader in `ota_1`; releases carry `-ota` / `-noota` factory images as for Hydra (the pack script reads the `ota_1` offset from the partition table).
- Polish characters on the OLED (`OLED_PL=1`) for Heltec V3, Heltec V4 and RAK4631.
- New build: `rak4631` (RAK WisBlock 4631, suffix `Rak`).

## Build 1373 (2026-11-18)
- New builds: `heltec-v3` (Heltec WiFi LoRa 32 V3, `He3`) and `heltec-v4` (Heltec WiFi LoRa 32 V4, `He4`), added to the 1373 release afterwards (built from the tagged commit).
- OnDemand `REQUEST_NODES_ONLINE` now answers with the 10 most recently heard nodes (within the last 2 hours, never the node itself), newest first, in a single packet (`packet_total` = 1). Before, every request sent all nodes heard in 2 hours as a series of packets, which loaded a large mesh. Request and response types are unchanged, so older apps still work; the Mesh+ 137 app labels the button "Nodes list (10 recent active)". `REQUEST_NODES_DIRECT_ONLINE` (direct neighbours) keeps the full segmented list.
- Release builds run in GitHub Actions (`.github/workflows/fwplus_release.yml`): every release env in parallel, then `bin/fwplus_pack_release.py` checks the version in each image, packs the Hydra `-ota` / `-noota` images and writes `SHA256SUMS.txt`, and a draft release is created. The inherited upstream workflows are disabled in this repository.

## Build 1372 (2026-11-18)
- New build: `heltec-wsl-v3` (Heltec Wireless Stick Lite V3).
- Version suffix names the board: `2.8.3.1372Hy` / `HyR` / `HyP` / `HyPR` (Hydra), `nF` (Pro-micro), `Xn` (Xiao nRF52840), `Xs` (Xiao ESP32-S3), `HeW` (Heltec WSL V3). `He3` (Heltec V3) and `He4` (Heltec V4) are reserved for upcoming builds.
- OnDemand noise floor history: `REQUEST_NOISE_FLOOR_HISTORY` (26) returns `NoiseFloorHistory` (`OnDemandResponse` field 13) with up to 10 averages of 20 consecutive RSSI samples, newest first, each with its age in seconds. Types 26/27 and field 13 are taken over from the dropped DTN overlay. The current value stays in `NodeStats.noise_floor`.

## Build 1371 (2026-11-17)
- New builds: `nrf52_promicro_diy_tcxo` (nRF52840 Pro-micro DIY), `seeed_xiao_nrf52840_kit` and `seeed-xiao-s3`. From build 1372 version suffixes are `Hy` / `HyP` / `HyR` / `HyPR` (Hydra), `nF`, `Xn` and `Xs`. OnDemand node stats and extended local stats report filesystem usage on nRF52 (littlefs block count); before, nRF52 builds did not compile.
- New numbering: version `2.8.3.137<build><suffix>` and FW+ version `137<build>`, counter restarted at 1 (`2.8.3.1371PR`, FW+ version 1371).
- `LoRaConfig.wifi_power` / `bt_power` renumbered 108/109 -> 200/201: field 108 collides with upstream `LoRaConfig.transparent_mode`, which current Meshtastic apps decode as a bool. Saved values from earlier builds reset to defaults once.
- Broadcast Assist config readable and writable over admin (`BROADCAST_ASSIST_CONFIG` get, `broadcast_assist` set, applied without reboot).
- The connect-time config dump now also carries NodeMod and Broadcast Assist, so clients show the real values without a separate request.
- ROUTER / ROUTER_LATE (and `is_power_saving`) no longer light-sleep while a BLE client is connected: the DARK -> LS timer used to fire on a connected but quiet phone, and the 30 s sleep dropped the link. The node now returns to DARK instead and sleeps after the client disconnects.

## Build 40 (2026-11-16)
- Bluetooth crash fix: newlib-nano (`--specs=nano.specs`) linked `memcpy`/`memset`/`memmove` into flash; the classic-ESP32 Bluetooth controller interrupt called them during flash writes and panicked (`Cache error`, `ld_acl.c` / `ea.c` asserts) or broke the write (`Readback failed`). Hydra builds now link the full newlib (`newlib_nano = no`) and drop the IRAM memcpy/memset wrappers.
- NimBLE host task back on the default core 0.
- NodeDB: `nodes.proto` saved atomically (`HYDRA_NODEDB_ATOMIC_SAVE`); routine saves held while a phone is connected over BLE, at most 30 min (`HYDRA_NODEDB_DEFER_WHILE_BLE`).
- `HYDRA_NO_USER_BUTTON`: no user button on GPIO39 (a floating pin read as a held button and put the node into deep sleep).
- New environment `hydra_psram` (standard E22, ESP32-WROVER with PSRAM); all Hydra environments in `variants/esp32/diy/hydra`.
- PSRAM environments: `CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=32768`, `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=16384`, Bluetooth controller HLI off, 256-byte flash write chunks.
- OnDemand node stats no longer crash when the radio is missing.

## Build 39 (2026-11-15)
- Configuration: all Hydra settings in `[hydra_userprefs]` (`variants/esp32/diy/hydra/platformio.ini`), shared by every Hydra environment.
- Initial values: node name, role (router roles allowed via `USERPREFS_ALLOW_ROUTER_ROLES`), LoRa TX power 2 dBm, fixed position, Wi-Fi, Wi-Fi TX power.
- `custom_ota_loader`: Meshtastic OTA loader `mt-esp32-ota.bin` bundled at 0x260000 in `factory.bin` and upload.
- `custom_admin_keys`: admin public keys in base64, as shown in the app.
- `ROUTER_MIN_TELEMETRY_INTERVAL_SECS` (4 h) and `NEIGHBORINFO_ALLOW_DEFAULT_CHANNEL` (NeighborInfo over LoRa on the default channel).
- Traceroute rate limit 10 s (upstream 30 s).
- Version string `2.8.3.<build>` with suffix `P` (E22P), `R` (PSRAM), `PR` (both).
- Bluetooth: settings saved before Bluetooth is disabled (a NimBLE teardown panic can no longer lose them); no-reboot module configs (NodeMod) keep Bluetooth on; advertising restarts after a disconnect during config download.

## Build 38 (2026-11-07)
- NodeMod, SignalReply, noise floor field in OnDemand.
- New LoRa config fields `wifi_power` (108) and `bt_power` (109), exposed in CLI and firmware.
- Admin origin gate (from upstream): admin messages with `from=0` accepted only from local clients.

## Builds 30-37 (2026-11-06)
- Store & Forward off by default; byte counters; quieter UDP relay log.
- PSRAM variant on the Freenove WROVER board; build labels `vNN` and `vNNp` (replaced in build 39).
- Opportunistic flooding (ported from the fork).
- NodeModAdmin included in the config dump (build hdev-v3).

## Builds 2-8 (2026-11-05)
- FW+ port: airtime windows, CPU sampler, port counters, telemetry, admin.
- `local_stats` chain, `local_stats_extended` (used and total flash on ESP32), RX history, limiters.
- Develop build numbering.

## Submodule `protobufs` (commit 777faea)
- `LoRaConfig.wifi_power = 200`, `LoRaConfig.bt_power = 201` (108/109 until the Unreleased entry), `NodeStats.noise_floor = 40`, and NodeStats counters.
