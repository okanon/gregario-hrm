/*
 * Relay: owns the relay state machine and its work queue (relay_wq).
 *
 * All Bluetooth work of the application runs on relay_wq, a dedicated
 * preemptive thread with a lower priority than the main thread, so that
 * Bluetooth can never delay the watchdog feed or DFU detection in
 * safety_poll(). Bluetooth callbacks only post events (relay_post()); the
 * state machine handles them on relay_wq and needs no locks.
 *
 * Stage 2 (docs/detailed-design.md section 14): downstream and upstream.
 * While a bike computer is connected, the relay finds the phone, connects,
 * discovers HRS and subscribes to 0x2A37. Notifications are only logged;
 * forwarding, NO_SIGNAL and HOLDING follow in stage 3.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RELAY_H_
#define RELAY_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/conn.h>

#include "upstream.h"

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

/** Short name of a relay state, for logs. */
const char *relay_state_name(enum relay_state state);

/**
 * Hand an event to relay_wq. Safe from Bluetooth callbacks; never blocks.
 * On failure the caller's connection reference is released here and the
 * event is dropped (and logged).
 */
void relay_post(const struct relay_evt *evt);

/**
 * Hand a 0x2A37 notification from upstream to relay_wq. Safe from the
 * notification callback; never blocks. The bytes are copied.
 */
void relay_up_notify(const uint8_t *data, uint16_t len);

#endif /* RELAY_H_ */
