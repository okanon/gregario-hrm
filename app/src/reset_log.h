/*
 * Reset history (docs/detailed-design.md 11.7, D-04): how often the
 * firmware restarted after a watchdog reset, a crash (fatal error) or a
 * CPU lockup, and the last such restart, kept in storage across power off.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef RESET_LOG_H_
#define RESET_LOG_H_

#include <stddef.h>

/**
 * Classify this start from the reset cause and the crash mark left in RAM
 * by the fatal error handler, count it in storage, and log the history.
 * Call once from main() after storage_init(); writes flash only after a
 * watchdog reset, a crash or a lockup (a few ms, about 0.1 s at most).
 */
void reset_log_init(void);

/**
 * Format the history for the log, for example
 * "wdt 0 crash 1 lockup 0, last crash (reason 0, pc 0x0003a1c4)".
 * Safe from any thread after reset_log_init().
 */
void reset_log_format(char *buf, size_t size);

#endif /* RESET_LOG_H_ */
