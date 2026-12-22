/*
 * Upstream: the phone side. Scanning with the candidate filter, the skip
 * list, connecting as Central, HRS discovery and the 0x2A37 subscription
 * (docs/design.md section 4, docs/detailed-design.md section 8).
 *
 * Callbacks in this module only copy data and post events to relay_wq
 * (relay.h). All other functions are called from relay_wq, except the skip
 * list, which the scan callback also reads (it is guarded by a spinlock).
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef UPSTREAM_H_
#define UPSTREAM_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/conn.h>

/* Longest Apple manufacturer data copied into a candidate event, for the
 * log only (D-12: confirm the overflow area layout). */
#define UPSTREAM_MFG_LOG_MAX 24

/* Handles found by HRS discovery. 0 means not present. */
struct upstream_hrs {
	uint16_t hrm_value;
	uint16_t hrm_ccc;
	uint16_t cp_value;
};

/**
 * Start a passive scan. The first matching advertisement of each scan is
 * posted as RELAY_EVT_UP_CANDIDATE; later ones are ignored until the next
 * upstream_scan_start().
 */
int upstream_scan_start(void);

/** Stop scanning. Not an error if it is not running. */
int upstream_scan_stop(void);

/**
 * Start connecting to addr. On success *conn holds the reference returned
 * by bt_conn_le_create(); the caller keeps it until the connection is gone
 * (docs/detailed-design.md section 5.2). The result follows as
 * RELAY_EVT_UP_CONNECTED.
 */
int upstream_connect(const bt_addr_le_t *addr, struct bt_conn **conn);

/** Discover HRS on conn. The result follows as RELAY_EVT_UP_DISCOVERED. */
int upstream_discover(struct bt_conn *conn);

/**
 * Enable 0x2A37 notifications on conn. The result follows as
 * RELAY_EVT_UP_SUBSCRIBED; notifications then go to relay_up_notify().
 */
int upstream_subscribe(struct bt_conn *conn, const struct upstream_hrs *hrs);

/**
 * Write value to the upstream Control Point. Completion is reported with
 * relay_cp_done(), unless this returns an error.
 */
int upstream_cp_write(struct bt_conn *conn, uint16_t handle, uint8_t value);

/** Skip addr as a candidate for CONFIG_APP_UP_SKIP_MS. */
void upstream_skip_add(const bt_addr_le_t *addr);

/** Forget every skipped address (manual rescan). */
void upstream_skip_clear(void);

#endif /* UPSTREAM_H_ */
