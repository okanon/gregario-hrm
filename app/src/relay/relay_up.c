/*
 * Relay upstream steps: scan, connect to a candidate, discover HRS and
 * subscribe, and release the connection. Decisions about the relay state
 * stay in relay.c. See docs/design.md section 4 and
 * docs/detailed-design.md sections 5 and 8.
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

#include "relay/relay.h"
#include "relay/relay_internal.h"
#include "relay/upstream.h"
#include "system/diag.h"

LOG_MODULE_DECLARE(relay, CONFIG_APP_LOG_LEVEL);

/* Retry when the scan cannot be started. */
#define SCAN_RETRY_MS 1000

/* Upstream: the reference from bt_conn_le_create(), held until
 * up_conn_gone() (docs/detailed-design.md section 5.2). */
static struct bt_conn *up_conn;
static bt_addr_le_t up_addr;
/* A disconnect of up_conn was requested; ignore its other events. */
static bool up_closing;
/* Upstream link failures (lost before subscribing) of the same peer in a
 * row. Such a failure is often the radio, for example right after the
 * bike computer connected (docs/detailed-design.md section 8.2; the cause is
 * assumed, not confirmed), so scanning waits before trying again, longer
 * each time, and the peer is skipped only after
 * CONFIG_APP_UP_LINK_FAIL_SKIP_COUNT failures. */
static bt_addr_le_t link_fail_addr;
static uint8_t link_fail_count;
/* Wait before the next scan; 0 starts it at once. */
static uint32_t scan_delay_ms;

static void scan_retry_handler(struct k_work *work);
static void connect_timeout_handler(struct k_work *work);

static K_WORK_DELAYABLE_DEFINE(scan_retry_work, scan_retry_handler);
static K_WORK_DELAYABLE_DEFINE(connect_timeout_work, connect_timeout_handler);

static void up_link_failed(const char *when, uint8_t err);

void up_scan_begin(void)
{
	(void)k_work_cancel_delayable(&scan_retry_work);
	if (scan_delay_ms > 0) {
		/* scan_retry_handler() calls this again after the wait. */
		k_work_reschedule_for_queue(&relay_wq, &scan_retry_work, K_MSEC(scan_delay_ms));
		scan_delay_ms = 0;
		return;
	}
	if (upstream_scan_start() != 0) {
		k_work_reschedule_for_queue(&relay_wq, &scan_retry_work, K_MSEC(SCAN_RETRY_MS));
	}
}

void up_scan_end(void)
{
	(void)k_work_cancel_delayable(&scan_retry_work);
	scan_delay_ms = 0;
	(void)upstream_scan_stop();
}

static void scan_retry_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (relay_state_get() == RELAY_SCANNING) {
		up_scan_begin();
	}
}

/* Ask for the upstream link to close. up_conn_gone() follows from a
 * callback, or is called here if the stack refuses. */
static void up_close_reason(uint8_t reason)
{
	int err;

	if (up_conn == NULL || up_closing) {
		return;
	}

	up_closing = true;
	err = bt_conn_disconnect(up_conn, reason);
	if (err) {
		/* -ENOTCONN: already gone. Its disconnect event may still be
		 * queued; up_conn_gone() then ignores it, so the reason is
		 * logged as 0x00. */
		if (err == -ENOTCONN) {
			LOG_DBG("upstream already disconnected");
		} else {
			LOG_WRN("upstream disconnect returned %d", err);
		}
		up_conn_gone(up_conn, 0);
	}
}

void up_close(void)
{
	up_close_reason(BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

void up_shutdown(void)
{
	(void)k_work_cancel_delayable(&scan_retry_work);
	(void)k_work_cancel_delayable(&connect_timeout_work);
	(void)upstream_scan_stop();
	/* A connection still being created is cancelled the same way. */
	up_close_reason(BT_HCI_ERR_REMOTE_POWER_OFF);
}

bool up_conn_held(void)
{
	return up_conn != NULL;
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
 * peer's fault: wait, then try again; skip the peer only after
 * CONFIG_APP_UP_LINK_FAIL_SKIP_COUNT failures in a row, so a peer that
 * never works is not retried forever.
 */
static void up_link_failed(const char *when, uint8_t err)
{
	char addr[BT_ADDR_LE_STR_LEN];

	if (link_fail_count > 0 && bt_addr_le_eq(&link_fail_addr, &up_addr)) {
		link_fail_count++;
	} else {
		bt_addr_le_copy(&link_fail_addr, &up_addr);
		link_fail_count = 1;
	}

	bt_addr_le_to_str(&up_addr, addr, sizeof(addr));
	if (link_fail_count >= CONFIG_APP_UP_LINK_FAIL_SKIP_COUNT) {
		LOG_WRN("upstream %s link failed %s (err 0x%02x, %u in a row), skipped for %d s",
		        addr, when, err, link_fail_count, CONFIG_APP_UP_SKIP_MS / 1000);
		upstream_skip_add(&up_addr);
		link_fail_count = 0;
		scan_delay_ms = 0;
	} else {
		/* 1x, 2x, 4x, 8x the base time; the count is at most 4 here. */
		scan_delay_ms = (uint32_t)CONFIG_APP_UP_LINK_RETRY_MS << (link_fail_count - 1);
		LOG_WRN("upstream %s link failed %s (err 0x%02x, %u in a row), retrying in %u ms",
		        addr, when, err, link_fail_count, scan_delay_ms);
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
void up_conn_gone(struct bt_conn *conn, uint8_t reason)
{
	if (conn == NULL || conn != up_conn) {
		return;
	}

	LOG_INF("upstream gone (reason 0x%02x)", reason);
	diag_disconnected(DIAG_LINK_UP, reason);

	/* Lost by itself before the subscription: count it as a link
	 * failure, with the reason from the disconnect event. A discovery
	 * or subscription result that finds the link gone leaves it to
	 * this event. */
	if (!up_closing && relay_state_get() == RELAY_CONNECTING) {
		up_link_failed("before subscribing", reason);
	}

	bt_conn_unref(up_conn);
	up_conn = NULL;
	up_closing = false;
	(void)k_work_cancel_delayable(&connect_timeout_work);
	fwd_flush(false);
	cp_clear();
	relay_up_released();
}

static void connect_timeout_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (relay_state_get() == RELAY_CONNECTING && up_conn != NULL && !up_closing) {
		up_fail("not finished in time");
	}
}

void up_on_candidate(const struct relay_up_candidate *cand)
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

		relay_hex_str(hex, sizeof(hex), cand->mfg, cand->mfg_len);
		LOG_INF("apple mfg data: %s", hex);
	}

	up_scan_end();
	bt_addr_le_copy(&up_addr, &cand->addr);

	if (upstream_connect(&cand->addr, &up_conn) != 0) {
		up_conn = NULL;
		upstream_skip_add(&cand->addr);
		up_scan_begin();
		return;
	}

	relay_set_state(RELAY_CONNECTING);
	k_work_reschedule_for_queue(&relay_wq, &connect_timeout_work,
				    K_MSEC(CONFIG_APP_UP_CONNECT_TIMEOUT_MS));
}

void up_on_connected(struct bt_conn *conn, uint8_t err)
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

void up_on_discovered(struct bt_conn *conn, int err, const struct upstream_hrs *hrs)
{
	if (conn != up_conn || up_closing) {
		return;
	}

	/* A link lost during discovery also ends it, reported as "not
	 * found" or as an error: that is not the peer lacking HRS. The
	 * disconnect event, queued behind this one, carries the reason and
	 * counts the failure in up_conn_gone(); if it never comes (event
	 * queue full), the connecting timeout cleans up. */
	if (!up_link_alive()) {
		LOG_DBG("upstream link lost during discovery");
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
	cp_set_handle(hrs->cp_value);

	if (upstream_subscribe(up_conn, hrs) != 0) {
		up_fail("subscribe start");
	}
}

void up_on_subscribed(struct bt_conn *conn, int err)
{
	if (conn != up_conn || up_closing) {
		return;
	}

	if (err && !up_link_alive()) {
		/* As in up_on_discovered(): the disconnect event follows. */
		LOG_DBG("upstream link lost during subscription");
		return;
	}
	if (err) {
		LOG_WRN("subscription err 0x%02x", err);
		up_fail("subscription");
		return;
	}

	link_fail_count = 0;
	(void)k_work_cancel_delayable(&connect_timeout_work);
	LOG_INF("subscribed to upstream 0x2A37");
	relay_enter_relaying();
}

void up_clear_skips(void)
{
	upstream_skip_clear();
	link_fail_count = 0;
	scan_delay_ms = 0;
}

struct bt_conn *up_conn_usable(void)
{
	return up_closing ? NULL : up_conn;
}
