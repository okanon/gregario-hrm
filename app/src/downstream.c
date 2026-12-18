/*
 * Downstream: advertising and the Heart Rate Service toward the bike
 * computer. See downstream.h and docs/design.md section 3.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/byteorder.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/logging/log.h>

#include "downstream.h"
#include "relay.h"

LOG_MODULE_REGISTER(downstream, CONFIG_APP_LOG_LEVEL);

/* HRS 1.0: Heart Rate Control Point value "Reset Energy Expended". */
#define HRS_CP_RESET_ENERGY_EXPENDED 0x01
/* HRS 1.0 application error: Control Point value not supported. */
#define HRS_ATT_ERR_CP_NOT_SUPPORTED 0x80

/* ---------- GATT service ---------- */

static void hrm_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);
	ARG_UNUSED(value);

	/*
	 * The value is the combined state of all peers, so it cannot tell
	 * whether the bike computer subscribed. relay_wq checks the held
	 * connection with downstream_subscribed().
	 */
	struct relay_evt evt = { .type = RELAY_EVT_DOWN_CCC_CHANGED };

	relay_post(&evt);
}

/*
 * Heart Rate Control Point (docs/design.md section 3.4). Must answer at
 * once. Upstream does not exist yet (stage 1), so a valid request is
 * answered "not supported", the same answer as when upstream has no 0x2A39.
 */
static ssize_t hrcp_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			  const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(flags);

	if (offset != 0) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}
	if (len != 1) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}
	if (((const uint8_t *)buf)[0] != HRS_CP_RESET_ENERGY_EXPENDED) {
		return BT_GATT_ERR(HRS_ATT_ERR_CP_NOT_SUPPORTED);
	}

	/* TODO(stage 3): forward to upstream when it has a Control Point. */
	return BT_GATT_ERR(HRS_ATT_ERR_CP_NOT_SUPPORTED);
}

BT_GATT_SERVICE_DEFINE(hrs_svc,
	BT_GATT_PRIMARY_SERVICE(BT_UUID_HRS),
	BT_GATT_CHARACTERISTIC(BT_UUID_HRS_MEASUREMENT, BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(hrm_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	BT_GATT_CHARACTERISTIC(BT_UUID_HRS_CONTROL_POINT, BT_GATT_CHRC_WRITE,
			       BT_GATT_PERM_WRITE, NULL, hrcp_write, NULL),
);

/* The 0x2A37 value attribute, looked up once instead of indexing attrs[]. */
static const struct bt_gatt_attr *hrm_attr;

/* ---------- Advertising ---------- */

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID16_ALL, BT_UUID_16_ENCODE(BT_UUID_HRS_VAL)),
	BT_DATA_BYTES(BT_DATA_GAP_APPEARANCE, BT_BYTES_LIST_LE16(CONFIG_BT_DEVICE_APPEARANCE)),
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

/* Written from relay_wq and the Bluetooth RX thread (connected()). */
static atomic_t advertising;

int downstream_adv_start(bool fast)
{
	uint32_t interval = BT_GAP_MS_TO_ADV_INTERVAL(fast ? CONFIG_APP_ADV_FAST_MS
							   : CONFIG_APP_ADV_SLOW_MS);
	const struct bt_le_adv_param *param =
		BT_LE_ADV_PARAM(BT_LE_ADV_OPT_CONN, interval, interval, NULL);
	int err;

	(void)downstream_adv_stop();

	err = bt_le_adv_start(param, ad, ARRAY_SIZE(ad), NULL, 0);
	if (err == -ENOMEM) {
		/* No free connection object yet: right after a disconnect the
		 * old object is freed only after the callbacks. The relay retries
		 * on the "recycled" callback, so this is expected. */
		LOG_DBG("advertising deferred: no free connection object");
		return err;
	}
	if (err) {
		LOG_WRN("advertising failed (err %d)", err);
		return err;
	}

	atomic_set(&advertising, 1);
	LOG_INF("advertising (%s)", fast ? "fast" : "slow");
	return 0;
}

int downstream_adv_stop(void)
{
	int err;

	if (!atomic_cas(&advertising, 1, 0)) {
		return 0;
	}

	err = bt_le_adv_stop();
	return err;
}

/* ---------- Notifications ---------- */

bool downstream_subscribed(struct bt_conn *conn)
{
	return conn != NULL && hrm_attr != NULL &&
	       bt_gatt_is_subscribed(conn, hrm_attr, BT_GATT_CCC_NOTIFY);
}

int downstream_notify(struct bt_conn *conn, const uint8_t *data, uint16_t len)
{
	if (conn == NULL || hrm_attr == NULL) {
		return -ENOTCONN;
	}

	/* Always to the held connection: NULL would notify every subscriber. */
	return bt_gatt_notify(conn, hrm_attr, data, len);
}

/* ---------- Connection callbacks (Bluetooth RX thread) ---------- */

static bool is_downstream(struct bt_conn *conn)
{
	struct bt_conn_info info;

	/* We are the Peripheral toward the bike computer. */
	return bt_conn_get_info(conn, &info) == 0 && info.role == BT_CONN_ROLE_PERIPHERAL;
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (!is_downstream(conn)) {
		return;
	}

	/* The controller stops connectable advertising on a connection. */
	atomic_set(&advertising, 0);

	if (err) {
		LOG_WRN("connection failed (err 0x%02x)", err);
		return;
	}

	struct relay_evt evt = {
		.type = RELAY_EVT_DOWN_CONNECTED,
		.conn = bt_conn_ref(conn),
	};

	relay_post(&evt);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (!is_downstream(conn)) {
		return;
	}

	struct relay_evt evt = {
		.type = RELAY_EVT_DOWN_DISCONNECTED,
		.conn = bt_conn_ref(conn),
		.reason = reason,
	};

	relay_post(&evt);
}

static void recycled(void)
{
	struct relay_evt evt = { .type = RELAY_EVT_CONN_RECYCLED };

	relay_post(&evt);
}

BT_CONN_CB_DEFINE(downstream_conn_cb) = {
	.connected = connected,
	.disconnected = disconnected,
	.recycled = recycled,
};

/* Logs the MTU of every connection, upstream and downstream (design 8). */
static void att_mtu_updated(struct bt_conn *conn, uint16_t tx, uint16_t rx)
{
	LOG_INF("ATT MTU tx %u rx %u (%s)", tx, rx,
	        is_downstream(conn) ? "downstream" : "upstream");
}

static struct bt_gatt_cb gatt_cb = {
	.att_mtu_updated = att_mtu_updated,
};

int downstream_init(void)
{
	hrm_attr = bt_gatt_find_by_uuid(hrs_svc.attrs, hrs_svc.attr_count,
					BT_UUID_HRS_MEASUREMENT);
	if (hrm_attr == NULL) {
		LOG_WRN("0x2A37 attribute not found");
		return -ENOENT;
	}

	bt_gatt_cb_register(&gatt_cb);
	return 0;
}
