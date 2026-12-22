# Design

This document describes how Gregar.io HRM behaves as seen from outside: the relay states, what the device does on the BLE links toward the phone and the bike computer, how heart rate is forwarded, the user interface, power behavior and diagnostics. How this is built inside (threads, references, error handling, configuration symbols) is in the [detailed design](detailed-design.md).

| Document                              | Contents                                                                        |
|---------------------------------------|---------------------------------------------------------------------------------|
| [Requirements](requirements.md)       | Purpose, scope, users, functional and non-functional requirements               |
| [Architecture](architecture.md)       | System structure, board contract, flash layout, firmware layers, recovery paths |
| Design (this document)                | Externally visible behavior: modules, states, BLE behavior, UI                  |
| [Detailed design](detailed-design.md) | Internals: threads, data flow, error handling, configuration                    |
| [Boards](boards/README.md)            | Supported boards, their capabilities and roles, one document per board          |
| [Reference peers](peers.md)           | Phone apps and bike computers used in tests, and what they were seen to do      |

Status: draft, 2026-12-21. The relay, the LED patterns, button clicks, event sounds and diagnostics are implemented, and so are Bluetooth shutdown at power off, auto power off and battery handling (measurement, warning and cut-off). So are the Battery and Device Information services (3.3). Values marked *(initial)* are starting points to be tuned on hardware; all of them are build-time options (NFR-503, listed in section 9).

Behavior that needs a board capability (user button, buzzer, battery measurement) exists only on boards that have it ([architecture, 2.2](architecture.md#22-capabilities)).

## 1. Overview

```mermaid
flowchart LR
    phone["Phone HR app<br/>HRS Peripheral"]
    up["upstream<br/>scan, connect,<br/>discover, subscribe"]
    relay["relay<br/>state machine,<br/>forwarding"]
    down["downstream<br/>advertise,<br/>HRS service, notify"]
    bike["Bike computer<br/>HRS Central"]
    ui["ui<br/>LED, buzzer"]
    btn["button<br/>clicks"]
    power["power<br/>power off"]

    phone -- "0x2A37 Notify" --> up
    up -- "events, measurements" --> relay
    relay -- "measurements" --> down
    down -- "0x2A37 Notify" --> bike
    bike -- "0x2A39 Write" --> down
    down -- "control point" --> relay
    relay -- "0x2A39 Write" --> up
    relay -- state --> ui
    btn -- "double click" --> relay
    btn -- "triple click" --> ui
    power -- "before power off" --> relay
```

- The device looks like an ordinary BLE heart rate sensor to the bike computer.
- One upstream (phone) and one downstream (bike computer). Upstream is looked for only while downstream is connected (FR-301).
- Each HRM notification from upstream is sent downstream unchanged (FR-101), except a no-contact notification (sensor contact supported but not detected), which is dropped by default (FR-107, section 5).

### 1.1 Modules

| Module       | Externally visible role                                                                   | Requirements               |
|--------------|-------------------------------------------------------------------------------------------|----------------------------|
| `relay`      | Owns the relay state (section 2), decides when to advertise, scan, connect and disconnect | FR-1xx, FR-301, FR-305–307 |
| `downstream` | Advertising, the HRS GATT service, notifications toward the bike computer (section 3)     | FR-201–206, FR-208         |
| `upstream`   | Finding, connecting to and subscribing to the phone (section 4)                           | FR-302–304                 |
| `button`     | Turns presses into click actions (section 6.1)                                            | FR-407                     |
| `ui`         | LED patterns and buzzer sounds, mute (sections 6.2, 6.3)                                  | FR-401–406                 |
| `power`      | Power button, auto power off, low battery power off, System OFF (section 7)               | FR-501–506                 |
| `battery`    | Battery voltage, low battery, battery level for the Battery Service (sections 3.3, 7.3)   | FR-504, FR-207             |
| `diag`       | Counters and log output (section 8)                                                       | FR-603–605                 |
| `safety`     | Watchdog and DFU entry; unchanged by the relay                                            | NFR-101–104                |

## 2. Relay states

### 2.1 States

| State         | Meaning                                             | Downstream                 | Upstream                                                    |
|---------------|-----------------------------------------------------|----------------------------|-------------------------------------------------------------|
| `ADVERTISING` | Waiting for a bike computer                         | Advertising                | Nothing                                                     |
| `SCANNING`    | Bike computer connected; looking for the phone      | Connected, not advertising | Scanning                                                    |
| `CONNECTING`  | Connecting to a candidate, discovering, subscribing | Connected                  | Connecting                                                  |
| `RELAYING`    | Forwarding heart rate                               | Connected                  | Subscribed, heart rate notifications arriving               |
| `NO_SIGNAL`   | Connected on both sides, but heart rate has stopped | Connected                  | Subscribed, no heart rate notification for 15 s *(initial)* |
| `HOLDING`     | Bike computer gone; keeping the phone for a while   | Advertising                | Subscribed, notifications dropped                           |

### 2.2 Transitions

```mermaid
stateDiagram-v2
    [*] --> ADVERTISING
    ADVERTISING --> SCANNING: downstream connected
    SCANNING --> CONNECTING: candidate found
    CONNECTING --> RELAYING: subscribed
    CONNECTING --> SCANNING: no HRS / failure / 10 s timeout
    RELAYING --> NO_SIGNAL: no heart rate notification for 15 s
    NO_SIGNAL --> RELAYING: heart rate notification received
    RELAYING --> SCANNING: upstream lost / rescan
    NO_SIGNAL --> SCANNING: upstream lost / rescan
    CONNECTING --> SCANNING: rescan
    SCANNING --> ADVERTISING: downstream lost
    CONNECTING --> ADVERTISING: downstream lost
    RELAYING --> HOLDING: downstream lost
    NO_SIGNAL --> HOLDING: downstream lost
    HOLDING --> RELAYING: downstream connected
    HOLDING --> ADVERTISING: 60 s passed / upstream lost / rescan
```

"Downstream lost" includes the device disconnecting a downstream that did not subscribe within 30 s (FR-204). "Rescan" is the manual rescan (section 6.1).

| Event                                                             | From                                  | To / action                                                                                                            |
|-------------------------------------------------------------------|---------------------------------------|------------------------------------------------------------------------------------------------------------------------|
| Downstream connected                                              | `ADVERTISING`                         | `SCANNING`. Stop advertising, start the 30 s subscription timer                                                        |
| Downstream connected                                              | `HOLDING`                             | `RELAYING`. Stop advertising, start the 30 s subscription timer; the no-signal time starts from now                    |
| Downstream subscribed to 0x2A37                                   | Any with downstream                   | Stop the 30 s subscription timer                                                                                       |
| Downstream not subscribed to 0x2A37 within 30 s                   | Any with downstream                   | Disconnect downstream, then as "downstream lost"                                                                       |
| Candidate found                                                   | `SCANNING`                            | `CONNECTING`. Stop scanning                                                                                            |
| Subscribed to 0x2A37                                              | `CONNECTING`                          | `RELAYING`; the no-signal time starts from now                                                                         |
| No HRS, or discovery or subscription refused while the link is up | `CONNECTING`                          | Disconnect, skip this peer for 60 s, `SCANNING`                                                                        |
| Link not established, or lost before the subscription             | `CONNECTING`                          | `SCANNING` after 1 s, 2 s for the next failure in a row; at the third failure in a row skip this peer for 60 s instead |
| `CONNECTING` not finished within 10 s                             | `CONNECTING`                          | Cancel the connection, skip this peer for 60 s, `SCANNING`                                                             |
| No heart rate notification for 15 s                               | `RELAYING`                            | `NO_SIGNAL`. Upstream stays connected                                                                                  |
| Heart rate notification received                                  | `NO_SIGNAL`                           | `RELAYING`                                                                                                             |
| Upstream lost                                                     | `RELAYING`, `NO_SIGNAL`               | `SCANNING`                                                                                                             |
| Upstream lost                                                     | `HOLDING`                             | `ADVERTISING`. Stop the hold timer; do not look for upstream                                                           |
| Downstream lost                                                   | `SCANNING`, `CONNECTING`              | `ADVERTISING`. Stop scanning or cancel the connection                                                                  |
| Downstream lost                                                   | `RELAYING`, `NO_SIGNAL`               | `HOLDING`. Advertise again, start the 60 s hold timer                                                                  |
| 60 s in `HOLDING`                                                 | `HOLDING`                             | Disconnect upstream, `ADVERTISING`                                                                                     |
| Manual rescan                                                     | `CONNECTING`, `RELAYING`, `NO_SIGNAL` | Disconnect upstream only, clear the skip list, `SCANNING`                                                              |
| Manual rescan                                                     | `SCANNING`                            | Clear the skip list, restart scanning                                                                                  |
| Manual rescan                                                     | `HOLDING`                             | Disconnect upstream, stop the hold timer, `ADVERTISING`                                                                |
| Manual rescan                                                     | `ADVERTISING`                         | Nothing                                                                                                                |
| 10 min in `ADVERTISING` without USB power                         | `ADVERTISING`                         | Auto power off (section 7.2)                                                                                           |

Rules for every transition:

- When either link is lost, queued measurements are dropped (FR-105).
- `NO_SIGNAL` is for display only and never causes a disconnection (FR-106). Some apps stop notifying while they are not measuring.
- The no-signal time is three notification intervals of the slowest app seen: HeartCast notifies about every 5 s (AirHRM about every 1 s; MeshTracker X1, 2026-12-18). One lost notification must not switch to `NO_SIGNAL`.
- A *heart rate notification* is any notification except a no-contact one (section 5). No-contact notifications alone end in `NO_SIGNAL`, whether they are dropped or forwarded.
- The no-signal time is measured from the last heart rate notification, or from entering `RELAYING` if none has arrived since. Entering `RELAYING` never leads straight to `NO_SIGNAL`.

### 2.3 Typical sequence

```mermaid
sequenceDiagram
    participant B as Bike computer
    participant H as Gregar.io HRM
    participant P as Phone HR app

    H->>B: Advertise (HRS)
    B->>H: Connect
    Note over H: SCANNING
    B->>H: Enable 0x2A37 notifications (CCC)
    P-->>H: Advertise (HRS UUID or Apple overflow area)
    H->>P: Connect
    H->>P: Discover HRS
    H->>P: Enable 0x2A37 notifications (CCC)
    Note over H: RELAYING
    loop about every 1 s
        P->>H: 0x2A37 Notify (bytes)
        H->>B: 0x2A37 Notify (same bytes)
    end
```

### 2.4 Relay session

The heart rate sounds (6.3) follow a *relay session*, not the state, because the upstream link can drop and come back several times during a ride.

| Event                                                                                                                                       | Session                                                                                                                     |
|---------------------------------------------------------------------------------------------------------------------------------------------|-----------------------------------------------------------------------------------------------------------------------------|
| First heart rate notification sent downstream while no session is active                                                                    | Session starts: "relay started" sound                                                                                       |
| Entering `ADVERTISING` (downstream gone and upstream released)                                                                              | Session ends (no sound)                                                                                                     |
| Manual rescan during a session                                                                                                              | Session continues; the no-notification time restarts from now, and the next heart rate notification plays "heart rate back" |
| `HOLDING` → `RELAYING` (bike computer back within the hold time)                                                                            | Session continues; the no-notification time restarts from now, so no sound                                                  |
| No heart rate notification sent for 30 s *(initial)* during a session, in any state with downstream (`NO_SIGNAL`, `SCANNING`, `CONNECTING`) | "Heart rate lost" sound, again 1 min later                                                                                  |
| Heart rate notification sent after a "heart rate lost" sound                                                                                | "Heart rate back" sound                                                                                                     |

- A short link drop that recovers within 30 s makes no sound. A long one, including the phone app quitting or the phone going out of range, gives "heart rate lost" even though the state is `SCANNING` and not `NO_SIGNAL`.
- Reconnecting during a session never plays "relay started" again.
- A manual rescan keeps the session because some phone apps (AirHRM) keep the link and the heart rate service while they do not send: the device connects again at once but no data comes. With the session kept, the rider still hears "heart rate lost" 30 s and 1 min later, or "heart rate back" when data comes.
- A short bike computer drop or a stop that ends in `HOLDING` keeps the session, in line with "no sound for `HOLDING`" (6.3). Only when the hold time runs out, or upstream is lost in `HOLDING`, does the next connection start a new session with the "relay started" sound.
- No heart rate sounds play in `HOLDING`: there is no bike computer to show heart rate to.

## 3. Downstream (bike computer side)

### 3.1 Advertising

| Item     | Value                                                                                                                       |
|----------|-----------------------------------------------------------------------------------------------------------------------------|
| Type     | Connectable, undirected                                                                                                     |
| Data     | Flags, 16-bit UUID list with HRS (`0x180D`), Appearance (Generic Heart Rate Sensor), device name                            |
| Name     | `Gregar.io HRM` and the last four hex digits of the address, e.g. `Gregar.io HRM A1B2` (FR-206). Fills the 31 bytes exactly |
| Interval | 100 ms for the first 30 s after start or after downstream is lost, then 1 s *(initial)*                                     |
| When     | In `ADVERTISING` and `HOLDING`. Stopped while a downstream is connected                                                     |

### 3.2 Identity

- The device always uses the same BLE address, across restarts and power off (FR-202). It uses the chip's static random address; privacy (changing addresses) is off.
- No pairing or bonding (C-04). The HRS does not require encryption.

### 3.3 GATT service

| Service / characteristic                | UUID     | Properties  | Behavior                                                                                |
|-----------------------------------------|----------|-------------|-----------------------------------------------------------------------------------------|
| Heart Rate Service                      | `0x180D` | Primary     |                                                                                         |
| ↳ Heart Rate Measurement                | `0x2A37` | Notify      | Measurements from upstream, unchanged; no-contact notifications are dropped (section 5) |
| ↳ ↳ Client Characteristic Configuration | `0x2902` | Read/Write  | Downstream enables notifications here                                                   |
| ↳ Heart Rate Control Point              | `0x2A39` | Write       | Always present; see 3.4                                                                 |
| Battery Service                         | `0x180F` | Primary     | Boards with battery measurement only (FR-207)                                           |
| ↳ Battery Level                         | `0x2A19` | Read/Notify | Percentage left until the cut-off (7.3)                                                 |
| Device Information Service              | `0x180A` | Primary     | Every board (FR-208)                                                                    |
| ↳ Manufacturer Name String              | `0x2A29` | Read        | `Gregar.io`                                                                             |
| ↳ Model Number String                   | `0x2A24` | Read        | `Gregar.io HRM`                                                                         |
| ↳ Firmware Revision String              | `0x2A26` | Read        | Firmware version, for example `0.3.1+0`                                                 |
| ↳ Hardware Revision String              | `0x2A27` | Read        | Zephyr board name, for example `meshtracker_x1`                                         |

- The Heart Rate Service is defined by the application, not by the SDK's HRS helper, because the helper sends only a heart rate value with fixed flags.
- One downstream at a time (FR-203). A second downstream cannot connect because advertising is stopped.
- The Battery and Device Information services use Zephyr's implementations (`CONFIG_BT_BAS`, `CONFIG_BT_DIS`). Their UUIDs are not advertised; the advertising data is unchanged (3.1).
- Body Sensor Location (`0x2A38`) is not exposed (requirements, section 2).
- Adding services moves the attribute handles of the Heart Rate Service. Without bonding a bike computer should discover them again on each connection; one that keeps old handles may need the sensor removed and paired again. The BSC100Max kept showing heart rate after the change (MeshTracker X1, 2026-12-21).

### 3.4 Heart Rate Control Point

The Control Point is always present because a forwarded measurement may contain Energy Expended, and HRS requires the Control Point in that case (assumption A-05). A write from downstream is answered at once; the device cannot wait for upstream before answering.

| Condition (checked in this order)                 | Response to downstream                           | Upstream                   |
|---------------------------------------------------|--------------------------------------------------|----------------------------|
| Length is not 1 byte                              | Error `0x0D` (Invalid Attribute Length)          | —                          |
| Value is not `0x01` (Reset Energy Expended)       | Error `0x80` (Control Point value not supported) | —                          |
| Upstream not connected, or upstream has no 0x2A39 | Error `0x80`                                     | —                          |
| A previous write to upstream has not finished     | Error `0xFE` (Procedure Already in Progress)     | —                          |
| Otherwise                                         | Success                                          | Write `0x01` to its 0x2A39 |

- If the upstream write then fails, downstream is not told. The failure is logged and counted (section 8).

## 4. Upstream (phone side)

### 4.1 Finding a candidate

Scanning is passive and runs only in `SCANNING`.

An advertisement is a candidate when all of these hold:

1. It advertises HRS in one of two ways:
    - the 16-bit UUID list contains `0x180D`; or
    - it carries the Apple overflow area (manufacturer data, company `0x004C`, type `0x01`, at least 19 bytes). iOS apps in the background advertise their UUIDs there as bits. The HRS bit is not known yet and is not checked (D-12 in the [detailed design](detailed-design.md#15-open-issues)), and other apps set bits there too, so this alone does not prove HRS; discovery decides (4.2).
2. Its signal is at or above −65 dBm *(initial)* (FR-303).
3. Its address is not on the skip list.

- The device connects to the first candidate found. *(Open: collect candidates for a while and pick the strongest, OI-05.)*
- Preferring a peer whose address had HRS earlier in the same power cycle is not implemented: the iPhone changed its address when the same app restarted (MeshTracker X1, 2026-12-18), so the address rarely matches (D-09 in the [detailed design](detailed-design.md#15-open-issues)).
- The skip list holds peers that had no HRS or did not finish connecting, for 60 s *(initial)* each. A link that fails before the subscription (not established, or lost during discovery) is usually the radio, not the peer: scanning starts again after 1 s *(initial)*, twice as long after each further failure of the same peer in a row, and the peer is skipped only at the third failure in a row *(initial)* (MeshTracker X1: an iPhone was skipped for 60 s after one such failure on 2026-12-18, and after two failures right after the bike computer connected on 2026-12-20). The time is short because iPhones change their address regularly, so a long entry would not help and could hit an unrelated device that later gets the same address. A manual rescan clears the list.

### 4.2 Connecting and subscribing

```mermaid
sequenceDiagram
    participant H as Gregar.io HRM
    participant P as Phone HR app

    Note over H: CONNECTING (10 s limit)
    H->>P: Connect
    H->>P: Discover HRS (0x180D)
    alt HRS found
        P-->>H: 0x2A37 handles, 0x2A39 if present
        H->>P: Write CCC: enable notifications
        Note over H: RELAYING
    else no HRS
        H->>P: Disconnect
        Note over H: skip peer 60 s, SCANNING
    end
```

- The whole step, from connecting to a confirmed subscription, must finish within 10 s *(initial)*. Otherwise the device cancels it, skips the peer and scans again (FR-304).
- The device does not ask the phone for a larger ATT MTU and caps its own at 23, so the MTU stays 23 even if the phone asks (C-04).

### 4.3 Radio parameters

| Parameter                      | Value *(initial)*           | Notes                                                                        |
|--------------------------------|-----------------------------|------------------------------------------------------------------------------|
| Transmit power                 | 0 dBm                       | Up to +8 dBm possible on nRF52840. Set at build time (detailed design, 12.1) |
| Upstream connection interval   | 50–100 ms                   | Notifications come about once a second                                       |
| Upstream supervision timeout   | 4 s                         |                                                                              |
| Downstream connection interval | Chosen by the bike computer |                                                                              |
| Candidate signal threshold     | −65 dBm                     |                                                                              |
| Scan interval and window       | 100 ms / 50 ms              | Half duty cycle; scanning runs only in `SCANNING` (D-01)                     |

The body often blocks the signal on a bike (phone in a pocket, computer on the handlebar), so these values are tuned outdoors.

## 5. Forwarding

| Rule                                                                                                                                                                                                                                                                                                                                                                                                                                        | Requirement    |
|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|----------------|
| Each upstream notification is sent downstream once, byte for byte. Flags, heart rate format, sensor contact, Energy Expended and RR intervals are kept.                                                                                                                                                                                                                                                                                     | FR-101, FR-102 |
| Notifications are sent only to the connected bike computer, never to other peers that subscribed to the device's HRS.                                                                                                                                                                                                                                                                                                                       | FR-101         |
| A notification is dropped when no downstream is connected or downstream has not enabled notifications.                                                                                                                                                                                                                                                                                                                                      | —              |
| A notification longer than downstream can carry (ATT MTU − 3) is dropped, not truncated.                                                                                                                                                                                                                                                                                                                                                    | FR-103         |
| Up to 8 *(initial)* notifications wait to be sent. When full, the oldest one is dropped.                                                                                                                                                                                                                                                                                                                                                    | FR-104         |
| At most one notification waits in the BLE stack for downstream; a second one only if the first is not confirmed within 1 s. The rest wait in the queue above, so a stalled bike computer cannot use up the stack's buffers.                                                                                                                                                                                                                 | FR-104         |
| A notification that cannot be sent because the BLE stack is out of buffers is retried a few times, then dropped.                                                                                                                                                                                                                                                                                                                            | FR-104         |
| When either link is lost, waiting notifications are dropped and pending retries cancelled.                                                                                                                                                                                                                                                                                                                                                  | FR-105         |
| A no-contact notification (flags bits 1–2 = `10`: sensor contact supported but not detected, for example `04 64` from AirHRM without a heart rate source) is dropped and counted. With `CONFIG_APP_FORWARD_NO_CONTACT` it is forwarded unchanged instead. Either way it is not heart rate: it does not reset the no-signal time, start a session or flash the LED. Notifications without sensor contact support (bit 2 = 0) are heart rate. | FR-107         |
| The time of the last heart rate notification is kept; 15 s *(initial)* without one means `NO_SIGNAL`.                                                                                                                                                                                                                                                                                                                                       | FR-106         |
| Every drop and send error is counted by reason (section 8).                                                                                                                                                                                                                                                                                                                                                                                 | FR-603         |

What real phone apps send, as observed on hardware, is recorded in [reference peers](peers.md).

## 6. User interface

### 6.1 Button (boards with a user button)

The actions and their conditions are defined in the [requirements, 4.4](requirements.md#44-user-interface). This table adds the feedback.

| Action               | Feedback                                                            |
|----------------------|---------------------------------------------------------------------|
| Short press (off)    | Power on tone; when muted, three quick blue blinks instead          |
| Double click         | Two quick blue blinks, short beep; then manual rescan (section 2.2) |
| Triple click         | Three quick blue blinks; a short tone only when unmuting (FR-407)   |
| Hold 3 s and release | Red LED while waiting for release, power off tone (section 7.1)     |
| Hold 3 s on USB      | Bootloader's DFU indication                                         |

- The number of clicks is decided 350 ms (checked on the MeshTracker X1, also with gloves) after the last release; a press longer than 0.6 s is a hold and cancels the count. A rescan therefore does not start on the second press of an intended triple click.
- Ease of use with gloves is checked on hardware.

### 6.2 LED

| State                                                                       | Pattern                                                      |
|-----------------------------------------------------------------------------|--------------------------------------------------------------|
| `ADVERTISING`                                                               | Blue, slow blink (every 2 s)                                 |
| `SCANNING`, `CONNECTING`                                                    | Blue, fast blink (every 0.5 s)                               |
| `RELAYING`, before the first heart rate notification on a new upstream link | Cyan, fast blink (every 0.5 s)                               |
| `RELAYING`                                                                  | Green, one short flash per forwarded heart rate notification |
| `NO_SIGNAL`                                                                 | Yellow, fast blink (every 0.5 s)                             |
| `HOLDING`                                                                   | Yellow, slow blink (every 2 s)                               |
| Waiting for button release before power off                                 | Red, steady                                                  |
| Low battery (below the warning threshold, 7.3)                              | Red short flash every 10 s, on top of the state pattern      |

- White is never used: the bootloader shows white in DFU (FR-402).
- Flashes are short (about 50 ms on) to save power (NFR-402).
- A button feedback pattern plays once and then the state pattern resumes.

### 6.3 Buzzer (boards with a buzzer)

On a ride the device is in a pocket or a bag, so the buzzer is the main way to learn the state without looking. Only a few sounds are used, because few can be told apart in wind noise.

| Event                                                                                   | Sound *(initial)*                                         | Status      | Notes                                                                                                                                                                                                        |
|-----------------------------------------------------------------------------------------|-----------------------------------------------------------|-------------|--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| Power on (power up, wake from System OFF, reset by hardware)                            | Rising arpeggio C7–E7–G7–C8, about 0.4 s                  | Implemented | Not when muted, and not after a watchdog reset, software reset or crash (FR-403). Replaceable at build time ([melodies](melodies.md))                                                                        |
| Power off (button, auto power off)                                                      | Falling arpeggio G7–E7–C7, about 0.45 s                   | Implemented | Not when muted. Played to the end before the chip turns off. Replaceable at build time ([melodies](melodies.md))                                                                                             |
| Power off at low battery cut-off (7.3)                                                  | Three 200 ms tones at about 1 kHz (the low battery sound) | Implemented | Replaces the power off tone, so that an empty battery can be told from a normal power off. Also when muted. Played to the end before the chip turns off. Replaceable at build time ([melodies](melodies.md)) |
| Relay started (first heart rate notification of a session, 2.4)                         | Three 80 ms tones at 3.1 kHz                              | Implemented | The most important one: tells the rider it works before riding off                                                                                                                                           |
| Heart rate lost (no heart rate notification for 30 s *(initial)* during a session, 2.4) | Two 0.4 s tones at 2.1 kHz                                | Implemented | At 30 s, once more 1 min *(initial)* later, then silent; whatever the reason (no data, or upstream link lost)                                                                                                |
| Heart rate back                                                                         | One 120 ms tone at 3.1 kHz                                | Implemented | Only after a "heart rate lost" sound, not after short gaps                                                                                                                                                   |
| Low battery (below the warning threshold, 7.3)                                          | Three 200 ms tones at about 1 kHz                         | Implemented | Once, when the warning starts (about 20 s after power on if the battery is already low). Also when muted. At cut-off a low battery melody replaces the power off tone (7.3, [melodies](melodies.md))         |
| Double click accepted                                                                   | One 15 ms beep at 4.2 kHz                                 | Implemented |                                                                                                                                                                                                              |
| Mute turned off (triple click)                                                          | One 150 ms tone at 3.1 kHz                                | Implemented | No sound when mute is turned on (FR-407)                                                                                                                                                                     |

- No sound for bike computer connect and disconnect (the bike computer shows it) or for `HOLDING` (it happens at every stop).
- Warnings differ by length and count rather than pitch (FR-405).
- When a sound is requested while another plays, the higher priority wins: low battery > heart rate lost > relay started > heart rate back > mute turned off > rescan beep. A lower priority request during a higher one is dropped.
- Power on and power off tones, including the low battery power off, are not part of this queue. A power off tone first stops any other sound in progress.
- Mute (triple click) silences the event sounds and the power on and power off tones (FR-406). The low battery warning and the low battery power off still play: the rider must know why the device switches off. Mute is stored in flash when it changes and kept across power off (detailed design, 11.6). A start while muted shows three quick blue blinks instead of the power on tone, so that it is not taken for a fault.
- Tones from about 400 Hz to 4 kHz are clearly audible on the MeshTracker X1 (2026-12-18), so the frequencies were not tuned to a resonance.

### 6.4 Vibration

Not used *(open, OI-06)*: hard to feel in a pocket while riding.

## 7. Power behavior

### 7.1 Power off

```mermaid
sequenceDiagram
    participant R as Rider
    participant H as Gregar.io HRM
    participant B as Bike computer
    participant P as Phone

    R->>H: Hold button 3 s (battery only, 10 s after start)
    Note over H: Red LED, wait for release
    R->>H: Release
    H->>B: Disconnect
    H->>P: Disconnect
    Note over H: wait up to 500 ms
    Note over H: Power off tone, LED and unused parts off
    Note over H: System OFF (wake on button or USB)
```

- Disconnecting first lets the bike computer notice at once (FR-502). The disconnect reason is `0x15` (remote device terminated because of power off). If the links are not closed within 500 ms, power off goes on anyway.
- A USB cable plugged in during these steps (about 2.5 s) is not checked again: the device then enters System OFF on USB power, and a button press or plugging USB in again turns it on.
- Power off is never entered on USB power (FR-505).

### 7.2 Auto power off

- Without USB power, if the device stays in `ADVERTISING` for 10 min *(initial)*, it powers off through the same steps as 7.1 (FR-503). The time counts from entering `ADVERTISING` or from unplugging USB, whichever is later, so unplugging USB while waiting starts the count. Only boards with a user button power off by themselves, because the button turns them on again.

### 7.3 Low battery (boards with battery measurement)

- The battery is measured only when needed; the measuring circuit is switched off in between.
- Two thresholds:
    - **Warning**: below the warning threshold (3.6 V *(initial, D-06)*, about 20 % left by the X1 curve of ZephCore and Meshtastic), the device keeps working and warns: the low battery sound once (6.3), so that the rider learns it before or during a ride without being disturbed again, and a red flash every 10 s (6.2). The warning stays until USB power is seen.
    - **Cut-off**: at 3.5 V or below, the device powers off through the same steps as 7.1 (FR-504), with the low battery sound in place of the power off tone, so the rider can tell an empty battery from a normal power off.
- Both thresholds are confirmed by several measurements before acting: after the first low reading, the battery is measured again every 10 s, and 3 low readings in a row decide.
- Nothing is decided on USB power (readings are higher while charging); unplugging starts the count again.
- Readings near 0 V or at 5 V or above are treated as invalid and cause no action.
- Every valid reading is also turned into a percentage and reported through the Battery Service (3.3, FR-207). The percentage is what is left until the cut-off: the board's battery curve gives the charge, and the charge at the cut-off counts as 0 %, so the bike computer shows 0 % when the device is about to power off. With the X1 curve the cut-off (3.5 V) is about 10 % of the cell, so the warning (3.6 V, about 20 % of the cell) shows about 12 %. A change is notified at most once a minute. Readings on USB power are reported too, so the level shows higher while charging.

## 8. Diagnostics

Logs go to the USB serial console. Output never waits for USB; when nothing is connected, output is dropped (FR-605).

| Counter                    | Meaning                                                                                                                     |
|----------------------------|-----------------------------------------------------------------------------------------------------------------------------|
| Received                   | 0x2A37 notifications from upstream                                                                                          |
| Sent                       | Notifications sent downstream                                                                                               |
| Dropped: queue full        | Oldest waiting notification dropped                                                                                         |
| Dropped: too long          | Longer than the forwarding buffer (20 bytes) or than downstream can carry (ATT MTU − 3)                                     |
| Dropped: no downstream     | Downstream not connected or not subscribed                                                                                  |
| Dropped: no contact        | No-contact notification (FR-107); not counted when `CONFIG_APP_FORWARD_NO_CONTACT` forwards it                              |
| Send errors                | Total, and by error value (the first 4 values; later ones as "other")                                                       |
| Disconnections             | For upstream and downstream, with the last HCI reason; upstream includes disconnections the relay asked for (reason `0x16`) |
| Control Point write errors | Failed writes to upstream 0x2A39                                                                                            |
| Event queue full           | Bluetooth events that could not be handed to the relay                                                                      |

- Counters are printed every 60 s, together with a heartbeat line (uptime, watchdog status, relay state), and are lost at power off and reset. They are not stored, to save flash writes; only the reset history below is.
- Example of the counter lines:

  ```
  stats rx 812 sent 790 drop full 0 long 0 no-down 0 no-contact 22 cp-err 0 evt-full 0
  links up-disc 2 (last 0x13) down-disc 1 (last 0x08) send-err 3 (-5 x2, -128 x1)
  resets wdt 0 crash 1 lockup 0, last crash (reason 25, pc 0x00052a90)
  ```

- Until a host opens the console, output collects in a 4 KiB buffer and later output is dropped once it is full, so the lines at start are kept. Every heartbeat also repeats the version, device name and address:

  ```
  heartbeat uptime=60s wdt=armed(4000ms,err=0) relay=RELAYING
  identity 0.3.1 on meshtracker_x1/nrf52840, name "Gregar.io HRM A1B2", address C0:11:22:33:A1:B2 (random)
  ```

- At start, the log shows the reset cause (FR-604) and the watchdog status (`wdt=armed(...)`, `wdt=inherited(...)` or `wdt=off(err=...)`).
- Reset history (FR-604): restarts after a watchdog reset, a crash (fatal error) or a CPU lockup are counted in flash, with the last one, and kept across power off and firmware updates. Other starts (power on, reset button, wake from System OFF, the restart after DFU) are not counted. A counted start logs a warning (`restarted after crash; resets ...`); the counts are also printed at start and every 60 s (`resets ...`). For a crash, `reason` is Zephyr's fatal error reason (`K_ERR_*`: 0 CPU exception, 2 stack check, 3 oops, 4 panic; 16 and above are ARM fault types, for example 25 a precise data bus error) and `pc` the address of the faulting instruction, which `addr2line` on the `zephyr.elf` of the same build turns into a function and line. Details are in the [detailed design](detailed-design.md), 11.7.
- The ATT MTU of each connection is logged.

## 9. Tunable values

| Value                                   | Initial                 | Section |
|-----------------------------------------|-------------------------|---------|
| Downstream subscription timeout         | 30 s                    | 2.2     |
| Connecting timeout                      | 10 s                    | 4.2     |
| Skip time for a failed candidate        | 60 s                    | 4.1     |
| Wait after a link failure               | 1 s, doubled each time  | 4.1     |
| Link failures in a row before a skip    | 3                       | 4.1     |
| Hold time after downstream is lost      | 60 s                    | 2.2     |
| No-signal time                          | 15 s                    | 2.1     |
| Auto power off time                     | 10 min                  | 7.2     |
| Forwarding queue size                   | 8                       | 5       |
| Candidate signal threshold              | −65 dBm                 | 4.1     |
| Transmit power                          | 0 dBm                   | 4.3     |
| Upstream connection interval            | 50–100 ms               | 4.3     |
| Upstream supervision timeout            | 4 s                     | 4.3     |
| Advertising interval (fast / slow)      | 100 ms / 1 s            | 3.1     |
| Scan interval and window                | 100 ms / 50 ms          | 4.3     |
| Fast advertising period                 | 30 s                    | 3.1     |
| Click decision time                     | 350 ms                  | 6.1     |
| Heart rate lost warning: first / repeat | 30 s / 1 min            | 6.3     |
| Low battery warning threshold           | 3.6 V *(initial, D-06)* | 7.3     |
| Low battery cut-off                     | 3.5 V (fixed by FR-504) | 7.3     |

The configuration symbols are listed in the [detailed design](detailed-design.md).

## 10. Open issues

| ID   | Issue                                                                                                                  |
|------|------------------------------------------------------------------------------------------------------------------------|
| D-01 | Advertising, scan and connection parameters, transmit power: values and how to set them (3.1, 4.3)                     |
| D-06 | Low battery warning threshold (7.3): 3.6 V initial; check the time from warning to cut-off by running the battery down |

Open issues of the requirements (OI-xx) are listed only in the [requirements](requirements.md#8-open-issues). Those that affect this document: OI-04 (3.2), OI-05 (4.1), OI-06 (6.4).
