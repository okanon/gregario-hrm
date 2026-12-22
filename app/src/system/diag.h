/*
 * Diagnostic counters (docs/design.md section 8, FR-603).
 *
 * Counters are atomic and may be updated from any thread. They are printed
 * every DIAG_PERIOD_MS from the system work queue and are lost at power off
 * or reset.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef DIAG_H_
#define DIAG_H_

#include <stdint.h>

/** Period of the counter log. */
#define DIAG_PERIOD_MS 60000

enum diag_counter {
	DIAG_RX,           /* 0x2A37 notifications from upstream */
	DIAG_SENT,         /* notifications sent downstream */
	DIAG_DROP_FULL,    /* oldest waiting notification dropped */
	DIAG_DROP_LONG,    /* longer than the buffer or downstream MTU - 3 */
	DIAG_DROP_NO_DOWN, /* downstream not connected or not subscribed */
	DIAG_DROP_NO_CONTACT, /* sensor contact not detected (FR-107) */
	DIAG_CP_ERR,       /* failed Control Point writes to upstream */
	DIAG_EVT_FULL,     /* Bluetooth events not handed to the relay */
	DIAG_COUNTER_COUNT,
};

enum diag_link {
	DIAG_LINK_UP,   /* phone */
	DIAG_LINK_DOWN, /* bike computer */
	DIAG_LINK_COUNT,
};

/** Start the periodic log. Call once from main(). */
void diag_init(void);

/** Add one to a counter. Any thread. */
void diag_count(enum diag_counter c);

/** Read a counter. Any thread. */
uint32_t diag_get(enum diag_counter c);

/**
 * Count a downstream send error by its value (a negative errno). Values
 * beyond the first few distinct ones are counted together as "other".
 * Any thread.
 */
void diag_send_error(int err);

/** Count a disconnection of a link and keep its HCI reason. Any thread. */
void diag_disconnected(enum diag_link link, uint8_t reason);

#endif /* DIAG_H_ */
