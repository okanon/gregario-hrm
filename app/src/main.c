/*
 * Gregar.io HRM: relays heart rate from a phone app to a bike computer
 * (docs/design.md). main() starts the relay and runs the main loop.
 *
 * The LED shows the relay state (ui.c), and a heartbeat line goes to the
 * console.
 *
 * The safety net (watchdog, reboot into the bootloader) is armed from
 * SYS_INIT before main() runs, because boards such as the MeshTracker X1
 * have no reset button and cannot otherwise get back into DFU mode.
 *
 * Bluetooth runs on its own work queue (relay.h); the main loop never waits
 * for it, so the watchdog feed and DFU detection keep running.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#include <app_version.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "battery.h"
#include "button.h"
#include "buzzer.h"
#include "diag.h"
#include "downstream.h"
#include "power.h"
#include "relay.h"
#include "safety.h"
#include "ui.h"

LOG_MODULE_REGISTER(main, CONFIG_APP_LOG_LEVEL);

/* Status line with the watchdog state (AGENTS.md checks it on hardware):
 * once at start, then at this interval. Each heartbeat also repeats the
 * version, device name and address, so that a console opened after start
 * still shows them (the lines at start may be lost, docs/design.md 8). */
#define HEARTBEAT_INTERVAL_MS 60000
#define TICKS_PER_HEARTBEAT   (HEARTBEAT_INTERVAL_MS / SAFETY_POLL_INTERVAL_MS)

static void log_heartbeat(void)
{
	const char *name;
	const char *addr;
	uint32_t batt_age_s;
	int batt_only_mv = battery_mv_on_battery(&batt_age_s);

	LOG_INF("heartbeat uptime=%llds wdt=%s relay=%s", k_uptime_get() / 1000,
	        safety_wdt_status(), relay_state_name(relay_state_get()));
	/* batt: last reading (higher while charging on USB); on-battery: the
	 * last reading without USB power and its age. -1: none yet. low: the
	 * low battery warning is on. */
	LOG_INF("battery batt=%dmV usb=%d on-battery=%dmV (%us ago) low=%d", battery_mv(),
	        safety_usb_powered(), batt_only_mv, batt_only_mv < 0 ? 0U : batt_age_s,
	        battery_low());

	if (downstream_identity(&name, &addr)) {
		LOG_INF("identity %s on %s, name \"%s\", address %s", APP_VERSION_STRING,
		        CONFIG_BOARD_TARGET, name, addr);
	} else {
		LOG_INF("identity %s on %s, Bluetooth not ready", APP_VERSION_STRING,
		        CONFIG_BOARD_TARGET);
	}
}

int main(void)
{
	/* Start full, so the first heartbeat comes right after start. */
	uint32_t hb_tick = TICKS_PER_HEARTBEAT;

	ui_init();
	button_init();
	diag_init();
	battery_init();
	buzzer_power_on();

	LOG_INF("gregario-hrm %s on %s, reset reason 0x%08x", APP_VERSION_STRING,
	        CONFIG_BOARD_TARGET, safety_reset_reason());

	if (relay_init() != 0) {
		LOG_ERR("relay init failed");
	}

	while (1) {
		/* The main loop feeds the watchdog: if it stalls, the SoC resets. */
		safety_poll();

		if (++hb_tick >= TICKS_PER_HEARTBEAT) {
			hb_tick = 0;
			log_heartbeat();
		}

		enum power_state ps = power_poll(relay_state_get() == RELAY_ADVERTISING);

		button_poll();
		ui_update(relay_state_get(), ps);

		k_msleep(SAFETY_POLL_INTERVAL_MS);
	}

	return 0;
}
