/*
 * Relay state machine on relay_wq. See relay.h, docs/design.md sections 2
 * and 5, and docs/detailed-design.md sections 3 to 7 and 10.
 *
 *   ADVERTISING --downstream connected--> SCANNING
 *   SCANNING --candidate--> CONNECTING --subscribed--> RELAYING
 *   CONNECTING --no HRS / failure / timeout--> SCANNING (peer skipped)
 *   RELAYING <--no notification for a while / notification--> NO_SIGNAL
 *   RELAYING, NO_SIGNAL --upstream lost--> SCANNING
 *   RELAYING, NO_SIGNAL --downstream lost--> HOLDING (upstream kept)
 *   HOLDING --downstream connected--> RELAYING
 *   HOLDING --hold time / upstream lost--> ADVERTISING
 *   SCANNING, CONNECTING --downstream lost--> ADVERTISING
 *   Manual rescan: see on_rescan(). Power off: see on_shutdown().
 *
 * This file holds the state, the downstream connection, the event
 * dispatch and the timers of the state machine. Forwarding and the
 * Control Point are in relay_fwd.c, the upstream steps in relay_up.c
 * (relay_internal.h).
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

#include "relay/downstream.h"
#include "relay/relay.h"
#include "relay/relay_internal.h"
#include "relay/upstream.h"
#include "system/diag.h"
#include "ui/ui.h"

LOG_MODULE_REGISTER(relay, CONFIG_APP_LOG_LEVEL);

/* Lower than the main thread (0), so Bluetooth work never delays
 * safety_poll(); preemptive, so it never holds the CPU until it yields. */
#define RELAY_WQ_PRIORITY K_PRIO_PREEMPT(5)

/* Event queue between Bluetooth callbacks and relay_wq (proposed size). */
#define RELAY_EVT_QUEUE_LEN 16

/* Relay check period: no-signal state (detailed design section 10). */
#define RELAY_CHECK_MS 1000

K_THREAD_STACK_DEFINE(relay_wq_stack, CONFIG_APP_RELAY_WQ_STACK_SIZE);
struct k_work_q relay_wq;

K_MSGQ_DEFINE(relay_evt_q, sizeof(struct relay_evt), RELAY_EVT_QUEUE_LEN, 4);

/* Published for other threads. Written on relay_wq. */
static atomic_t state = ATOMIC_INIT(RELAY_ADVERTISING);

/* State machine data, touched only on relay_wq. */
static struct bt_conn *down_conn;
static bool bt_ready;
static bool adv_wanted;
static bool adv_fast;
/* Starting advertising failed; retried when a connection object is freed. */
static bool adv_failed;

/* Power off requested (relay_shutdown()): nothing restarts; given once
 * both links are released. */
static bool shutting_down;
static K_SEM_DEFINE(shutdown_sem, 0, 1);

/* Relay session (docs/design.md 2.4), relay_wq only. */
static bool session_active;
static uint32_t last_sent;
static uint8_t lost_warnings;
/* Play "heart rate back" with the next notification: set by a "heart rate
 * lost" sound or a manual rescan during the session. */
static bool back_pending;

static void evt_work_handler(struct k_work *work);
static void init_work_handler(struct k_work *work);
static void subscribe_timeout_handler(struct k_work *work);
static void adv_slow_handler(struct k_work *work);
static void relay_check_handler(struct k_work *work);
static void hold_handler(struct k_work *work);

static K_WORK_DEFINE(evt_work, evt_work_handler);
static K_WORK_DEFINE(init_work, init_work_handler);
static K_WORK_DELAYABLE_DEFINE(subscribe_timeout_work, subscribe_timeout_handler);
static K_WORK_DELAYABLE_DEFINE(adv_slow_work, adv_slow_handler);
static K_WORK_DELAYABLE_DEFINE(relay_check_work, relay_check_handler);
static K_WORK_DELAYABLE_DEFINE(hold_work, hold_handler);

static const char *const state_names[] = {
	[RELAY_ADVERTISING] = "ADVERTISING",
	[RELAY_SCANNING] = "SCANNING",
	[RELAY_CONNECTING] = "CONNECTING",
	[RELAY_RELAYING] = "RELAYING",
	[RELAY_NO_SIGNAL] = "NO_SIGNAL",
	[RELAY_HOLDING] = "HOLDING",
};

/* Heart rate notifications sent downstream (relay_session_sent()). */
static atomic_t hr_sent;

uint32_t relay_sent_count(void)
{
	return (uint32_t)atomic_get(&hr_sent);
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
	back_pending = false;
}

/* A notification went downstream: start the session or say that heart
 * rate is back. */
void relay_session_sent(void)
{
	atomic_inc(&hr_sent);
	last_sent = k_uptime_get_32();
	if (!session_active) {
		session_active = true;
		lost_warnings = 0;
		back_pending = false;
		LOG_INF("relay session started");
		ui_sound(UI_SOUND_RELAY_STARTED);
	} else if (back_pending) {
		lost_warnings = 0;
		back_pending = false;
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
		back_pending = true;
		LOG_INF("heart rate lost for %u s", gap / 1000);
		ui_sound(UI_SOUND_HR_LOST);
	}
}

void relay_set_state(enum relay_state next)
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

void relay_hex_str(char *out, size_t size, const uint8_t *data, size_t len)
{
	size_t pos = 0;

	out[0] = '\0';
	for (size_t i = 0; i < len && pos + 3 < size; i++) {
		pos += snprintk(&out[pos], size - pos, i ? " %02x" : "%02x", data[i]);
	}
}

struct bt_conn *relay_down_conn(void)
{
	return down_conn;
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

void relay_enter_relaying(void)
{
	/* The no-signal time starts now, so RELAYING never falls straight
	 * into NO_SIGNAL. */
	fwd_relaying_started();
	relay_set_state(RELAY_RELAYING);
}

static void shutdown_check(void);

void relay_up_released(void)
{
	if (shutting_down) {
		shutdown_check();
		return;
	}
	if (relay_state_get() == RELAY_HOLDING) {
		/* Nothing left to hold for the bike computer. */
		(void)k_work_cancel_delayable(&hold_work);
		relay_set_state(RELAY_ADVERTISING);
	} else if (down_conn != NULL) {
		relay_set_state(RELAY_SCANNING);
		up_scan_begin();
	}
}

/* ---------- No-signal check, hold ---------- */

static void relay_check_handler(struct k_work *work)
{
	uint32_t age = fwd_rx_age_ms();
	enum relay_state st = relay_state_get();

	ARG_UNUSED(work);

	/* For display only: never disconnects (FR-106). */
	if (st == RELAY_RELAYING && age >= CONFIG_APP_NO_SIGNAL_MS) {
		relay_set_state(RELAY_NO_SIGNAL);
	} else if (st == RELAY_NO_SIGNAL && age < CONFIG_APP_NO_SIGNAL_MS) {
		relay_set_state(RELAY_RELAYING);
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
	relay_set_state(RELAY_ADVERTISING);
	up_close();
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
	fwd_update_down_ready();
	k_work_reschedule_for_queue(&relay_wq, &subscribe_timeout_work,
				    K_MSEC(CONFIG_APP_DOWN_SUBSCRIBE_TIMEOUT_MS));
	k_work_reschedule_for_queue(&relay_wq, &relay_check_work, K_MSEC(RELAY_CHECK_MS));

	if (relay_state_get() == RELAY_HOLDING) {
		/* Bike computer back within the hold time: keep upstream and the
		 * session; the gap restarts now, so no sound (design 2.4). */
		(void)k_work_cancel_delayable(&hold_work);
		last_sent = k_uptime_get_32();
		relay_enter_relaying();
	} else {
		relay_set_state(RELAY_SCANNING);
		up_scan_begin();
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
	diag_disconnected(DIAG_LINK_DOWN, reason);

	(void)k_work_cancel_delayable(&subscribe_timeout_work);
	(void)k_work_cancel_delayable(&relay_check_work);
	bt_conn_unref(down_conn);
	down_conn = NULL;
	fwd_update_down_ready();
	fwd_flush(true);

	if (st == RELAY_RELAYING || st == RELAY_NO_SIGNAL) {
		/* Keep the phone for a while: the bike computer may come back
		 * (a short drop, or the rider stopped). */
		relay_set_state(RELAY_HOLDING);
		k_work_reschedule_for_queue(&relay_wq, &hold_work, K_MSEC(CONFIG_APP_HOLD_MS));
	} else {
		relay_set_state(RELAY_ADVERTISING);
		up_scan_end();
		up_close();
	}

	adv_begin();
}

static void on_down_ccc_changed(void)
{
	bool was_ready = fwd_down_ready();

	fwd_update_down_ready();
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
	/*
	 * The session continues (design 2.4): the rider asked because heart
	 * rate is missing, and a phone app that keeps its link without sending
	 * (AirHRM) connects again at once. The gap restarts now, so "heart rate
	 * lost" comes again after 30 s and 1 min more if nothing arrives, and
	 * "heart rate back" when it does. Leaving for ADVERTISING still ends
	 * the session (relay_set_state()).
	 */
	if (session_active) {
		last_sent = k_uptime_get_32();
		lost_warnings = 0;
		back_pending = true;
	}

	switch (relay_state_get()) {
	case RELAY_ADVERTISING:
		LOG_INF("rescan: no bike computer, nothing to do");
		return;
	case RELAY_HOLDING:
		LOG_INF("rescan: releasing upstream");
		(void)k_work_cancel_delayable(&hold_work);
		/* Advertising keeps running; up_conn_gone() follows. */
		relay_set_state(RELAY_ADVERTISING);
		up_close();
		return;
	case RELAY_SCANNING:
		LOG_INF("rescan: skip list cleared, scanning again");
		up_clear_skips();
		up_scan_end();
		up_scan_begin();
		return;
	case RELAY_CONNECTING:
	case RELAY_RELAYING:
	case RELAY_NO_SIGNAL:
		LOG_INF("rescan: skip list cleared, dropping upstream");
		up_clear_skips();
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

/* ---------- Shutdown before power off (FR-502) ---------- */

static void shutdown_check(void)
{
	if (shutting_down && down_conn == NULL && !up_conn_held()) {
		LOG_INF("shutdown: both links released");
		k_sem_give(&shutdown_sem);
	}
}

static void down_release(void)
{
	(void)k_work_cancel_delayable(&subscribe_timeout_work);
	(void)k_work_cancel_delayable(&relay_check_work);
	bt_conn_unref(down_conn);
	down_conn = NULL;
	fwd_update_down_ready();
	fwd_flush(true);
}

static void on_shutdown(void)
{
	int err;

	if (shutting_down) {
		shutdown_check();
		return;
	}

	LOG_INF("shutdown: disconnecting for power off");
	shutting_down = true;
	session_end();
	adv_end();
	(void)k_work_cancel_delayable(&hold_work);
	up_shutdown();

	if (down_conn != NULL) {
		err = bt_conn_disconnect(down_conn, BT_HCI_ERR_REMOTE_POWER_OFF);
		if (err) {
			/* -ENOTCONN: already gone, no event follows. */
			LOG_WRN("shutdown: downstream disconnect returned %d", err);
			down_release();
		}
	}

	shutdown_check();
}

/* While shutting down, only the releases of the two links are handled:
 * nothing advertises, scans or connects again. */
static void handle_evt_shutdown(const struct relay_evt *evt)
{
	switch (evt->type) {
	case RELAY_EVT_DOWN_DISCONNECTED:
		if (evt->conn == down_conn) {
			LOG_INF("downstream disconnected (reason 0x%02x)", evt->reason);
			diag_disconnected(DIAG_LINK_DOWN, evt->reason);
			down_release();
		}
		break;
	case RELAY_EVT_DOWN_CONNECTED:
		/* Advertising has stopped; refuse a late connection. */
		(void)bt_conn_disconnect(evt->conn, BT_HCI_ERR_REMOTE_POWER_OFF);
		break;
	case RELAY_EVT_UP_CONNECTED:
		/* Cancelled (err set) or established just before the cancel:
		 * up_on_connected() ignores the latter, up_closing is set. */
		up_on_connected(evt->conn, evt->reason);
		break;
	case RELAY_EVT_UP_GONE:
		up_conn_gone(evt->conn, evt->reason);
		break;
	case RELAY_EVT_SHUTDOWN:
		on_shutdown();
		break;
	default:
		break;
	}

	shutdown_check();
}

static void handle_evt(const struct relay_evt *evt)
{
	if (shutting_down) {
		handle_evt_shutdown(evt);
		return;
	}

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
		up_on_candidate(&evt->cand);
		break;
	case RELAY_EVT_UP_CONNECTED:
		up_on_connected(evt->conn, evt->reason);
		break;
	case RELAY_EVT_UP_GONE:
		up_conn_gone(evt->conn, evt->reason);
		break;
	case RELAY_EVT_UP_DISCOVERED:
		up_on_discovered(evt->conn, evt->err, &evt->hrs);
		break;
	case RELAY_EVT_UP_SUBSCRIBED:
		up_on_subscribed(evt->conn, evt->err);
		break;
	case RELAY_EVT_CP_WRITE:
		cp_on_write(evt->cp_value);
		break;
	case RELAY_EVT_CP_WRITE_DONE:
		cp_on_write_done(evt->err);
		break;
	case RELAY_EVT_RESCAN:
		on_rescan();
		break;
	case RELAY_EVT_SHUTDOWN:
		on_shutdown();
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
		} else if (evt.type == RELAY_EVT_SHUTDOWN) {
			/* Bluetooth never started: nothing to disconnect. */
			k_sem_give(&shutdown_sem);
		}
		if (evt.conn != NULL) {
			bt_conn_unref(evt.conn);
		}
	}
}

int relay_post(const struct relay_evt *evt)
{
	if (k_msgq_put(&relay_evt_q, evt, K_NO_WAIT) != 0) {
		diag_count(DIAG_EVT_FULL);
		LOG_WRN("event queue full, event %d dropped", evt->type);
		if (evt->conn != NULL) {
			bt_conn_unref(evt->conn);
		}
		return -ENOMSG;
	}

	(void)k_work_submit_to_queue(&relay_wq, &evt_work);
	return 0;
}

int relay_shutdown(k_timeout_t timeout)
{
	struct relay_evt evt = { .type = RELAY_EVT_SHUTDOWN };
	int err;

	k_sem_reset(&shutdown_sem);
	err = relay_post(&evt);
	if (err) {
		return err;
	}
	return k_sem_take(&shutdown_sem, timeout);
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
	relay_set_state(RELAY_ADVERTISING);
	adv_begin();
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
