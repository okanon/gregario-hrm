# Architecture

This document describes how Gregar.io HRM is put together: the system around it, the board contract that every supported board meets, the flash layout and boot flow, the firmware layers, the safety and recovery paths, and how the firmware is built and released. It covers the structure that the behavior in the [design](design.md) runs on.

This document does not name boards except as examples. Board-specific facts (parts, pins, bootloader versions, what was checked on hardware) are in the [board documents](boards/README.md).

| Document                              | Contents                                                                        |
|---------------------------------------|---------------------------------------------------------------------------------|
| [Requirements](requirements.md)       | Purpose, scope, users, functional and non-functional requirements               |
| Architecture (this document)          | System structure, board contract, flash layout, firmware layers, recovery paths |
| [Design](design.md)                   | Externally visible behavior: modules, states, BLE behavior, UI                  |
| [Detailed design](detailed-design.md) | Internals: threads, data flow, error handling, configuration                    |
| [Boards](boards/README.md)            | Supported boards, their capabilities and roles, one document per board          |
| [Reference peers](peers.md)           | Phone apps and bike computers used in tests, and what they were seen to do      |

Status: draft, 2026-12-21. Implemented: safety net (`safety.c`), power button (`power.c`), buzzer (`buzzer.c`), the relay (`relay.c`, `upstream.c`, `downstream.c`), the user interface (`button.c`, `ui.c`) diagnostics (`diag.c`), Bluetooth shutdown and auto power off before System OFF, battery handling (`battery.c`), the Battery and Device Information services, persistent storage (`storage.c`) and the reset history (`reset_log.c`). Parts marked *(planned)* follow the design and do not exist in code yet.

## 1. System context

```mermaid
flowchart LR
    wearable["Wearable<br/>(AirPods Pro 3, Apple Watch, ...)"]
    phone["Phone HR app<br/>(AirHRM, HeartCast, ...)<br/>HRS Peripheral"]
    subgraph hrm["Gregar.io HRM"]
        central["Upstream side<br/>BLE Central"]
        peripheral["Downstream side<br/>BLE Peripheral"]
        central --> peripheral
    end
    bike["Bike computer<br/>HRS Central"]
    host["Developer PC<br/>(USB)"]

    wearable -- heart rate --> phone
    phone -- "0x2A37 Notify" --> central
    peripheral -- "0x2A37 Notify" --> bike
    host <-->|"UF2 (DFU), serial log"| hrm
```

- The device is a BLE Central toward the phone and a BLE Peripheral toward the bike computer, at the same time. The relay is one-to-one (requirements C-05).
- Heart rate measurements pass through as byte sequences (FR-101). The firmware does not parse them.
- USB is used only for firmware update and logs. There is no over-the-air update.

## 2. Board contract

All application code is shared by every board (NFR-501). A board is supported when it meets the platform requirements below and provides the devicetree names the application looks for. Anything a board lacks among the optional capabilities simply turns the matching feature off at build time.

### 2.1 Platform requirements

Every supported board **must** have:

| Item                | Requirement                                                                                                                                        |
|---------------------|----------------------------------------------------------------------------------------------------------------------------------------------------|
| SoC                 | nRF52840                                                                                                                                           |
| Bootloader          | UF2 bootloader of the Adafruit nRF52 family: enters DFU when GPREGRET is `0x57`, accepts application blocks in `0x27000`–`0xEA000` (end exclusive) |
| Flash layout        | SoftDevice S140 7.x area kept, partitions as in section 4.1 (Zephyr `nrf52840_partition_uf2_sdv7.dtsi`)                                            |
| USB                 | USB device with the CDC ACM console as `zephyr,console` (logs and the 1200 bps touch)                                                              |
| USB power detection | Through the SoC (`POWER.USBREGSTATUS.VBUSDETECT`). No board pin is needed                                                                          |
| Watchdog            | `wdt0`                                                                                                                                             |
| Hardware recovery   | At least one way to reach DFU that does not depend on the application (for example a reset button, or a button and USB plug-in reset)              |
| RGB LED             | Aliases `led-red`, `led-green`, `led-blue` (build fails without them)                                                                              |

A board that does not meet these (another SoC, another bootloader, another flash layout) is not added as a board. It is a design change and starts with this document.

### 2.2 Capabilities

| Capability          | Devicetree names                                                                                                                                                                                                        | Required | Without it                                                                                                                                                                      |
|---------------------|-------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|----------|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| RGB LED             | aliases `led-red`, `led-green`, `led-blue`                                                                                                                                                                              | Yes      | Build error                                                                                                                                                                     |
| User button         | alias `sw0`                                                                                                                                                                                                             | No       | No button DFU, no power button, no click actions                                                                                                                                |
| Buzzer              | alias `buzzer` (PWM) and node label `sensor_power` (power switch)                                                                                                                                                       | No       | Buzzer calls do nothing                                                                                                                                                         |
| Built-in battery    | —                                                                                                                                                                                                                       | No       | Not used by the code. The firmware treats "no USB power" (`safety_usb_powered()` false) as battery operation; a board without a battery reaches it only with an external supply |
| Battery measurement | node label `vbatt` with compatible `voltage-divider` (`io-channels`, `output-ohms`, `full-ohms`, optional `power-gpios`), and a node with compatible `gregario-hrm,battery` (`ocv-capacity-table-0`, the battery curve) | No       | No low battery warning or power off, no Battery Service                                                                                                                         |
| Parts to keep off   | see the table below                                                                                                                                                                                                     | No       | Nothing to switch off                                                                                                                                                           |

Parts to keep off: each name is optional. `power.c` drives the listed property to its inactive level at start and before System OFF.

| Devicetree name             | Property       | Typical part                                         |
|-----------------------------|----------------|------------------------------------------------------|
| node label `sensor_power`   | `enable-gpios` | Power switch of sensors (and the buzzer)             |
| node label `haptic`         | `en-gpios`     | Haptic driver enable                                 |
| node label `vbat_enable`    | `enable-gpios` | Battery divider switch (until `vbatt` takes it over) |
| node label `flash_power`    | `enable-gpios` | External flash power                                 |
| node label `gps_enable_pin` | `gpios`        | GNSS power                                           |
| node label `gps_vrtc_pin`   | `gpios`        | GNSS RTC domain power                                |
| node label `gps_reset_pin`  | `gpios`        | GNSS reset                                           |
| node label `gps_sleep_pin`  | `gpios`        | GNSS sleep / interrupt                               |
| node label `gps_rtcint_pin` | `gpios`        | GNSS RTC interrupt                                   |
| alias `lora0`               | `reset-gpios`  | Radio chip held in reset                             |

A part that cannot be described this way (for example a regulator mode or a pin that must stay low through a gpio-hog) is handled in the board's overlay. A new kind of part needs a new name in this table and in `power.c`.

- The application uses only these names. It never checks the board name.
- `app/boards/<board>.overlay` adds what the board definition lacks (for example the LED aliases) and disables peripherals the application does not use.
- Which board has which capability is in the [board matrix](boards/README.md).

### 2.3 Adding a board

1. Check the platform requirements (2.1). Stop if any is not met.
2. Add or reuse the board definition. A board defined in this repository goes under `boards/<vendor>/<board>/`.
3. Add `app/boards/<board>.overlay` with the LED aliases and the capabilities in 2.2. A board with battery measurement also needs its battery curve (`gregario-hrm,battery`); the build fails without it.
4. Write `docs/boards/<board>.md` from the template, and add a row to the board matrix.
5. Add the board to the CI build matrix.
6. Try it on hardware in the order given in the board document, starting with the recovery paths.

## 3. System on the board

```mermaid
flowchart LR
    subgraph soc["nRF52840"]
        radio["BLE radio"]
        usb["USB device<br/>(VBUS detection)"]
        gpio["GPIO / PWM / ADC"]
        wdt["Watchdog"]
    end
    led["RGB LED"]
    button["User button<br/>(optional)"]
    buzzer["Buzzer<br/>(optional)"]
    batt["Battery measurement<br/>(optional)"]
    unused["Parts to keep off<br/>(optional)"]
    recovery["Hardware recovery<br/>(reset button or<br/>button + USB reset)"]

    gpio --> led
    button --> gpio
    gpio -- PWM --> buzzer
    batt --> gpio
    gpio -- "held off / in reset" --> unused
    recovery -. "reset" .-> soc
```

- The hardware recovery path is a circuit or a button outside the firmware's control. The firmware cannot disable it.
- Parts that the relay does not use are switched off at start and before power off (FR-506).

## 4. Flash layout and boot flow

### 4.1 Flash layout

The layout is the same on every board (2.1).

| Area                           | Address range                   | Size    | Written by                                                                                                       |
|--------------------------------|---------------------------------|---------|------------------------------------------------------------------------------------------------------------------|
| MBR                            | `0x000000`–`0x001000`           | 4 KiB   | Never                                                                                                            |
| SoftDevice S140 7.x            | `0x001000`–`0x027000`           | 152 KiB | Never. Zephyr does not use it; only its area is kept                                                             |
| Application (`code_partition`) | `0x027000`–`0x0EC000`           | 788 KiB | UF2, below `0x0EA000` only                                                                                       |
| ↳ Bootloader app data reserve  | `0x0EA000`–`0x0F4000` (overlap) | 40 KiB  | Not by UF2 (the bootloader rejects it). Covers the last 8 KiB of `code_partition` and all of `storage_partition` |
| Storage (`storage_partition`)  | `0x0EC000`–`0x0F4000`           | 32 KiB  | Settings (NVS) at run time through flash_area (`storage.c`)                                                      |
| UF2 bootloader                 | `0x0F4000`–`0x100000`           | 48 KiB  | Never                                                                                                            |
| UICR                           | `0x10001000`–                   | —       | Only the items the board definition sets (listed in each board document)                                         |

Address ranges are written as start (inclusive) to end (exclusive).

- The application starts at `0x27000`, after the SoftDevice area that the bootloader expects. BLE uses the SoftDevice Controller, which is linked into the application.
- `code_partition` in devicetree is 8 KiB larger than what the bootloader accepts over UF2. The partition is not changed. Instead, every UF2 block must be below `0x0EA000` (NFR-106), and the application must stay at or below 75 % of `code_partition`, about 591 KiB (NFR-107). The current application is about 50 KiB.
- The storage partition may hold data from a previous firmware. `storage.c` checks it for its own format mark at start and erases it otherwise (detailed design, 11.6).

### 4.2 Boot flow

```mermaid
flowchart TD
    start(["Power on / reset /<br/>wake from System OFF"]) --> bl{"UF2 bootloader"}
    bl -- "GPREGRET = 0x57<br/>(DFU request from app)" --> dfu["UF2 DFU<br/>(USB drive)"]
    bl -- "Board-specific trigger<br/>(button held, double reset)" --> dfu
    bl -- otherwise --> zephyr

    dfu -- "No USB within a few seconds" --> zephyr
    dfu -- "Eject / idle timeout" --> zephyr
    dfu -- "UF2 copied" --> write["Write application"] --> zephyr

    subgraph zephyr["Application (Zephyr)"]
        direction TB
        pk["PRE_KERNEL: GPIO, WDT drivers"]
        s0["POST_KERNEL 0: safety.c<br/>start WDT, read reset cause, button"]
        s1["POST_KERNEL 1: power.c<br/>switch off unused parts"]
        cdc["USB CDC ACM console"]
        main["main(): storage check, then main loop"]
        pk --> s0 --> s1 --> cdc --> main
    end
```

- The bootloader's own DFU triggers and timeouts differ between bootloader builds. They are listed in each board document.
- The safety net starts from `SYS_INIT`, before `main()`, so it is active even if later initialization hangs.
- The reset cause register is read and cleared once, in `safety.c`, and shared with other modules (FR-604).

## 5. Firmware structure

### 5.1 Layers

```mermaid
flowchart TB
    subgraph app["Application (app/src)"]
        direction LR
        main["main.c<br/>main loop"]
        system["system/<br/>safety, power, battery,<br/>storage, reset_log, diag"]
        relay["relay/<br/>relay, upstream,<br/>downstream"]
        ui["ui/<br/>ui, button, buzzer"]
    end
    subgraph ncs["nRF Connect SDK v3.4.3 / Zephyr 4.4.2"]
        direction LR
        kernel["Kernel"]
        drivers["GPIO, PWM, WDT, ADC"]
        usbstack["USB device stack<br/>(CDC ACM)"]
        bt["Bluetooth Host, GATT,<br/>bt_gatt_dm"]
        sdc["SoftDevice Controller"]
    end
    subgraph board["Board support"]
        direction LR
        dts["Board definitions<br/>(boards/ or NCS)"]
        overlay["app/boards/*.overlay<br/>capability names,<br/>unused peripherals off"]
    end
    hw["nRF52840 + UF2 bootloader + MBR / SoftDevice area"]

    app --> ncs --> board --> hw
```

- The application depends only on the board contract (section 2).
- The folders under `app/src` group the modules by function; they are not layers. Modules call across them where needed (for example `system/power.c` uses `relay/` and `ui/buzzer.c`, and `relay/` counts in `system/diag.c`). Headers are included by their path under `app/src`, for example `#include "relay/relay.h"`.
- Code taken from other projects keeps its copyright and license notice (NFR-601).

### 5.2 Modules

| Module                 | Responsibility                                                                                   | Status |
|------------------------|--------------------------------------------------------------------------------------------------|--------|
| `main.c`               | Main loop: calls `safety_poll()`, `power_poll()`, `button_poll()` and `ui_update()` every 100 ms | Exists |
| `system/safety.c/h`    | Watchdog, DFU entry (button, 1200 bps touch), reset cause                                        | Exists |
| `system/power.c/h`     | Power button, System OFF, unused parts off                                                       | Exists |
| `system/log_format.c`  | Log lines with aligned module names                                                              | Exists |
| `system/diag.c/h`      | Diagnostic counters, periodic log output                                                         | Exists |
| `system/battery.c/h`   | Battery voltage measurement and low battery detection                                            | Exists |
| `system/storage.c/h`   | Persistent storage in `storage_partition` (settings with NVS), check of its format at start      | Exists |
| `system/reset_log.c/h` | Reset history (watchdog, crash, lockup) kept in storage; crash mark in RAM                       | Exists |
| `relay/relay.c/h`      | Relay state machine and events; `relay_fwd.c` forwarding, `relay_up.c` upstream connection steps | Exists |
| `relay/upstream.c/h`   | Scanning, connecting, service discovery and subscription toward the phone                        | Exists |
| `relay/downstream.c/h` | Advertising, the HRS GATT service, notifications toward the bike computer                        | Exists |
| `ui/buzzer.c/h`        | Buzzer tones with a timer that always stops the sound                                            | Exists |
| `ui/button.c/h`        | Click counting (double and triple click)                                                         | Exists |
| `ui/ui.c/h`            | LED patterns and buzzer events, mute                                                             | Exists |

The behavior of each module is in the [design](design.md).

### 5.3 Execution model

```mermaid
flowchart LR
    subgraph btrx["Bluetooth RX thread<br/>(callbacks)"]
        cb["connected / disconnected /<br/>notification / write"]
    end
    subgraph relaywq["relay_wq<br/>(dedicated work queue)"]
        sm["State machine,<br/>timers, sending"]
    end
    subgraph mainthr["Main thread"]
        loop["safety_poll()<br/>power_poll()<br/>UI update"]
    end
    wdt["Hardware watchdog"]

    cb -- "events only" --> sm
    sm -- "state" --> loop
    loop -- "feed" --> wdt
```

- **Main thread**: runs the safety net every 100 ms. It never waits for BLE work, so DFU entry and the watchdog feed keep working (NFR-103).
- **Bluetooth callbacks**: only hand events over. They do not send or wait.
- **`relay_wq`**: one dedicated thread runs the whole relay state machine, so relay state needs no locks. It has a lower priority than the main thread.
- The watchdog is fed only from `safety_poll()` (NFR-101). Whether the feed also checks that `relay_wq` is alive is an open design question.

## 6. Safety and recovery paths

A board may have no reset button, no removable battery and no reachable debug port. Recovery must therefore be possible through several independent paths, and the areas that those paths depend on (bootloader, MBR, UICR) are never written (NFR-105).

```mermaid
flowchart TD
    app["Application running"]
    hang["Application hung"]
    crash["Fatal error"]
    dfu["UF2 DFU"]
    bl["Bootloader"]

    app -- "1200 bps touch (safety.c)" --> dfu
    app -- "Button 3 s on USB (safety.c)" --> dfu
    app --> hang
    app --> crash
    hang -- "Watchdog 4 s" --> bl
    crash -- "CONFIG_RESET_ON_FATAL_ERROR" --> bl
    hang -- "Hardware recovery<br/>(board-specific)" --> bl
    bl -- "Board-specific DFU trigger" --> dfu
```

| Path                           | Handled by               | Needs                        | Condition                                      |
|--------------------------------|--------------------------|------------------------------|------------------------------------------------|
| 1200 bps touch                 | Application (`safety.c`) | Platform (USB CDC ACM)       | USB connected, main loop runs                  |
| Button 3 s while running       | Application (`safety.c`) | User button                  | USB powered, main loop runs                    |
| Hardware recovery → bootloader | Hardware + bootloader    | Platform (hardware recovery) | Board-specific; independent of the application |
| Watchdog (4 s) → bootloader    | Hardware + bootloader    | Platform (watchdog)          | Application hung                               |
| Fatal error → reset            | Zephyr                   | —                            | `CONFIG_RESET_ON_FATAL_ERROR=y`                |

- Each board document lists which of these paths were checked on that board.
- The UF2 bootloader returns to the application shortly after entering DFU if USB is not connected, so the DFU paths are for use with USB power.
- The watchdog keeps running across software resets and is inherited by the next firmware, until the next power cycle or watchdog reset. A firmware written from another firmware may inherit that firmware's watchdog setting instead (see the board documents).
- Tests that hang the device on purpose are done only on boards with a reset button.

## 7. Power states

```mermaid
stateDiagram-v2
    [*] --> Running: power on
    Running --> SystemOff: battery only, 10 s after start, button held 3 s and released
    Running --> SystemOff: auto power off / low battery
    SystemOff --> Running: button press / USB plug-in
    Running --> DFU: USB powered and button 3 s, or 1200 bps touch
    DFU --> Running: UF2 written / eject / timeout
```

- **Running**: the application runs. Unused parts are off.
- **System OFF**: the nRF52840 is off. Before entering, the firmware disconnects both BLE links (FR-502), turns the LED and unused parts off and sets the button pin to wake the chip.
- **DFU**: the UF2 bootloader runs.
- Entering System OFF is not allowed while USB powered (FR-505). Boards without a user button never enter System OFF: nothing could turn them on again except a reset or USB.

## 8. Repository layout

```
gregario-hrm/
├── app/                          Application (CMakeLists.txt, prj.conf, src/, boards/<board>.overlay, dts/bindings/)
├── boards/<vendor>/<board>/      Board definitions kept in this repository
├── zephyr/module.yml             Makes this repository a Zephyr module (board_root)
├── west.yml                      Pins nRF Connect SDK v3.4.3
├── docs/                         Requirements and design documents
│   ├── peers.md                  Reference peers: phone apps and bike computers seen in tests
│   ├── melodies.md               How to replace the power on, power off and low battery melodies
│   └── boards/                   One document per board, board matrix, template
├── .github/
│   ├── workflows/pipeline.yml    Build, notices check, release
│   ├── scripts/                  SBOM to notices, bundling, notices comparison
│   └── assets/logo.svg
├── README.md
└── LICENSE                       Apache-2.0
```

## 9. Build and release

```mermaid
flowchart TD
    trigger(["push to main / pull request / v* tag"]) --> build
    subgraph build["build (matrix: one job per board)"]
        direction TB
        wb["west build<br/>(NCS toolchain container)"]
        sbom["west ncs-sbom → spdx_to_notices.py<br/>→ THIRD_PARTY_NOTICES.md"]
        zip["bundle.sh → board.zip<br/>(hex, uf2, notices, LICENSE) + SBOM"]
        wb --> sbom --> zip
    end
    build --> notices["notices: compare with the latest release"]
    notices --> release{"v* tag?"}
    release -- yes --> draft["Draft GitHub Release with the zip files"]
    release -- no --> done(["done"])
```

- A board definition taken from another project is added to the SBOM as an extra component.
- The firmware version is in `app/VERSION` (Zephyr's application version file). It is logged at start (`gregario-hrm 0.3.1 on <board>`) and matches the release tag (`v0.3.1`).
- Development happens in the Dev Container (`.devcontainer/`). The container has no access to devices. Writing firmware is done by a person on the host.
- *(Planned)* CI checks every board's build, because a bad image on a board without a debug port cannot be fixed with a debugger. A failed check fails the build:
    - every UF2 block lies in the accepted range (NFR-106);
    - the application stays within 75 % of `code_partition` (NFR-107);
    - the safety net options are enabled and the debug port is not locked (NFR-101, NFR-102, NFR-105);
    - the options that cap the ATT MTU at 23 are set (C-04).

  The exact list of configuration symbols is in the [detailed design, 12.3](detailed-design.md#123-checked-in-ci-planned).

## 10. External dependencies

| Dependency           | Version                      | Used for                                               |
|----------------------|------------------------------|--------------------------------------------------------|
| nRF Connect SDK      | v3.4.3 (Zephyr 4.4.2)        | RTOS, drivers, USB, Bluetooth                          |
| Zephyr SDK toolchain | 1.0.1 (in the NCS container) | Build. C library: picolibc                             |
| UF2 bootloader       | Per board (board documents)  | Firmware update (DFU)                                  |
| SoftDevice S140      | 7.x                          | Area only. It fixes the application start at `0x27000` |

Board definitions taken from other projects are listed in the board documents.

## 11. Key decisions

| Decision                                                        | Reason                                                                                                               |
|-----------------------------------------------------------------|----------------------------------------------------------------------------------------------------------------------|
| Forward HRM notifications as raw bytes                          | Keeps RR intervals and all fields (FR-101). Avoids SDK helpers that only pass parsed values.                         |
| Look for upstream only after downstream connects                | Saves power and avoids holding the phone when no bike computer is listening (FR-301).                                |
| No pairing or bonding; ATT MTU capped at 23                     | Zephyr requires a larger MTU when SMP is enabled. A fixed 23 lets every upstream notification fit downstream (C-04). |
| Keep the bootloader, SoftDevice area and partitions as they are | They are the recovery path on boards without a debug port. Changing them risks a device that cannot be recovered.    |
| Safety net in `SYS_INIT`, fed only from the main loop           | Active before `main()`; a hang in the application stops the feed and resets the device (NFR-101).                    |
| One dedicated work queue for the relay                          | Keeps BLE work away from the main loop and the system work queue; one thread means no locks for relay state.         |
| Board differences as capabilities in devicetree                 | One code base for every board; a new board needs no code change (NFR-501, NFR-504).                                  |
