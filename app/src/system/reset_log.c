/*
 * Reset history. See reset_log.h.
 *
 * RESETREAS tells a watchdog reset (DOG) and a CPU lockup (LOCKUP) apart,
 * but a crash and an intended soft reset both show as SREQ: the NCS fatal
 * error handler (CONFIG_RESET_ON_FATAL_ERROR) calls sys_arch_reboot(), and
 * the UF2 bootloader also resets the chip after writing firmware or leaving
 * DFU. A crash therefore leaves a mark in RAM that is not cleared at start
 * (__noinit). The fatal error handler only writes this mark; flash is
 * written at the next start, never while handling the fault.
 *
 * The mark is added in front of Zephyr's fatal error path with the linker
 * option --wrap=z_fatal_error (CMakeLists.txt): the arch fault code calls
 * __wrap_z_fatal_error(), which writes the mark and calls the original;
 * that logs and calls the NCS handler, which resets. Those and the safety
 * Kconfig stay unchanged. z_fatal_error() is a kernel internal function
 * (Zephyr 4.4.2, kernel/fatal.c); the build fails if it is renamed.
 *
 * The UF2 bootloader runs between the reset and this firmware and uses RAM
 * from 0x20007F7C. A mark in Zephyr's usual no-init RAM (about 0x20009000
 * and above) was overwritten (XIAO, 2026-12-22), so the mark is placed
 * first in no-init RAM, below that address (reset_log.ld; the link fails
 * otherwise). The mark carries a magic number and a check value; a mark
 * that does not match is ignored and the start is not counted as a crash.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <hal/nrf_power.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/fatal.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/section_tags.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/printk.h>

#include "system/reset_log.h"
#include "system/safety.h"
#include "system/storage.h"

LOG_MODULE_REGISTER(reset_log, CONFIG_APP_LOG_LEVEL);

#define RESETS_KEY "hrm/resets"

/* "CRSH". */
#define CRASH_MAGIC 0x48535243u

struct crash_mark {
	uint32_t magic;
	uint32_t reason;
	uint32_t pc;
	uint32_t check;
};

enum reset_cause {
	CAUSE_NONE,
	CAUSE_WDT,
	CAUSE_CRASH,
	CAUSE_LOCKUP,
};

static const char *const cause_names[] = {
	[CAUSE_NONE] = "none",
	[CAUSE_WDT] = "wdt",
	[CAUSE_CRASH] = "crash",
	[CAUSE_LOCKUP] = "lockup",
};

/* Stored as RESETS_KEY. Raise STORAGE_VERSION in storage.c, or use a new
 * key, if the layout changes. */
struct reset_record {
	uint16_t wdt;
	uint16_t crash;
	uint16_t lockup;
	uint8_t last;   /* enum reset_cause */
	uint8_t unused;
	uint32_t last_reason; /* K_ERR_* of the last crash */
	uint32_t last_pc;     /* PC of the last crash, 0 if unknown */
};

static struct crash_mark crash_mark __attribute__((section(".reset_log_noinit")));
static struct reset_record record;
static bool stored;

static uint32_t mark_check(const struct crash_mark *m)
{
	return ~(m->magic ^ (m->reason << 8) ^ m->pc);
}

void __real_z_fatal_error(unsigned int reason, const struct arch_esf *esf);
void __wrap_z_fatal_error(unsigned int reason, const struct arch_esf *esf);

/* Runs in the fault context: RAM writes only, then the original path,
 * which logs and resets. esf may be NULL on some paths. */
void __wrap_z_fatal_error(unsigned int reason, const struct arch_esf *esf)
{
	crash_mark.reason = reason;
	crash_mark.pc = esf != NULL ? esf->basic.pc : 0;
	crash_mark.magic = CRASH_MAGIC;
	crash_mark.check = mark_check(&crash_mark);

	__real_z_fatal_error(reason, esf);
}

static void count(uint16_t *n)
{
	if (*n < UINT16_MAX) {
		(*n)++;
	}
}

void reset_log_init(void)
{
	uint32_t reas = safety_reset_reason();
	struct crash_mark mark = crash_mark;
	bool crashed = (reas & POWER_RESETREAS_SREQ_Msk) && mark.magic == CRASH_MAGIC &&
		       mark.check == mark_check(&mark);
	enum reset_cause cause = CAUSE_NONE;
	int len;

	/* Clear the mark at once, so that it is never counted twice. */
	memset(&crash_mark, 0, sizeof(crash_mark));

	if (reas & POWER_RESETREAS_DOG_Msk) {
		cause = CAUSE_WDT;
	} else if (reas & POWER_RESETREAS_LOCKUP_Msk) {
		cause = CAUSE_LOCKUP;
	} else if (crashed) {
		cause = CAUSE_CRASH;
	}

	len = storage_load(RESETS_KEY, &record, sizeof(record));
	if (len != sizeof(record) || record.last > CAUSE_LOCKUP) {
		if (len != 0 && len != -ENODEV) {
			LOG_WRN("reset history not read (%d), starting again", len);
		}
		memset(&record, 0, sizeof(record));
	}
	stored = storage_ready();

	if (cause != CAUSE_NONE) {
		count(cause == CAUSE_WDT ? &record.wdt :
		      cause == CAUSE_CRASH ? &record.crash : &record.lockup);
		record.last = cause;
		record.last_reason = cause == CAUSE_CRASH ? mark.reason : 0;
		record.last_pc = cause == CAUSE_CRASH ? mark.pc : 0;

		int err = storage_save(RESETS_KEY, &record, sizeof(record));

		if (err) {
			stored = false;
			if (err != -ENODEV) {
				LOG_WRN("reset history not stored (%d)", err);
			}
		}
	}

	char buf[80];

	reset_log_format(buf, sizeof(buf));
	if (cause != CAUSE_NONE) {
		LOG_WRN("restarted after %s; resets %s", cause_names[cause], buf);
	} else {
		LOG_INF("resets %s", buf);
	}
}

void reset_log_format(char *buf, size_t size)
{
	size_t len = snprintk(buf, size, "wdt %u crash %u lockup %u", record.wdt, record.crash,
			      record.lockup);

	if (len < size && record.last == CAUSE_CRASH) {
		len += snprintk(buf + len, size - len, ", last crash (reason %u, pc 0x%08x)",
				record.last_reason, record.last_pc);
	} else if (len < size && record.last != CAUSE_NONE) {
		len += snprintk(buf + len, size - len, ", last %s", cause_names[record.last]);
	}
	if (len < size && !stored) {
		snprintk(buf + len, size - len, " (not stored)");
	}
}
