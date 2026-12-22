/*
 * Button clicks (docs/design.md 6.1): double click for a manual rescan,
 * triple click to toggle mute. Boards without sw0 get empty functions.
 *
 * Holds are not handled here: safety.c (3 s on USB: DFU) and power.c (3 s
 * on battery: power off) read the same button. A press longer than a click
 * cancels the click count, so a hold never also counts as clicks.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef BUTTON_H_
#define BUTTON_H_

/** Start sampling sw0. Call once from main() before the main loop. */
void button_init(void);

/**
 * Carry out a decided click action (rescan, mute, feedback). Call from the
 * main loop; never blocks.
 */
void button_poll(void);

#endif /* BUTTON_H_ */
