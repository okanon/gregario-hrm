/*
 * Safety net for boards without a reset button (e.g. SenseCAP MeshTracker X1).
 *
 * The watchdog and the DFU entry inputs are armed automatically from
 * SYS_INIT (POST_KERNEL), before main() runs.
 *
 * Provides three ways back to a recoverable state:
 *   - Hardware watchdog: a hung application is reset, so the bootloader
 *     runs again and its button-hold DFU entry becomes reachable.
 *   - Button hold: holding sw0 for SAFETY_DFU_HOLD_MS while USB power is
 *     present reboots into the UF2 bootloader (only on boards that define
 *     the sw0 alias). Without USB the UF2 bootloader returns to the app
 *     within 3 s anyway, so on battery the hold is left to the app (power
 *     off, see power.h).
 *   - USB "1200 bps touch": opening the console CDC ACM port at 1200 baud
 *     and dropping DTR reboots into the UF2 bootloader.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef SAFETY_H_
#define SAFETY_H_

#include <stdbool.h>
#include <stdint.h>

/* Hardware watchdog timeout. safety_poll() must run well within this. */
#define SAFETY_WDT_TIMEOUT_MS 4000

/* How long sw0 must be held to request the bootloader. */
#define SAFETY_DFU_HOLD_MS 3000

/* Recommended interval between safety_poll() calls. */
#define SAFETY_POLL_INTERVAL_MS 100

/**
 * Feed the watchdog and check the DFU entry requests.
 *
 * Call periodically (every SAFETY_POLL_INTERVAL_MS) from the thread whose
 * progress proves that the application is healthy. Does not return if a
 * DFU request is detected.
 */
void safety_poll(void);

/**
 * Describe the hardware watchdog state for diagnostics.
 *
 * Returns e.g. "armed(4000ms,err=0)", "inherited(4000ms,err=-16)" or
 * "off(err=-19)". "inherited" means the WDT was already running at boot,
 * left by an earlier firmware across a soft reset. The returned string is
 * a static buffer; call from one thread only (the main loop).
 */
const char *safety_wdt_status(void);

/**
 * Whether USB power (VBUS) is present.
 */
bool safety_usb_powered(void);

/**
 * Reset reason of this boot (nRF RESETREAS bits, POWER_RESETREAS_*_Msk).
 *
 * RESETREAS is read once and cleared in SYS_INIT (the bootloader leaves it
 * to the application), so that every module sees the same value and the
 * next boot does not see this boot's cause. 0 means power-up.
 */
uint32_t safety_reset_reason(void);

/**
 * Reboot into the UF2 bootloader (mass-storage DFU mode). Does not return.
 */
void safety_enter_dfu(void);

#endif /* SAFETY_H_ */
