/*
 * Default power on and power off melodies.
 *
 * A melody file defines melody_power_on[] and melody_power_off[] as
 * arrays of struct buzzer_tone (buzzer.h); it is included by buzzer.c only.
 * It may also define melody_low_battery[], played instead of the power off
 * melody at the low battery cut-off, together with
 * #define MELODY_HAS_LOW_BATTERY; without it buzzer.c plays three low
 * tones (the low battery warning sound).
 * Select another file with CONFIG_APP_MELODY_FILE. Whatever the file
 * contains, buzzer.c keeps the limits: duty 50 %, each tone at most 1 s,
 * power on at most 2 s, power off and low battery at most 2.5 s,
 * frequencies outside 100 Hz-10 kHz silent.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#include "notes.h"

/* Short gap between notes so that each note stands out. */
#define GAP_MS 20

/* Rising C major arpeggio, ending on a held high C: "ready". */
static const struct buzzer_tone melody_power_on[] = {
	{ NOTE_C7, 70 },  { REST, GAP_MS },
	{ NOTE_E7, 70 },  { REST, GAP_MS },
	{ NOTE_G7, 70 },  { REST, GAP_MS },
	{ NOTE_C8, 160 },
};

/* Falling arpeggio, slowing down to a held low C: "good night". */
static const struct buzzer_tone melody_power_off[] = {
	{ NOTE_G7, 90 },  { REST, GAP_MS },
	{ NOTE_E7, 110 }, { REST, GAP_MS },
	{ NOTE_C7, 220 },
};
