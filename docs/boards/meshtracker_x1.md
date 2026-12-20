# SenseCAP MeshTracker X1

Zephyr board name: `meshtracker_x1`. Role: product.
Board definition: `boards/seeed/meshtracker_x1/`, ported from [ZephCore](https://github.com/liquidraver/ZephCore) (MIT, commit `0076c92`). See `boards/seeed/meshtracker_x1/README.md`.

## Summary

A sealed LoRa tracker with an nRF52840, an RGB LED, a buzzer, one button and a built-in 1100 mAh battery. Gregar.io HRM uses only the SoC, the LED, the button and the buzzer. The board has **no reset button, a battery that cannot be removed and no reachable debug port**, so a firmware that cannot reach DFU could leave the device unusable until the battery runs out. Work on this board follows the safety requirements ([requirements](../requirements.md#51-safety-and-recoverability), section 5.1) and keeps the recovery paths ([architecture](../architecture.md#6-safety-and-recovery-paths), section 6) working.

## Platform check

| Item              | Value                                                                                               |
|-------------------|-----------------------------------------------------------------------------------------------------|
| SoC               | nRF52840                                                                                            |
| Bootloader        | UF2, Meshtastic build 2.6.3 (updated from Seeed's 0.10.0-18 on 2026-12-16)                          |
| Board-ID          | `nRF52840-MeshTracker-X1` (Meshtastic build); `nRF52840-MeshTracker-X1-v1` (Seeed build)            |
| SoftDevice        | S140 7.3.0                                                                                          |
| Partition file    | `nrf52840_partition_uf2_sdv7.dtsi`                                                                  |
| Hardware recovery | Button held while plugging in USB resets the chip (NAND gate to nRESET); then hold 3 s to enter DFU |
| UICR items set    | `nfct-pins-as-gpios` (board definition). PSELRESET is set by the bootloader, not by the firmware    |

## Capabilities and pins

| Capability          | Devicetree name                                  | Pin                          | Notes                                                                                                                                                                                |
|---------------------|--------------------------------------------------|------------------------------|--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| RGB LED             | `led-red`, `led-green`, `led-blue` (app overlay) | P0.03, P0.24, P0.28          | Active high. Blue color not checked on hardware. The board's `led0`/`led1` are not used                                                                                              |
| User button         | `sw0`                                            | P0.06                        | Also wakes from System OFF (SENSE high) and feeds the reset circuit                                                                                                                  |
| Buzzer              | `buzzer` (PWM), `sensor_power`                   | P0.25 (PWM), P1.07 (power)   | Passive buzzer (assumed). Power is on only while a tone plays; 5 ms start-up delay                                                                                                   |
| Battery measurement | `vbatt` (app overlay)                            | P1.06 (switch), P0.02 / AIN0 | Ratio 2:1 (ZephCore, Meshtastic; resistors unknown). Switch on only while measuring (about 10 ms every 60 s); 40 us acquisition. Warning below 3.6 V, cut-off at 3.5 V (`battery.c`) |
| USB detection       | — (SoC `USBREGSTATUS.VBUSDETECT`)                | P0.05 not used               |                                                                                                                                                                                      |
| Charger status      | —                                                | P1.03, P1.04                 | Never touched by the firmware                                                                                                                                                        |

## Parts kept off

| Part                                                         | Devicetree name                                                                      | How it is kept off                                                                             | Pin                               |
|--------------------------------------------------------------|--------------------------------------------------------------------------------------|------------------------------------------------------------------------------------------------|-----------------------------------|
| Sensor power rail (barometer, haptic driver, buzzer)         | `sensor_power`                                                                       | Low, except while the buzzer plays (`buzzer.c`)                                                | P1.07                             |
| Haptic driver (DRV2605L) enable                              | `haptic` (`en-gpios`)                                                                | Low                                                                                            | P1.05                             |
| Battery divider switch                                       | `vbat_enable`                                                                        | Low, except while `battery.c` measures (a timer switches it off after 50 ms at the latest)     | P1.06                             |
| QSPI flash power                                             | `flash_power`                                                                        | Low                                                                                            | P0.15                             |
| GNSS (AG3335M) power, RTC power, reset, sleep, RTC interrupt | `gps_enable_pin`, `gps_vrtc_pin`, `gps_reset_pin`, `gps_sleep_pin`, `gps_rtcint_pin` | Low                                                                                            | P1.11, P1.13, P0.08, P0.30, P0.29 |
| GNSS UART                                                    | `uart0`                                                                              | Disabled in the overlay                                                                        | P0.13, P0.14                      |
| LR2021 (LoRa)                                                | alias `lora0` (`reset-gpios`)                                                        | Held in reset                                                                                  | P1.10                             |
| RTC power                                                    | gpio-hog `rtc-power-on`                                                              | Low (overlay)                                                                                  | P0.09                             |
| REG0 DC/DC                                                   | `reg0`                                                                               | Disabled in the overlay (LDO mode), because it is not known whether the board has the inductor | —                                 |

`app/src/power.c` sets these pins at start and again before System OFF.

## Bootloader behavior

- Holding the button for 3 s at boot (power on, or reset) enters DFU. Checked with both the Seeed build 0.10.0-18 and the Meshtastic build 2.6.3.
- Without USB, DFU returns to the application after 3 s (Meshtastic build 2.6.3, source and hardware).
- Left idle in DFU for 6 min, the application starts (Seeed build).
- The bootloader shows a white LED in DFU.
- While Meshtastic firmware is installed, the 1200 bps touch gives a serial-only DFU without a USB drive. Use the button or `meshtastic --enter-dfu` instead.

## Recovery paths

| Path                                       | Available | Checked on hardware                                         |
|--------------------------------------------|-----------|-------------------------------------------------------------|
| 1200 bps touch                             | Yes       | Yes (2026-12-17)                                            |
| Button 3 s while running, USB powered      | Yes       | Yes (2026-12-17)                                            |
| Button held + USB plug-in, then button 3 s | Yes       | Yes (2026-12-16)                                            |
| Watchdog (4 s)                             | Yes       | Setting checked in the log only; no hang test on this board |
| Fatal error reset                          | Yes       | Not checked                                                 |

Pressing the button while USB is already connected does not reset the chip. The reset happens only at the moment USB is plugged in (checked 2026-12-17).

## Known issues and constraints

- **Inherited watchdog**: when written from Meshtastic, the firmware may inherit Meshtastic's 90 s watchdog (paused while the CPU sleeps) until the next watchdog reset or full power loss. During that time the 4 s timeout does not apply. The log shows `wdt=inherited(90000ms,...)`.
- **Storage partition**: still holds Meshtastic data. Erase it before first use, or accept invalid data.
- **UF2 range**: the Meshtastic build 2.6.3 uses `0xE0000`–`0xEA000` as scratch space while updating itself. An application reaching that area would be invalidated by a bootloader update (no effect below about 740 KiB).
- **Log gaps**: USB serial logs sometimes miss lines. This is the CDC ACM buffer dropping output, not a reset.
- **No schematic**: Seeed does not publish the schematic (asked Seeed support, 2026-12-16). Pin roles come from ZephCore, Meshtastic and the public block diagram, and are cross-checked between them; values not found there (for example the battery divider's resistors) are unknown. Pins whose role is not certain, such as the charger status lines, are not used.
- **No hang tests**: tests that hang the firmware on purpose are not run on this board. To check a watchdog reset here, stop only the feed while keeping DFU detection running, and agree on it first.

Observed with the reference peers (2026-12-18, not caused by this board):

- BSC100Max: while powering off, it disconnects (`0x13`), reconnects within 1 s and subscribes, then drops a few seconds later (`0x08`). The relay goes `HOLDING` → `RELAYING` → `HOLDING`; this is accepted as is (suppressing it was considered and not done).
- BSC100Max: after about 90 s without heart rate, it showed 0 for a long time even though notifications were sent again and it stayed connected and subscribed; it recovered by itself (OI-08).
- AirHRM: the first notification after subscribing can be `04 64` (sensor contact not detected, 100 bpm); it is forwarded unchanged.

## Hardware checks

| Date       | Firmware                                   | What was checked                                                                                                                                                                                                                | Result                                                      |
|------------|--------------------------------------------|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|-------------------------------------------------------------|
| 2026-12-16 | Meshtastic, bootloader 0.10.0-18           | Button 3 s at boot enters DFU; 6 min idle in DFU starts the application                                                                                                                                                         | OK                                                          |
| 2026-12-16 | Meshtastic                                 | Button held + USB plug-in resets the chip, then 3 s enters DFU                                                                                                                                                                  | OK                                                          |
| 2026-12-16 | —                                          | Bootloader updated to Meshtastic build 2.6.3                                                                                                                                                                                    | OK; Board-ID changed to `nRF52840-MeshTracker-X1`           |
| 2026-12-17 | blinky                                     | Boots, heartbeat log, LED colors; watchdog armed at 4 s                                                                                                                                                                         | OK                                                          |
| 2026-12-17 | blinky                                     | DFU by button (USB powered) and by 1200 bps touch                                                                                                                                                                               | OK                                                          |
| 2026-12-17 | blinky + `power.c`                         | Power off by button on battery; wake by button and by USB plug-in                                                                                                                                                               | OK                                                          |
| 2026-12-17 | `2e23bb4` (blinky + `buzzer.c`)            | Power on tone (button, USB) and power off tone; no power on tone after a software reset; reset cause in the log; DFU and power off still work                                                                                   | OK                                                          |
| 2026-12-18 | Relay stage 1 (downstream only)            | Bike computer (BSC100Max) pairs and shows the test heart rate rising every 1 s; ATT MTU 23                                                                                                                                      | OK                                                          |
| 2026-12-18 | Relay stage 1 (downstream only)            | Reconnects after a link loss; identity address unchanged after a reset; a client that does not subscribe is disconnected after 30 s                                                                                             | OK                                                          |
| 2026-12-18 | Relay stage 1 (downstream only)            | Watchdog armed at 4 s with Bluetooth on; DFU by 1200 bps touch                                                                                                                                                                  | OK                                                          |
| 2026-12-18 | Local buzzer test build                    | Tones from 392 Hz to 1.9 kHz are clearly audible, not only 2-4 kHz                                                                                                                                                              | OK                                                          |
| 2026-12-18 | Relay stage 2 (upstream, logged only)      | AirHRM and HeartCast found by the HRS UUID (RSSI −25 to −51 dBm), connected, HRS discovered and 0x2A37 subscribed within about 1.5 s; upstream ATT MTU 23; notifications about every 1 s (AirHRM) and every 4–5.4 s (HeartCast) | OK                                                          |
| 2026-12-18 | Relay stage 2 (upstream, logged only)      | HR app stopped: upstream lost (0x13), back to scanning, reconnects when the app starts again (the iPhone used a new address); bike computer lost: upstream released, advertising again, both links back after it reconnects     | OK                                                          |
| 2026-12-18 | Relay stage 2 (upstream, logged only)      | Watchdog inherited at 4 s after a software reset; DFU by 1200 bps touch                                                                                                                                                         | OK                                                          |
| 2026-12-18 | Relay stage 2 (upstream, logged only)      | Power cycle stops the watchdog: `wdt=armed(4000ms,err=0)` after power on, `inherited` only after software resets                                                                                                                | OK                                                          |
| 2026-12-18 | Relay stage 3 (`5b358a3`)                  | AirHRM (about 1 s) and HeartCast (about 5 s) forwarded byte for byte; the bike computer (BSC100Max) shows the phone's heart rate; received = sent, no drops or send errors over several minutes                                 | OK                                                          |
| 2026-12-18 | Relay stage 3 (`5b358a3`)                  | `NO_SIGNAL` after about 15 s without a notification, back to `RELAYING` when they resume; HR app stopped: back to scanning, relaying again when it restarts                                                                     | OK                                                          |
| 2026-12-18 | Relay stage 3 (`5b358a3`)                  | Bike computer lost: `HOLDING`, back to `RELAYING` without rescanning when it reconnects; upstream released after 60 s (AirHRM and HeartCast)                                                                                    | OK                                                          |
| 2026-12-18 | Relay stage 3 (`2965aa1`)                  | Bike computer powered off while relaying AirHRM: one extra notification allowed after the 1 s guard, no more, then `HOLDING`; DFU by 1200 bps touch                                                                             | OK                                                          |
| 2026-12-18 | Relay stage 3 (`2965aa1`)                  | Not tested: Control Point forwarding (neither AirHRM nor HeartCast has 0x2A39)                                                                                                                                                  | —                                                           |
| 2026-12-19 | Stage 4 (`526b1d8`)                        | LED pattern of every relay state, the button feedback and the red LED while power off waits for the release                                                                                                                     | OK                                                          |
| 2026-12-19 | Stage 4 (`4b4f14f`)                        | Double click rescans (relaying again after about 1.5 s); triple click toggles mute; also with gloves. A 3 s hold still enters DFU on USB power and powers off on battery, with no click action                                  | OK                                                          |
| 2026-12-19 | Stage 4 (`03c60a4`)                        | Sounds: click, relay started (three tones), heart rate lost at 30 s and 90 s (also while scanning), heart rate back; no sound when the bike computer returns in `HOLDING`; mute silences them, the power off tone still plays   | OK                                                          |
| 2026-12-19 | Stage 4 (`03c60a4`)                        | HR app stopped while iOS keeps the link: `NO_SIGNAL` (yellow) for about 48–80 s until the phone disconnects (0x13), then scanning, as designed (FR-106)                                                                         | OK                                                          |
| 2026-12-20 | Stage 4 (`8e602d0`)                        | Device name with the last four hex digits of the address; the BSC100Max shows the whole name and reconnects without pairing again                                                                                               | OK                                                          |
| 2026-12-20 | Stage 4 (`1dca1d5`)                        | Diagnostics: disconnections per link and their last reason match the log (phone 0x13, bike computer 0x13 then 0x08 when powered off)                                                                                            | OK                                                          |
| 2026-12-20 | Stage 4 (`130cc2d`)                        | Console opened about 30 s after start: all lines from start are kept (4 KiB buffer); the heartbeat repeats version, name and address                                                                                            | OK                                                          |
| 2026-12-20 | Stage 4 (`598feb1`, `relay.c` split)       | As stage 3: bike computer back in `HOLDING`, released after 60 s, reconnection, manual rescan                                                                                                                                   | OK                                                          |
| 2026-12-20 | Stage 4 (`598feb1`)                        | Phone connected about 50 ms after the bike computer: "failed to establish" twice, so the phone was skipped for 60 s; a double click recovered at once                                                                           | Known issue, not fixed yet                                  |
| 2026-12-20 | Stage 4 (`8572ead`, test build with 1 min) | Power off by button disconnects both links first; auto power off after 1 min in `ADVERTISING` on battery, counted from unplugging USB; wake by button                                                                           | OK                                                          |
| 2026-12-20 | Stage 6 A (battery, measure only)          | On battery after a full charge: 4314–4320 mV for 6 min with the bike computer connected; 4316–4368 mV while charging on USB; no invalid reading or guard                                                                        | OK; ratio 2:1 plausible (ZephCore's curve: 100 % = 4290 mV) |
| 2026-12-20 | Stage 6 B (test build, warning 4.4 V)      | Started on battery: warning after 3 readings (21 s), sound once, red flash every 10 s, heartbeat `low=1`; USB plugged in: warning cleared at the next reading (17 s later)                                                      | OK                                                          |
| 2026-12-20 | Stage 6 B (test build, cut-off 4.4 V)      | Not on USB power; on battery: low battery melody played to the end, then power off; button press powers on; no watchdog reset                                                                                                   | OK                                                          |

## References

- Seeed hardware diagram: https://files.seeedstudio.com/wiki/SenseCAP/MeshTrackerX1/HardwareDiagram729.png
- Meshtastic bootloader: https://github.com/meshtastic/nRF52_Bootloader (`src/boards/mesh_tracker_x1/`)
- Meshtastic firmware (GPL-3.0, reference only): https://github.com/meshtastic/firmware (`variants/nrf52840/seeed_mesh_tracker_X1/`)
- MeshCore (MIT): https://github.com/meshcore-dev/MeshCore (`variants/meshtracker_x1/`)
