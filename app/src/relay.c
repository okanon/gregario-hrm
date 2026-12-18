/*
 * Relay state machine on relay_wq. See relay.h, docs/design.md section 2
 * and docs/detailed-design.md sections 3 to 5 and 10.
 *
 * Stage 1: downstream only.
 *   ADVERTISING --downstream connected--> SCANNING (stands for "downstream
 *   connected"; no scanning until stage 2)
 *   SCANNING --downstream lost--> ADVERTISING
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>

#include "downstream.h"
#include "relay.h"

/* Lower than the main thread (0), so Bluetooth work never delays
 * safety_poll(); preemptive, so it never holds the CPU until it yields. */
#define RELAY_WQ_PRIORITY K_PRIO_PREEMPT(5)

/* Event queue between Bluetooth callbacks and relay_wq (proposed size). */
#define RELAY_EVT_QUEUE_LEN 16

#if IS_ENABLED(CONFIG_APP_TEST_HRM)
#define TEST_HRM_INTERVAL_MS 1000
#endif

K_THREAD_STACK_DEFINE(relay_wq_stack, CONFIG_APP_RELAY_WQ_STACK_SIZE);
static struct k_work_q relay_wq;

K_MSGQ_DEFINE(relay_evt_q, sizeof(struct relay_evt), RELAY_EVT_QUEUE_LEN, 4);

/* Published for other threads; written only on relay_wq. */
static atomic_t state = ATOMIC_INIT(RELAY_ADVERTISING);

/* State machine data, touched only on relay_wq. */
static struct bt_conn *down_conn;
static bool bt_ready;
static bool adv_wanted;
static bool adv_fast;
/* Starting advertising failed; retried when a connection object is freed. */
static bool adv_failed;

static void evt_work_handler(struct k_work *work);
static void init_work_handler(struct k_work *work);
static void subscribe_timeout_handler(struct k_work *work);
static void adv_slow_handler(struct k_work *work);

static K_WORK_DEFINE(evt_work, evt_work_handler);
static K_WORK_DEFINE(init_work, init_work_handler);
static K_WORK_DELAYABLE_DEFINE(subscribe_timeout_work, subscribe_timeout_handler);
static K_WORK_DELAYABLE_DEFINE(adv_slow_work, adv_slow_handler);

#if IS_ENABLED(CONFIG_APP_TEST_HRM)
static void test_hrm_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(test_hrm_work, test_hrm_handler);
#endif

static const char *const state_names[] = {
	[RELAY_ADVERTISING] = "ADVERTISING",
	[RELAY_SCANNING] = "SCANNING",
	[RELAY_CONNECTING] = "CONNECTING",
	[RELAY_RELAYING] = "RELAYING",
	[RELAY_NO_SIGNAL] = "NO_SIGNAL",
	[RELAY_HOLDING] = "HOLDING",
};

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

static void set_state(enum relay_state next)
{
	enum relay_state prev = relay_state_get();

	if (prev != next) {
		atomic_set(&state, next);
		printk("relay: %s -> %s\n", relay_state_name(prev), relay_state_name(next));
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

/* ---------- Test measurements (stage 1 only) ---------- */

#if IS_ENABLED(CONFIG_APP_TEST_HRM)
static void test_hrm_handler(struct k_work *work)
{
	static uint8_t bpm = 60;
	/* Flags 0x06: 8-bit heart rate, sensor contact supported and detected
	 * (the format AirHRM sends, docs/boards/xiao_ble.md). */
	uint8_t hrm[2] = { 0x06, bpm };
	int err;

	ARG_UNUSED(work);

	if (down_conn == NULL || !downstream_subscribed(down_conn)) {
		return;
	}

	err = downstream_notify(down_conn, hrm, sizeof(hrm));
	if (err) {
		printk("relay: test notify failed (err %d)\n", err);
	}

	/* Step 60..89 bpm so that updates are visible on the bike computer. */
	bpm = (bpm >= 89) ? 60 : bpm + 1;

	k_work_reschedule_for_queue(&relay_wq, &test_hrm_work, K_MSEC(TEST_HRM_INTERVAL_MS));
}
#endif

/* ---------- Event handling ---------- */

static void on_down_connected(struct bt_conn *conn)
{
	char addr[BT_ADDR_LE_STR_LEN];

	if (down_conn != NULL) {
		/* Advertising stops on the first connection, so this should not
		 * happen; refuse a second downstream anyway (FR-203). */
		printk("relay: second downstream refused\n");
		(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return;
	}

	down_conn = bt_conn_ref(conn);
	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
	printk("relay: downstream connected %s\n", addr);

	adv_end();
	k_work_reschedule_for_queue(&relay_wq, &subscribe_timeout_work,
				    K_MSEC(CONFIG_APP_DOWN_SUBSCRIBE_TIMEOUT_MS));
	set_state(RELAY_SCANNING);
}

static void on_down_disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (conn != down_conn) {
		/* Late event for a connection we no longer hold. */
		return;
	}

	printk("relay: downstream disconnected (reason 0x%02x)\n", reason);

	(void)k_work_cancel_delayable(&subscribe_timeout_work);
#if IS_ENABLED(CONFIG_APP_TEST_HRM)
	(void)k_work_cancel_delayable(&test_hrm_work);
#endif
	bt_conn_unref(down_conn);
	down_conn = NULL;

	set_state(RELAY_ADVERTISING);
	adv_begin();
}

static void on_down_ccc_changed(void)
{
	if (down_conn == NULL || !downstream_subscribed(down_conn)) {
		return;
	}

	printk("relay: downstream subscribed\n");
	(void)k_work_cancel_delayable(&subscribe_timeout_work);
#if IS_ENABLED(CONFIG_APP_TEST_HRM)
	k_work_reschedule_for_queue(&relay_wq, &test_hrm_work, K_NO_WAIT);
#endif
}

static void subscribe_timeout_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (down_conn == NULL || downstream_subscribed(down_conn)) {
		return;
	}

	/* FR-204: a peer that does not subscribe must not block the device.
	 * The disconnected event then does the cleanup. */
	printk("relay: downstream did not subscribe, disconnecting\n");
	(void)bt_conn_disconnect(down_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

static void on_conn_recycled(void)
{
	/* A connection object became free: retry advertising if it failed. */
	if (adv_wanted && adv_failed) {
		adv_begin();
	}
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

void relay_post(const struct relay_evt *evt)
{
	if (k_msgq_put(&relay_evt_q, evt, K_NO_WAIT) != 0) {
		printk("relay: event queue full, event %d dropped\n", evt->type);
		if (evt->conn != NULL) {
			bt_conn_unref(evt->conn);
		}
		return;
	}

	(void)k_work_submit_to_queue(&relay_wq, &evt_work);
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
		printk("relay: Bluetooth init failed (err %d)\n", err);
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
		printk("relay: Bluetooth ready, address %s\n", addr_str);
	}

	bt_ready = true;
	set_state(RELAY_ADVERTISING);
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
