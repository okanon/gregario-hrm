/*
 * User interface: LED patterns for the relay state (docs/design.md 6.2).
 *
 * Only ui.c drives the LEDs while the firmware runs; power.c switches them
 * off just before System OFF.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef UI_H_
#define UI_H_

#include "power.h"
#include "relay.h"

/** Configure the LEDs (off). Call once from main() before the main loop. */
void ui_init(void);

/**
 * Show the pattern for the current state. Call from the main loop every
 * SAFETY_POLL_INTERVAL_MS; never blocks.
 */
void ui_update(enum relay_state rs, enum power_state ps);

#endif /* UI_H_ */
