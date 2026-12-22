# Detailed design

This document describes how the firmware is built inside: source files and interfaces, threads, the event flow, connection handling, the forwarding pipeline, timers, the integration with the safety net and power handling, configuration, and the implementation and test plan. The externally visible behavior it implements is in the [design](design.md).

| Document                        | Contents                                                                        |
|---------------------------------|---------------------------------------------------------------------------------|
| [Requirements](requirements.md) | Purpose, scope, users, functional and non-functional requirements               |
| [Architecture](architecture.md) | System structure, board contract, flash layout, firmware layers, recovery paths |
| [Design](design.md)             | Externally visible behavior: modules, states, BLE behavior, UI                  |
| Detailed design (this document) | Internals: threads, data flow, error handling, configuration                    |
| [Boards](boards/README.md)      | Supported boards, their capabilities and roles, one document per board          |
| [Reference peers](peers.md)           | Phone apps and bike computers used in tests, and what they were seen to do      |

Status: draft, 2026-12-21. Stages 1–3 of section 14 are implemented, and from stage 4 the LED patterns, button clicks, relay session sounds, the melody file, the diagnostics module, Bluetooth shutdown at power off and auto power off, and from stage 6 the battery measurement, warning and cut-off, the Battery and Device Information services (FR-207, FR-208), and persistent storage: the sections on `safety`, `power`, `buzzer`, `relay`, `upstream`, `downstream`, `button`, `ui`, `diag`, `battery`, `storage` and `reset_log` describe existing code. Parts marked *(planned)* belong to later stages; their names marked *(proposed)* may change during implementation. Facts about Zephyr behavior refer to Zephyr 4.4.2 as shipped with nRF Connect SDK v3.4.3.

## 1. Source layout

```
app/
├── CMakeLists.txt
├── Kconfig                 Application options (section 12)
├── prj.conf
├── boards/<board>.overlay  Capability names, unused peripherals off
├── dts/bindings/           Binding of the battery curve node (11.5)
└── src/
    ├── main.c              Main loop
    ├── safety.c/h          Watchdog, DFU entry, reset cause          (exists)
    ├── power.c/h           Power button, System OFF, parts off       (exists)
    ├── buzzer.c/h          Tones, background player                  (exists)
    ├── melodies/           Power on and off melodies, note names     (exists)
    ├── relay.c/h           State machine, events, relay_wq           (exists)
    ├── relay_fwd.c         Forwarding queue, sending, Control Point  (exists)
    ├── relay_up.c          Upstream steps, up_conn_gone()            (exists)
    ├── relay_internal.h    Shared by the relay files only            (exists)
    ├── upstream.c/h        Scan, connect, discovery, subscription    (exists)
    ├── downstream.c/h      Advertising, HRS service, notify          (exists)
    ├── log_format.c        Log lines with aligned module names       (exists)
    ├── button.c/h          Click counting                            (exists)
    ├── ui.c/h              LED patterns, sound requests, mute        (exists)
    ├── diag.c/h            Counters, periodic log                    (exists)
    ├── battery.c/h         Battery measurement, Battery Service      (exists)
    ├── storage.c/h         Persistent storage (settings, NVS)        (exists)
    └── reset_log.c/h/.ld   Reset history, crash mark                 (exists)
```

Every source file carries `SPDX-FileCopyrightText` and `SPDX-License-Identifier: Apache-2.0`. Comments in code are in English.

## 2. Module interfaces

### 2.1 Existing

| Module       | Function                                                                                    | Called from                        | Notes                                                                                                                                                            |
|--------------|---------------------------------------------------------------------------------------------|------------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `safety`     | `void safety_poll(void)`                                                                    | Main loop, 100 ms                  | Feeds the watchdog, checks DFU requests (button, 1200 bps). Does not return on a DFU request                                                                     |
| `safety`     | `const char *safety_wdt_status(void)`                                                       | Main loop only                     | `armed(...)`, `inherited(...)` or `off(err=...)`; static buffer                                                                                                  |
| `safety`     | `bool safety_usb_powered(void)`                                                             | Any thread                         | Reads `POWER.USBREGSTATUS.VBUSDETECT`                                                                                                                            |
| `safety`     | `uint32_t safety_reset_reason(void)`                                                        | Any thread                         | `RESETREAS` read and cleared once in `SYS_INIT`; 0 means power-up                                                                                                |
| `safety`     | `void safety_enter_dfu(void)`                                                               | Any thread                         | Writes `0x57` to GPREGRET and reboots. Does not return                                                                                                           |
| `power`      | `enum power_state power_poll(bool waiting_for_bike)`                                        | Main loop                          | Button and auto power off (`waiting_for_bike`: relay in `ADVERTISING`); returns `POWER_OFF_PENDING` while waiting for release; does not return once powering off |
| `relay`      | `int relay_shutdown(k_timeout_t timeout)`                                                   | `power`, main thread only          | Disconnect both links (reason `0x15`) and wait for both to be released, up to `timeout`; nothing restarts. Never on `relay_wq` (it would wait for itself)        |
| `buzzer`     | `void buzzer_power_on(bool muted)`                                                          | `main()`                           | Blocks for the tone (about 0.4 s); nothing when muted                                                                                                            |
| `buzzer`     | `void buzzer_power_off(bool low_battery, bool muted)`                                       | `power.c`                          | Stops other sounds, blocks for the power off or low battery melody (at most 2.5 s); no power off melody when muted                                               |
| `power`      | `void power_request_off(enum power_off_reason)`                                             | Any thread (`battery`)             | Ask for power off (low battery): sets an atomic flag that `power_poll()` acts on; dropped on USB power                                                           |
| `battery`    | `void battery_init(void)`, `battery_shutdown(void)`                                         | `main()`; `power.c`                | Start measuring; stop for good before System OFF                                                                                                                 |
| `battery`    | `int battery_mv(void)`, `battery_mv_on_battery(uint32_t *age_s)`, `bool battery_low(void)`  | Any thread (`main`, `ui`)          | Last reading, last reading without USB power, warning state                                                                                                      |
| `relay`      | `int relay_init(void)`                                                                      | `main()`                           | Start `relay_wq`; Bluetooth and advertising start on it                                                                                                          |
| `relay`      | `enum relay_state relay_state_get(void)`, `relay_state_name()`                              | Any thread                         | Current state, read atomically                                                                                                                                   |
| `relay`      | `int relay_post(const struct relay_evt *evt)`                                               | `upstream`, `downstream` callbacks | Hand an event to `relay_wq`; `-ENOMSG` and counted when the queue is full                                                                                        |
| `relay`      | `void relay_up_notify(const uint8_t *data, uint16_t len)`                                   | Upstream notify callback           | Put a notification into `fwd_q` (section 6)                                                                                                                      |
| `relay`      | `void relay_down_sent(void *gen)`                                                           | Downstream notify completion       | Lower the in-flight count of that generation (section 6)                                                                                                         |
| `relay`      | `enum relay_cp_result relay_cp_request(uint8_t value)`, `void relay_cp_done(uint8_t err)`   | Control Point callbacks            | Section 7                                                                                                                                                        |
| `upstream`   | `int upstream_scan_start(void)`, `upstream_scan_stop(void)`                                 | `relay_wq`                         | Passive scan with candidate filter                                                                                                                               |
| `upstream`   | `int upstream_connect(const bt_addr_le_t *addr, struct bt_conn **conn)`                     | `relay_wq`                         | Create the connection                                                                                                                                            |
| `upstream`   | `int upstream_discover(struct bt_conn *conn)`, `upstream_subscribe(conn, hrs)`              | `relay_wq`                         | HRS discovery and 0x2A37 subscription                                                                                                                            |
| `upstream`   | `int upstream_cp_write(struct bt_conn *conn, uint16_t handle, uint8_t value)`               | `relay_wq`                         | Write the upstream Control Point                                                                                                                                 |
| `upstream`   | `void upstream_skip_add(const bt_addr_le_t *addr)`, `upstream_skip_clear(void)`             | `relay_wq`                         | Skip list (8.2)                                                                                                                                                  |
| `downstream` | `int downstream_init(void)`, `downstream_adv_start(bool fast)`, `downstream_adv_stop(void)` | `relay_wq`                         | HRS attribute lookup, advertising                                                                                                                                |
| `downstream` | `bool downstream_subscribed(struct bt_conn *conn)`                                          | `relay_wq`                         | Notifications enabled on that connection                                                                                                                         |
| `downstream` | `int downstream_notify(conn, data, len, void *user_data)`                                   | `relay_wq`                         | Notify on the held downstream connection, with a completion callback                                                                                             |
| `relay`      | `void relay_rescan(void)`, `uint32_t relay_sent_count(void)`                                | `button`; `ui`                     | Post a manual rescan event; number of heart rate notifications sent (LED flash)                                                                                  |
| `diag`       | `void diag_init(void)`                                                                      | `main()`                           | Start the counter log, every `DIAG_PERIOD_MS` (60 s) on the system work queue                                                                                    |
| `diag`       | `void diag_count(enum diag_counter)`, `uint32_t diag_get(enum diag_counter)`                | Any thread                         | Atomic counters of section 8 of the design                                                                                                                       |
| `diag`       | `void diag_send_error(int err)`, `diag_disconnected(enum diag_link, uint8_t reason)`        | Any thread (`relay_wq` today)      | Send errors by value (4 values, then "other"); disconnections per link with the last reason                                                                      |
| `button`     | `void button_init(void)`, `button_poll(void)`                                               | `main()`; main loop                | Click counting from `sw0` (20 ms timer); the action runs in `button_poll()`                                                                                      |
| `ui`         | `void ui_init(void)`, `ui_update(enum relay_state, enum power_state)`                       | `main()`; main loop                | LED pattern for the state                                                                                                                                        |
| `ui`         | `void ui_feedback(uint8_t count)`, `bool ui_mute_toggle(void)`, `bool ui_muted(void)`       | `button`                           | Button feedback (blue blinks), mute                                                                                                                              |
| `ui`         | `void ui_sound(enum ui_sound)`                                                              | Any thread                         | Request an event sound; mute applied here                                                                                                                        |
| `storage`    | `void storage_init(void)`, `bool storage_ready(void)`, `storage_status(void)`               | `main()`; any thread               | Check of `storage_partition` and settings at start (11.6)                                                                                                        |
| `storage`    | `int storage_load(const char *key, void *buf, size_t len)`                                  | `ui_init()`                        | Settings keys under `hrm/`; `-ENODEV` without storage                                                                                                            |
| `storage`    | `int storage_save(const char *key, const void *buf, size_t len)`                            | `ui`, `reset_log` (main thread)    | Writes flash; call only when the value changes                                                                                                                   |
| `reset_log`  | `void reset_log_init(void)`                                                                 | `main()`                           | Counts a restart after a watchdog reset, crash or lockup (11.7)                                                                                                  |
| `reset_log`  | `void reset_log_format(char *buf, size_t size)`                                             | `diag` (system work queue)         | The history for the log                                                                                                                                          |
| `buzzer`     | `void buzzer_request(tones, count, prio)`                                                   | `ui`                               | Play tones in the background on the system work queue; priority applied here                                                                                     |

Constants: `SAFETY_WDT_TIMEOUT_MS` 4000, `SAFETY_DFU_HOLD_MS` 3000, `SAFETY_POLL_INTERVAL_MS` 100, `POWER_OFF_HOLD_MS` 3000, `POWER_OFF_GUARD_MS` 10000, `POWER_OFF_RELEASE_TIMEOUT_MS` 10000.

Rules:

- Only `ui` drives the LEDs (`power.c` switches them off just before System OFF) and requests event sounds. The power on and power off melodies are played directly by `main()` and `power.c`.
- Only `relay` changes the relay state. `upstream` and `downstream` report, they do not decide.
- No module checks the board. Missing capabilities compile to empty functions.

## 3. Threads

| Thread                             | Priority                                | Kind        | Runs                                                                                |
|------------------------------------|-----------------------------------------|-------------|-------------------------------------------------------------------------------------|
| Bluetooth RX and other NCS threads | NCS defaults                            | Cooperative | Bluetooth callbacks                                                                 |
| System work queue                  | −1 (`CONFIG_SYSTEM_WORKQUEUE_PRIORITY`) | Cooperative | NCS and USB internal work; background buzzer player (short steps, never waits)      |
| Main thread                        | 0 (`CONFIG_MAIN_THREAD_PRIORITY`)       | Preemptive  | `safety_poll()`, `power_poll()`, `button_poll()`, `ui_update()` every 100 ms        |
| `relay_wq`                         | 5 (`K_PRIO_PREEMPT(5)`)                 | Preemptive  | Relay state machine, scanning, connecting, discovery, sending, all relay timers     |
| `gatt_dm` work queue (NCS)         | 10 (`CONFIG_BT_GATT_DM_WORKQ_PRIO`)     | Preemptive  | Discovery steps of `gatt_dm`; own queue, stack 1024 (`CONFIG_BT_GATT_DM_WORKQ_OWN`) |
| Timer ISR                          | —                                       | Interrupt   | Buzzer guard, button sampling (20 ms), LED flash end and feedback steps (`k_timer`) |

Priority values are the defaults in the current `.config` (2026-12-17).

- `relay_wq` is lower than the main thread so that long GATT work cannot delay the watchdog feed or DFU detection. It is preemptive so that it never holds the CPU until it yields.
- `relay_wq` is a dedicated queue (`k_work_queue_start()`), not the system work queue, which NCS and USB already use. Its stack is 2048 bytes (`CONFIG_APP_RELAY_WQ_STACK_SIZE`), not yet measured with `CONFIG_THREAD_ANALYZER` (D-11). The system work queue stack is measured again after Bluetooth is enabled.
- The main thread never waits on Bluetooth. The one exception is `relay_shutdown()` during power off, bounded to 500 ms; the watchdog is fed after it, before the power off melody (at most 2.5 s).
- Every power off (button, auto, low battery) runs on the main thread, so `relay_shutdown()` never waits on its own thread (11.4).

## 4. Event flow

```mermaid
sequenceDiagram
    participant RX as BT RX thread
    participant Q as relay_wq
    participant M as Main thread

    RX->>RX: callback (connected, notification, ...)
    RX->>Q: relay_post(event) with bt_conn_ref()
    Q->>Q: handle event, change state
    Q->>Q: bt_conn_unref() when done
    M->>Q: relay_state_get() (atomic read)
    M->>Q: relay_rescan() (event)
```

- Bluetooth callbacks only copy data into an event and post it. They never send, wait, or touch relay state.
- Events go through a `k_msgq` of 16 entries drained by one work item on `relay_wq`. Notifications do not use this queue; they use the forwarding queue (section 6).
- If `k_msgq_put()` fails, the callback releases the reference it took for the event and counts "event queue full". Candidate events are limited to one per scan (8.1), so the queue is not filled by advertisements.
- Callbacks read relay data only through values published as `atomic_t` (`relay_state`, `cp_busy`, `up_cp_handle`); they never read the state machine's own variables.
- Every state change happens on `relay_wq`. The state machine therefore needs no locks. Data shared with callbacks (the Control Point flag, counters, the published state) is `atomic_t`.

Event types (`enum relay_evt_type` in `relay.h`):

| Event                         | Source            | Payload                                                    |
|-------------------------------|-------------------|------------------------------------------------------------|
| `RELAY_EVT_DOWN_CONNECTED`    | `downstream`      | `bt_conn *` (referenced)                                   |
| `RELAY_EVT_DOWN_DISCONNECTED` | `downstream`      | `bt_conn *`, reason                                        |
| `RELAY_EVT_DOWN_CCC_CHANGED`  | `downstream`      | — (`relay_wq` checks the held connection)                  |
| `RELAY_EVT_CONN_RECYCLED`     | `downstream`      | — (a connection object was freed; advertising may restart) |
| `RELAY_EVT_UP_CANDIDATE`      | `upstream`        | address, RSSI, how it matched                              |
| `RELAY_EVT_UP_CONNECTED`      | `upstream`        | `bt_conn *`, reason (not 0: failed or cancelled)           |
| `RELAY_EVT_UP_GONE`           | `upstream`        | `bt_conn *`, reason                                        |
| `RELAY_EVT_UP_DISCOVERED`     | `upstream`        | `bt_conn *`, handles, or error                             |
| `RELAY_EVT_UP_SUBSCRIBED`     | `upstream`        | `bt_conn *`, error                                         |
| `RELAY_EVT_CP_WRITE`          | `downstream`      | value                                                      |
| `RELAY_EVT_CP_WRITE_DONE`     | `upstream`        | error (for the log)                                        |
| `RELAY_EVT_RESCAN`            | `button`          | —                                                          |
| `RELAY_EVT_SHUTDOWN`          | `power`           | —                                                          |
| Timer expiries                | `relay_wq` itself | —                                                          |

## 5. Connections

### 5.1 Roles and limits

- `CONFIG_BT_MAX_CONN=2`: one upstream, one downstream.
- The role of a new connection is read with `bt_conn_get_info()`: Peripheral role means downstream, Central role means upstream.
- A second downstream cannot arrive because advertising stops on the first connection.

### 5.2 Reference rules

Each held connection has exactly one reference.

| Variable    | Reference taken                                                                                                                                                                                         | Reference released                                                  |
|-------------|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|---------------------------------------------------------------------|
| `down_conn` | In `connected` with `err == 0`: `bt_conn_ref()`                                                                                                                                                         | In the disconnect handling: `bt_conn_unref()`, set to `NULL`        |
| `up_conn`   | The reference returned by `bt_conn_le_create()` is kept as is, from the moment the connection is started, so it can be cancelled before it is established. **No extra `bt_conn_ref()` in `connected`.** | In `up_conn_gone()`, exactly once: `bt_conn_unref()`, set to `NULL` |

- Taking another reference in the upstream `connected` callback would leave one reference after `up_conn_gone()`. That slot is never reused, and a few reconnects would use up both connection slots (NFR-302).
- A connection passed from a callback to `relay_wq` gets its own `bt_conn_ref()` / `bt_conn_unref()` pair, separate from the held reference.
- Before acting on an event, `relay_wq` checks that its connection is the one held. Late events from an old connection are ignored.

### 5.3 Losing the upstream connection

All three ways of learning that upstream is gone end in one function on `relay_wq`, `up_conn_gone()` (`relay_up.c`), which releases the reference, flushes the forwarding queue and the send slot, stops timers, clears the Control Point flag, and changes state (through `relay_up_released()` in `relay.c`).

```mermaid
flowchart TD
    a["Connection cancelled before it was established<br/>(10 s timeout, rescan)"] -- "connected callback with<br/>BT_HCI_ERR_UNKNOWN_CONN_ID" --> gone
    b["Established connection lost<br/>(including a cancel that came too late)"] -- "disconnected callback" --> gone
    c["bt_conn_le_create() or bt_conn_disconnect()<br/>returned an error"] -- "caller, at once" --> gone
    gone["up_conn_gone()<br/>on relay_wq"]
```

- Cancelling before establishment does not produce a `disconnected` callback. In Zephyr 4.4.2, `bt_conn_disconnect()` calls `bt_le_create_conn_cancel()` for a connection being created, and the stack then reports `connected` with `BT_HCI_ERR_UNKNOWN_CONN_ID` (`subsys/bluetooth/host/conn.c`, `hci_core.c`).
- `bt_conn_disconnect()` may return `-ENOTCONN` when the link is already gone. A non-zero return does not stop the state machine: the caller calls `up_conn_gone()` itself (reason `0x00`). A `disconnected` event still queued for that link is then ignored, so its reason is lost; the relay therefore avoids closing a link that is already gone (8.2).
- `up_conn_gone()` is idempotent: it acts only when its argument is the held `up_conn`.

## 6. Forwarding pipeline

```mermaid
flowchart TD
    rx["Upstream notify callback<br/>(BT RX thread)"] --> nul{"data == NULL?"}
    nul -- "yes (unsubscribed)" --> stop["Return BT_GATT_ITER_STOP,<br/>queue nothing"]
    nul -- no --> nc{"No-contact<br/>(flags & 0x06 == 0x04)?"}
    nc -- "yes, dropped by default" --> drop5["Drop, count 'no contact'"]
    nc -- "no, or forwarded by option" --> len1{"Length ≤ 20<br/>(buffer size)?"}
    len1 -- no --> drop0["Drop, count 'too long'"]
    len1 -- yes --> chk1{"Downstream connected<br/>and subscribed?"}
    chk1 -- no --> drop1["Drop, count 'no downstream'"]
    chk1 -- yes --> put["Put into fwd_q (k_msgq, 8)"]
    put -- "full" --> old["Drop oldest, count 'queue full',<br/>then put"]
    put --> kick["Submit send work on relay_wq"]
    old --> kick
    kick --> busy{"In flight: 0,<br/>or 1 past the 1 s guard?"}
    busy -- no --> waitc["Wait for a completion callback<br/>or the disconnect"]
    busy -- yes --> slot{"Send slot empty?"}
    slot -- no --> len
    slot -- yes --> take["Move one item from fwd_q to the slot"]
    take --> len{"Length ≤ downstream<br/>ATT MTU − 3?"}
    len -- no --> drop2["Drop, count 'too long'"]
    len -- yes --> send["bt_gatt_notify_cb() on down_conn"]
    send -- "0" --> ok["Count 'sent', clear slot;<br/>next item after the completion callback"]
    send -- "-ENOMEM" --> retry{"3rd failure?"}
    retry -- no --> later["Retry in 20 ms (delayable work)"]
    retry -- yes --> drop3["Drop, count send error"]
    send -- "-ENOTCONN" --> flush["Flush queue and slot<br/>(disconnect handling follows)"]
    send -- "other error" --> drop4["Drop, count send error"]
```

- **Unsubscribe**: Zephyr calls the notify callback once with `data == NULL` and length 0 when the subscription is removed, including when upstream disconnects (`subsys/bluetooth/host/gatt.c`). The callback checks this first and returns `BT_GATT_ITER_STOP` without queueing anything.
- **No-contact notifications** (FR-107, [design, 5](design.md#5-forwarding)): the callback tests the sensor contact bits of the first byte (`flags & 0x06 == 0x04`: supported, not detected; an empty notification is not one). By default such a notification is counted as `DIAG_DROP_NO_CONTACT` and dropped before the other checks. With `CONFIG_APP_FORWARD_NO_CONTACT=y` it goes on like any other and is not counted. In both cases it does not update `last_rx`, and after a successful send `relay_wq` tests the same bits again and does not call `relay_session_sent()`, so it neither starts a session nor flashes the LED.
- **Item**: `struct fwd_item { uint8_t len; uint8_t data[20]; }`. 20 bytes is the largest notification at ATT MTU 23.
- **Two length checks**: the callback drops data longer than the buffer (20 bytes); the sender drops an item longer than the downstream ATT MTU − 3. With the MTU capped at 23 (C-04) neither should trigger; both stay so that a later MTU change cannot truncate data. Both count as "too long".
- **Queue overflow**: the callback does `k_msgq_put(K_NO_WAIT)`; on `-ENOMSG` it removes one item with `k_msgq_get(K_NO_WAIT)` and puts again. The callback never waits.
- **Notifications in flight**: in Zephyr 4.4.2, `bt_gatt_notify_cb()` called from a thread other than the system work queue waits for a free ATT buffer (`K_FOREVER` in `bt_att_chan_create_pdu()`, `subsys/bluetooth/host/att.c`); it does not return `-ENOMEM` when the pool is empty. The pool is shared by both links: upstream requests (discovery, subscription, Control Point) and downstream responses use it too, and a response waits up to 30 s for a buffer in the Bluetooth RX thread. So the number of notifications handed to the stack is capped:
    - Normally one at a time: the next goes after the completion callback (`func` of `bt_gatt_notify_params`, run on the system work queue).
    - If the oldest has no completion after 1 s (the guard), one more may go, never a third. The guard does not count the stuck one as free: its buffer stays held until its completion or the disconnect.
    - The count goes down on the completion callback and when `bt_gatt_notify_cb()` returns an error, never below 0. It is reset to 0 when downstream is lost: the stack frees those buffers and reports no completion. A generation number, passed as the callback's `user_data` and changed on each reset, makes a late completion from an old connection leave the count alone.
    - Only `relay_wq` increments the count and waits; items wait in `fwd_q` (drop-oldest). The notification callback in the RX thread never waits.
    - `CONFIG_BT_ATT_TX_COUNT=7` keeps at least 3 buffers free next to 2 heart rate notifications in flight and 1 battery level notification per link (boards with the Battery Service, 11.5; a `BUILD_ASSERT` in `relay_fwd.c`).
    - Notifications come at most about once a second, so this never limits normal forwarding. The `-ENOMEM` retry stays for other failures of the same kind.
- **Send slot**: one item moved out of the queue before sending. `k_msgq` has no way to push back to the head, and leaving the head in place with `k_msgq_peek()` would race with the overflow handling above.
- **Target**: always the held `down_conn`, never `NULL`. With `NULL`, a phone that subscribed to the device's own HRS would receive the data too.
- **Attribute**: the 0x2A37 attribute is found once at start with `bt_gatt_find_by_uuid()` and kept, instead of indexing the service array.
- **Flush**: on any disconnect, `relay_wq` purges `fwd_q`, clears the slot and cancels the 20 ms retry work. A retry left pending would otherwise run on the next connection.
- **No-signal time**: each upstream heart rate notification (not a no-contact one) stores `k_uptime_get()` in an atomic `last_rx`. On entering `RELAYING` (from `CONNECTING` or `HOLDING`), `relay_wq` sets `last_rx` to the current time, so the 1 s check cannot fall into `NO_SIGNAL` at once.
- **Relay session** ([design, 2.4](design.md#24-relay-session)): `relay_wq` keeps `session_active`, `last_sent` (time of the last heart rate notification sent downstream), `lost_warnings` (0, 1 or 2) and `back_pending`. The same 1 s check work runs while downstream is connected, in every state:
    - first successful send of a heart rate notification with `session_active == false`: set it, request "relay started";
    - successful send of a heart rate notification with `back_pending`: request "heart rate back", clear `back_pending` and `lost_warnings`;
    - `session_active` and `now − last_sent` ≥ 30 s with `lost_warnings == 0`, or ≥ 90 s with `lost_warnings == 1`: request "heart rate lost", increment `lost_warnings`, set `back_pending`;
    - manual rescan during a session: keep the session, set `last_sent` to the current time, clear `lost_warnings`, set `back_pending`;
    - entering `ADVERTISING`: clear `session_active`, `lost_warnings` and `back_pending`;
    - `HOLDING` → `RELAYING`: keep the session and set `last_sent` to the current time;
    - in `HOLDING` the check does not run (it runs only while downstream is connected).

## 7. Heart Rate Control Point

```mermaid
sequenceDiagram
    participant B as Bike computer
    participant RX as BT RX thread
    participant Q as relay_wq
    participant P as Phone

    B->>RX: Write 0x2A39 = 0x01
    RX->>RX: check length, value, up_cp_handle != 0
    RX->>RX: atomic_cas(cp_busy, 0, 1)
    RX-->>B: Write Response (success)
    RX->>Q: RELAY_EVT_CP_WRITE
    Q->>P: bt_gatt_write(0x2A39 = 0x01)
    P-->>RX: write callback (success or error)
    RX->>RX: relay_cp_done(): atomic_clear(cp_busy)
    RX->>Q: EVT_CP_WRITE_DONE (log)
```

- The write callback must answer at once, so checks happen there and the upstream write runs on `relay_wq`. Error codes are in the [design, 3.4](design.md#34-heart-rate-control-point).
- Whether upstream has a Control Point is published as `atomic_t up_cp_handle` (0 = none). `relay_wq` sets it after discovery and clears it in `up_conn_gone()`. The write callback reads only this value, not `up_conn` or the relay state.
- If `atomic_cas()` fails, a previous write is still running: answer `0xFE`.
- `cp_busy` is cleared in every one of these cases, or it would answer `0xFE` forever:
    - the upstream write callback (success or failure);
    - `bt_gatt_write()` returning an error at once (for example `-ENOMEM`): no callback follows, and the link may still be up;
    - `up_conn` already gone when the work runs;
    - `up_conn_gone()`.
- An upstream failure is logged and counted; downstream already received success.

## 8. Upstream details

### 8.1 Scanning

- `bt_le_scan_start()` with `BT_LE_SCAN_PASSIVE` and the application's own callback. `bt_scan` is not used, because its UUID filter cannot match the Apple overflow area.
- The callback parses advertising data with `bt_data_parse()`:
    - `BT_DATA_UUID16_SOME` / `BT_DATA_UUID16_ALL` containing `0x180D`; or
    - `BT_DATA_MANUFACTURER_DATA` with company `0x004C` (little-endian `4C 00`) followed by type `0x01`, and a length of at least 19 bytes (2 company + 1 type + 16 bit field).
- The bits of the overflow area are **not** checked in the first version. iOS derives the bit for each service UUID itself and does not document the mapping, so the HRS bit is unknown. False matches (any iPhone with a background app) are limited by the RSSI threshold, the skip list and HRS discovery (8.3).
- In stages 2 and 3, AirHRM and HeartCast were always found by the HRS UUID, so the overflow match has not been seen yet. The exact layout is still to be confirmed from captured advertisements (D-12): whether a length byte follows the type (some descriptions show `4C 00 01 <16 bytes>`, others `4C 00 01 10 <16 bytes>`; the ≥ 19 byte check accepts both), and which bit HRS sets. If the bit is stable, filtering on it can be added then.
- RSSI below the threshold, or an address on the skip list, ends the check.
- The first matching advertisement is posted as `EVT_UP_CANDIDATE`; `relay_wq` stops scanning before connecting.
- Advertisements keep arriving until `relay_wq` (lower priority than the BT RX thread) gets to run and stop scanning. An `atomic_t cand_posted` flag allows only one `EVT_UP_CANDIDATE` per scan: the callback posts only if `atomic_cas(&cand_posted, 0, 1)` succeeds, and `upstream_scan_start()` clears it.

### 8.2 Skip list and preference

- A link failure before the subscription is told apart from a peer without HRS: when discovery or subscription ends, `relay_wq` checks that the link is still connected (`bt_conn_get_info()`). `gatt_dm` reports a lost link as "service not found" or as an error, so the result alone cannot tell. If the link is gone, the result is ignored: the `disconnected` event, queued after it, counts the failure in `up_conn_gone()` with the real reason (for example `0x3E` when the link was reported connected but never worked). If that event never comes (event queue full), the 10 s connecting timeout cleans up. The last failing address and its count of failures in a row are kept. Below `CONFIG_APP_UP_LINK_FAIL_SKIP_COUNT` the next scan waits `CONFIG_APP_UP_LINK_RETRY_MS`, doubled for each further failure (`scan_retry_work`); at the count the address goes to the skip list and the next scan starts at once. A successful subscription, a manual rescan or the end of scanning clears the count and the wait. Assumed cause, not confirmed: right after the bike computer connects, its discovery and parameter updates take most of the radio time, so the first packets of the new upstream link are missed (`0x3E`); retrying at once fails the same way.
- A small array of 8 entries of `{bt_addr_le_t addr; int64_t until;}`. Entries expire after 60 s. When full, the oldest entry is replaced.
- *(Not implemented, D-09.)* The address of the last peer that had HRS would be kept for the current power cycle and preferred when seen again *(proposed: a candidate with that address is accepted even if another candidate came first within the same scan window)*.
- Stage 2 finding (MeshTracker X1, 2026-12-18): the iPhone advertised with a new random address each time the same HR app was stopped and started again, so the last known address rarely matches. The preference is not implemented; D-09 decides whether to drop it or use another key.

### 8.3 Connecting, discovery, subscription

| Step         | API                                                                                             | Completion                                                  |
|--------------|-------------------------------------------------------------------------------------------------|-------------------------------------------------------------|
| Connect      | `bt_conn_le_create()` with the upstream connection parameters                                   | `connected` callback                                        |
| Discover HRS | `bt_gatt_dm_start()` for `BT_UUID_HRS`                                                          | `completed` / `service_not_found` / `error_found` callbacks |
| Read handles | `bt_gatt_dm_char_by_uuid()`, `bt_gatt_dm_desc_by_uuid()` for 0x2A37 value and CCC, 0x2A39 value | —                                                           |
| Release      | `bt_gatt_dm_data_release()`                                                                     | —                                                           |
| Subscribe    | `bt_gatt_subscribe()` with `BT_GATT_CCC_NOTIFY`                                                 | `subscribe` callback                                        |

- One 10 s delayable work covers the whole sequence. It is cancelled on `EVT_UP_SUBSCRIBED`.
- `struct bt_gatt_subscribe_params` and `struct bt_gatt_write_params` are linked into the stack's internal lists until the operation ends, so they are `static` (one per upstream connection), never local variables. The write buffer for 0x2A39 is static as well.
- `bt_hrs_client` is not used: it passes parsed values only, limits the number of RR intervals, and gives no raw bytes.
- `bt_gatt_exchange_mtu()` is never called and `CONFIG_BT_GATT_AUTO_UPDATE_MTU` stays off. The MTU of each connection is logged from the `att_mtu_updated` callback.

## 9. Downstream details

- The service is declared with `BT_GATT_SERVICE_DEFINE`: HRS primary service, 0x2A37 (Notify) with `BT_GATT_CCC`, 0x2A39 (Write).
- The CCC `cfg_changed` callback posts `EVT_DOWN_SUBSCRIBED` with the new value. "Subscribed" for forwarding means the held `down_conn` has notifications enabled, checked with `bt_gatt_is_subscribed()`.
- Advertising uses `bt_le_adv_start()` with `BT_LE_ADV_PARAM(BT_LE_ADV_OPT_CONN, min, max, NULL)` and a fast or slow interval (`BT_LE_ADV_CONN` no longer exists in Zephyr 4.4.2). A 30 s delayable work switches from fast to slow.
- Advertising is restarted from `relay_wq` after the downstream disconnect is handled, not from the callback.
- Identity: the default static random identity of the nRF52840 (derived from FICR). `CONFIG_BT_PRIVACY` stays off. The address stays the same after a reset (checked on the MeshTracker X1 in stage 1); after System OFF it is not checked yet.
- The SDK's `CONFIG_BT_HRS` / `bt_hrs_notify()` is not used: it sends only a heart rate value with flags fixed to `0x06`.

## 10. Timers

All relay timers are `k_work_delayable` on `relay_wq`, so their handlers run in the same thread as the state machine. Durations tuned on hardware are listed only in the [design, section 9](design.md#9-tunable-values); the others are internal and given here.

| Timer                        | Duration    | Started                           | Cancelled                                                          |
|------------------------------|-------------|-----------------------------------|--------------------------------------------------------------------|
| Downstream subscription      | design 9    | Downstream connected              | Downstream subscribed, downstream lost                             |
| Connecting                   | design 9    | `CONNECTING` entered              | Subscribed, upstream gone                                          |
| Hold                         | design 9    | `HOLDING` entered                 | Downstream connected, upstream gone, rescan                        |
| Relay check                  | 1 s period  | Downstream connected              | Downstream lost                                                    |
| Fast advertising             | design 9    | Advertising started fast          | Advertising stopped                                                |
| Scan retry                   | 1 s         | Starting the scan failed          | Scan started, downstream lost                                      |
| Send retry                   | 20 ms       | `-ENOMEM` from notify             | Any disconnect                                                     |
| Send completion guard        | 1 s         | First notification in flight sent | Downstream lost (on expiry with nothing in flight it does nothing) |
| Diagnostics output           | 60 s period | Start                             | —                                                                  |
| Liveness mark *(open, D-07)* | 1 s period  | `relay_wq` started                | —                                                                  |

- The relay check covers the no-signal state and the heart rate lost sound (section 6).
- Auto power off is not a relay timer: `power_poll()` measures it on the main thread (11.4).
- The buzzer guard is a `k_timer` (interrupt context), not a work item, so it works even if all threads are stuck (section 11.3).

## 11. Safety, power and buzzer integration

### 11.1 Main loop

```c
/* As in main.c, without the heartbeat log. */
for (;;) {
    safety_poll();                      /* watchdog feed, DFU requests */
    enum power_state ps = power_poll(relay_state_get() == RELAY_ADVERTISING); /* may not return */
    button_poll();
    ui_update(relay_state_get(), ps);
    k_msleep(SAFETY_POLL_INTERVAL_MS);
}
```

- Before the loop, `main()` calls `storage_init()`, `reset_log_init()` (11.7) and then `safety_poll()` once, before the power on tone and before Bluetooth starts: the first start after another firmware erases `storage_partition` (about 0.7 s, 11.6).
- The watchdog is fed only in `safety_poll()`. Nothing else feeds it.
- `safety.c` and its Kconfig (`CONFIG_WATCHDOG`, `CONFIG_RESET_ON_FATAL_ERROR`, `CONFIG_REBOOT`, `CONFIG_UART_LINE_CTRL`) are not changed by the relay work.

### 11.2 Watchdog and `relay_wq` *(open, D-07)*

Today the feed proves only that the main loop runs. If `relay_wq` hangs, the main loop keeps feeding.

Proposal: a 1 s delayable work on `relay_wq` stores `k_uptime_get()` in an atomic "alive" mark. `safety_poll()` stops feeding when the mark is older than 3 s. The check is enabled only after `relay_wq` has started. This changes `safety.c` and is agreed before implementation.

### 11.3 Buzzer

- Power: `sensor_power` (P1.07 on the X1) is switched on only while a tone plays, with the board's `startup-delay-us` (5 ms) before the first tone.
- Each tone sets the PWM to 50 % duty; rests and the end set the pulse width to 0, which the nRF PWM driver turns into a low pin (`drivers/pwm/pwm_nrfx.c`), so no DC flows through the buzzer. The end order is "pulse width 0, then rail off".
- Guard: a `k_timer` restarted with 1 s for every tone stops the PWM and switches the rail off if the playing code never gets there. Stopping the PWM is safe in interrupt context.
- No power on tone when `safety_reset_reason()` shows a watchdog reset, software reset or CPU lockup.
- Every tone, blocking or not, starts through `tone_start()`: duty 50 %, length cut to 1 s, guard restarted. Frequencies outside 100 Hz–10 kHz play as silence.
- Event sounds (`buzzer_request()`) play in the background: a work item on the system work queue takes the request, a delayable work item steps through the tones. Both run on the same queue, so the player state has one user; only the pending request is shared (spinlock). A request with a higher priority than the sound playing replaces it, a lower one is dropped. `ui` gives the priority (low battery > heart rate lost > relay started > heart rate back > mute turned off > click) and applies mute.
- `buzzer_power_off()` first stops the player for good (`k_work_cancel_sync()`, `k_work_cancel_delayable_sync()`, pulse width 0, rail off), so the PWM and `sensor_power` have one owner at a time.
- The power on and power off melodies come from the header selected by `CONFIG_APP_MELODY_FILE` (default `src/melodies/default.h`; see [melodies](melodies.md)). A melody file may also define the low battery melody (`melody_low_battery[]` with `MELODY_HAS_LOW_BATTERY`); without it the cut-off plays the warning sound. They block the main thread, and the power on melody plays before the first watchdog feed, so they are cut at 2 s (power on) and 2.5 s (power off, played right after a feed) whatever the file contains.
- `K_MSEC()` and `MIN()` evaluate their argument more than once: never pass them a call with side effects such as `tone_start()`.

### 11.4 Power off

```mermaid
flowchart TD
    a1["Button held 3 s, released"] --> a
    a2["ADVERTISING without USB<br/>for 10 min"] --> a
    a3["power_request_off(LOW_BATTERY)<br/>from battery"] --> a
    a["power_poll() on the main thread"] --> b["relay_shutdown(500 ms)<br/>disconnect both links, wait"]
    b --> b2["safety_poll(): feed the watchdog"]
    b2 --> c["Stop other sounds, then<br/>power off tone, or low battery sound at cut-off"]
    c --> d["LEDs off, parts to keep off<br/>switched off or held in reset"]
    d --> e["sw0 as SENSE input<br/>(level that wakes the chip)"]
    e --> f["sys_poweroff()"]
```

- Unused parts are a table of `gpio_dt_spec` built with `UNUSED_GPIO()` from optional devicetree names; a missing name adds nothing. The same table runs at `SYS_INIT` (POST_KERNEL 1) and before System OFF.
- The sense level is derived from the `sw0` flags (pull and active level), so the same code works for any board.
- All power off requests end in `power_poll()` on the main thread, which already checks USB power every 100 ms:
    - **Auto power off**: `power_poll()` keeps the time since `relay_state_get() == ADVERTISING && !safety_usb_powered()` became true; any other state or USB power resets it. Unplugging USB while waiting therefore starts the count.
    - **Low battery**: `battery` calls `power_request_off(POWER_OFF_LOW_BATTERY)`, which sets an atomic flag; `power_poll()` acts on it, with the low battery melody. On USB power the flag is dropped (FR-505); `battery` asks again after unplugging if still low. A button hold in progress keeps the low battery melody.
- None of these run on `relay_wq`, so `relay_shutdown()` cannot wait on itself.
- While shutting down, `relay_wq` handles only the releases of the two links (`handle_evt_shutdown()`): it does not advertise, scan or connect again, and refuses a late downstream connection. A semaphore is given once both references are released.
- Auto power off waits while the button is held, because a held button would wake the chip at once.

### 11.5 Battery

- The divider switch is on only during a measurement: `battery.c` switches it on, waits `power-on-sample-delay-us` (10 ms on the X1) as a delayable work item, reads, and switches it off on every path before anything else. A `k_timer` switches it off after 50 ms at the latest, and `battery_shutdown()` stops measuring before System OFF. `power.c` still drives it low at start and before System OFF.
- Every 60 s on the system work queue (the first 1 s after start). The heartbeat logs the last reading and the last one taken without USB power (`battery batt=... usb=... on-battery=...`, `none` until there is a reading; `battery n/a` on boards without `vbatt`), since readings while charging are higher.
- The board describes the divider as a `voltage-divider` node `vbatt` (architecture, 2.2): ADC channel, resistor values and the switch (`power-gpios`). `battery.c` reads it with `VOLTAGE_DIVIDER_DT_SPEC_GET()` and `voltage_divider_scale_dt()` (`zephyr/drivers/adc/voltage_divider.h`), so the ratio is never in application code. Several samples are taken and averaged.
- Readings below 0.5 V or at 5 V and above are ignored.
- Warning (below `CONFIG_APP_BATT_WARN_MV`) and cut-off (at or below `CONFIG_APP_BATT_CUTOFF_MV`) need several consecutive readings: after the first low reading, measure again every 10 s (`BATT_RECHECK_MS`); 3 low readings in a row (`BATT_CONFIRM_COUNT`) decide, one reading above starts over and returns to 60 s. Failed or invalid readings neither count nor start over. On USB power nothing is decided and the counts and the warning are cleared at the next reading (so the warning can stay up to 60 s after plugging in); the count restarts on unplugging.
- The warning is the atomic `battery_low()`. `ui` plays the low battery sound on its rising edge (also when muted) and adds a red flash every 10 s, at least 300 ms away from a state flash, so the sound and the LED need no call from `battery`.
- The heartbeat logs `low=0/1`; the decisions are logged at once (`battery low: ...`, `battery empty: ..., powering off`, `USB power, low battery warning cleared`).
- Cut-off calls `power_request_off(POWER_OFF_LOW_BATTERY)` once; `battery` never powers off by itself. Boards without `sw0` ignore the request (no button to power on again).
- Charger pins are never touched.
- Battery Service (`CONFIG_APP_BAS`, FR-207): selected by default when the board has `vbatt`, and then needs a node with compatible `gregario-hrm,battery` (binding in `app/dts/bindings/`, built on Zephyr's `battery.yaml`) whose `ocv-capacity-table-0` gives the voltage at 0 %, 10 %, …, 100 % (a `BUILD_ASSERT` in `battery.c`). Each valid reading is turned into a charge with `battery_soc_lookup()` (`zephyr/drivers/sensor/battery.h`) and scaled so that the charge at `CONFIG_APP_BATT_CUTOFF_MV` is 0 % and the top of the curve 100 % (a cut-off at or above the top, in test builds, gives 100 % above it and 0 % otherwise). The percentage is kept for `battery_percent()` and the heartbeat (`batt=4316mV(99%)`), and given to `bt_bas_set_battery_level()` when it changed, at most once per 60 s even while rechecks run every 10 s. That call notifies every subscribed peer (normally the bike computer; the phone could subscribe too) from the system work queue, where Zephyr does not wait for an ATT buffer; a failure is logged and the next reading tries again. Since a link that stops acknowledging is dropped by its supervision timeout (32 s at most) within 60 s, at most one battery notification per link holds an ATT buffer (section 6).

### 11.6 Storage

- `storage_partition` (`0xEC000`–`0xF4000`, 32 KiB in the SoC flash, architecture 4.1) is owned by the Zephyr settings subsystem with the NVS backend. Bluetooth stores nothing there (`CONFIG_BT_SETTINGS` not set, asserted in `storage.c`); with pairing later (OI-04) its keys would go to the same settings.
- Application values are settings keys under `hrm/`, read and written with `storage_load()` and `storage_save()`:
    - `hrm/mute`: one byte, 1 when muted. Read in `ui_init()`; written by `ui_mute_toggle()` only when mute changes, from the main thread (a few ms, about 0.1 s when NVS erases a sector). If it cannot be written, mute still applies until power off.
- `settings_subsys_init()` succeeds only once per boot, so `storage_init()` checks the partition before it:
    1. An erased partition is new.
    2. Otherwise a temporary NVS instance with the same geometry as the settings backend (8 sectors of 4 KiB) mounts it, only to read the format mark: NVS ID 1, magic `GHRM` and a format version. No mark, another version, or a failed mount: the data is another firmware's (Meshtastic on the X1), and the partition is erased. Mounting such data may already rewrite parts of it; it is erased next anyway.
    3. `settings_subsys_init()`; on an error the partition is erased once and the call is tried again (a failed call leaves the subsystem uninitialized).
    4. The mark is written through the settings NVS instance (`settings_storage_get()`) if it is missing, so the next start does not erase again. Settings uses NVS IDs from `0x8000`, so ID 1 never collides.
- On any error the firmware runs without storage until the next start (`storage off(<err>)` in the start log); it never stops the boot. Raising the format version erases the data at the next start.
- The start log shows `storage new`, `storage ok`, `storage erased` or `storage off(<err>)`. Erasing logs its duration: 684 ms for 32 KiB on both boards.
- `hrm/resets`: 16 bytes, the reset history (11.7). Written by `reset_log_init()` only at a start after a watchdog reset, a crash or a lockup.
- Up to the first watchdog feed the worst case is about 2.1 s (a repair while mounting other data, the erase, and a second erase after a failed init), within the 4 s timeout.

### 11.7 Reset history

- `RESETREAS` (read once in `safety.c`) shows a watchdog reset (`DOG`) and a CPU lockup (`LOCKUP`), but a crash and an intended soft reset both show as `SREQ`: NCS `CONFIG_RESET_ON_FATAL_ERROR` resets with `sys_arch_reboot()`, and the UF2 bootloader also resets the chip after writing firmware or leaving DFU.
- A crash therefore leaves a mark in RAM: magic `CRSH`, the fatal error reason, the PC (0 when there is no exception frame) and a check value. The mark is written in front of Zephyr's fatal error path by wrapping `z_fatal_error()` with the linker option `--wrap=z_fatal_error`; the original path, the NCS handler and the safety Kconfig are unchanged. Wrapping `k_sys_fatal_error_handler()` does not work: its call stays inside `kernel/fatal.c`, where `--wrap` does not apply. Nothing is written to flash while handling the fault.
- The mark must survive the UF2 bootloader, which runs between the reset and the firmware. The Adafruit and Meshtastic bootloaders use RAM from `0x20007F7C` (double reset magic at `0x20007F7C`, their no-init RAM from `0x20007F80`, data, bss and stack from `0x20008000`; `linker/nrf52840.ld` of both). A mark in Zephyr's usual no-init RAM (about `0x20009F00`) was overwritten (XIAO, 2026-12-22). The mark is therefore in its own section, placed first in no-init RAM (`CONFIG_NOINIT_SNIPPET_FIRST`, `reset_log.ld`), right after bss (about `0x20005800`); the link fails if it would reach `0x20007F7C`.
- At start `reset_log_init()` copies the mark and clears it at once, so that it is never counted twice. The start counts as a crash only with `SREQ` and a valid mark; `DOG` and `LOCKUP` come first.
- The history is the settings key `hrm/resets`: counts of watchdog resets, crashes and lockups (16 bits each, saturating) and the last one with its reason and PC. It is written only at a counted start. Without storage the start is still logged, with `(not stored)`.
- There is no command to clear the history.

## 12. Configuration

### 12.1 Zephyr and NCS options

| Option                                                       | Value                               | Reason                                                                                                                                                                         |
|--------------------------------------------------------------|-------------------------------------|--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `CONFIG_BT`                                                  | y                                   |                                                                                                                                                                                |
| `CONFIG_BT_PERIPHERAL`, `CONFIG_BT_CENTRAL`                  | y                                   | Downstream and upstream                                                                                                                                                        |
| `CONFIG_BT_GATT_CLIENT`                                      | y                                   | Upstream subscription                                                                                                                                                          |
| `CONFIG_BT_GATT_DM`                                          | y                                   | Upstream discovery (NCS)                                                                                                                                                       |
| `CONFIG_BT_MAX_CONN`                                         | 2                                   |                                                                                                                                                                                |
| `CONFIG_BT_DEVICE_NAME`                                      | `"Gregar.io HRM"`                   | Base of the name; `downstream.c` appends the last four hex digits of the identity address at start (FR-206). A build check keeps the advertising data within 31 bytes          |
| `CONFIG_BT_DEVICE_NAME_DYNAMIC`, `CONFIG_BT_DEVICE_NAME_MAX` | y, 20                               | The name is set at run time (`bt_set_name()`)                                                                                                                                  |
| `CONFIG_BT_DEVICE_NAME_GATT_WRITABLE`                        | n                                   | Peers cannot rename the device                                                                                                                                                 |
| `CONFIG_BT_DEVICE_APPEARANCE`                                | Generic Heart Rate Sensor (832)     | Assigned Numbers: category 0x00D, subcategory 0                                                                                                                                |
| `CONFIG_BT_SMP`                                              | n                                   | Required to cap the MTU at 23 (C-04)                                                                                                                                           |
| `CONFIG_BT_L2CAP_TX_MTU`                                     | 23                                  | C-04                                                                                                                                                                           |
| `CONFIG_BT_BUF_ACL_RX_SIZE`                                  | 27                                  | ATT MTU 23 + L2CAP header 4                                                                                                                                                    |
| `CONFIG_BT_GATT_AUTO_UPDATE_MTU`                             | n (default)                         | C-04                                                                                                                                                                           |
| `CONFIG_BT_ATT_TX_COUNT`                                     | 7                                   | ATT buffers shared by both links: 2 heart rate and 2 battery notifications (1 per link) in flight at most, 3 left for requests and responses (section 6)                       |
| `CONFIG_BT_PRIVACY`                                          | n                                   | Fixed address (FR-202)                                                                                                                                                         |
| `CONFIG_BT_CTLR_TX_PWR_0` (choice `CONFIG_BT_CTLR_TX_PWR_*`) | 0 dBm                               | Transmit power. The SoftDevice Controller applies it as the default at start (`sdc_default_tx_power_set()` in `nrf/subsys/bluetooth/controller/hci_driver.c`)                  |
| `CONFIG_FLASH`, `CONFIG_FLASH_MAP`, `CONFIG_NVS`             | y                                   | Persistent storage (11.6)                                                                                                                                                      |
| `CONFIG_SETTINGS`, `CONFIG_SETTINGS_NVS`                     | y                                   | Persistent storage in `storage_partition` (11.6)                                                                                                                               |
| `CONFIG_NOINIT_SNIPPET_FIRST`                                | y                                   | The crash mark goes first in no-init RAM, below the bootloader's RAM (11.7)                                                                                                    |
| `CONFIG_NVS_LOG_LEVEL_WRN`                                   | y                                   | NVS logs its layout at every mount otherwise                                                                                                                                   |
| `CONFIG_BT_SETTINGS`                                         | not set                             | No bonding                                                                                                                                                                     |
| `CONFIG_BT_DIS`                                              | y                                   | Device Information Service (FR-208): manufacturer `Gregar.io`, model `Gregar.io HRM`, firmware revision from `app/VERSION`, hardware revision `$(BOARD)` (`app/Kconfig`)       |
| `CONFIG_BT_DIS_PNP`                                          | n                                   | No PnP ID: there is no assigned vendor ID to report                                                                                                                            |
| `CONFIG_BT_BAS`                                              | selected by `CONFIG_APP_BAS`        | Battery Service on boards with battery measurement (FR-207, 11.5)                                                                                                              |
| `CONFIG_LOG`, `CONFIG_LOG_MODE_DEFERRED`                     | y                                   | All modules log with `LOG_*`, never `printk()`. Logging never waits in the caller; the log thread writes to the console and drops messages when its buffer is full             |
| `CONFIG_APP_LOG_LEVEL`                                       | 3 (info)                            | Log level of the application modules (`app/Kconfig`)                                                                                                                           |
| `CONFIG_LOG_BACKEND_UART_OUTPUT_CUSTOM`, `CONFIG_LOG_OUTPUT` | y                                   | Standard text format with the module name right-aligned to `CONFIG_APP_LOG_SOURCE_WIDTH` (10), set from `log_format.c` in `PRE_KERNEL_1` so that panic output is formatted too |
| `CONFIG_THREAD_ANALYZER`                                     | y in development builds *(planned)* | Stack sizing (D-11)                                                                                                                                                            |

- With SMP enabled, Zephyr 4.4.2 raises the minimum of `CONFIG_BT_L2CAP_TX_MTU` to 65 and of `CONFIG_BT_BUF_ACL_RX_SIZE` to 69 (`subsys/bluetooth/host/Kconfig.l2cap`, `common/Kconfig`). Bonding later would therefore end the fixed MTU (OI-04).
- The CDC ACM UART has no `hw-flow-control`. Zephyr 4.4.2 then drops output when the buffer is full instead of waiting (`subsys/usb/device_next/class/usbd_cdc_acm.c`, `cdc_acm_poll_out()`). **Do not enable `hw-flow-control`**: output would wait in 1 ms steps and stall the main loop and `relay_wq` while USB is unplugged.

### 12.2 Application options

Defaults are the initial values in the [design, section 9](design.md#9-tunable-values), so a tuned value is changed in one place. Options still marked *(planned)* do not exist yet; their names may change. Values that are not in the design: `CONFIG_APP_RELAY_WQ_STACK_SIZE` starts at 2048 (section 3), and `CONFIG_APP_CLICK_DECIDE_MS` takes 350 from the design's 300–400 ms range.

| Option                                                     | Design value                                                                        |
|------------------------------------------------------------|-------------------------------------------------------------------------------------|
| `CONFIG_APP_UP_CONN_INTERVAL_MIN_MS`                       | Upstream connection interval                                                        |
| `CONFIG_APP_UP_CONN_INTERVAL_MAX_MS`                       | Upstream connection interval                                                        |
| `CONFIG_APP_UP_SUPERVISION_TIMEOUT_MS`                     | Upstream supervision timeout                                                        |
| `CONFIG_APP_UP_RSSI_MIN_DBM`                               | Candidate signal threshold                                                          |
| `CONFIG_APP_UP_CONNECT_TIMEOUT_MS`                         | Connecting timeout                                                                  |
| `CONFIG_APP_UP_LINK_RETRY_MS`                              | Wait after a link failure                                                           |
| `CONFIG_APP_UP_LINK_FAIL_SKIP_COUNT`                       | Link failures in a row before a skip                                                |
| `CONFIG_APP_UP_SKIP_MS`                                    | Skip time for a failed candidate                                                    |
| `CONFIG_APP_DOWN_SUBSCRIBE_TIMEOUT_MS`                     | Downstream subscription timeout                                                     |
| `CONFIG_APP_HOLD_MS`                                       | Hold time                                                                           |
| `CONFIG_APP_NO_SIGNAL_MS`                                  | No-signal time                                                                      |
| `CONFIG_APP_AUTO_OFF_MIN`                                  | Auto power off                                                                      |
| `CONFIG_APP_FWD_QUEUE_LEN`                                 | Forwarding queue size                                                               |
| `CONFIG_APP_ADV_FAST_MS`, `_SLOW_MS`                       | Advertising intervals                                                               |
| `CONFIG_APP_ADV_FAST_PERIOD_S`                             | Fast advertising period                                                             |
| `CONFIG_APP_SCAN_INTERVAL_MS`, `CONFIG_APP_SCAN_WINDOW_MS` | Scan interval and window                                                            |
| `CONFIG_APP_CLICK_DECIDE_MS`                               | Click decision time                                                                 |
| `CONFIG_APP_NO_SIGNAL_WARN_S`                              | Heart rate lost sound: first                                                        |
| `CONFIG_APP_NO_SIGNAL_WARN_REPEAT_S`                       | Heart rate lost sound: repeat                                                       |
| `CONFIG_APP_BATT_WARN_MV`                                  | Low battery warning threshold                                                       |
| `CONFIG_APP_BATT_CUTOFF_MV`                                | Low battery cut-off (FR-504; only test builds change it)                            |
| `CONFIG_APP_RELAY_WQ_STACK_SIZE`                           | `relay_wq` stack                                                                    |
| `CONFIG_APP_LOG_LEVEL`, `CONFIG_APP_LOG_SOURCE_WIDTH`      | Not in the design (12.1)                                                            |
| `CONFIG_APP_MELODY_FILE`                                   | Not in the design (11.3)                                                            |
| `CONFIG_APP_FORWARD_NO_CONTACT`                            | No-contact notifications forwarded instead of dropped (design 5, FR-107); default n |
| `CONFIG_APP_BAS`                                           | Not in the design (11.5); on by default with `vbatt`                                |

### 12.3 Checked in CI *(planned)*

Not in CI yet: the values are checked by hand after each build. From the final `.config` of every board: `CONFIG_WATCHDOG=y`, `CONFIG_RESET_ON_FATAL_ERROR=y`, `CONFIG_REBOOT=y`, `CONFIG_UART_LINE_CTRL=y`, `CONFIG_NRF_APPROTECT_LOCK` not set; with Bluetooth: `CONFIG_BT_SMP` not set, `CONFIG_BT_L2CAP_TX_MTU=23`, `CONFIG_BT_BUF_ACL_RX_SIZE=27`, `CONFIG_BT_GATT_AUTO_UPDATE_MTU` not set, `CONFIG_BT_ATT_TX_COUNT=5`. Plus the UF2 range and size checks ([architecture, 9](architecture.md#9-build-and-release)).

## 13. Resource budget

| Resource            | Budget                                                                           | Now                                |
|---------------------|----------------------------------------------------------------------------------|------------------------------------|
| Flash (application) | ≤ 75 % of `code_partition`, about 591 KiB (NFR-107)                              | 258,064 B, 32.0 % (X1, 2026-12-22) |
| `relay_wq` stack    | Measured, start 2048 bytes                                                       | 2048, not measured (D-11)          |
| Connection slots    | 2                                                                                | 2                                  |
| Forwarding queue    | 8 × 21 bytes                                                                     | 8 × 21 bytes                       |
| ATT buffers         | 7, shared; at most 2 used by heart rate notifications and 2 by the battery level | 7                                  |

The size is checked after each stage of section 14, and reported if it approaches the limit.

## 14. Implementation and test plan

| Stage | Status    | Content                                                                                                | Board                                                                                                  | Checks                                                                  |
|-------|-----------|--------------------------------------------------------------------------------------------------------|--------------------------------------------------------------------------------------------------------|-------------------------------------------------------------------------|
| 1     | Done (X1) | Downstream only: advertising, HRS service, a fixed test 0x2A37 every second (test code, removed later) | Development board                                                                                      | Bike computer pairs and shows the value; address unchanged after reset  |
| 2     | Done (X1) | Upstream only: scan, connect, discover, subscribe as modules (from `mtu_probe`)                        | Development board                                                                                      | AirHRM and HeartCast connect; notifications arrive                      |
| 3     | Done (X1) | Relay: state machine and forwarding                                                                    | Development board                                                                                      | Phone heart rate on the bike computer; disconnect, reconnect, 60 s hold |
| 4     | Done (X1) | UI: LED, clicks, diagnostics, auto power off                                                           | Both                                                                                                   | Patterns per state; clicks need a board with a button                   |
| 5     | Done (X1) | Full check on the product board                                                                        | Product board                                                                                          | Stages 1–4; power off and DFU still work                                |
| 6     | Done (X1) | Battery: measurement, warning, cut-off                                                                 | Product board (threshold logic first on the development board with simulated readings in a test build) | Thresholds, invalid readings ignored                                    |
| 7     | Planned   | Long run                                                                                               | Product board                                                                                          | Real rides: drops and recovery, battery life                            |

Stages 1–6 were checked on the product board (MeshTracker X1), without hang tests; from 2026-12-19 the X1 is the main test board. Results are in [MeshTracker X1](boards/meshtracker_x1.md#hardware-checks).

At every stage:

- The safety net still works: watchdog status in the log, DFU by 1200 bps touch, and DFU by button on boards with a button.
- New drivers and configuration go to the development board first when it has the hardware; parts that only the product board has are tried there directly (NFR-502).
- Tests that hang the firmware on purpose run only on boards with a reset button ([boards](boards/README.md)).

## 15. Open issues

| ID   | Issue                                                                                                                      |
|------|----------------------------------------------------------------------------------------------------------------------------|
| D-07 | Watchdog feed depends on `relay_wq` liveness (11.2); changes `safety.c`                                                    |
| D-08 | Transmit power: 0 dBm (`CONFIG_BT_CTLR_TX_PWR_*`, 12.1) worked on the desk in stages 1–6; confirm on real rides in stage 7 |
| D-09 | Preference rule for the last known upstream address (8.2); the iPhone address changes when the app restarts                |
| D-11 | Event queue size and `relay_wq` stack size, after measurement (4, 3)                                                       |
| D-12 | Apple overflow area: exact layout and the HRS bit, from captured advertisements (8.1)                                      |

Open issues D-01 and D-06 are in the [design](design.md#10-open-issues); OI-xx are in the [requirements](requirements.md#8-open-issues).
