# Requirements

This document defines what Gregar.io HRM must do and under which constraints. It says *what*, not *how*: the structure is in the architecture document, and the behavior and internals are in the design documents.

| Document                              | Contents                                                                        |
|---------------------------------------|---------------------------------------------------------------------------------|
| Requirements (this document)          | Purpose, scope, users, functional and non-functional requirements               |
| [Architecture](architecture.md)       | System structure, board contract, flash layout, firmware layers, recovery paths |
| [Design](design.md)                   | Externally visible behavior: modules, states, BLE behavior, UI                  |
| [Detailed design](detailed-design.md) | Internals: threads, data flow, error handling, configuration                    |
| [Boards](boards/README.md)            | Supported boards, their capabilities and roles, one document per board          |
| [Reference peers](peers.md)           | Phone apps and bike computers used in tests, and what they were seen to do      |

Status: draft, 2026-12-21. The relay, the user interface, power off and battery handling are implemented, no-contact notifications are dropped (FR-107), and the Battery and Device Information services are exposed (FR-207, FR-208); a failed upstream link is retried after a wait, and mute and a reset history are kept across power off (FR-406, FR-604) (version 0.4.0).

Conventions:

- Requirement IDs are stable. Do not reuse a deleted ID.
- **Must** is mandatory. **Should** is expected unless there is a documented reason. **May** is optional.
- Times and thresholds that are tuned on hardware are not given here. Their current values are in the [design, section 9](design.md#9-tunable-values). Numbers that are given here are fixed by the requirement.

## 1. Purpose

Some bike computers cannot connect to a heart rate sensor that is broadcast by the phone they are already connected to. Gregar.io HRM is a small BLE relay that receives heart rate from a phone app and passes it on, so the bike computer sees an ordinary BLE heart rate sensor.

```mermaid
flowchart LR
    wearable["Wearable<br/>(AirPods Pro 3, Apple Watch, ...)"]
    phone["Phone HR app<br/>(HRS Peripheral)"]
    hrm["Gregar.io HRM<br/>Central + Peripheral"]
    bike["Bike computer<br/>(HRS Central)"]

    wearable -- heart rate --> phone
    phone -- "BLE HRS<br/>0x2A37 Notify" --> hrm
    hrm -- "BLE HRS<br/>0x2A37 Notify" --> bike
```

Terms used in this document:

| Term       | Meaning                                                                                  |
|------------|------------------------------------------------------------------------------------------|
| Upstream   | The phone app that broadcasts heart rate. Gregar.io HRM connects to it as a BLE Central. |
| Downstream | The bike computer. It connects to Gregar.io HRM, which acts as a BLE Peripheral.         |
| HRS        | Bluetooth Heart Rate Service (`0x180D`)                                                  |
| HRM        | Heart Rate Measurement characteristic (`0x2A37`, Notify)                                 |
| DFU        | Device Firmware Update. Here, the UF2 bootloader mode that accepts a new firmware file   |

## 2. Scope

In scope:

- Relaying HRS heart rate measurements from one upstream device to one downstream device.
- Device behavior on the supported boards: connection handling, button, LED, buzzer, power off, battery protection, as far as each board has the parts.
- Safety measures that keep the device recoverable (watchdog, DFU entry).

Out of scope:

- The phone app and the wearable. Gregar.io HRM works with any app that broadcasts a standard HRS.
- Interpreting or processing heart rate data (averaging, zones, recording).
- Relaying other BLE profiles (power, cadence, speed).
- The HRS Body Sensor Location characteristic (`0x2A38`, optional). The device cannot know it before upstream connects, a fixed value could be wrong, and bike computers rarely show it.
- Over-the-air firmware update. Firmware is written over USB only.
- Parts of a board that the relay does not need (for example LoRa and GNSS on the SenseCAP MeshTracker X1).

Reference environment for the first release (v1.0):

| Role       | Device and software                                                    |
|------------|------------------------------------------------------------------------|
| Upstream   | AirHRM on iPhone, with the app in the foreground and in the background |
| Downstream | iGPSPORT BSC100Max                                                     |
| Relay      | SenseCAP MeshTracker X1 on battery                                     |

Acceptance criteria for v1.0:

- In the reference environment, heart rate is shown on the bike computer through a continuous ride of several hours without a manual reset.
- Connection drops during the ride recover by themselves (UC-03).
- All requirements marked **must** are met, and the safety measures (NFR-101 to NFR-107) are confirmed on the product board.

## 3. Users and use cases

| Actor     | Description                                                                                        |
|-----------|----------------------------------------------------------------------------------------------------|
| Rider     | Uses the device while cycling. Often wears gloves. The device is in a pocket or bag, out of sight. |
| Developer | Builds and writes firmware, reads logs over USB.                                                   |

Main use cases:

| ID    | Use case                                                                                                         |
|-------|------------------------------------------------------------------------------------------------------------------|
| UC-01 | The rider turns the device on, starts the phone app, and the bike computer shows heart rate without extra steps. |
| UC-02 | The bike computer pairs with the device once as a heart rate sensor and finds it again on later rides.           |
| UC-03 | During a ride, connections drop briefly (body blocks the signal, stop at a café) and recover by themselves.      |
| UC-04 | The rider forces the device to look for the phone again with a button action, without looking at it.             |
| UC-05 | The rider turns the device off after the ride, or it turns itself off when left unused.                          |
| UC-06 | The developer updates the firmware over USB and recovers the device if the firmware misbehaves.                  |

## 4. Functional requirements

### 4.1 Relay

| ID     | Requirement                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 |
|--------|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| FR-101 | The device **must** forward each HRM notification from upstream to downstream as the same byte sequence, without changing it. Flags, 8/16-bit heart rate, sensor contact, Energy Expended and RR intervals are kept. The device reads only the sensor contact bits of the flags (FR-107).                                                                                                                                                                                                   |
| FR-102 | The device **must** send one downstream notification per upstream notification. It **must not** thin out, average or merge values. The only exception is FR-107.                                                                                                                                                                                                                                                                                                                            |
| FR-103 | If a notification is longer than downstream can carry, the device **must** drop it rather than truncate it, and record the drop.                                                                                                                                                                                                                                                                                                                                                            |
| FR-104 | When forwarding falls behind, the device **must** prefer the latest values: it keeps a small buffer and drops the oldest entry when the buffer is full.                                                                                                                                                                                                                                                                                                                                     |
| FR-105 | Values received on a previous connection **must not** be sent on a new connection.                                                                                                                                                                                                                                                                                                                                                                                                          |
| FR-106 | The device **must** detect when upstream heart rate stops for a while (no-signal time) and show it to the rider: no notification, or only notifications that say the sensor has no contact (FR-107). This alone **must not** cause a disconnection, because some apps stop notifying while not measuring.                                                                                                                                                                                   |
| FR-107 | A notification whose flags say that sensor contact is supported but not detected (a *no-contact notification*) **should not** be sent downstream, and **must** be counted when dropped. Its heart rate is not a measurement (AirHRM sends 100 bpm when it has no heart rate source), and bike computers show and record it (BSC100Max shows 100). A build option forwards it unchanged instead. Either way it does not count as heart rate for the user interface (FR-106, FR-401, FR-404). |

### 4.2 Downstream (bike computer side)

| ID     | Requirement                                                                                                                                                                                                                                                    |
|--------|----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| FR-201 | The device **must** appear to the bike computer as a standard BLE heart rate sensor (HRS with HRM Notify).                                                                                                                                                     |
| FR-202 | The device **must** keep the same BLE address across restarts and power cycles, so a bike computer can find it again after pairing once.                                                                                                                       |
| FR-203 | The device **must** accept one downstream connection at a time. It stops advertising while one is connected and resumes when it disconnects.                                                                                                                   |
| FR-204 | If a connected downstream device does not subscribe to heart rate within a set time (downstream subscription timeout), the device **must** disconnect it and advertise again, so a stray scanner app cannot block the bike computer.                           |
| FR-205 | The device **must** expose the Heart Rate Control Point (`0x2A39`) and forward "Reset Energy Expended" to upstream when upstream supports it. Writes that are invalid or cannot be forwarded are rejected with the standard error codes (design, section 3.4). |
| FR-206 | The device name **should** let the rider tell several units apart in the bike computer's sensor list: `Gregar.io HRM` and the last four hex digits of the address.                                                                                             |
| FR-207 | On boards that can measure the battery, the device **should** report the battery level in percent through the standard Battery Service (`0x180F`), so the bike computer can show it.                                                                           |
| FR-208 | The device **should** expose the standard Device Information Service (`0x180A`) with the manufacturer, model, firmware and hardware revision, so the installed firmware can be read from the bike computer or a phone.                                         |

### 4.3 Upstream (phone side)

| ID     | Requirement                                                                                                                                                                                              |
|--------|----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| FR-301 | The device **must** look for upstream only while a downstream device is connected.                                                                                                                       |
| FR-302 | The device **must** find phone apps that advertise HRS either in the normal UUID list or in the Apple overflow area (iOS apps in the background).                                                        |
| FR-303 | The device **must** connect only to nearby devices (signal strength at or above a threshold), so it does not pick up another rider's phone.                                                              |
| FR-304 | If a candidate turns out to have no HRS, or connecting does not finish within a set time, the device **must** give up on it, skip it for a while, and keep looking.                                      |
| FR-305 | When upstream disconnects while downstream is connected, the device **must** look for upstream again automatically.                                                                                      |
| FR-306 | When downstream disconnects, the device **must** keep the upstream connection for a while (hold time), so a short downstream drop does not restart the whole chain. After that, it disconnects upstream. |
| FR-307 | The rider **must** be able to drop the current upstream and look again (manual rescan), without dropping downstream.                                                                                     |

### 4.4 User interface

The user interface depends on what the board has. Every board has an RGB LED. A user button and a buzzer are optional board capabilities ([boards](boards/README.md)). A requirement that needs a capability applies only to boards that have it; on other boards the feature is absent.

| ID     | Requirement                                                                                                                                                                                                                                                                                                                                                      |
|--------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| FR-401 | The LED **must** show the relay state (waiting for bike computer, looking for phone, relaying, no signal, holding, low battery).                                                                                                                                                                                                                                 |
| FR-402 | The LED **must not** use a color or pattern that can be confused with the bootloader's DFU indication (white).                                                                                                                                                                                                                                                   |
| FR-403 | On boards with a buzzer, the buzzer **must** signal power on and power off, unless the rider muted it (FR-406); the power off at the low battery cut-off is signaled even when muted. Power on **must not** be signaled after an unintended restart (watchdog, crash), so the rider can tell them apart.                                                         |
| FR-404 | On boards with a buzzer, the buzzer **should** signal events the rider needs without looking: relay started, heart rate lost for a long time, heart rate back after such a loss, low battery, button action accepted.                                                                                                                                            |
| FR-405 | Buzzer signals **should** be distinguishable by length and count rather than pitch, and **should not** repeat during normal stops (traffic lights, breaks).                                                                                                                                                                                                      |
| FR-406 | The rider **should** be able to mute the buzzer. Mute **should** be kept across power off, and **should** also silence the power on and power off tones, but not the low battery warning and the low battery power off.                                                                                                                                          |
| FR-407 | On boards with a user button, button actions **must** be usable with gloves and without looking. Each accepted action **must** give feedback (LED, and buzzer when present and not muted). Exception: toggling mute gives a sound only when mute is turned off, so that "sound" means unmuted and "silence" means muted; details are in the [design](design.md). |

Button actions (boards with a user button):

| Action               | Condition                      | Result        |
|----------------------|--------------------------------|---------------|
| Short press          | Device off                     | Power on      |
| Double click         | Running                        | Manual rescan |
| Triple click         | Running                        | Toggle mute   |
| Hold 3 s and release | Battery only, 10 s after start | Power off     |
| Hold 3 s             | USB powered                    | Enter DFU     |

### 4.5 Power and battery

| ID     | Requirement                                                                                                                                                                                                                                                                                                                                                                                                    |
|--------|----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| FR-501 | On boards with a user button, the rider **must** be able to turn the device off with the button when running on battery. Turning off **must not** be possible in the first 10 s after start. This avoids turning off by accident right after power on, including when the button is still held as the bootloader returns to the application after a DFU attempt on battery (it returns after 3 s without USB). |
| FR-502 | Before turning off, the device **should** disconnect upstream and downstream, so the bike computer notices at once.                                                                                                                                                                                                                                                                                            |
| FR-503 | On battery, the device **must** turn itself off after waiting for a bike computer for a set time (auto power off time) with no connection.                                                                                                                                                                                                                                                                     |
| FR-504 | On boards that can measure the battery, the device **must** turn itself off when the battery is low (3.5 V or below, confirmed by several measurements). Clearly invalid readings (near 0 V, 5 V or above) **must not** trigger any action.                                                                                                                                                                    |
| FR-505 | The device **must not** turn itself off or enter power off while powered by USB.                                                                                                                                                                                                                                                                                                                               |
| FR-506 | Parts of the board that the relay does not use **must** be kept powered down. Each board document lists these parts and how they are switched off.                                                                                                                                                                                                                                                             |

### 4.6 Firmware update and diagnostics

| ID     | Requirement                                                                                                                                                                                           |
|--------|-------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| FR-601 | Firmware **must** be written as a UF2 file over USB through the existing UF2 bootloader.                                                                                                              |
| FR-602 | The running firmware **must** enter DFU on request: by opening the USB serial port at 1200 bps on every board, and by holding the user button for 3 s while USB powered on boards with a user button. |
| FR-603 | The firmware **must** print logs and diagnostic counters (received, sent, dropped by reason, send errors, disconnections, Control Point errors) over USB serial.                                      |
| FR-604 | The firmware **must** report the reset cause at start (power on, watchdog, software reset, crash, wake from power off). It **should** keep the number of restarts after a watchdog reset, a crash or a CPU lockup, and the last one, across power off.                                                                               |
| FR-605 | Logging **must not** block the firmware when USB is not connected.                                                                                                                                    |

## 5. Non-functional requirements

### 5.1 Safety and recoverability

A supported board may have no reset button, a battery that cannot be removed, and no reachable debug port (the SenseCAP MeshTracker X1 has all three). On such a board, a bad firmware that cannot reach DFU could leave the device unusable until the battery runs out. These requirements apply to every firmware build, including test builds.

| ID      | Requirement                                                                                                                                                                                                                                              |
|---------|----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| NFR-101 | A hardware watchdog **must** run with a timeout of 8 s or less (currently 4 s). It **must** be fed only where the firmware has confirmed that it is making progress, never unconditionally from a timer.                                                 |
| NFR-102 | A fatal error **must** reset the device.                                                                                                                                                                                                                 |
| NFR-103 | The DFU entry paths in FR-602 **must** keep working while the relay is busy. Long BLE operations **must not** block them.                                                                                                                                |
| NFR-104 | If the watchdog cannot be started, the firmware **must** keep running and keep the DFU paths, and report the failure in the log.                                                                                                                         |
| NFR-105 | The firmware **must not** write to the MBR, SoftDevice, bootloader or UICR areas, and **must not** lock the debug port.                                                                                                                                  |
| NFR-106 | Every block of the UF2 file **must** lie at or above `0x27000` and below `0xEA000` (end exclusive), the range every supported bootloader accepts. `0xEA000` and above is the bootloader's app data area. This **should** be checked automatically in CI. |
| NFR-107 | The application **must** stay at or below 75 % of its flash partition (about 591 KiB of 788 KiB).                                                                                                                                                        |

### 5.2 Hardware protection

| ID      | Requirement                                                                                              |
|---------|----------------------------------------------------------------------------------------------------------|
| NFR-201 | The buzzer **must** run at 50 % duty or less, at most 1 s per sound, and **must** be stopped by a timer. |
| NFR-202 | The firmware **must not** touch the battery charger control pins.                                        |
| NFR-203 | The firmware **must not** drive a pin as output if another chip drives it.                               |

### 5.3 Reliability

| ID      | Requirement                                                                                                                                                                                                                                                                             |
|---------|-----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| NFR-301 | The device **should** run a full ride (several hours) without manual intervention, recovering from connection drops by itself.                                                                                                                                                          |
| NFR-302 | Repeated connects and disconnects **must not** exhaust resources (connection slots, buffers).                                                                                                                                                                                           |
| NFR-303 | The device **should not** add a noticeable delay. A notification received from upstream **should** be handed to the downstream connection within its next connection event in normal operation, well within the about 1 s update interval of heart rate apps. *(Open: numeric target.)* |

### 5.4 Power consumption

| ID      | Requirement                                                                                                              |
|---------|--------------------------------------------------------------------------------------------------------------------------|
| NFR-401 | The device **should** last a long ride on one charge of the product board's battery. *(Open: target hours.)*             |
| NFR-402 | LED, advertising and scanning **should** be tuned for low current (short LED on time, slower advertising after a while). |

### 5.5 Portability and maintainability

| ID      | Requirement                                                                                                                                                                                                                                          |
|---------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| NFR-501 | The same application code **must** build for every supported board. Board differences are handled in devicetree and overlays, not by board checks in code.                                                                                           |
| NFR-502 | New drivers and configuration **should** be tried on a development board before the product board when the development board has the hardware. Parts that only the product board has are tried on it directly, with the recovery paths kept working. |
| NFR-503 | Tunable values (timeouts, thresholds, radio parameters) **should** be build-time configuration options.                                                                                                                                              |
| NFR-504 | Adding a board that meets the board contract ([architecture](architecture.md)) **should** need only a board definition, an overlay and a board document, without changes to application code.                                                        |

### 5.6 Licensing

| ID      | Requirement                                                                                                          |
|---------|----------------------------------------------------------------------------------------------------------------------|
| NFR-601 | The project is licensed under Apache-2.0. Third-party code **must** keep its original copyright and license notices. |
| NFR-602 | Each release **must** include an SBOM and a third-party notices file.                                                |

## 6. Constraints

| ID   | Constraint                                                                                                                                                                                                                                                                         |
|------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| C-01 | Target SoC: nRF52840. Supported boards and their roles (product, development) are listed in [boards](boards/README.md). A new board must meet the board contract in the [architecture](architecture.md).                                                                           |
| C-02 | nRF Connect SDK v3.4.3 (Zephyr 4.4.2), C. Upgrading the SDK or adding dependencies needs prior agreement.                                                                                                                                                                          |
| C-03 | The existing UF2 bootloader and SoftDevice S140 7.3.0 layout stay as they are. The application starts at `0x27000`.                                                                                                                                                                |
| C-04 | No pairing or bonding in the first version. This lets the device cap its ATT MTU at 23, even if the phone requests a larger one, so upstream notifications fit downstream unchanged. (In XIAO testing, iPhone did not request a larger MTU, but the design does not rely on this.) |
| C-05 | The relay is one-to-one: one upstream, one downstream.                                                                                                                                                                                                                             |

## 7. Assumptions

| ID   | Assumption                                                                       | Verified                                                                                                                                                             |
|------|----------------------------------------------------------------------------------|----------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| A-01 | Upstream apps send HRM notifications of at most 20 bytes when the ATT MTU is 23. | AirHRM: 2-byte notifications (XIAO)                                                                                                                                  |
| A-03 | Upstream apps may stop notifying while not measuring, but stay connected.        | AirHRM on XIAO; AirHRM with the MeshTracker X1: no notifications while not measuring or about 30 s after going to the background, link kept (2026-12-20, 2026-12-21) |
| A-04 | Bike computers remember a sensor by its BLE address.                             | BSC100Max with the MeshTracker X1: recognized as the same sensor after a long time off, and after the device name changed (2026-12-20) without pairing again         |
| A-05 | HRS 1.0 requires the Control Point when Energy Expended is supported.            | Reported in review (HRS 1.0, sections 3.1 and 3.3); not yet read by us in the specification                                                                          |

## 8. Open issues

| ID    | Issue                                                                                                                                                                                                                       |
|-------|-----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| OI-02 | Battery life target (NFR-401).                                                                                                                                                                                              |
| OI-04 | Whether to add pairing and bonding later, and how to handle larger notifications then.                                                                                                                                      |
| OI-05 | How to choose among several upstream candidates (first found, or strongest signal).                                                                                                                                         |
| OI-06 | Whether to use vibration on boards that have it.                                                                                                                                                                            |
| OI-07 | Numeric latency target for NFR-303.                                                                                                                                                                                         |
| OI-08 | Whether to work around bike computers that show 0 for a long time after heart rate came back (BSC100Max with HeartCast, after about 90 s without data; not reproduced with AirHRM), for example by reconnecting downstream. |
