/*
 * Persistent storage in storage_partition (docs/detailed-design.md 11.6).
 *
 * The Zephyr settings subsystem (NVS backend) owns the partition. Before it
 * is initialized, storage_init() checks that the partition holds this
 * firmware's data; data of another firmware (for example Meshtastic on the
 * MeshTracker X1) is erased. The application stores its values as settings
 * keys under "hrm/".
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STORAGE_H_
#define STORAGE_H_

#include <stdbool.h>

/**
 * Prepare the storage. Call once from main() before Bluetooth is enabled,
 * and feed the watchdog right after: erasing the partition takes up to
 * about 0.7 s. Never fails the boot: on an error the firmware runs without
 * storage until the next start.
 */
void storage_init(void);

/** True when storage_init() succeeded and values can be saved. */
bool storage_ready(void);

/** Short status for the log, for example "ok", "new", "erased" or "off(-5)". */
const char *storage_status(void);

#endif /* STORAGE_H_ */
