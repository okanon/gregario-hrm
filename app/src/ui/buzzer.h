/*
 * Buzzer: tones for power on and power off (blocking), and short event
 * sounds that play in the background (buzzer_request()).
 *
 * The buzzer is on PWM (devicetree alias "buzzer") and is powered from the
 * sensor rail (sensor_power, P1.07 on the X1), which is kept off otherwise
 * and switched on only while a tone plays.
 *
 * Rules (AGENTS.md): duty 50 %, each tone at most 1 s, always stopped by a
 * timer. A k_timer stops the buzzer and switches the rail off even if the
 * caller never gets to do it.
 *
 * On boards without the buzzer alias the functions do nothing.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef BUZZER_H_
#define BUZZER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** One tone: frequency (0 for silence) and length. Lengths above 1 s are
 * cut to 1 s. */
struct buzzer_tone {
	uint32_t freq_hz;
	uint16_t ms;
};

/**
 * Play the power-on melody (rising C major arpeggio) if this boot is a
 * power on: power-up, wake from System OFF (button or USB), or the hardware
 * reset. Not after a watchdog reset, a soft reset or a CPU lockup (from
 * safety_reset_reason()).
 *
 * Nothing is played when muted is true (mute stored across power off,
 * D-05). Blocks for about 0.4 s; call once from main() before the main
 * loop.
 */
void buzzer_power_on(bool muted);

/**
 * Stop any other sound for good and play the power off melody, or the low
 * battery melody when low_battery is true. When muted is true the power
 * off melody is skipped; the low battery melody always plays, so that the
 * rider knows why it switched off. Blocks for the melody (at most 2.5 s);
 * called from the power off sequence before the rails are switched off.
 */
void buzzer_power_off(bool low_battery, bool muted);

/**
 * Play tones in the background, on the system work queue; never blocks.
 * tones must stay valid until played (static const). A request with a
 * higher prio than the sound playing replaces it; otherwise the request is
 * dropped. Nothing plays after buzzer_power_off() has started. Safe from
 * any thread.
 */
void buzzer_request(const struct buzzer_tone *tones, size_t count, uint8_t prio);

#endif /* BUZZER_H_ */
