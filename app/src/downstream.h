/*
 * Downstream: the bike computer side. Advertising, the Heart Rate Service
 * (0x180D) GATT server and notifications on the held connection.
 *
 * The service is defined here rather than with CONFIG_BT_HRS, because the
 * SDK helper sends only a heart rate value with fixed flags, while the relay
 * forwards measurements byte for byte (docs/design.md section 3.3).
 *
 * Callbacks in this module only post events to relay_wq (relay.h). All
 * other functions are called from relay_wq.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef DOWNSTREAM_H_
#define DOWNSTREAM_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/bluetooth/conn.h>

/** Prepare the service. Call on relay_wq after bt_enable(). */
int downstream_init(void);

/**
 * Start connectable advertising (docs/design.md section 3.1). Restarts it
 * if already running, so it also switches between fast and slow.
 *
 * @param fast true for the fast interval, false for the slow one.
 */
int downstream_adv_start(bool fast);

/** Stop advertising. Not an error if it is not running. */
int downstream_adv_stop(void);

/**
 * Device name and identity address as text, for the log. Any thread.
 *
 * @return false until downstream_init() has set them.
 */
bool downstream_identity(const char **name, const char **addr);

/** Whether conn has enabled 0x2A37 notifications. */
bool downstream_subscribed(struct bt_conn *conn);

/**
 * Send a Heart Rate Measurement notification to conn only (never to all
 * peers), unchanged. relay_down_sent(user_data) is called when it is sent.
 *
 * @return 0, or the error of bt_gatt_notify() (-ENOMEM: out of buffers,
 *         -ENOTCONN: link gone).
 */
int downstream_notify(struct bt_conn *conn, const uint8_t *data, uint16_t len,
		      void *user_data);

#endif /* DOWNSTREAM_H_ */
