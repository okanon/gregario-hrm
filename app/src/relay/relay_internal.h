/*
 * Shared between the relay's own files (relay.c, relay_fwd.c, relay_up.c);
 * not for other modules, which use relay.h.
 *
 * Everything declared here runs on relay_wq unless its comment says
 * otherwise. The reference rules of docs/detailed-design.md section 5 hold
 * across the files: relay.c holds the downstream reference, relay_up.c the
 * upstream one.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RELAY_INTERNAL_H_
#define RELAY_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/kernel.h>

#include "relay/relay.h"
#include "relay/upstream.h"

/* ---------- relay.c: state machine ---------- */

extern struct k_work_q relay_wq;

void relay_set_state(enum relay_state next);

/* The held downstream connection, or NULL. */
struct bt_conn *relay_down_conn(void);

/* Enter RELAYING (subscribed upstream, or bike computer back in HOLDING). */
void relay_enter_relaying(void);

/* The upstream reference was released: HOLDING ends, or scan again while
 * downstream is still here. Called by up_conn_gone() only. */
void relay_up_released(void);

/* A heart rate notification (not a no-contact one) went downstream: relay
 * session (docs/design.md 2.4) and the count behind relay_sent_count(). */
void relay_session_sent(void);

/*
 * Whether a 0x2A37 value is a no-contact notification (FR-107): its flags
 * say sensor contact is supported (bit 2) but not detected (bit 1 clear),
 * as AirHRM sends "04 64" without a heart rate source. Such a value is not
 * heart rate. Any thread.
 */
static inline bool hrm_no_contact(const uint8_t *data, size_t len)
{
	return len >= 1 && (data[0] & 0x06) == 0x04;
}

/* "06 48 ..." for len bytes, with the terminating NUL. */
#define HEX_STR_LEN(len) ((len) * 3 + 1)
void relay_hex_str(char *out, size_t size, const uint8_t *data, size_t len);

/* ---------- relay_fwd.c: forwarding and Control Point ---------- */

/* Publish whether downstream is connected and subscribed. */
void fwd_update_down_ready(void);

/* The value last published by fwd_update_down_ready(). */
bool fwd_down_ready(void);

/* Drop waiting notifications; also the one in flight if down_lost. */
void fwd_flush(bool down_lost);

/* RELAYING starts: the no-signal time starts now. */
void fwd_relaying_started(void);

/* Time since the last upstream notification. */
uint32_t fwd_rx_age_ms(void);

/* Upstream Control Point handle found (0: none), or upstream gone. */
void cp_set_handle(uint16_t handle);
void cp_clear(void);

/* RELAY_EVT_CP_WRITE and RELAY_EVT_CP_WRITE_DONE. */
void cp_on_write(uint8_t value);
void cp_on_write_done(int err);

/* ---------- relay_up.c: upstream connection steps ---------- */

void up_scan_begin(void);
void up_scan_end(void);

/* Ask for the upstream link to close; up_conn_gone() follows. */
void up_close(void);

/* The single place where the upstream reference is released. */
void up_conn_gone(struct bt_conn *conn, uint8_t reason);

/* Power off: stop scanning and the upstream timers, and disconnect the
 * phone with reason 0x15; up_conn_gone() follows. */
void up_shutdown(void);

/* Whether the upstream reference is still held. */
bool up_conn_held(void);

/* Clear the skip list and the pending link failure (manual rescan). */
void up_clear_skips(void);

/* The upstream connection if it is not closing, else NULL. */
struct bt_conn *up_conn_usable(void);

void up_on_candidate(const struct relay_up_candidate *cand);
void up_on_connected(struct bt_conn *conn, uint8_t err);
void up_on_discovered(struct bt_conn *conn, int err, const struct upstream_hrs *hrs);
void up_on_subscribed(struct bt_conn *conn, int err);

#endif /* RELAY_INTERNAL_H_ */
