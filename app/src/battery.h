/*
 * Battery voltage (docs/design.md 7.3, docs/detailed-design.md 11.5).
 *
 * Boards describe the divider as a "voltage-divider" node labelled vbatt
 * (ADC channel, ratio, switch in power-gpios). Without it, there is no
 * battery measurement and battery_mv() returns -1.
 *
 * Stage A: measure and log only. No warning, no power off.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef BATTERY_H_
#define BATTERY_H_

#include <stdint.h>

/** Set up the ADC and the divider switch (off), start measuring. Call once
 * from main(). */
void battery_init(void);

/** Last valid battery voltage in mV, or -1 if none yet. Any thread. */
int battery_mv(void);

/**
 * Last valid voltage measured without USB power (not charging), in mV, or
 * -1 if none since start. *age_s is set to its age in seconds. Lets the
 * log show the battery's own voltage while USB is connected. Any thread.
 */
int battery_mv_on_battery(uint32_t *age_s);

/**
 * Stop measuring for good and switch the divider off. Call before System
 * OFF, so that no measurement can switch the divider on again; output
 * latches keep their level while the chip is off.
 */
void battery_shutdown(void);

#endif /* BATTERY_H_ */
