# Reference peers

This document records what the phone apps and bike computers used in tests were seen to do. It describes the peers, not Gregar.io HRM: behavior here is not caused by the firmware or the board, but the design takes it into account. Board documents keep only the checks of the board itself.

| Document                              | Contents                                                                        |
|---------------------------------------|---------------------------------------------------------------------------------|
| [Requirements](requirements.md)       | Purpose, scope, users, functional and non-functional requirements               |
| [Architecture](architecture.md)       | System structure, board contract, flash layout, firmware layers, recovery paths |
| [Design](design.md)                   | Externally visible behavior: modules, states, BLE behavior, UI                  |
| [Detailed design](detailed-design.md) | Internals: threads, data flow, error handling, configuration                    |
| [Boards](boards/README.md)            | Supported boards, their capabilities and roles, one document per board          |
| Reference peers (this document)       | Phone apps and bike computers used in tests, and what they were seen to do      |

Each entry gives the date and the board it was seen with. The reference environment for v1.0 is in the [requirements, section 2](requirements.md#2-scope).

## Upstream: phone apps

### AirHRM (iPhone)

Heart rate source in the tests: AirPods Pro 3.

Seen with the XIAO nRF52840 (2026-12-15):

- iPhone did not request an MTU exchange; the ATT MTU stayed 23.
- Notifications about once a second, 2 bytes, flags `0x06` (8-bit heart rate, sensor contact detected). No RR intervals and no Energy Expended.
- While the app was not measuring, connecting and subscribing worked but no notifications came.
- The app advertised HRS sometimes in the 16-bit UUID list and sometimes in the Apple overflow area (the overflow area while not measuring).
- With the app in the background, scanning and reconnecting from scratch worked, and notifications came right after subscribing.

Seen with the MeshTracker X1:

- Found by the HRS UUID, connected and subscribed within about 1.5 s; the iPhone used a new random address each time the app was stopped and started again (2026-12-18).
- With the app stopped while iOS keeps the link, no notifications came for about 48–80 s until the phone disconnected (`0x13`) (2026-12-19).
- It keeps the link and the heart rate service while it does not send, so a manual rescan connects again at once but brings no data (2026-12-20).
- Without a heart rate source (AirPods heart rate off, 2026-12-21):
    - If the app starts while the relay is scanning, it connects and sends `04 64` (sensor contact supported but not detected, 100 bpm) about every second. If the app was already running, it connects and sends nothing.
    - Put in the background right after connecting, it stopped sending about 30 s later and kept the link (`NO_SIGNAL`).
    - These are no-contact notifications ([requirements, FR-107](requirements.md#41-relay)).
- No Heart Rate Control Point (`0x2A39`).

### HeartCast (iPhone)

Heart rate source in the tests: AirPods Pro 3.

Seen with the MeshTracker X1:

- Found by the HRS UUID, connected and subscribed within about 1.5 s; notifications about every 4–5.4 s, the slowest app seen. The no-signal time (15 s) is three of its intervals (2026-12-18).
- No Heart Rate Control Point (`0x2A39`).

## Downstream: bike computers

### iGPSPORT BSC100Max

Seen with the MeshTracker X1:

- ATT MTU 23; it pairs with the relay as a heart rate sensor and shows the phone's heart rate (2026-12-18).
- It recognizes the relay as the same sensor after a long time off, and after the device name changed (2026-12-20), without pairing again ([requirements, A-04](requirements.md#7-assumptions)).
- While powering off, it disconnects (`0x13`), reconnects within 1 s and subscribes, then drops a few seconds later (`0x08`). The relay goes `HOLDING` → `RELAYING` → `HOLDING`, and logs "no completion for the last notification" just before the `0x08`; this is accepted as is (suppressing it was considered and not done) (2026-12-18, 2026-12-21).
- With HeartCast: after about 90 s without heart rate, it showed 0 for a long time even though notifications were sent again and it stayed connected and subscribed; it recovered by itself ([requirements, OI-08](requirements.md#8-open-issues)). Not reproduced with AirHRM.
- It shows 100 for `04 64` from AirHRM: it does not hide a value whose sensor contact is not detected (2026-12-21).
- With those `04 64` dropped by the relay (FR-107), so that no notification comes, it shows 0 (2026-12-21).
- It kept relaying after the Battery and Device Information services moved the Heart Rate Service handles (2026-12-21). Whether it shows the battery level could not be checked.
