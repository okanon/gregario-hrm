/*
 * Power button: hold sw0 on battery to power off (System OFF); a press
 * powers on again.
 *
 * Power off:
 *   - only on battery (no USB power) and not within POWER_OFF_GUARD_MS of
 *     boot; on USB power the same hold means DFU (safety.c)
 *   - hold sw0 for POWER_OFF_HOLD_MS, then release it; the off sequence
 *     runs on release, so that the release does not wake the chip again
 *   - not released within POWER_OFF_RELEASE_TIMEOUT_MS, or USB plugged in
 *     meanwhile: power off is cancelled
 *
 * Power on: a press of sw0 (or plugging in USB) wakes the chip from System
 * OFF. Waking is a reset, so the bootloader runs first: a short press boots
 * the app, a 3 s hold enters DFU.
 *
 * Low battery: battery.c calls power_request_off(); power_poll() powers off
 * on the main thread, with the low battery melody instead of the power off
 * melody. Not on USB power (FR-505), and not while sw0 is held (it would
 * wake the chip at once).
 *
 * Only boards with the sw0 alias power off; elsewhere power_poll() does
 * nothing and power_request_off() is ignored (no button to power on again).
 * A board with battery measurement but no button would need a way back on
 * first.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef POWER_H_
#define POWER_H_

#include <stdbool.h>

/* How long sw0 must be held on battery to request power off. */
#define POWER_OFF_HOLD_MS 3000

/*
 * No power off within this time after boot (AGENTS.md guard). Covers a
 * button still held when the UF2 bootloader returns to the app 3 s after a
 * button-hold DFU entry on battery, and presses right after power on. A
 * power-off loop cannot lock the device out: with USB power the app never
 * powers off, and button + USB plug-in resets into the bootloader.
 */
#define POWER_OFF_GUARD_MS 10000

/* Power off is cancelled if sw0 is not released within this time. */
#define POWER_OFF_RELEASE_TIMEOUT_MS 10000

/* Wait for the Bluetooth links to close before power off (FR-502). The
 * watchdog is fed after it, before the power off or low battery melody
 * (at most 2.5 s, buzzer.c), so each wait stays well below the 4 s
 * watchdog timeout. */
#define POWER_OFF_BT_TIMEOUT_MS 500

/* Why power off was requested from another module. */
enum power_off_reason {
	POWER_OFF_LOW_BATTERY = 1,
};

enum power_state {
	/* Normal operation. */
	POWER_IDLE,
	/* Hold detected; waiting for sw0 to be released before powering off. */
	POWER_OFF_PENDING,
};

/**
 * Check the power button and the auto power off time. Call from the main
 * loop, next to safety_poll().
 * Never blocks. Does not return once the off sequence has started.
 *
 * @param waiting_for_bike true while the relay waits for a bike computer
 *        (ADVERTISING); on battery, power off after CONFIG_APP_AUTO_OFF_MIN.
 * @return POWER_OFF_PENDING while waiting for sw0 to be released, so that
 *         the caller can show it (e.g. a solid LED); POWER_IDLE otherwise.
 */
enum power_state power_poll(bool waiting_for_bike);

/**
 * Ask for power off; power_poll() carries it out on the main thread. Never
 * blocks; safe from any thread. Dropped while on USB power.
 */
void power_request_off(enum power_off_reason reason);

#endif /* POWER_H_ */
