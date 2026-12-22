/*
 * Relay: owns the relay state machine and its work queue (relay_wq).
 *
 * All Bluetooth work of the application runs on relay_wq, a dedicated
 * preemptive thread with a lower priority than the main thread, so that
 * Bluetooth can never delay the watchdog feed or DFU detection in
 * safety_poll(). Bluetooth callbacks only post events (relay_post()); the
 * state machine handles them on relay_wq and needs no locks.
 *
 * Stage 3 (docs/detailed-design.md section 14): the relay. Upstream 0x2A37
 * notifications are forwarded downstream byte for byte, NO_SIGNAL and
 * HOLDING are handled, and Control Point writes are passed upstream.
 * Rescan, shutdown and the relay session sounds follow with the UI.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RELAY_H_
#define RELAY_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/conn.h>

#include "relay/upstream.h"

/* Relay states (docs/design.md section 2.1). */
enum relay_state {
	RELAY_ADVERTISING,
	RELAY_SCANNING,
	RELAY_CONNECTING,
	RELAY_RELAYING,
	RELAY_NO_SIGNAL,
	RELAY_HOLDING,
};

enum relay_evt_type {
	/* Downstream connection established (conn referenced). */
	RELAY_EVT_DOWN_CONNECTED,
	/* Downstream connection lost (conn referenced). */
	RELAY_EVT_DOWN_DISCONNECTED,
	/* The 0x2A37 CCC changed; relay_wq checks the held connection. */
	RELAY_EVT_DOWN_CCC_CHANGED,
	/* A connection object was freed; advertising may restart. */
	RELAY_EVT_CONN_RECYCLED,
	/* Upstream candidate found by the scan (cand). */
	RELAY_EVT_UP_CANDIDATE,
	/* Upstream connection established, or failed or cancelled when
	 * reason is not 0 (conn referenced). */
	RELAY_EVT_UP_CONNECTED,
	/* Established upstream connection lost (conn referenced, reason). */
	RELAY_EVT_UP_GONE,
	/* HRS discovery finished (conn referenced, err, hrs). */
	RELAY_EVT_UP_DISCOVERED,
	/* 0x2A37 subscription finished (conn referenced, err). */
	RELAY_EVT_UP_SUBSCRIBED,
	/* Downstream wrote the Control Point; write it upstream (cp_value). */
	RELAY_EVT_CP_WRITE,
	/* The upstream Control Point write finished (err), for the log. */
	RELAY_EVT_CP_WRITE_DONE,
	/* Manual rescan (double click). */
	RELAY_EVT_RESCAN,
	/* Power off: disconnect both links and stop (relay_shutdown()). */
	RELAY_EVT_SHUTDOWN,
};

/* Answer to a downstream Control Point write (docs/design.md 3.4). */
enum relay_cp_result {
	RELAY_CP_ACCEPTED,
	/* Upstream not connected, or it has no Control Point. */
	RELAY_CP_NO_UPSTREAM,
	/* A previous upstream write has not finished. */
	RELAY_CP_BUSY,
};

struct relay_up_candidate {
	bt_addr_le_t addr;
	int8_t rssi;
	/* Matched only by the Apple overflow area, not by the HRS UUID. */
	bool apple;
	uint8_t mfg_len;
	uint8_t mfg[UPSTREAM_MFG_LOG_MAX];
};

struct relay_evt {
	enum relay_evt_type type;
	/* Referenced by the poster with bt_conn_ref(); relay_wq unrefs. */
	struct bt_conn *conn;
	/* HCI reason or error of a connection event. */
	uint8_t reason;
	/* Error of a discovery or subscription event. */
	int err;
	union {
		struct relay_up_candidate cand;
		struct upstream_hrs hrs;
		uint8_t cp_value;
	};
};

/**
 * Start relay_wq and, on it, enable Bluetooth and start advertising.
 * Does not wait for Bluetooth; call once from main() before the main loop.
 *
 * @return 0, or a negative error code if the event queue cannot be used.
 */
int relay_init(void);

/** Current relay state. Safe from any thread. */
enum relay_state relay_state_get(void);

/**
 * Number of heart rate notifications sent downstream since start (wraps);
 * no-contact notifications (FR-107) do not count. The UI flashes the LED
 * when it changes. Safe from any thread.
 */
uint32_t relay_sent_count(void);

/**
 * Manual rescan (docs/design.md 2.2): drop the phone and look again, with
 * the skip list cleared. Safe from any thread; never blocks.
 */
void relay_rescan(void);

/**
 * Before power off (FR-502): stop advertising and scanning, disconnect the
 * bike computer and the phone (reason 0x15, power off) and wait until both
 * links are released, up to timeout. Nothing restarts afterwards.
 *
 * Call from the main thread only, never on relay_wq (it would wait for
 * itself). Keep timeout well below the watchdog timeout.
 *
 * @return 0 when both links are released, -EAGAIN on timeout, or -ENOMSG
 *         if the request could not be queued (then it does not wait).
 */
int relay_shutdown(k_timeout_t timeout);

/** Short name of a relay state, for logs. */
const char *relay_state_name(enum relay_state state);

/**
 * Hand an event to relay_wq. Safe from Bluetooth callbacks; never blocks.
 * On failure the caller's connection reference is released here and the
 * event is dropped (logged and counted).
 *
 * @return 0, or -ENOMSG if the event queue is full.
 */
int relay_post(const struct relay_evt *evt);

/**
 * Hand a 0x2A37 notification from upstream to relay_wq. Safe from the
 * notification callback; never blocks. The bytes are copied.
 */
void relay_up_notify(const uint8_t *data, uint16_t len);

/**
 * A downstream notification has been sent; the next one may go. gen is the
 * user data given to downstream_notify(). Safe from any thread.
 */
void relay_down_sent(void *gen);

/**
 * Ask for a Control Point write upstream. Reads only atomics and never
 * blocks, so the downstream write callback can answer at once.
 */
enum relay_cp_result relay_cp_request(uint8_t value);

/**
 * The upstream Control Point write finished (err 0 on success). Safe from
 * the GATT callback; clears the busy flag at once.
 */
void relay_cp_done(uint8_t err);

#endif /* RELAY_H_ */
