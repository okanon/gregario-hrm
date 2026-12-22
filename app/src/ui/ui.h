/*
 * User interface: LED patterns for the relay state (docs/design.md 6.2),
 * button feedback and mute (6.1).
 *
 * Only ui.c drives the LEDs while the firmware runs; power.c switches them
 * off just before System OFF.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef UI_H_
#define UI_H_

#include "relay/relay.h"
#include "system/power.h"

/**
 * Configure the LEDs (off) and read the stored mute. When muted, blink
 * blue 3 times (as after the triple click) so that a start without the
 * power on tone is not mistaken for a fault. Call once from main() after
 * storage_init() and before the main loop.
 */
void ui_init(void);

/**
 * Show the pattern for the current state. Call from the main loop every
 * SAFETY_POLL_INTERVAL_MS; never blocks. Also shows a low battery
 * (battery_low()): a short red flash every 10 s on top of the state
 * pattern, and the low battery sound once when it starts.
 */
void ui_update(enum relay_state rs, enum power_state ps);

/**
 * Blink blue `count` times to acknowledge a button action, then return to
 * the state pattern. Call from the main thread.
 */
void ui_feedback(uint8_t count);

/**
 * Toggle mute and store it, so that it lasts across power off (D-05). Call
 * from the main thread: writing flash may block for about 0.1 s. If it
 * cannot be stored, mute still applies until power off.
 * @return true if muted.
 */
bool ui_mute_toggle(void);

/**
 * Whether sounds are muted: the event sounds except UI_SOUND_UNMUTE and
 * UI_SOUND_LOW_BATTERY, and the power on and power off tones except the
 * low battery power off. Safe from any thread.
 */
bool ui_muted(void);

/* Event sounds (docs/design.md 6.3), in priority order: a sound replaces a
 * lower one that is playing; a lower one is dropped. */
enum ui_sound {
	UI_SOUND_RESCAN = 1,
	UI_SOUND_UNMUTE,
	UI_SOUND_HR_BACK,
	UI_SOUND_RELAY_STARTED,
	UI_SOUND_HR_LOST,
	UI_SOUND_LOW_BATTERY,
};

/**
 * Play an event sound unless muted (UI_SOUND_UNMUTE and
 * UI_SOUND_LOW_BATTERY always play). Never blocks; safe from any thread.
 * Power on and power off tones are not event sounds (buzzer.h).
 */
void ui_sound(enum ui_sound sound);

#endif /* UI_H_ */
