/*
 * Buzzer: short tones for power on and power off.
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

/**
 * Play the power-on melody (rising C major arpeggio) if this boot is a
 * power on: power-up, wake from System OFF (button or USB), or the hardware
 * reset. Not after a watchdog reset, a soft reset or a CPU lockup (from
 * safety_reset_reason()).
 *
 * Blocks for about 0.4 s; call once from main() before the main loop.
 */
void buzzer_power_on(void);

/**
 * Play the power-off melody (falling arpeggio). Blocks for about 0.45 s;
 * called from the power-off sequence before the rails are switched off.
 */
void buzzer_power_off(void);

#endif /* BUZZER_H_ */
