/*
 * Diagnostic counters. See diag.h.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#include "system/diag.h"
#include "system/reset_log.h"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(diag, CONFIG_APP_LOG_LEVEL);

/* Distinct send error values kept apart; later ones go to "other". */
#define SEND_ERR_SLOTS 4

static atomic_t counters[DIAG_COUNTER_COUNT];

static struct k_spinlock lock;
static struct {
	int value;
	uint32_t count;
} send_err[SEND_ERR_SLOTS];
static uint32_t send_err_other;

static atomic_t disc_count[DIAG_LINK_COUNT];
/* HCI reason of the last disconnection; -1 before the first one. */
static atomic_t disc_last[DIAG_LINK_COUNT] = {ATOMIC_INIT(-1), ATOMIC_INIT(-1)};

static void log_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(log_work, log_handler);

void diag_count(enum diag_counter c)
{
	if (c < DIAG_COUNTER_COUNT) {
		atomic_inc(&counters[c]);
	}
}

uint32_t diag_get(enum diag_counter c)
{
	return c < DIAG_COUNTER_COUNT ? (uint32_t)atomic_get(&counters[c]) : 0;
}

void diag_send_error(int err)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	size_t i;

	for (i = 0; i < SEND_ERR_SLOTS; i++) {
		if (send_err[i].count == 0 || send_err[i].value == err) {
			break;
		}
	}
	if (i < SEND_ERR_SLOTS) {
		send_err[i].value = err;
		send_err[i].count++;
	} else {
		send_err_other++;
	}

	k_spin_unlock(&lock, key);
}

void diag_disconnected(enum diag_link link, uint8_t reason)
{
	if (link < DIAG_LINK_COUNT) {
		atomic_inc(&disc_count[link]);
		atomic_set(&disc_last[link], reason);
	}
}

/* "3 (last 0x13)" or "0". */
static void format_link(char *buf, size_t size, enum diag_link link)
{
	long count = atomic_get(&disc_count[link]);
	long last = atomic_get(&disc_last[link]);

	if (last < 0) {
		snprintk(buf, size, "%ld", count);
	} else {
		snprintk(buf, size, "%ld (last 0x%02lx)", count, last);
	}
}

/* "0" or "3 (-5 x2, -128 x1)" with "other" for the rest. */
static void format_send_errors(char *buf, size_t size)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	uint32_t total = send_err_other;
	size_t len;

	for (size_t i = 0; i < SEND_ERR_SLOTS; i++) {
		total += send_err[i].count;
	}

	len = snprintk(buf, size, "%u", total);
	for (size_t i = 0; i < SEND_ERR_SLOTS && send_err[i].count > 0 && len < size; i++) {
		len += snprintk(buf + len, size - len, "%s%d x%u", i == 0 ? " (" : ", ",
				send_err[i].value, send_err[i].count);
	}
	if (send_err_other > 0 && len < size) {
		len += snprintk(buf + len, size - len, ", other x%u", send_err_other);
	}
	if (total > 0 && len < size) {
		snprintk(buf + len, size - len, ")");
	}

	k_spin_unlock(&lock, key);
}

static void log_handler(struct k_work *work)
{
	char up[24];
	char down[24];
	char errs[72];

	ARG_UNUSED(work);

	LOG_INF("stats rx %u sent %u drop full %u long %u no-down %u no-contact %u cp-err %u "
		"evt-full %u",
		diag_get(DIAG_RX), diag_get(DIAG_SENT), diag_get(DIAG_DROP_FULL),
		diag_get(DIAG_DROP_LONG), diag_get(DIAG_DROP_NO_DOWN),
		diag_get(DIAG_DROP_NO_CONTACT), diag_get(DIAG_CP_ERR),
		diag_get(DIAG_EVT_FULL));

	format_link(up, sizeof(up), DIAG_LINK_UP);
	format_link(down, sizeof(down), DIAG_LINK_DOWN);
	format_send_errors(errs, sizeof(errs));
	LOG_INF("links up-disc %s down-disc %s send-err %s", up, down, errs);

	char resets[80];

	reset_log_format(resets, sizeof(resets));
	LOG_INF("resets %s", resets);

	k_work_reschedule(&log_work, K_MSEC(DIAG_PERIOD_MS));
}

void diag_init(void)
{
	k_work_reschedule(&log_work, K_MSEC(DIAG_PERIOD_MS));
}
