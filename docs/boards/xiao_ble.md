# Seeed XIAO nRF52840

Zephyr board name: `xiao_ble`. Role: development.
Board definition: in nRF Connect SDK (`zephyr/boards/seeed/xiao_ble/`).

## Summary

A small nRF52840 module with an RGB LED and a reset button. It has no user button and no buzzer, so the features that need them are absent. It is easy to recover (double press of the reset button enters DFU), so new drivers and configuration are tried here first, and tests that hang the firmware on purpose run only here.

## Platform check

| Item              | Value                                                                                     |
|-------------------|-------------------------------------------------------------------------------------------|
| SoC               | nRF52840                                                                                  |
| Bootloader        | UF2 0.6.1                                                                                 |
| Board-ID          | `Seeed_XIAO_nRF52840_Sense` (also on the non-Sense board; matches Zephyr's `board.cmake`) |
| SoftDevice        | S140 7.3.0                                                                                |
| Partition file    | `nrf52840_partition_uf2_sdv7.dtsi`                                                        |
| Hardware recovery | Reset button; double press enters DFU                                                     |
| UICR items set    | `gpio-as-nreset` (board definition)                                                       |

## Capabilities and pins

| Capability     | Devicetree name                                  | Pin                 | Notes                                                                 |
|----------------|--------------------------------------------------|---------------------|-----------------------------------------------------------------------|
| RGB LED        | `led-red`, `led-green`, `led-blue` (app overlay) | P0.26, P0.30, P0.06 | Active low                                                            |
| USB detection  | — (SoC `USBREGSTATUS.VBUSDETECT`)                | —                   |                                                                       |
| Charger status | —                                                | P0.17 (believed)    | `pwm0` is disabled in the overlay so the PWM driver does not drive it |

No user button, buzzer, battery measurement or parts to keep off.

## Parts kept off

None.

## Bootloader behavior

- Double press of the reset button enters DFU.
- Other timeouts: not checked.

## Recovery paths

| Path                       | Available | Checked on hardware                                               |
|----------------------------|-----------|-------------------------------------------------------------------|
| 1200 bps touch             | Yes       | Not recorded                                                      |
| Button 3 s while running   | No        | —                                                                 |
| Reset button, double press | Yes       | Not recorded                                                      |
| Watchdog (4 s)             | Yes       | Inheritance across software reset checked; hang test not recorded |
| Fatal error reset          | Yes       | Not checked                                                       |

## Known issues and constraints

- The NCS v3.4.3 board definition has no battery measurement node (`vbatt` / `voltage-divider`), so the capability is absent. If a later SDK adds one, check the generated `zephyr.dts` and disable it in `app/boards/xiao_ble.overlay` unless battery measurement is wanted on this board.
- The watchdog keeps running across software resets and is inherited by the next firmware; a power cycle stops it (checked on this board with bootloader 0.6.1).
- Zephyr's `wdt_setup()` returns no error when the watchdog is already running, so inheritance is detected from the hardware state at start.

## Hardware checks

| Date       | Firmware                     | What was checked                                                                                                                                                                                                                                                                                                                                                                                  | Result |
|------------|------------------------------|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|--------|
| 2026-12-15 | mtu_probe                    | Upstream only with AirHRM on iPhone (passive scan, connect, subscribe). Downstream not tested                                                                                                                                                                                                                                                                                                     | OK     |
| —          | blinky                       | Application at `0x27000`; watchdog inheritance across software reset                                                                                                                                                                                                                                                                                                                              | OK     |
| 2026-12-21 | `fbd7687`                    | Persistent storage: first start erased old data in `storage_partition` (684 ms, `storage erased`); after reset and after writing new firmware `storage ok` without erasing; DFU by 1200 bps; relay with AirHRM and the BSC100Max                                                                                                                                                                  | OK     |
| 2026-12-22 | `eeed909` + local crash test | Reset history: with the mark in Zephyr's usual no-init RAM (`0x20009F3C`) a crash was not recorded (the UF2 bootloader overwrote it); with the mark first in no-init RAM (`0x20005800`) each crash was recorded (`crash 1`, then `crash 2`, reason 25, PC in the test function); after DFU and writing the normal build no restart was counted and the history was kept; `resets` line every 60 s | OK     |

Upstream behavior seen in these checks (AirHRM) is in [reference peers](../peers.md).

## References

- Zephyr board documentation: `zephyr/boards/seeed/xiao_ble/doc/`
