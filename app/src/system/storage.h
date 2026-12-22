/*
 * Persistent storage in storage_partition (docs/detailed-design.md 11.6).
 *
 * The Zephyr settings subsystem (NVS backend) owns the partition. Before it
 * is initialized, storage_init() checks that the partition holds this
 * firmware's data; data of another firmware (for example Meshtastic on the
 * MeshTracker X1) is erased. The application stores its values as settings
 * keys under "hrm/" with storage_load() and storage_save().
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STORAGE_H_
#define STORAGE_H_

#include <stdbool.h>
#include <stddef.h>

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

/**
 * Read the value of a settings key, for example "hrm/mute".
 * @return the length of the stored value, 0 if the key is not stored, or a
 *         negative error code (-ENODEV without storage).
 */
int storage_load(const char *key, void *buf, size_t len);

/**
 * Store the value of a settings key. Writes flash: call only when the value
 * changes, from a thread that may block (usually a few ms; up to about
 * 0.1 s when NVS has to erase a sector).
 * @return 0, or a negative error code (-ENODEV without storage).
 */
int storage_save(const char *key, const void *buf, size_t len);

#endif /* STORAGE_H_ */
