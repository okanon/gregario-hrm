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
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "relay/downstream.h"
#include "relay/relay.h"
#include "system/battery.h"
#include "system/diag.h"
#include "system/power.h"
#include "system/reset_log.h"
#include "system/safety.h"
#include "system/storage.h"
#include "ui/button.h"
#include "ui/buzzer.h"
#include "ui/ui.h"

LOG_MODULE_REGISTER(main, CONFIG_APP_LOG_LEVEL);

/* Status line with the watchdog state (AGENTS.md checks it on hardware):
 * once at start, then at this interval. Each heartbeat also repeats the
 * version, device name and address, so that a console opened after start
 * still shows them (the lines at start may be lost, docs/design.md 8). */
#define HEARTBEAT_INTERVAL_MS 60000
#define TICKS_PER_HEARTBEAT   (HEARTBEAT_INTERVAL_MS / SAFETY_POLL_INTERVAL_MS)

/*
 * batt: last reading and its percentage by the board's curve (higher while
 * charging on USB); on-battery: the last
 * reading without USB power and its age; "none" until there is one. low:
 * the low battery warning is on. "n/a" on boards that do not measure the
 * battery. The buffers are copied by the deferred logger (strings outside
 * read-only memory).
 */
static void log_battery(void)
{
	char batt[24];
	char on_batt[32];
	uint32_t age_s;
	int mv = battery_mv();
	int only_mv = battery_mv_on_battery(&age_s);

	if (!battery_supported()) {
		LOG_INF("battery n/a");
		return;
	}

	if (mv < 0) {
		strcpy(batt, "none");
	} else {
		snprintk(batt, sizeof(batt), "%dmV(%d%%)", mv, battery_percent());
	}
	if (only_mv < 0) {
		strcpy(on_batt, "none");
	} else {
		snprintk(on_batt, sizeof(on_batt), "%dmV (%us ago)", only_mv, age_s);
	}
	LOG_INF("battery batt=%s usb=%d on-battery=%s low=%d", batt, safety_usb_powered(),
	        on_batt, battery_low());
}

static void log_heartbeat(void)
{
	const char *name;
	const char *addr;

	LOG_INF("heartbeat uptime=%llds wdt=%s relay=%s", k_uptime_get() / 1000,
	        safety_wdt_status(), relay_state_name(relay_state_get()));
	log_battery();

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

	/* Before Bluetooth, and before the power on tone: the first start
	 * after another firmware erases storage_partition (up to about 0.7 s),
	 * so feed the watchdog right after it. */
	storage_init();
	reset_log_init();
	safety_poll();

	ui_init();
	button_init();
	diag_init();
	battery_init();
	buzzer_power_on(ui_muted());

	LOG_INF("gregario-hrm %s on %s, reset reason 0x%08x, storage %s", APP_VERSION_STRING,
	        CONFIG_BOARD_TARGET, safety_reset_reason(), storage_status());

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
