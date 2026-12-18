/*
 * Relay state machine on relay_wq. See relay.h, docs/design.md sections 2
 * and 5, and docs/detailed-design.md sections 3 to 7 and 10.
 *
 * Stage 3: the relay.
 *   ADVERTISING --downstream connected--> SCANNING
 *   SCANNING --candidate--> CONNECTING --subscribed--> RELAYING
 *   CONNECTING --no HRS / failure / timeout--> SCANNING (peer skipped)
 *   RELAYING <--no notification for a while / notification--> NO_SIGNAL
 *   RELAYING, NO_SIGNAL --upstream lost--> SCANNING
 *   RELAYING, NO_SIGNAL --downstream lost--> HOLDING (upstream kept)
 *   HOLDING --downstream connected--> RELAYING
 *   HOLDING --hold time / upstream lost--> ADVERTISING
 *   SCANNING, CONNECTING --downstream lost--> ADVERTISING
 * Rescan, shutdown and the relay session sounds come with the UI (stage 4).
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
#include <zephyr/sys/printk.h>

#include "downstream.h"
#include "relay.h"
#include "ui.h"
#include "upstream.h"

LOG_MODULE_REGISTER(relay, CONFIG_APP_LOG_LEVEL);

/* Lower than the main thread (0), so Bluetooth work never delays
 * safety_poll(); preemptive, so it never holds the CPU until it yields. */
#define RELAY_WQ_PRIORITY K_PRIO_PREEMPT(5)

/* Event queue between Bluetooth callbacks and relay_wq (proposed size). */
#define RELAY_EVT_QUEUE_LEN 16

/* Largest notification at ATT MTU 23 (design section 5). */
#define FWD_MAX_LEN 20

/* Retry when the scan cannot be started. */
#define SCAN_RETRY_MS 1000

/* Send retries after -ENOMEM (detailed design section 6). */
#define SEND_RETRY_MS  20
#define SEND_RETRY_MAX 3

/* A sent notification normally completes within a few connection events.
 * If the completion has not come after this, one more may be sent. */
#define TX_GUARD_MS 1000

/*
 * Notifications handed to the stack and not completed yet. Normally 1;
 * the guard allows a second one, never more, so with
 * CONFIG_BT_ATT_TX_COUNT=5 at least 3 ATT buffers stay free for upstream
 * requests and downstream responses (detailed design section 6).
 */
#define TX_INFLIGHT_MAX 2
BUILD_ASSERT(CONFIG_BT_ATT_TX_COUNT >= TX_INFLIGHT_MAX + 3,
	     "keep at least 3 ATT buffers free next to the notifications in flight");

/* Relay check period: no-signal state (detailed design section 10). */
#define RELAY_CHECK_MS 1000

/* Diagnostic counters are logged at this period (design section 8). */
#define DIAG_PERIOD_MS 60000

struct fwd_item {
	uint8_t len;
	uint8_t data[FWD_MAX_LEN];
};

K_THREAD_STACK_DEFINE(relay_wq_stack, CONFIG_APP_RELAY_WQ_STACK_SIZE);
static struct k_work_q relay_wq;

K_MSGQ_DEFINE(relay_evt_q, sizeof(struct relay_evt), RELAY_EVT_QUEUE_LEN, 4);
K_MSGQ_DEFINE(fwd_q, sizeof(struct fwd_item), CONFIG_APP_FWD_QUEUE_LEN, 1);

/* Diagnostic counters (design section 8), updated from any thread. */
static atomic_t cnt_rx;
static atomic_t cnt_sent;
static atomic_t cnt_drop_full;
static atomic_t cnt_drop_long;
static atomic_t cnt_drop_no_down;
static atomic_t cnt_send_err;
static atomic_t cnt_cp_err;
static atomic_t cnt_evt_full;

/*
 * Published for other threads. Written on relay_wq, except where noted;
 * callbacks read relay data only through these.
 */
static atomic_t state = ATOMIC_INIT(RELAY_ADVERTISING);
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

/* State machine data, touched only on relay_wq. */
static struct bt_conn *down_conn;
static bool bt_ready;
static bool adv_wanted;
static bool adv_fast;
/* Starting advertising failed; retried when a connection object is freed. */
static bool adv_failed;

/* Upstream: the reference from bt_conn_le_create(), held until
 * up_conn_gone() (docs/detailed-design.md section 5.2). */
static struct bt_conn *up_conn;
static bt_addr_le_t up_addr;
/* A disconnect of up_conn was requested; ignore its other events. */
static bool up_closing;
/* The last upstream link failure (lost before subscribing). A peer is
 * skipped only when it fails twice in a row. */
/* Relay session (docs/design.md 2.4), relay_wq only. */
static bool session_active;
static uint32_t last_sent;
static uint8_t lost_warnings;

static bt_addr_le_t link_fail_addr;
static bool link_fail_pending;

/* Send slot: one item taken out of fwd_q (detailed design section 6). */
static struct fwd_item slot;
static bool slot_full;
static uint8_t send_retries;
/* Log the first forwarded notification after entering RELAYING. */
static bool first_fwd_logged;

static void up_conn_gone(struct bt_conn *conn, uint8_t reason);
static void up_close(void);
static void up_link_failed(const char *when, uint8_t err);
static void evt_work_handler(struct k_work *work);
static void init_work_handler(struct k_work *work);
static void subscribe_timeout_handler(struct k_work *work);
static void adv_slow_handler(struct k_work *work);
static void connect_timeout_handler(struct k_work *work);
static void scan_retry_handler(struct k_work *work);
static void send_handler(struct k_work *work);
static void tx_guard_handler(struct k_work *work);
static void relay_check_handler(struct k_work *work);
static void hold_handler(struct k_work *work);
static void diag_handler(struct k_work *work);

static K_WORK_DEFINE(evt_work, evt_work_handler);
static K_WORK_DEFINE(init_work, init_work_handler);
static K_WORK_DELAYABLE_DEFINE(subscribe_timeout_work, subscribe_timeout_handler);
static K_WORK_DELAYABLE_DEFINE(adv_slow_work, adv_slow_handler);
static K_WORK_DELAYABLE_DEFINE(connect_timeout_work, connect_timeout_handler);
static K_WORK_DELAYABLE_DEFINE(scan_retry_work, scan_retry_handler);
static K_WORK_DELAYABLE_DEFINE(send_work, send_handler);
static K_WORK_DELAYABLE_DEFINE(tx_guard_work, tx_guard_handler);
static K_WORK_DELAYABLE_DEFINE(relay_check_work, relay_check_handler);
static K_WORK_DELAYABLE_DEFINE(hold_work, hold_handler);
static K_WORK_DELAYABLE_DEFINE(diag_work, diag_handler);

static const char *const state_names[] = {
	[RELAY_ADVERTISING] = "ADVERTISING",
	[RELAY_SCANNING] = "SCANNING",
	[RELAY_CONNECTING] = "CONNECTING",
	[RELAY_RELAYING] = "RELAYING",
	[RELAY_NO_SIGNAL] = "NO_SIGNAL",
	[RELAY_HOLDING] = "HOLDING",
};

uint32_t relay_sent_count(void)
{
	return (uint32_t)atomic_get(&cnt_sent);
}

const char *relay_state_name(enum relay_state s)
{
	if ((unsigned int)s >= ARRAY_SIZE(state_names)) {
		return "?";
	}
	return state_names[s];
}

enum relay_state relay_state_get(void)
{
	return (enum relay_state)atomic_get(&state);
}

static void session_end(void)
{
	if (session_active) {
		LOG_INF("relay session ended");
	}
	session_active = false;
	lost_warnings = 0;
}

/* A notification went downstream: start the session or say that heart
 * rate is back. */
static void session_sent(void)
{
	last_sent = k_uptime_get_32();
	if (!session_active) {
		session_active = true;
		lost_warnings = 0;
		LOG_INF("relay session started");
		ui_sound(UI_SOUND_RELAY_STARTED);
	} else if (lost_warnings > 0) {
		lost_warnings = 0;
		LOG_INF("heart rate back");
		ui_sound(UI_SOUND_HR_BACK);
	}
}

/* From the 1 s check, while downstream is connected. */
static void session_check(void)
{
	uint32_t gap = k_uptime_get_32() - last_sent;

	if (!session_active || lost_warnings >= 2) {
		return;
	}
	if ((lost_warnings == 0 && gap >= CONFIG_APP_NO_SIGNAL_WARN_S * 1000U) ||
	    (lost_warnings == 1 &&
	     gap >= (CONFIG_APP_NO_SIGNAL_WARN_S + CONFIG_APP_NO_SIGNAL_WARN_REPEAT_S) * 1000U)) {
		lost_warnings++;
		LOG_INF("heart rate lost for %u s", gap / 1000);
		ui_sound(UI_SOUND_HR_LOST);
	}
}

static void set_state(enum relay_state next)
{
	enum relay_state prev = relay_state_get();

	/* Downstream gone and upstream released: the ride is over. */
	if (next == RELAY_ADVERTISING) {
		session_end();
	}

	if (prev != next) {
		atomic_set(&state, next);
		LOG_INF("%s -> %s", relay_state_name(prev), relay_state_name(next));
	}
}

/* "06 48 ..." for len bytes, with the terminating NUL. */
#define HEX_STR_LEN(len) ((len) * 3 + 1)

static void hex_str(char *out, size_t size, const uint8_t *data, size_t len)
{
	size_t pos = 0;

	out[0] = '\0';
	for (size_t i = 0; i < len && pos + 3 < size; i++) {
		pos += snprintk(&out[pos], size - pos, i ? " %02x" : "%02x", data[i]);
	}
}

/* ---------- Advertising ---------- */

/* Advertise fast now, slow after CONFIG_APP_ADV_FAST_PERIOD_S. */
static void adv_begin(void)
{
	adv_wanted = true;
	adv_fast = true;
	adv_failed = downstream_adv_start(true) != 0;
	if (!adv_failed) {
		k_work_reschedule_for_queue(&relay_wq, &adv_slow_work,
					    K_SECONDS(CONFIG_APP_ADV_FAST_PERIOD_S));
	}
	/* On failure (for example no free connection object yet), the next
	 * RELAY_EVT_CONN_RECYCLED retries. */
}

static void adv_end(void)
{
	adv_wanted = false;
	adv_failed = false;
	(void)k_work_cancel_delayable(&adv_slow_work);
	(void)downstream_adv_stop();
}

static void adv_slow_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (adv_wanted && adv_fast) {
		adv_fast = false;
		adv_failed = downstream_adv_start(false) != 0;
	}
}

/* ---------- Forwarding (design section 5, detailed design section 6) ---------- */

static void update_down_ready(void)
{
	atomic_set(&down_ready, down_conn != NULL && downstream_subscribed(down_conn));
}

/*
 * Drop waiting notifications (FR-105). When downstream is lost, the
 * notification in flight is forgotten too: its completion is not reported
 * for a link that is gone.
 */
static void fwd_flush(bool down_lost)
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

static void enter_relaying(void)
{
	/* The no-signal time starts now, so RELAYING never falls straight
	 * into NO_SIGNAL. */
	atomic_set(&last_rx, (atomic_val_t)k_uptime_get_32());
	first_fwd_logged = false;
	set_state(RELAY_RELAYING);
}

static void send_handler(struct k_work *work)
{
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
			atomic_inc(&cnt_drop_no_down);
			slot_full = false;
			continue;
		}

		/* Second length check: what downstream can carry (FR-103). */
		if (slot.len > bt_gatt_get_mtu(down_conn) - 3) {
			atomic_inc(&cnt_drop_long);
			slot_full = false;
			continue;
		}

		atomic_inc(&tx_inflight);
		err = downstream_notify(down_conn, slot.data, slot.len,
					(void *)(uintptr_t)atomic_get(&tx_gen));
		if (err == 0) {
			char hex[HEX_STR_LEN(FWD_MAX_LEN)];

			atomic_inc(&cnt_sent);
			session_sent();
			hex_str(hex, sizeof(hex), slot.data, slot.len);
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

		atomic_inc(&cnt_send_err);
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

	atomic_inc(&cnt_rx);
	atomic_set(&last_rx, (atomic_val_t)k_uptime_get_32());

	/* First length check: the buffer size. */
	if (len > FWD_MAX_LEN) {
		atomic_inc(&cnt_drop_long);
		return;
	}
	if (!atomic_get(&down_ready)) {
		atomic_inc(&cnt_drop_no_down);
		return;
	}

	item.len = (uint8_t)len;
	memcpy(item.data, data, len);

	/* Drop the oldest when full (FR-104). The notification callback is
	 * the only producer, so the second put cannot fail. */
	if (k_msgq_put(&fwd_q, &item, K_NO_WAIT) != 0) {
		struct fwd_item old;

		(void)k_msgq_get(&fwd_q, &old, K_NO_WAIT);
		atomic_inc(&cnt_drop_full);
		(void)k_msgq_put(&fwd_q, &item, K_NO_WAIT);
	}

	/* Does not move a pending send retry forward. */
	(void)k_work_schedule_for_queue(&relay_wq, &send_work, K_NO_WAIT);
}

/* ---------- No-signal check, hold, diagnostics ---------- */

static void relay_check_handler(struct k_work *work)
{
	uint32_t age = k_uptime_get_32() - (uint32_t)atomic_get(&last_rx);
	enum relay_state st = relay_state_get();

	ARG_UNUSED(work);

	/* For display only: never disconnects (FR-106). */
	if (st == RELAY_RELAYING && age >= CONFIG_APP_NO_SIGNAL_MS) {
		set_state(RELAY_NO_SIGNAL);
	} else if (st == RELAY_NO_SIGNAL && age < CONFIG_APP_NO_SIGNAL_MS) {
		set_state(RELAY_RELAYING);
	}

	if (down_conn != NULL) {
		session_check();
		k_work_reschedule_for_queue(&relay_wq, &relay_check_work, K_MSEC(RELAY_CHECK_MS));
	}
}

static void hold_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (relay_state_get() != RELAY_HOLDING) {
		return;
	}

	LOG_INF("bike computer not back in %d s, releasing upstream",
	        CONFIG_APP_HOLD_MS / 1000);
	/* Advertising keeps running; up_conn_gone() follows. */
	set_state(RELAY_ADVERTISING);
	up_close();
}

static void diag_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	LOG_INF("stats rx %ld sent %ld drop full %ld long %ld no-down %ld send-err %ld "
	        "cp-err %ld evt-full %ld",
	        (long)atomic_get(&cnt_rx), (long)atomic_get(&cnt_sent),
	        (long)atomic_get(&cnt_drop_full), (long)atomic_get(&cnt_drop_long),
	        (long)atomic_get(&cnt_drop_no_down), (long)atomic_get(&cnt_send_err),
	        (long)atomic_get(&cnt_cp_err), (long)atomic_get(&cnt_evt_full));

	k_work_reschedule_for_queue(&relay_wq, &diag_work, K_MSEC(DIAG_PERIOD_MS));
}

/* ---------- Upstream ---------- */

static void scan_begin(void)
{
	(void)k_work_cancel_delayable(&scan_retry_work);
	if (upstream_scan_start() != 0) {
		k_work_reschedule_for_queue(&relay_wq, &scan_retry_work, K_MSEC(SCAN_RETRY_MS));
	}
}

static void scan_end(void)
{
	(void)k_work_cancel_delayable(&scan_retry_work);
	(void)upstream_scan_stop();
}

static void scan_retry_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (relay_state_get() == RELAY_SCANNING) {
		scan_begin();
	}
}

/* Ask for the upstream link to close. up_conn_gone() follows from a
 * callback, or is called here if the stack refuses. */
static void up_close(void)
{
	int err;

	if (up_conn == NULL || up_closing) {
		return;
	}

	up_closing = true;
	err = bt_conn_disconnect(up_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	if (err) {
		/* -ENOTCONN: already gone, no callback follows. */
		if (err == -ENOTCONN) {
			LOG_DBG("upstream already disconnected");
		} else {
			LOG_WRN("upstream disconnect returned %d", err);
		}
		up_conn_gone(up_conn, 0);
	}
}

static bool up_link_alive(void)
{
	struct bt_conn_info info;

	return up_conn != NULL && bt_conn_get_info(up_conn, &info) == 0 &&
	       info.state == BT_CONN_STATE_CONNECTED;
}

/*
 * The link failed before the subscription (not established, or lost
 * during discovery or subscription). Often a radio problem, not the
 * peer's fault: skip the peer only if it also failed the time before, so
 * a peer that never works is not retried in a tight loop.
 */
static void up_link_failed(const char *when, uint8_t err)
{
	char addr[BT_ADDR_LE_STR_LEN];

	bt_addr_le_to_str(&up_addr, addr, sizeof(addr));
	if (link_fail_pending && bt_addr_le_eq(&link_fail_addr, &up_addr)) {
		LOG_WRN("upstream %s link failed again %s (err 0x%02x), skipped for %d s", addr,
		        when, err, CONFIG_APP_UP_SKIP_MS / 1000);
		upstream_skip_add(&up_addr);
		link_fail_pending = false;
	} else {
		LOG_WRN("upstream %s link failed %s (err 0x%02x), retrying", addr, when, err);
		bt_addr_le_copy(&link_fail_addr, &up_addr);
		link_fail_pending = true;
	}
}

/* The candidate failed (no HRS, an error, or too slow): skip it, then
 * scan again once the link is gone. */
static void up_fail(const char *why)
{
	char addr[BT_ADDR_LE_STR_LEN];

	bt_addr_le_to_str(&up_addr, addr, sizeof(addr));
	LOG_WRN("upstream %s failed: %s, skipped for %d s", addr, why,
	        CONFIG_APP_UP_SKIP_MS / 1000);
	upstream_skip_add(&up_addr);
	up_close();
}

/* The single place where the upstream reference is released
 * (docs/detailed-design.md section 5.3). Idempotent. */
static void up_conn_gone(struct bt_conn *conn, uint8_t reason)
{
	if (conn == NULL || conn != up_conn) {
		return;
	}

	LOG_INF("upstream gone (reason 0x%02x)", reason);

	/* Lost by itself before the subscription: count it as a link
	 * failure, whichever of the events came first. */
	if (!up_closing && relay_state_get() == RELAY_CONNECTING) {
		up_link_failed("before subscribing", reason);
	}

	bt_conn_unref(up_conn);
	up_conn = NULL;
	up_closing = false;
	(void)k_work_cancel_delayable(&connect_timeout_work);
	fwd_flush(false);
	atomic_clear(&up_cp_handle);
	atomic_clear(&cp_busy);

	if (relay_state_get() == RELAY_HOLDING) {
		/* Nothing left to hold for the bike computer. */
		(void)k_work_cancel_delayable(&hold_work);
		set_state(RELAY_ADVERTISING);
	} else if (down_conn != NULL) {
		set_state(RELAY_SCANNING);
		scan_begin();
	}
}

static void connect_timeout_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (relay_state_get() == RELAY_CONNECTING && up_conn != NULL && !up_closing) {
		up_fail("not finished in time");
	}
}

static void on_up_candidate(const struct relay_up_candidate *cand)
{
	char addr[BT_ADDR_LE_STR_LEN];

	if (relay_state_get() != RELAY_SCANNING || up_conn != NULL) {
		return;
	}

	bt_addr_le_to_str(&cand->addr, addr, sizeof(addr));
	LOG_INF("candidate %s rssi %d via %s", addr, cand->rssi,
	        cand->apple ? "Apple overflow area" : "HRS UUID");
	if (cand->apple) {
		/* D-12: record the overflow area layout. */
		char hex[HEX_STR_LEN(UPSTREAM_MFG_LOG_MAX)];

		hex_str(hex, sizeof(hex), cand->mfg, cand->mfg_len);
		LOG_INF("apple mfg data: %s", hex);
	}

	scan_end();
	bt_addr_le_copy(&up_addr, &cand->addr);

	if (upstream_connect(&cand->addr, &up_conn) != 0) {
		up_conn = NULL;
		upstream_skip_add(&cand->addr);
		scan_begin();
		return;
	}

	set_state(RELAY_CONNECTING);
	k_work_reschedule_for_queue(&relay_wq, &connect_timeout_work,
				    K_MSEC(CONFIG_APP_UP_CONNECT_TIMEOUT_MS));
}

static void on_up_connected(struct bt_conn *conn, uint8_t err)
{
	if (conn != up_conn) {
		return;
	}

	if (err) {
		/* Failed (for example 0x3E, not established), or cancelled
		 * before it was established. up_conn_gone() counts a failure
		 * that was not our own cancel. */
		up_conn_gone(conn, err);
		return;
	}

	if (up_closing) {
		return;
	}

	LOG_INF("upstream connected, discovering HRS");
	if (upstream_discover(up_conn) != 0) {
		up_fail("discovery start");
	}
}

static void on_up_discovered(struct bt_conn *conn, int err, const struct upstream_hrs *hrs)
{
	if (conn != up_conn || up_closing) {
		return;
	}

	/* A link lost during discovery also ends it, reported as "not
	 * found" or as an error: that is not the peer lacking HRS. */
	if (!up_link_alive()) {
		up_link_failed("during discovery", 0);
		up_close();
		return;
	}

	if (err == -ENOENT) {
		up_fail("no HRS");
		return;
	}
	if (err || hrs->hrm_value == 0 || hrs->hrm_ccc == 0) {
		LOG_WRN("discovery err %d, 0x2A37 %u, CCC %u", err, hrs->hrm_value,
		        hrs->hrm_ccc);
		up_fail("discovery");
		return;
	}

	LOG_INF("HRS found: 0x2A37 %u, CCC %u, 0x2A39 %u", hrs->hrm_value,
	        hrs->hrm_ccc, hrs->cp_value);
	atomic_set(&up_cp_handle, hrs->cp_value);

	if (upstream_subscribe(up_conn, hrs) != 0) {
		up_fail("subscribe start");
	}
}

static void on_up_subscribed(struct bt_conn *conn, int err)
{
	if (conn != up_conn || up_closing) {
		return;
	}

	if (err && !up_link_alive()) {
		up_link_failed("during subscription", err);
		up_close();
		return;
	}
	if (err) {
		LOG_WRN("subscription err 0x%02x", err);
		up_fail("subscription");
		return;
	}

	link_fail_pending = false;
	(void)k_work_cancel_delayable(&connect_timeout_work);
	LOG_INF("subscribed to upstream 0x2A37");
	enter_relaying();
}

/* ---------- Control Point (design 3.4, detailed design 7) ---------- */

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
		atomic_inc(&cnt_cp_err);
	}
	(void)relay_post(&evt);
}

static void on_cp_write(uint8_t value)
{
	uint16_t handle = (uint16_t)atomic_get(&up_cp_handle);
	int err;

	if (up_conn == NULL || up_closing || handle == 0) {
		/* Downstream already got success; log and count. */
		LOG_WRN("Control Point 0x%02x: upstream gone", value);
		atomic_inc(&cnt_cp_err);
		atomic_clear(&cp_busy);
		return;
	}

	err = upstream_cp_write(up_conn, handle, value);
	if (err) {
		/* No callback follows. */
		LOG_WRN("Control Point 0x%02x: upstream write failed (err %d)", value, err);
		atomic_inc(&cnt_cp_err);
		atomic_clear(&cp_busy);
		return;
	}

	LOG_INF("Control Point 0x%02x: writing upstream", value);
}

static void on_cp_write_done(int err)
{
	if (err) {
		LOG_WRN("Control Point: upstream answered error 0x%02x", err);
	} else {
		LOG_INF("Control Point: upstream write done");
	}
}

/* ---------- Downstream events ---------- */

static void on_down_connected(struct bt_conn *conn)
{
	char addr[BT_ADDR_LE_STR_LEN];

	if (down_conn != NULL) {
		/* Advertising stops on the first connection, so this should not
		 * happen; refuse a second downstream anyway (FR-203). */
		LOG_WRN("second downstream refused");
		(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return;
	}

	down_conn = bt_conn_ref(conn);
	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
	LOG_INF("downstream connected %s", addr);

	adv_end();
	update_down_ready();
	k_work_reschedule_for_queue(&relay_wq, &subscribe_timeout_work,
				    K_MSEC(CONFIG_APP_DOWN_SUBSCRIBE_TIMEOUT_MS));
	k_work_reschedule_for_queue(&relay_wq, &relay_check_work, K_MSEC(RELAY_CHECK_MS));

	if (relay_state_get() == RELAY_HOLDING) {
		/* Bike computer back within the hold time: keep upstream and the
		 * session; the gap restarts now, so no sound (design 2.4). */
		(void)k_work_cancel_delayable(&hold_work);
		last_sent = k_uptime_get_32();
		enter_relaying();
	} else {
		set_state(RELAY_SCANNING);
		scan_begin();
	}
}

static void on_down_disconnected(struct bt_conn *conn, uint8_t reason)
{
	enum relay_state st = relay_state_get();

	if (conn != down_conn) {
		/* Late event for a connection we no longer hold. */
		return;
	}

	LOG_INF("downstream disconnected (reason 0x%02x)", reason);

	(void)k_work_cancel_delayable(&subscribe_timeout_work);
	(void)k_work_cancel_delayable(&relay_check_work);
	bt_conn_unref(down_conn);
	down_conn = NULL;
	update_down_ready();
	fwd_flush(true);

	if (st == RELAY_RELAYING || st == RELAY_NO_SIGNAL) {
		/* Keep the phone for a while: the bike computer may come back
		 * (a short drop, or the rider stopped). */
		set_state(RELAY_HOLDING);
		k_work_reschedule_for_queue(&relay_wq, &hold_work, K_MSEC(CONFIG_APP_HOLD_MS));
	} else {
		set_state(RELAY_ADVERTISING);
		scan_end();
		up_close();
	}

	adv_begin();
}

static void on_down_ccc_changed(void)
{
	bool was_ready = atomic_get(&down_ready);

	update_down_ready();
	if (down_conn == NULL || !downstream_subscribed(down_conn)) {
		if (was_ready) {
			LOG_INF("downstream unsubscribed");
			fwd_flush(false);
		}
		return;
	}

	if (!was_ready) {
		LOG_INF("downstream subscribed");
	}
	(void)k_work_cancel_delayable(&subscribe_timeout_work);
}

static void subscribe_timeout_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (down_conn == NULL || downstream_subscribed(down_conn)) {
		return;
	}

	/* FR-204: a peer that does not subscribe must not block the device.
	 * The disconnected event then does the cleanup. */
	LOG_WRN("downstream did not subscribe, disconnecting");
	(void)bt_conn_disconnect(down_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

static void on_conn_recycled(void)
{
	/* A connection object became free: retry advertising if it failed. */
	if (adv_wanted && adv_failed) {
		adv_begin();
	}
}

/* ---------- Event dispatch ---------- */

/* Manual rescan (docs/design.md 2.2, the "Manual rescan" rows). */
static void on_rescan(void)
{
	session_end();

	switch (relay_state_get()) {
	case RELAY_ADVERTISING:
		LOG_INF("rescan: no bike computer, nothing to do");
		return;
	case RELAY_HOLDING:
		LOG_INF("rescan: releasing upstream");
		(void)k_work_cancel_delayable(&hold_work);
		/* Advertising keeps running; up_conn_gone() follows. */
		set_state(RELAY_ADVERTISING);
		up_close();
		return;
	case RELAY_SCANNING:
		LOG_INF("rescan: skip list cleared, scanning again");
		upstream_skip_clear();
		link_fail_pending = false;
		scan_end();
		scan_begin();
		return;
	case RELAY_CONNECTING:
	case RELAY_RELAYING:
	case RELAY_NO_SIGNAL:
		LOG_INF("rescan: skip list cleared, dropping upstream");
		upstream_skip_clear();
		link_fail_pending = false;
		/* up_conn_gone() goes back to SCANNING: downstream is still here. */
		up_close();
		return;
	}
}

void relay_rescan(void)
{
	struct relay_evt evt = { .type = RELAY_EVT_RESCAN };

	(void)relay_post(&evt);
}

static void handle_evt(const struct relay_evt *evt)
{
	switch (evt->type) {
	case RELAY_EVT_DOWN_CONNECTED:
		on_down_connected(evt->conn);
		break;
	case RELAY_EVT_DOWN_DISCONNECTED:
		on_down_disconnected(evt->conn, evt->reason);
		break;
	case RELAY_EVT_DOWN_CCC_CHANGED:
		on_down_ccc_changed();
		break;
	case RELAY_EVT_CONN_RECYCLED:
		on_conn_recycled();
		break;
	case RELAY_EVT_UP_CANDIDATE:
		on_up_candidate(&evt->cand);
		break;
	case RELAY_EVT_UP_CONNECTED:
		on_up_connected(evt->conn, evt->reason);
		break;
	case RELAY_EVT_UP_GONE:
		up_conn_gone(evt->conn, evt->reason);
		break;
	case RELAY_EVT_UP_DISCOVERED:
		on_up_discovered(evt->conn, evt->err, &evt->hrs);
		break;
	case RELAY_EVT_UP_SUBSCRIBED:
		on_up_subscribed(evt->conn, evt->err);
		break;
	case RELAY_EVT_CP_WRITE:
		on_cp_write(evt->cp_value);
		break;
	case RELAY_EVT_CP_WRITE_DONE:
		on_cp_write_done(evt->err);
		break;
	case RELAY_EVT_RESCAN:
		on_rescan();
		break;
	}
}

static void evt_work_handler(struct k_work *work)
{
	struct relay_evt evt;

	ARG_UNUSED(work);

	while (k_msgq_get(&relay_evt_q, &evt, K_NO_WAIT) == 0) {
		if (bt_ready) {
			handle_evt(&evt);
		}
		if (evt.conn != NULL) {
			bt_conn_unref(evt.conn);
		}
	}
}

int relay_post(const struct relay_evt *evt)
{
	if (k_msgq_put(&relay_evt_q, evt, K_NO_WAIT) != 0) {
		atomic_inc(&cnt_evt_full);
		LOG_WRN("event queue full, event %d dropped", evt->type);
		if (evt->conn != NULL) {
			bt_conn_unref(evt->conn);
		}
		return -ENOMSG;
	}

	(void)k_work_submit_to_queue(&relay_wq, &evt_work);
	return 0;
}

/* ---------- Start ---------- */

static void init_work_handler(struct k_work *work)
{
	bt_addr_le_t addr;
	size_t count = 1;
	char addr_str[BT_ADDR_LE_STR_LEN];
	int err;

	ARG_UNUSED(work);

	/* Synchronous: waits on relay_wq, never on the main thread. */
	err = bt_enable(NULL);
	if (err) {
		LOG_ERR("Bluetooth init failed (err %d)", err);
		return;
	}

	err = downstream_init();
	if (err) {
		return;
	}

	/* FR-202: the address must not change; log it to check across resets. */
	bt_id_get(&addr, &count);
	if (count > 0) {
		bt_addr_le_to_str(&addr, addr_str, sizeof(addr_str));
		LOG_INF("Bluetooth ready, address %s", addr_str);
	}

	bt_ready = true;
	set_state(RELAY_ADVERTISING);
	adv_begin();
	k_work_reschedule_for_queue(&relay_wq, &diag_work, K_MSEC(DIAG_PERIOD_MS));
}

int relay_init(void)
{
	const struct k_work_queue_config cfg = {
		.name = "relay_wq",
	};

	k_work_queue_start(&relay_wq, relay_wq_stack, K_THREAD_STACK_SIZEOF(relay_wq_stack),
			   RELAY_WQ_PRIORITY, &cfg);

	return k_work_submit_to_queue(&relay_wq, &init_work) < 0 ? -EIO : 0;
}
