/*
 * Relay forwarding: the queue from upstream notifications to downstream,
 * sending with a cap on notifications in flight, and the Control Point
 * pass-through. See docs/design.md sections 3.4 and 5, and
 * docs/detailed-design.md sections 6 and 7.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

#include "relay/downstream.h"
#include "relay/relay.h"
#include "relay/relay_internal.h"
#include "system/diag.h"

LOG_MODULE_DECLARE(relay, CONFIG_APP_LOG_LEVEL);

/* Largest notification at ATT MTU 23 (design section 5). */
#define FWD_MAX_LEN 20

/* Send retries after -ENOMEM (detailed design section 6). */
#define SEND_RETRY_MS  20
#define SEND_RETRY_MAX 3

/* A sent notification normally completes within a few connection events.
 * If the completion has not come after this, one more may be sent. */
#define TX_GUARD_MS 1000

/*
 * Notifications handed to the stack and not completed yet. Normally 1;
 * the guard allows a second one, never more. With the battery level
 * notifications of the Battery Service (at most 1 per link, battery.c;
 * the phone may subscribe too), at least 3 ATT buffers stay free for
 * upstream requests and downstream responses (detailed design section 6).
 */
#define TX_INFLIGHT_MAX 2
#define BAS_INFLIGHT_MAX (IS_ENABLED(CONFIG_APP_BAS) ? CONFIG_BT_MAX_CONN : 0)
BUILD_ASSERT(CONFIG_BT_ATT_TX_COUNT >= TX_INFLIGHT_MAX + BAS_INFLIGHT_MAX + 3,
	     "keep at least 3 ATT buffers free next to the notifications in flight");

struct fwd_item {
	uint8_t len;
	uint8_t data[FWD_MAX_LEN];
};

K_MSGQ_DEFINE(fwd_q, sizeof(struct fwd_item), CONFIG_APP_FWD_QUEUE_LEN, 1);

/* Published for other threads; callbacks read relay data only through these. */

/* Downstream connected and subscribed to 0x2A37. */
static atomic_t down_ready;
/* Upstream Control Point value handle, 0 if none. */
static atomic_t up_cp_handle;
/* An upstream Control Point write is running (set by the GATT write
 * callback, cleared on completion). */
static atomic_t cp_busy;
/* k_uptime_get_32() of the last upstream notification (set by the
 * notification callback). */
static atomic_t last_rx;
/* Downstream notifications in flight (0..TX_INFLIGHT_MAX). Incremented
 * only on relay_wq; decremented by the completion callback and on a send
 * error; reset to 0 when downstream is lost. Never below 0. */
static atomic_t tx_inflight;
/* Changes when downstream is lost, so a completion for a notification of
 * an earlier connection is ignored instead of decrementing the count. */
static atomic_t tx_gen;
/* The guard expired with one notification in flight: a second may go
 * (relay_wq only). */
static bool tx_stalled;

/* Send slot: one item taken out of fwd_q (detailed design section 6). */
static struct fwd_item slot;
static bool slot_full;
static uint8_t send_retries;
/* Log the first forwarded notification after entering RELAYING. */
static bool first_fwd_logged;

static void send_handler(struct k_work *work);
static void tx_guard_handler(struct k_work *work);

static K_WORK_DELAYABLE_DEFINE(send_work, send_handler);
static K_WORK_DELAYABLE_DEFINE(tx_guard_work, tx_guard_handler);

void fwd_update_down_ready(void)
{
	struct bt_conn *conn = relay_down_conn();

	atomic_set(&down_ready, conn != NULL && downstream_subscribed(conn));
}

/*
 * Drop waiting notifications (FR-105). When downstream is lost, the
 * notification in flight is forgotten too: its completion is not reported
 * for a link that is gone.
 */
void fwd_flush(bool down_lost)
{
	k_msgq_purge(&fwd_q);
	slot_full = false;
	send_retries = 0;
	(void)k_work_cancel_delayable(&send_work);
	if (down_lost) {
		/* The stack frees every buffer of the lost link and reports no
		 * completion for them. */
		atomic_inc(&tx_gen);
		atomic_clear(&tx_inflight);
		tx_stalled = false;
		(void)k_work_cancel_delayable(&tx_guard_work);
	}
}

/* Decrement the in-flight count, never below 0. Any thread. */
static void tx_inflight_dec(void)
{
	atomic_val_t v;

	do {
		v = atomic_get(&tx_inflight);
		if (v <= 0) {
			return;
		}
	} while (!atomic_cas(&tx_inflight, v, v - 1));
}

/* Whether another notification may be handed to the stack (relay_wq). */
static bool tx_may_send(void)
{
	atomic_val_t n = atomic_get(&tx_inflight);

	if (n == 0) {
		tx_stalled = false;
		return true;
	}
	/* One stuck past the guard: allow exactly one more. */
	return n < TX_INFLIGHT_MAX && tx_stalled;
}

bool fwd_down_ready(void)
{
	return atomic_get(&down_ready);
}

void fwd_relaying_started(void)
{
	/* The no-signal time starts now, so RELAYING never falls straight
	 * into NO_SIGNAL. */
	atomic_set(&last_rx, (atomic_val_t)k_uptime_get_32());
	first_fwd_logged = false;
}

uint32_t fwd_rx_age_ms(void)
{
	return k_uptime_get_32() - (uint32_t)atomic_get(&last_rx);
}

static void send_handler(struct k_work *work)
{
	struct bt_conn *down_conn = relay_down_conn();
	int err;

	ARG_UNUSED(work);

	while (true) {
		/*
		 * bt_gatt_notify_cb() waits for a free ATT buffer when called
		 * from this thread (Zephyr 4.4.2, bt_att_chan_create_pdu() uses
		 * K_FOREVER outside the system work queue), so the number in
		 * flight is capped. Waiting items stay in fwd_q (drop-oldest);
		 * the notification callback (BT RX thread) never waits.
		 */
		if (!tx_may_send()) {
			return;
		}

		if (!slot_full) {
			if (k_msgq_get(&fwd_q, &slot, K_NO_WAIT) != 0) {
				return;
			}
			slot_full = true;
			send_retries = 0;
		}

		if (down_conn == NULL || !downstream_subscribed(down_conn)) {
			diag_count(DIAG_DROP_NO_DOWN);
			slot_full = false;
			continue;
		}

		/* Second length check: what downstream can carry (FR-103). */
		if (slot.len > bt_gatt_get_mtu(down_conn) - 3) {
			diag_count(DIAG_DROP_LONG);
			slot_full = false;
			continue;
		}

		atomic_inc(&tx_inflight);
		err = downstream_notify(down_conn, slot.data, slot.len,
					(void *)(uintptr_t)atomic_get(&tx_gen));
		if (err == 0) {
			char hex[HEX_STR_LEN(FWD_MAX_LEN)];

			diag_count(DIAG_SENT);
			/* A forwarded no-contact notification is not heart rate
			 * (CONFIG_APP_FORWARD_NO_CONTACT, FR-107). */
			if (!hrm_no_contact(slot.data, slot.len)) {
				relay_session_sent();
			}
			relay_hex_str(hex, sizeof(hex), slot.data, slot.len);
			if (!first_fwd_logged) {
				first_fwd_logged = true;
				LOG_INF("forwarding started: %s", hex);
			} else {
				LOG_DBG("forwarded: %s", hex);
			}
			slot_full = false;
			/* The guard measures the oldest notification in flight:
			 * started only when the first one goes. */
			if (atomic_get(&tx_inflight) == 1) {
				k_work_reschedule_for_queue(&relay_wq, &tx_guard_work,
							    K_MSEC(TX_GUARD_MS));
			}
			/* relay_down_sent() continues with the next item. */
			return;
		}

		/* Not handed to the stack: no completion follows. */
		tx_inflight_dec();

		if (err == -ENOMEM && ++send_retries < SEND_RETRY_MAX) {
			k_work_reschedule_for_queue(&relay_wq, &send_work, K_MSEC(SEND_RETRY_MS));
			return;
		}
		if (err == -ENOTCONN) {
			/* The disconnect handling follows. */
			fwd_flush(true);
			return;
		}

		diag_send_error(err);
		LOG_WRN("downstream notify failed (err %d), dropped", err);
		slot_full = false;
	}
}

static void tx_guard_handler(struct k_work *work)
{
	atomic_val_t n = atomic_get(&tx_inflight);

	ARG_UNUSED(work);

	/*
	 * The guard does not decrement: the buffer is still held by the stack
	 * until the completion or the disconnect, and counting it as free
	 * would let more than TX_INFLIGHT_MAX pile up on a dying link.
	 */
	if (n == 0) {
		return;
	}
	if (n < TX_INFLIGHT_MAX) {
		LOG_WRN("no completion for the last notification, allowing one more");
		tx_stalled = true;
		k_work_schedule_for_queue(&relay_wq, &send_work, K_NO_WAIT);
	} else {
		/* Wait for a completion or the disconnect; fwd_q drops the
		 * oldest meanwhile. */
		LOG_WRN("%ld notifications without completion, waiting", (long)n);
	}
}

void relay_down_sent(void *gen)
{
	if ((atomic_val_t)(uintptr_t)gen != atomic_get(&tx_gen)) {
		/* From a connection that is gone; the count was reset. */
		return;
	}
	tx_inflight_dec();
	(void)k_work_schedule_for_queue(&relay_wq, &send_work, K_NO_WAIT);
}

void relay_up_notify(const uint8_t *data, uint16_t len)
{
	struct fwd_item item;
	bool no_contact = hrm_no_contact(data, len);

	diag_count(DIAG_RX);

	/* A no-contact notification is not heart rate (FR-107): it never
	 * resets the no-signal time, and is dropped unless forwarded by
	 * option. */
	if (no_contact) {
		if (!IS_ENABLED(CONFIG_APP_FORWARD_NO_CONTACT)) {
			diag_count(DIAG_DROP_NO_CONTACT);
			return;
		}
	} else {
		atomic_set(&last_rx, (atomic_val_t)k_uptime_get_32());
	}

	/* First length check: the buffer size. */
	if (len > FWD_MAX_LEN) {
		diag_count(DIAG_DROP_LONG);
		return;
	}
	if (!atomic_get(&down_ready)) {
		diag_count(DIAG_DROP_NO_DOWN);
		return;
	}

	item.len = (uint8_t)len;
	memcpy(item.data, data, len);

	/* Drop the oldest when full (FR-104). The notification callback is
	 * the only producer, so the second put cannot fail. */
	if (k_msgq_put(&fwd_q, &item, K_NO_WAIT) != 0) {
		struct fwd_item old;

		(void)k_msgq_get(&fwd_q, &old, K_NO_WAIT);
		diag_count(DIAG_DROP_FULL);
		(void)k_msgq_put(&fwd_q, &item, K_NO_WAIT);
	}

	/* Does not move a pending send retry forward. */
	(void)k_work_schedule_for_queue(&relay_wq, &send_work, K_NO_WAIT);
}

/* ---------- Control Point (design 3.4, detailed design 7) ---------- */

void cp_set_handle(uint16_t handle)
{
	atomic_set(&up_cp_handle, handle);
}

void cp_clear(void)
{
	atomic_clear(&up_cp_handle);
	atomic_clear(&cp_busy);
}

enum relay_cp_result relay_cp_request(uint8_t value)
{
	struct relay_evt evt = {
		.type = RELAY_EVT_CP_WRITE,
		.cp_value = value,
	};

	if (atomic_get(&up_cp_handle) == 0) {
		return RELAY_CP_NO_UPSTREAM;
	}
	if (!atomic_cas(&cp_busy, 0, 1)) {
		return RELAY_CP_BUSY;
	}
	if (relay_post(&evt) != 0) {
		/* Not queued: no write will clear the flag. */
		atomic_clear(&cp_busy);
		return RELAY_CP_BUSY;
	}
	return RELAY_CP_ACCEPTED;
}

void relay_cp_done(uint8_t err)
{
	struct relay_evt evt = {
		.type = RELAY_EVT_CP_WRITE_DONE,
		.err = err,
	};

	atomic_clear(&cp_busy);
	if (err) {
		diag_count(DIAG_CP_ERR);
	}
	(void)relay_post(&evt);
}

void cp_on_write(uint8_t value)
{
	uint16_t handle = (uint16_t)atomic_get(&up_cp_handle);
	struct bt_conn *up_conn = up_conn_usable();
	int err;

	if (up_conn == NULL || handle == 0) {
		/* Downstream already got success; log and count. */
		LOG_WRN("Control Point 0x%02x: upstream gone", value);
		diag_count(DIAG_CP_ERR);
		atomic_clear(&cp_busy);
		return;
	}

	err = upstream_cp_write(up_conn, handle, value);
	if (err) {
		/* No callback follows. */
		LOG_WRN("Control Point 0x%02x: upstream write failed (err %d)", value, err);
		diag_count(DIAG_CP_ERR);
		atomic_clear(&cp_busy);
		return;
	}

	LOG_INF("Control Point 0x%02x: writing upstream", value);
}

void cp_on_write_done(int err)
{
	if (err) {
		LOG_WRN("Control Point: upstream answered error 0x%02x", err);
	} else {
		LOG_INF("Control Point: upstream write done");
	}
}
