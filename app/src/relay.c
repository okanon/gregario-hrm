/*
 * Relay state machine on relay_wq. See relay.h, docs/design.md section 2
 * and docs/detailed-design.md sections 3 to 5 and 10.
 *
 * Stage 2: downstream and upstream, no forwarding yet.
 *   ADVERTISING --downstream connected--> SCANNING
 *   SCANNING --candidate--> CONNECTING --subscribed--> RELAYING
 *   CONNECTING --no HRS / failure / timeout--> SCANNING (peer skipped)
 *   RELAYING --upstream lost--> SCANNING
 *   any --downstream lost--> ADVERTISING (upstream released; HOLDING and
 *   NO_SIGNAL follow in stage 3)
 * Upstream notifications are counted and logged, not forwarded.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/printk.h>

#include "downstream.h"
#include "relay.h"
#include "upstream.h"

LOG_MODULE_REGISTER(relay, CONFIG_APP_LOG_LEVEL);

/* Lower than the main thread (0), so Bluetooth work never delays
 * safety_poll(); preemptive, so it never holds the CPU until it yields. */
#define RELAY_WQ_PRIORITY K_PRIO_PREEMPT(5)

/* Event queue between Bluetooth callbacks and relay_wq (proposed size). */
#define RELAY_EVT_QUEUE_LEN 16

/* Upstream notifications waiting for relay_wq (design section 5). */
#define UP_NOTIFY_MAX_LEN 20

/* Retry when the scan cannot be started. */
#define SCAN_RETRY_MS 1000

#if IS_ENABLED(CONFIG_APP_TEST_HRM)
#define TEST_HRM_INTERVAL_MS 1000
#endif

struct up_notification {
	uint8_t len;
	uint8_t data[UP_NOTIFY_MAX_LEN];
};

K_THREAD_STACK_DEFINE(relay_wq_stack, CONFIG_APP_RELAY_WQ_STACK_SIZE);
static struct k_work_q relay_wq;

K_MSGQ_DEFINE(relay_evt_q, sizeof(struct relay_evt), RELAY_EVT_QUEUE_LEN, 4);
K_MSGQ_DEFINE(up_ntf_q, sizeof(struct up_notification), CONFIG_APP_FWD_QUEUE_LEN, 1);

/* Diagnostic counters (design section 8), updated from any thread. */
static atomic_t cnt_up_rx;
static atomic_t cnt_up_too_long;
static atomic_t cnt_up_queue_full;

/* Published for other threads; written only on relay_wq. */
static atomic_t state = ATOMIC_INIT(RELAY_ADVERTISING);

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

static void up_conn_gone(struct bt_conn *conn, uint8_t reason);
static void evt_work_handler(struct k_work *work);
static void init_work_handler(struct k_work *work);
static void subscribe_timeout_handler(struct k_work *work);
static void adv_slow_handler(struct k_work *work);
static void connect_timeout_handler(struct k_work *work);
static void scan_retry_handler(struct k_work *work);
static void up_ntf_handler(struct k_work *work);

static K_WORK_DEFINE(evt_work, evt_work_handler);
static K_WORK_DEFINE(init_work, init_work_handler);
static K_WORK_DELAYABLE_DEFINE(subscribe_timeout_work, subscribe_timeout_handler);
static K_WORK_DELAYABLE_DEFINE(adv_slow_work, adv_slow_handler);
static K_WORK_DELAYABLE_DEFINE(connect_timeout_work, connect_timeout_handler);
static K_WORK_DELAYABLE_DEFINE(scan_retry_work, scan_retry_handler);
static K_WORK_DEFINE(up_ntf_work, up_ntf_handler);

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
		LOG_INF("%s -> %s", relay_state_name(prev), relay_state_name(next));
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

/* ---------- Upstream ---------- */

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
		/* For example -ENOTCONN: already gone, no callback follows. */
		LOG_WRN("upstream disconnect returned %d", err);
		up_conn_gone(up_conn, 0);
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

	bt_conn_unref(up_conn);
	up_conn = NULL;
	up_closing = false;
	(void)k_work_cancel_delayable(&connect_timeout_work);
	k_msgq_purge(&up_ntf_q);

	if (down_conn != NULL) {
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
		/* Failed, or cancelled before it was established. Skip the peer
		 * unless the cancel was ours (then it was skipped already). */
		if (!up_closing) {
			LOG_WRN("upstream connection failed (err 0x%02x)", err);
			upstream_skip_add(&up_addr);
		}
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

	if (upstream_subscribe(up_conn, hrs) != 0) {
		up_fail("subscribe start");
	}
}

static void on_up_subscribed(struct bt_conn *conn, int err)
{
	if (conn != up_conn || up_closing) {
		return;
	}

	if (err) {
		LOG_WRN("subscription err 0x%02x", err);
		up_fail("subscription");
		return;
	}

	(void)k_work_cancel_delayable(&connect_timeout_work);
	LOG_INF("subscribed to upstream 0x2A37");
	set_state(RELAY_RELAYING);
}

static void up_ntf_handler(struct k_work *work)
{
	struct up_notification n;

	ARG_UNUSED(work);

	while (k_msgq_get(&up_ntf_q, &n, K_NO_WAIT) == 0) {
		/* Stage 2: log only. Stage 3 forwards these bytes unchanged. */
		char hex[HEX_STR_LEN(UP_NOTIFY_MAX_LEN)];

		hex_str(hex, sizeof(hex), n.data, n.len);
		LOG_INF("upstream 0x2A37 #%ld: %s", (long)atomic_get(&cnt_up_rx), hex);
	}
}

void relay_up_notify(const uint8_t *data, uint16_t len)
{
	struct up_notification n;

	atomic_inc(&cnt_up_rx);

	if (len > UP_NOTIFY_MAX_LEN) {
		atomic_inc(&cnt_up_too_long);
		return;
	}

	n.len = (uint8_t)len;
	memcpy(n.data, data, len);

	/* Drop the oldest when full (FR-104). The notification callback is
	 * the only producer, so the retry cannot fail again. */
	if (k_msgq_put(&up_ntf_q, &n, K_NO_WAIT) != 0) {
		struct up_notification old;

		(void)k_msgq_get(&up_ntf_q, &old, K_NO_WAIT);
		atomic_inc(&cnt_up_queue_full);
		(void)k_msgq_put(&up_ntf_q, &n, K_NO_WAIT);
	}

	(void)k_work_submit_to_queue(&relay_wq, &up_ntf_work);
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
		LOG_WRN("test notify failed (err %d)", err);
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
		LOG_WRN("second downstream refused");
		(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return;
	}

	down_conn = bt_conn_ref(conn);
	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
	LOG_INF("downstream connected %s", addr);

	adv_end();
	k_work_reschedule_for_queue(&relay_wq, &subscribe_timeout_work,
				    K_MSEC(CONFIG_APP_DOWN_SUBSCRIBE_TIMEOUT_MS));
	set_state(RELAY_SCANNING);
	scan_begin();
}

static void on_down_disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (conn != down_conn) {
		/* Late event for a connection we no longer hold. */
		return;
	}

	LOG_INF("downstream disconnected (reason 0x%02x)", reason);

	(void)k_work_cancel_delayable(&subscribe_timeout_work);
#if IS_ENABLED(CONFIG_APP_TEST_HRM)
	(void)k_work_cancel_delayable(&test_hrm_work);
#endif
	bt_conn_unref(down_conn);
	down_conn = NULL;

	/* Stage 2: release upstream at once. Stage 3 keeps it (HOLDING). */
	scan_end();
	up_close();

	set_state(RELAY_ADVERTISING);
	adv_begin();
}

static void on_down_ccc_changed(void)
{
	if (down_conn == NULL || !downstream_subscribed(down_conn)) {
		return;
	}

	LOG_INF("downstream subscribed");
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
		LOG_WRN("event queue full, event %d dropped", evt->type);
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
