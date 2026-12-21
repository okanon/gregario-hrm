/*
 * Battery voltage (docs/design.md 7.3, docs/detailed-design.md 11.5).
 *
 * Boards describe the divider as a "voltage-divider" node labelled vbatt
 * (ADC channel, ratio, switch in power-gpios). Without it, there is no
 * battery measurement and battery_mv() returns -1.
 *
 * Low battery (FR-504): below CONFIG_APP_BATT_WARN_MV the battery is "low"
 * (battery_low()); at or below CONFIG_APP_BATT_CUTOFF_MV battery.c asks
 * power.c to power off (power_request_off()). Each needs
 * BATT_CONFIRM_COUNT readings in a row, and neither is checked on USB
 * power.
 *
 * Battery Service (FR-207, CONFIG_APP_BAS): each reading is turned into the
 * percentage left until the cut-off, with the curve of the board's
 * "gregario-hrm,battery" node, and reported to the bike computer.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef BATTERY_H_
#define BATTERY_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/devicetree.h>

/** Set up the ADC and the divider switch (off), start measuring. Call once
 * from main(). */
void battery_init(void);

/** Whether this board measures the battery (it has a vbatt node). */
static inline bool battery_supported(void)
{
	return DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(vbatt));
}

/** Last valid battery voltage in mV, or -1 if none yet. Any thread. */
int battery_mv(void);

/** Percentage left until the cut-off for the last valid reading, by the
 * board's battery curve (0 % at CONFIG_APP_BATT_CUTOFF_MV, 100 % at the top
 * of the curve), or -1 if none yet. Any thread. */
int battery_percent(void);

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

/**
 * Whether the battery is low (below the warning threshold, confirmed). Set
 * once confirmed and kept until USB power is seen, so that it does not
 * flicker; false on boards without battery measurement. Any thread.
 */
bool battery_low(void);

#endif /* BATTERY_H_ */
