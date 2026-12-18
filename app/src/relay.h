/*
 * Relay: owns the relay state machine and its work queue (relay_wq).
 *
 * All Bluetooth work of the application runs on relay_wq, a dedicated
 * preemptive thread with a lower priority than the main thread, so that
 * Bluetooth can never delay the watchdog feed or DFU detection in
 * safety_poll(). Bluetooth callbacks only post events (relay_post()); the
 * state machine handles them on relay_wq and needs no locks.
 *
 * Stage 1 (docs/detailed-design.md section 14): downstream only. The state
 * moves between ADVERTISING and SCANNING ("downstream connected"); nothing
 * scans yet. Upstream and forwarding follow in stages 2 and 3.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RELAY_H_
#define RELAY_H_

#include <stdint.h>
#include <zephyr/bluetooth/conn.h>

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
};

struct relay_evt {
	enum relay_evt_type type;
	/* Referenced by the poster with bt_conn_ref(); relay_wq unrefs. */
	struct bt_conn *conn;
	uint8_t reason;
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

/** Short name of a relay state, for logs. */
const char *relay_state_name(enum relay_state state);

/**
 * Hand an event to relay_wq. Safe from Bluetooth callbacks; never blocks.
 * On failure the caller's connection reference is released here and the
 * event is dropped (and logged).
 */
void relay_post(const struct relay_evt *evt);

#endif /* RELAY_H_ */
