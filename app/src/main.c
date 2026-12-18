/*
 * Gregar.io HRM: relays heart rate from a phone app to a bike computer
 * (docs/design.md). main() starts the relay and runs the main loop.
 *
 * Until the UI (ui.c) exists, the RGB LED steps through all seven on/off
 * combinations of red, green and blue, and a heartbeat line goes to the
 * console, so that the board and each LED channel can still be checked.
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
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "buzzer.h"
#include "power.h"
#include "relay.h"
#include "safety.h"

LOG_MODULE_REGISTER(main, CONFIG_APP_LOG_LEVEL);

#define BLINK_INTERVAL_MS 500
#define TICKS_PER_BLINK   (BLINK_INTERVAL_MS / SAFETY_POLL_INTERVAL_MS)

/* Status line with the watchdog state (AGENTS.md checks it on hardware):
 * once at start, then at this interval. */
#define HEARTBEAT_INTERVAL_MS 60000
#define TICKS_PER_HEARTBEAT   (HEARTBEAT_INTERVAL_MS / SAFETY_POLL_INTERVAL_MS)

/* Every board must provide the app-specific LED aliases (app/boards/). */
#if !DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(led_red)) || \
	!DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(led_green)) || \
	!DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(led_blue))
#error "Board overlay must define led-red, led-green and led-blue aliases"
#endif

enum led_channel {
	LED_RED,
	LED_GREEN,
	LED_BLUE,
	LED_COUNT,
};

static const struct gpio_dt_spec leds[LED_COUNT] = {
	[LED_RED] = GPIO_DT_SPEC_GET(DT_ALIAS(led_red), gpios),
	[LED_GREEN] = GPIO_DT_SPEC_GET(DT_ALIAS(led_green), gpios),
	[LED_BLUE] = GPIO_DT_SPEC_GET(DT_ALIAS(led_blue), gpios),
};

static bool led_ok[LED_COUNT];

/* Colours as bit masks of enum led_channel. */
struct colour {
	const char *name;
	uint8_t mask;
};

static const struct colour colours[] = {
	{ "red", BIT(LED_RED) },
	{ "green", BIT(LED_GREEN) },
	{ "blue", BIT(LED_BLUE) },
	{ "yellow", BIT(LED_RED) | BIT(LED_GREEN) },
	{ "cyan", BIT(LED_GREEN) | BIT(LED_BLUE) },
	{ "magenta", BIT(LED_RED) | BIT(LED_BLUE) },
	{ "white", BIT(LED_RED) | BIT(LED_GREEN) | BIT(LED_BLUE) },
};

static void leds_init(void)
{
	for (int i = 0; i < LED_COUNT; i++) {
		led_ok[i] = gpio_is_ready_dt(&leds[i]) &&
			    gpio_pin_configure_dt(&leds[i], GPIO_OUTPUT_INACTIVE) == 0;
		if (!led_ok[i]) {
			LOG_WRN("LED channel %d unavailable", i);
		}
	}
}

/* Light the channels in mask; mask 0 turns the LED off. */
static void leds_set(uint8_t mask)
{
	for (int i = 0; i < LED_COUNT; i++) {
		if (led_ok[i]) {
			gpio_pin_set_dt(&leds[i], (mask & BIT(i)) ? 1 : 0);
		}
	}
}

int main(void)
{
	uint32_t tick = 0;
	/* Start full, so the first heartbeat comes right after start. */
	uint32_t hb_tick = TICKS_PER_HEARTBEAT;
	size_t colour_idx = 0;
	bool lit = false;

	leds_init();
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
			LOG_INF("heartbeat uptime=%llds wdt=%s relay=%s", k_uptime_get() / 1000,
			        safety_wdt_status(), relay_state_name(relay_state_get()));
		}

		if (power_poll() == POWER_OFF_PENDING) {
			/* Solid red until the button is released and power goes off. */
			leds_set(BIT(LED_RED));
			tick = 0;
			lit = false;
		} else if (++tick >= TICKS_PER_BLINK) {
			tick = 0;
			lit = !lit;

			if (lit) {
				/* On phase: show the next colour. */
				const struct colour *c = &colours[colour_idx];

				leds_set(c->mask);
				LOG_DBG("led %s", c->name);
				colour_idx = (colour_idx + 1) % ARRAY_SIZE(colours);
			} else {
				/* Off phase. */
				leds_set(0);
				LOG_DBG("led off");
			}
		}

		k_msleep(SAFETY_POLL_INTERVAL_MS);
	}

	return 0;
}
