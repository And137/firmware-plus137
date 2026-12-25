<div align="center" markdown="1">

<img src=".github/meshtastic_logo.png" alt="Meshtastic Logo" width="80"/>

<h1>firmware+ for Meshtastic devices (Meshtastic 2.8.4)</h1>

</div>

## Overview

Fork of the Meshtastic firmware with the FW+ additions, for Meshtastic devices in any role (client, router, base
station). From build 13732 it is based on the stock release v2.8.4. Build environments:

| Environment | Board | Suffix in 1371 | Suffix from 1372 |
| ----------- | ----- | -------------- | ---------------- |
| `hydra` | Meshtastic DIY v1 Hydra, ESP32 without PSRAM, standard E22 (hardware model `HYDRA`) | none | `Hy` |
| `hydra_blegrace` | Same board as `hydra`, plus the Bluetooth link grace (no nap while a phone pairs, a minute awake after a link; from 13728) | - | `HyG` |
| `hydra_psram` | Hydra on an ESP32-WROVER with PSRAM, standard E22 (up to 1000 nodes) | `R` | `HyR` |
| `hydraE22P` | Hydra, ESP32 without PSRAM, E22P module | `P` | `HyP` |
| `hydraE22P_psram` | Freenove ESP32-WROVER with PSRAM, E22P module (up to 1000 nodes) | `PR` | `HyPR` |
| `nrf52_promicro_diy_tcxo` | nRF52840 Pro-micro DIY with an E22 / HT-RA62 module (TCXO) | none | `nF` |
| `seeed_xiao_nrf52840_kit` | Seeed Xiao nRF52840 Kit (Wio-SX1262) | none | `Xn` |
| `seeed-xiao-s3` | Seeed Xiao ESP32-S3 (Wio-SX1262, 8 MB flash, PSRAM) | none | `Xs` |
| `heltec-wsl-v3` | Heltec Wireless Stick Lite V3 (ESP32-S3, SX1262, 8 MB flash) | - | `HeW` |
| `heltec-v3` | Heltec WiFi LoRa 32 V3 (ESP32-S3, SX1262, OLED), from build 1373 | - | `He3` |
| `heltec-v4` | Heltec WiFi LoRa 32 V4 (ESP32-S3, SX1262, OLED), from build 1373 | - | `He4` |
| `rak4631` | RAK WisBlock 4631 (nRF52840, SX1262, optional RAK1921 OLED), from build 1374 | - | `Rak` |
| `tbeam` | LILYGO T-Beam (ESP32), from build 1375 | - | `Tb` |
| `tbeam_psram` | LILYGO T-Beam v1.0 / v1.1 with PSRAM (ESP32-WROVER), up to 500 nodes; not for a T-Beam without PSRAM | - | `TbR` |
| `tlora-v2-1-1_6` | LILYGO T-LoRa V2.1-1.6 (ESP32), from build 1375 | - | `TL16` |
| `tbeam-s3-core` | LILYGO T-Beam Supreme / S3 Core (ESP32-S3), from build 1375 | - | `TbS3` |
| `heltec-wireless-paper` | Heltec Wireless Paper (ESP32-S3, e-paper), from build 1375 | - | `HeWP` |
| `station-g2` | B&Q Station G2 (ESP32-S3), from build 1375 | - | `SG2` |
| `t-deck` | LILYGO T-Deck (ESP32-S3, keyboard, TFT), from build 1375 | - | `TD` |
| `t-echo` | LILYGO T-Echo (nRF52840, e-paper), from build 1375 | - | `TE` |
| `heltec-mesh-node-t114` | Heltec Mesh Node T114 (nRF52840, TFT), from build 1375 | - | `T114` |
| `heltec-mesh-node-t096` | Heltec Mesh Node T096 (nRF52840, TFT), from build 1375 | - | `T96` |
| `tracker-t1000-e` | Seeed SenseCAP T1000-E tracker (nRF52840), from build 1375 | - | `T1k` |
| `heltec-mesh-pocket-5000-inkhud` | Heltec MeshPocket 5000 mAh, InkHUD (nRF52840), from build 1375 | - | `MP5` |
| `heltec-mesh-pocket-10000-inkhud` | Heltec MeshPocket 10000 mAh, InkHUD (nRF52840), from build 1375 | - | `MP10` |
| `rak_killer_v2` | [RAK Killer v2](https://github.com/Uroboros67/rak_killer): SuperMini nRF52840 + HT-RA62 (hardware model `PRIVATE_HW`), from build 1375 | - | `RK2` |
| `nrf52_promicro_diy_tcxo_bleudp` | Pro-micro (as `nrf52_promicro_diy_tcxo`) with the Bluetooth -> UDP bridge for RecoveryGateway, from build 1378 | - | `BnF` |
| `rak4631_bleudp` | RAK4631 with the Bluetooth -> UDP bridge, from build 1378 | - | `BRak` |
| `seeed_xiao_nrf52840_kit_bleudp` | Xiao nRF52840 Kit with the Bluetooth -> UDP bridge, from build 1378 | - | `BXn` |
| `rak_killer_v2_bleudp` | RAK Killer v2 with the Bluetooth -> UDP bridge, from build 1378 | - | `BRK2` |
| `rp2040-lora` | RP2040-LoRa (RP2040), from build 1375 | - | `R24` |
| `picow` | Raspberry Pi Pico W with a LoRa module (RP2040), from build 1375 | - | `PiW` |
| `native` | Linux (`meshtasticd`, x86_64 and arm64, Debian 12 / Raspberry Pi OS Bookworm), from build 1375 | - | `Lx` |

Tested on hardware: the Hydra variants, nRF52 Pro-micro with a radio module, Heltec V3, RAK4631 and Xiao nRF52840.
The boards added in build 1375 are not tested yet.

> [!NOTE]
> **Version suffixes from build 1372.** Every build names its board at the end of the version: Hydra `Hy`
> (`2.8.3.1372Hy`, `HyR`, `HyP`, `HyPR`), Pro-micro `nF`, Xiao nRF52840 `Xn`, Xiao ESP32-S3 `Xs`. `P` (E22P module)
> and `R` (PSRAM) keep their meaning. Release 1371 used the old form (`2.8.3.1371`, `R`, `P`, `PR`).

> [!WARNING]
> **Never flash an E22P build (`hydraE22P`, `hydraE22P_psram`, version suffix `P` / `PR`, from build 1372 `HyP` / `HyPR`) onto a board with a standard E22 module.**
> It damages the radio. Match the build to the module on the board: standard E22 -> `hydra` or `hydra_psram`
> (none / `R`, later `Hy` / `HyR`), E22P -> `hydraE22P` or `hydraE22P_psram` (`P` / `PR`, later `HyP` / `HyPR`). The suffix is the last part of the
> firmware version shown in the app, so check it before updating over OTA as well.

> [!CAUTION]
> The Pro-micro build does not limit TX power for an external PA: with the default settings the SX1262 transmits
> at 22 dBm. With an E22-900M30S or M33S module, set a low `tx_power` in the app before setting the region.

Main additions over upstream: ShortSlow as the default LoRa preset (from build 1375), a flood guard that ignores a
node sending too many packets for a penalty time (from build 1377), a Bluetooth -> UDP bridge that lets an nRF52
node join UDP multicast through a [RecoveryGateway](https://github.com/And137/RecoveryGateway) (`_bleudp` builds,
from build 1378; a phone can connect next to the gateway from build 1379, the app can connect through the gateway over TCP from build 13710), node statistics on demand
(OnDemand), telemetry and position limiters,
opportunistic flooding, NodeMod / SignalReply, Wi-Fi and Bluetooth TX power settings, and extra
diagnostics (channel utilization, flash and heap counters, relay and duplicate counters).
The Wi-Fi / Bluetooth TX power settings (`wifi_power`, `bt_power`) apply to every ESP32 board (the Bluetooth power is
read when Bluetooth starts, so a change needs a restart); nRF52 and RP2040 ignore them. The NodeDB write fixes apply to Hydra only; the other boards have the
FW+ modules and statistics. The Wi-Fi / Bluetooth power code has been tested on Hydra only so far.
Based on the stock Meshtastic release v2.8.4 (2026-12-24), merged in at build 13732; up to build 13731 on upstream
`develop` from 2026-11-02.
The Pro-micro builds leave out a few stock features to fit the flash (from 13732): the display mirror to the app, the
radar view of the bearings/distance frame and waypoints on the node (screen display and geofence alerts; the app still
receives, shows and sends waypoints). The Pro-micro Bluetooth -> UDP build (`BnF`) leaves out Canned Messages as well.

## Version string

`2.8.4.137<build><suffix>`, for example `2.8.4.13732HyPR` for build 32. The build number comes from `fwplus_build.txt`
(`hydra_build.txt` up to build 13731) and is shared by every environment; the firmware-plus137 numbering restarted at 1
(builds up to 40 used `2.8.3.<build><suffix>`). Up to build 13731 the version started with `2.8.3` (code base: stock
`develop` from 2026-11-02 with the fixes listed in [CHANGELOG.md](CHANGELOG.md)), from 13732 with `2.8.4` (code base:
stock release v2.8.4). The
same `137<build>` number is the FW+ version reported over OnDemand. The suffix
marks the board (see the table above): Hydra `Hy`, plus `P` for the E22P module and `R` for PSRAM; `nF` =
Pro-micro, `Xn` = Xiao nRF52840, `Xs` = Xiao ESP32-S3, `HeW` / `He3` / `He4` = Heltec WSL V3 / V3 / V4, `Rak` =
RAK4631; from build 1375 also the suffixes of the new boards in the table above. In build 1371 only the Hydra PSRAM / E22P builds had a
suffix (`R`, `P`, `PR`).

## Flashing

- **ESP32 (Hydra, T-Beam, T-LoRa, Xiao ESP32-S3, Heltec WSL V3 / V3 / V4 / Wireless Paper, T-Beam S3, Station G2,
  T-Deck):** flash `firmware-<env>-<version>-ota.factory.bin` at
  offset `0x0` with esptool. The `-ota` image carries the Meshtastic OTA loader, so later updates can come over
  Bluetooth or Wi-Fi from the app; `-noota` leaves it out (USB updates only). From build 1374 the ESP32-S3 boards get
  both variants too (1373 and older: one `factory.bin` without the loader).
- **nRF52 (Pro-micro, Xiao nRF52840, RAK4631, T-Echo, T114, T096, T1000-E, MeshPocket, RAK Killer v2):** double-tap
  reset to open the UF2 bootloader drive, then copy `firmware-<env>-<version>.uf2` onto it. The `.zip` is for DFU
  updates over USB or Bluetooth.
- **RP2040 (RP2040-LoRa, Pico W):** hold BOOTSEL while plugging in USB, then copy `firmware-<env>-<version>.uf2`
  onto the drive.
- **Linux:** unpack `meshtasticd-<version>-linux-<arch>.tar.gz` and follow its `README.txt`.

## Settings for every board (userprefs)

`userprefs.ini` in the repository root holds the build settings that apply to **every** board, ESP32, nRF52 and RP2040
alike: node name, role, initial TX power, router telemetry floor, NeighborInfo on the default channel, fixed position and
the Wi-Fi TX power of an ESP32. All lines are off; remove the leading `;` to switch one on. The file is in git, so it must
hold nothing private.

Private values (Wi-Fi name and password, admin public keys) go to `userprefs.local.ini`: copy
`userprefs.local.ini.example`, fill it in, and it is added after `userprefs.ini` on every build. It is ignored by git.
Admin keys (up to three, base64 as the app shows them) are converted at build time by
`extra_scripts/userprefs_admin_keys.py`; an invalid key stops the build. `USERPREFS_*` values are applied on the first
boot after a clean flash or a factory reset. A board's own settings (for Hydra, below) come after these and win.

## Hydra configuration

The Hydra-only settings live in the `[hydra_userprefs]` section at the top of
`variants/esp32/diy/hydra/platformio.ini` and apply to every Hydra environment. Node name, fixed position, Wi-Fi client
and admin keys moved to `userprefs.ini` / `userprefs.local.ini` (above).
Values marked `USERPREFS_*` are applied on the first boot after a clean flash or a factory reset.

| Option | Default | Effect |
| ------ | ------- | ------ |
| `ota_loader` | `yes` | Adds the Meshtastic OTA loader (`mt-esp32-ota.bin`, partition `ota_1`) to `factory.bin` and to upload. |
| `USERPREFS_CONFIG_DEVICE_ROLE` + `USERPREFS_ALLOW_ROUTER_ROLES` | off (from 13728; was `ROUTER_LATE`) | Initial role; without them the stock default (CLIENT) applies. A router role naps a minute after the phone leaves. |
| `HYDRA_NO_USER_BUTTON` | on | No user button on GPIO39; comment out on boards that have one (with a pull-up). |
| `USERPREFS_LORACONFIG_TX_POWER` | `2` | Initial LoRa power on the SX1262 chip, dBm. The E22P amplifier adds gain; measure and tune. |
| `HYDRA_NODEDB_ATOMIC_SAVE` | `1` | Write `nodes.proto` via temp file + rename; a crash during the write keeps the old database. |
| `HYDRA_NODEDB_DEFER_WHILE_BLE` | `1800000` | Hold routine NodeDB flash writes while a phone is connected over BLE, at most this many ms. |
| `ESP32_WIFI_TX_POWER_QDBM` | `8` | Wi-Fi TX power in 0.25 dBm, range 8..84. |
| `newlib_nano` | `no` | Full newlib: keeps `memcpy`/`memset` in IRAM. Needed for Bluetooth on the classic ESP32. |

## Change log

What changed in each build: [CHANGELOG.md](CHANGELOG.md).

## Credits

Special thanks to:

- [musznik/firmware](https://github.com/musznik/firmware), the original FW+ (Meshtastic+, [loranet.pl](https://loranet.pl)).
  Without him there would be no FW+.
- [JacekVV](https://github.com/JacekVV), whose fork
  [Meshtastic-develop---2.8.3-hdev](https://github.com/JacekVV/Meshtastic-develop---2.8.3-hdev) became the base of
  this FW+ version.

Also:

- Upstream firmware: the [Meshtastic](https://meshtastic.org) project and its contributors.
- [rpc](https://github.com/rpce): Heltec V4 low-battery sleep and wake-up patch.
- Board designs: [NanoVHF/Meshtastic-DIY](https://github.com/NanoVHF/Meshtastic-DIY/tree/main),
  [Uroboros67/rak_killer](https://github.com/Uroboros67/rak_killer) (RAK Killer v2; variant from musznik/firmware).
