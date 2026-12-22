/*
 * Upstream: the phone side. See upstream.h.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>
#include <bluetooth/gatt_dm.h>

#include "relay/relay.h"
#include "relay/upstream.h"

LOG_MODULE_REGISTER(upstream, CONFIG_APP_LOG_LEVEL);

/* Apple manufacturer data with the service UUID overflow area: company
 * 0x004C (little endian), type 0x01, then the bit field. The length check
 * accepts the layouts with and without a length byte after the type (D-12). */
#define APPLE_COMPANY_ID   0x004C
#define APPLE_TYPE_OVERFLOW 0x01
#define APPLE_OVERFLOW_MIN 19

#define SKIP_LIST_LEN 8

BUILD_ASSERT(CONFIG_APP_SCAN_WINDOW_MS <= CONFIG_APP_SCAN_INTERVAL_MS,
	     "scan window must not exceed the scan interval");
BUILD_ASSERT(CONFIG_APP_UP_CONN_INTERVAL_MIN_MS <= CONFIG_APP_UP_CONN_INTERVAL_MAX_MS,
	     "upstream connection interval: min must not exceed max");

/* ---------- Skip list ---------- */

struct skip_entry {
	bt_addr_le_t addr;
	int64_t until;
};

static struct skip_entry skip_list[SKIP_LIST_LEN];
/* Read from the scan callback (BT RX thread), written on relay_wq. */
static struct k_spinlock skip_lock;

static bool skip_contains(const bt_addr_le_t *addr)
{
	int64_t now = k_uptime_get();
	k_spinlock_key_t key = k_spin_lock(&skip_lock);
	bool found = false;

	for (size_t i = 0; i < ARRAY_SIZE(skip_list); i++) {
		if (skip_list[i].until > now && bt_addr_le_eq(&skip_list[i].addr, addr)) {
			found = true;
			break;
		}
	}

	k_spin_unlock(&skip_lock, key);
	return found;
}

void upstream_skip_add(const bt_addr_le_t *addr)
{
	int64_t now = k_uptime_get();
	k_spinlock_key_t key = k_spin_lock(&skip_lock);
	size_t slot = 0;

	/* Same address, else a free or expired slot, else the one that
	 * expires first (the oldest entry). */
	for (size_t i = 0; i < ARRAY_SIZE(skip_list); i++) {
		if (bt_addr_le_eq(&skip_list[i].addr, addr) || skip_list[i].until <= now) {
			slot = i;
			break;
		}
		if (skip_list[i].until < skip_list[slot].until) {
			slot = i;
		}
	}

	bt_addr_le_copy(&skip_list[slot].addr, addr);
	skip_list[slot].until = now + CONFIG_APP_UP_SKIP_MS;

	k_spin_unlock(&skip_lock, key);
}

void upstream_skip_clear(void)
{
	k_spinlock_key_t key = k_spin_lock(&skip_lock);

	memset(skip_list, 0, sizeof(skip_list));
	k_spin_unlock(&skip_lock, key);
}

/* ---------- Scanning ---------- */

/* Only one candidate event per scan (docs/detailed-design.md section 8.1). */
static atomic_t cand_posted;

struct adv_match {
	bool hrs_uuid;
	bool apple;
	uint8_t mfg_len;
	uint8_t mfg[UPSTREAM_MFG_LOG_MAX];
};

static bool adv_field(struct bt_data *data, void *user_data)
{
	struct adv_match *m = user_data;

	switch (data->type) {
	case BT_DATA_UUID16_SOME:
	case BT_DATA_UUID16_ALL:
		for (uint8_t i = 0; i + 1 < data->data_len; i += 2) {
			if (sys_get_le16(&data->data[i]) == BT_UUID_HRS_VAL) {
				m->hrs_uuid = true;
				return false;
			}
		}
		break;
	case BT_DATA_MANUFACTURER_DATA:
		if (data->data_len >= APPLE_OVERFLOW_MIN &&
		    sys_get_le16(data->data) == APPLE_COMPANY_ID &&
		    data->data[2] == APPLE_TYPE_OVERFLOW) {
			m->apple = true;
			m->mfg_len = MIN(data->data_len, sizeof(m->mfg));
			memcpy(m->mfg, data->data, m->mfg_len);
		}
		break;
	default:
		break;
	}

	return true;
}

static void scan_cb(const bt_addr_le_t *addr, int8_t rssi, uint8_t adv_type,
		    struct net_buf_simple *ad)
{
	struct adv_match m = { 0 };

	/* Cheap checks first: this runs for every advertisement nearby. */
	if (atomic_get(&cand_posted) != 0 || rssi < CONFIG_APP_UP_RSSI_MIN_DBM) {
		return;
	}
	if (adv_type != BT_GAP_ADV_TYPE_ADV_IND && adv_type != BT_GAP_ADV_TYPE_ADV_DIRECT_IND) {
		return;
	}

	bt_data_parse(ad, adv_field, &m);
	if (!m.hrs_uuid && !m.apple) {
		return;
	}
	if (skip_contains(addr)) {
		return;
	}
	if (!atomic_cas(&cand_posted, 0, 1)) {
		return;
	}

	struct relay_evt evt = {
		.type = RELAY_EVT_UP_CANDIDATE,
		.cand.rssi = rssi,
		/* The HRS UUID is proof enough; the Apple area alone is not. */
		.cand.apple = !m.hrs_uuid,
		.cand.mfg_len = m.mfg_len,
	};

	bt_addr_le_copy(&evt.cand.addr, addr);
	memcpy(evt.cand.mfg, m.mfg, m.mfg_len);
	relay_post(&evt);
}

int upstream_scan_start(void)
{
	/* D-01: initial values, to be tuned outdoors. */
	const struct bt_le_scan_param param = BT_LE_SCAN_PARAM_INIT(
		BT_LE_SCAN_TYPE_PASSIVE, BT_LE_SCAN_OPT_NONE,
		BT_GAP_MS_TO_SCAN_INTERVAL(CONFIG_APP_SCAN_INTERVAL_MS),
		BT_GAP_MS_TO_SCAN_WINDOW(CONFIG_APP_SCAN_WINDOW_MS));
	int err;

	atomic_clear(&cand_posted);

	err = bt_le_scan_start(&param, scan_cb);
	if (err == -EALREADY) {
		return 0;
	}
	if (err) {
		LOG_WRN("scan start failed (err %d)", err);
	}
	return err;
}

int upstream_scan_stop(void)
{
	int err = bt_le_scan_stop();

	return (err == -EALREADY) ? 0 : err;
}

/* ---------- Connecting ---------- */

int upstream_connect(const bt_addr_le_t *addr, struct bt_conn **conn)
{
	const struct bt_le_conn_param param = BT_LE_CONN_PARAM_INIT(
		BT_GAP_MS_TO_CONN_INTERVAL(CONFIG_APP_UP_CONN_INTERVAL_MIN_MS),
		BT_GAP_MS_TO_CONN_INTERVAL(CONFIG_APP_UP_CONN_INTERVAL_MAX_MS), 0,
		BT_GAP_MS_TO_CONN_TIMEOUT(CONFIG_APP_UP_SUPERVISION_TIMEOUT_MS));
	int err;

	err = bt_conn_le_create(addr, BT_CONN_LE_CREATE_CONN, &param, conn);
	if (err) {
		LOG_WRN("connect failed (err %d)", err);
	}
	return err;
}

static bool is_upstream(struct bt_conn *conn)
{
	struct bt_conn_info info;

	/* We are the Central toward the phone. */
	return bt_conn_get_info(conn, &info) == 0 && info.role == BT_CONN_ROLE_CENTRAL;
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (!is_upstream(conn)) {
		return;
	}

	/* Also reports a connection cancelled before it was established
	 * (err BT_HCI_ERR_UNKNOWN_CONN_ID, docs/detailed-design.md 5.3). */
	struct relay_evt evt = {
		.type = RELAY_EVT_UP_CONNECTED,
		.conn = bt_conn_ref(conn),
		.reason = err,
	};

	relay_post(&evt);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (!is_upstream(conn)) {
		return;
	}

	struct relay_evt evt = {
		.type = RELAY_EVT_UP_GONE,
		.conn = bt_conn_ref(conn),
		.reason = reason,
	};

	relay_post(&evt);
}

BT_CONN_CB_DEFINE(upstream_conn_cb) = {
	.connected = connected,
	.disconnected = disconnected,
};

/* ---------- Discovery ---------- */

static void post_discovered(struct bt_conn *conn, int err, const struct upstream_hrs *hrs)
{
	struct relay_evt evt = {
		.type = RELAY_EVT_UP_DISCOVERED,
		.conn = bt_conn_ref(conn),
		.err = err,
	};

	if (hrs != NULL) {
		evt.hrs = *hrs;
	}
	relay_post(&evt);
}

static void dm_completed(struct bt_gatt_dm *dm, void *context)
{
	struct upstream_hrs hrs = { 0 };
	const struct bt_gatt_dm_attr *chrc;
	const struct bt_gatt_dm_attr *desc;
	struct bt_conn *conn = bt_gatt_dm_conn_get(dm);

	ARG_UNUSED(context);

	chrc = bt_gatt_dm_char_by_uuid(dm, BT_UUID_HRS_MEASUREMENT);
	if (chrc != NULL) {
		desc = bt_gatt_dm_desc_by_uuid(dm, chrc, BT_UUID_HRS_MEASUREMENT);
		if (desc != NULL) {
			hrs.hrm_value = desc->handle;
		}
		desc = bt_gatt_dm_desc_by_uuid(dm, chrc, BT_UUID_GATT_CCC);
		if (desc != NULL) {
			hrs.hrm_ccc = desc->handle;
		}
	}

	chrc = bt_gatt_dm_char_by_uuid(dm, BT_UUID_HRS_CONTROL_POINT);
	if (chrc != NULL) {
		desc = bt_gatt_dm_desc_by_uuid(dm, chrc, BT_UUID_HRS_CONTROL_POINT);
		if (desc != NULL) {
			hrs.cp_value = desc->handle;
		}
	}

	/* Only a completed discovery must be released by the application;
	 * gatt_dm releases itself on "not found" and on errors. */
	(void)bt_gatt_dm_data_release(dm);

	post_discovered(conn, 0, &hrs);
}

static void dm_service_not_found(struct bt_conn *conn, void *context)
{
	ARG_UNUSED(context);
	post_discovered(conn, -ENOENT, NULL);
}

static void dm_error_found(struct bt_conn *conn, int err, void *context)
{
	ARG_UNUSED(context);
	post_discovered(conn, err != 0 ? err : -EIO, NULL);
}

static const struct bt_gatt_dm_cb dm_cb = {
	.completed = dm_completed,
	.service_not_found = dm_service_not_found,
	.error_found = dm_error_found,
};

int upstream_discover(struct bt_conn *conn)
{
	int err = bt_gatt_dm_start(conn, BT_UUID_HRS, &dm_cb, NULL);

	if (err) {
		LOG_WRN("discovery start failed (err %d)", err);
	}
	return err;
}

/* ---------- Subscription ---------- */

static uint8_t notify_cb(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			 const void *data, uint16_t length)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(params);

	if (data == NULL) {
		/* Unsubscribed, or the link is gone: the stack is removing
		 * this subscription. */
		return BT_GATT_ITER_STOP;
	}

	relay_up_notify(data, length);
	return BT_GATT_ITER_CONTINUE;
}

static void subscribe_cb(struct bt_conn *conn, uint8_t err,
			 struct bt_gatt_subscribe_params *params)
{
	ARG_UNUSED(params);

	struct relay_evt evt = {
		.type = RELAY_EVT_UP_SUBSCRIBED,
		.conn = bt_conn_ref(conn),
		.err = err,
	};

	relay_post(&evt);
}

/* ---------- Control Point ---------- */

static void cp_write_cb(struct bt_conn *conn, uint8_t err, struct bt_gatt_write_params *params)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(params);

	relay_cp_done(err);
}

/* Linked into the stack until the write ends: static, like the buffer. */
static struct bt_gatt_write_params cp_params;
static uint8_t cp_buf;

int upstream_cp_write(struct bt_conn *conn, uint16_t handle, uint8_t value)
{
	cp_buf = value;
	memset(&cp_params, 0, sizeof(cp_params));
	cp_params.func = cp_write_cb;
	cp_params.handle = handle;
	cp_params.data = &cp_buf;
	cp_params.length = sizeof(cp_buf);

	return bt_gatt_write(conn, &cp_params);
}

/* ---------- Subscription (static params) ---------- */

/* Linked into the stack until the subscription ends, so it must outlive
 * the call: static, one for the single upstream connection. */
static struct bt_gatt_subscribe_params sub_params;

int upstream_subscribe(struct bt_conn *conn, const struct upstream_hrs *hrs)
{
	int err;

	memset(&sub_params, 0, sizeof(sub_params));
	sub_params.notify = notify_cb;
	sub_params.subscribe = subscribe_cb;
	sub_params.value = BT_GATT_CCC_NOTIFY;
	sub_params.value_handle = hrs->hrm_value;
	sub_params.ccc_handle = hrs->hrm_ccc;

	err = bt_gatt_subscribe(conn, &sub_params);
	if (err) {
		LOG_WRN("subscribe failed (err %d)", err);
	}
	return err;
}
