# SenseCAP MeshTracker X1

Zephyr board definition for the [Seeed SenseCAP MeshTracker X1](https://www.seeedstudio.com/sensecap-meshtracker-x1-meshtastic-gps-tracker-p-6935.html) (board name: `meshtracker_x1`).

The X1 is a card-sized tracker built around the nRF52840. It has no reset button, its battery cannot be removed, and the enclosure is sealed.

> [!NOTE]
> Checked on hardware with the Gregar.io HRM firmware; the results are in [docs/boards/meshtracker_x1.md](../../../docs/boards/meshtracker_x1.md#hardware-checks). Seeed does not publish the schematic: pin assignments come from ZephCore, Meshtastic and MeshCore and are cross-checked between them.

## Hardware described

| Function            | Peripheral / pins                                                                                        |
|---------------------|----------------------------------------------------------------------------------------------------------|
| SoC                 | nRF52840 with BLE, 32.768 kHz crystal                                                                    |
| RGB LED             | red P0.03, green P0.24, blue P0.28 (active high)                                                         |
| User button (`sw0`) | P0.06, active high, pull-down                                                                            |
| Buzzer              | PWM0, P0.25                                                                                              |
| Haptic driver       | DRV2605L on I2C0, enable P1.05                                                                           |
| Battery voltage     | AIN0 (P0.02), 2:1 divider, enable P1.06                                                                  |
| LoRa radio          | Semtech LR2021 on SPI2 (SCK P0.11, MOSI P1.09, MISO P1.08, CS P0.12, RESET P1.10, BUSY P0.07, IRQ P1.01) |
| GNSS                | Dual-band L1+L5 on UART0 (TX P0.13, RX P0.14)                                                            |
| Barometer           | SPA06 on I2C0 (SDA P1.15, SCL P1.14)                                                                     |
| RTC                 | On I2C1 (SDA P0.26, SCL P0.27), power P0.09                                                              |
| External flash      | 8 MB QSPI flash, power P0.15                                                                             |
| Sensor power        | P1.07                                                                                                    |
| Console             | USB CDC ACM                                                                                              |

## Flash layout

UF2 bootloader with SoftDevice S140 v7 (`nrf52840_partition_uf2_sdv7.dtsi`):

| Region      | Address              |
|-------------|----------------------|
| SoftDevice  | `0x00000`–`0x27000`  |
| Application | `0x27000`–`0xEC000`  |
| Storage     | `0xEC000`–`0xF4000`  |
| Bootloader  | `0xF4000`–`0x100000` |

## Origin and license

This board definition is ported from [ZephCore](https://github.com/liquidraver/ZephCore/tree/master/zephcore/boards/nrf52840/meshtracker_x1).

| File                                                                                                                                                                                                                                   | Origin                        | License    |
|----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|-------------------------------|------------|
| `board.yml`, `board.cmake`, `Kconfig.meshtracker_x1`, `meshtracker_x1_nrf52840_defconfig`, `meshtracker_x1_nrf52840.dts`, `meshtracker_x1_nrf52840-pinctrl.dtsi`, `meshtracker_x1_nrf52840.yaml`, `nrf52_wakeup.dtsi`, `qspi-ext.dtsi` | ZephCore                      | MIT        |
| `pre_dt_board.cmake`                                                                                                                                                                                                                   | Zephyr (Nordic Semiconductor) | Apache-2.0 |
| `Kconfig.defconfig`                                                                                                                                                                                                                    | This repository               | Apache-2.0 |

The ported files keep ZephCore's original copyright notices and `SPDX-License-Identifier: MIT`.

### Changes from ZephCore

Compared with ZephCore `0076c92` (2026-12-07), all ported files are unchanged except `meshtracker_x1_nrf52840.dts`:

- The flash layout uses Zephyr's standard `nordic/nrf52840_partition_uf2_sdv7.dtsi` (UF2 bootloader with SoftDevice S140 v7). ZephCore includes `nordic/nrf52840_partition.dtsi`, deletes its partitions and redefines them in its own `common/nrf52_partitions_sdv7.dtsi`.
- `qspi-ext.dtsi` and `nrf52_wakeup.dtsi` are included from this directory instead of ZephCore's `../../common/`.

The two files that are not in ZephCore make the board usable by any Zephyr application, not only ZephCore:

- `Kconfig.defconfig` enables the USB device stack and the CDC ACM console by default, as Zephyr's `xiao_ble` does. ZephCore sets up USB in its application instead; without this file, an application that does not do so fails to link because the console device (`cdc_acm_uart`) is missing.
- `pre_dt_board.cmake` only suppresses the devicetree compiler warnings about nRF52840 nodes that share a unit address (`power`/`clock`, `acl`/`flash-controller`).
