/*
 * Button clicks. See button.h.
 *
 * sw0 is sampled every 20 ms by a timer, so that short presses are not
 * missed between two runs of the 100 ms main loop. The timer only counts
 * clicks; the action runs in the main loop (button_poll()).
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#include "ui/button.h"
#include "relay/relay.h"
#include "ui/ui.h"

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(sw0))

#include <zephyr/drivers/gpio.h>

LOG_MODULE_REGISTER(button, CONFIG_APP_LOG_LEVEL);

#define SAMPLE_MS 20
/* A level must be read this many times in a row to count (40 ms). */
#define DEBOUNCE_SAMPLES 2
/* A press longer than this is a hold, not a click; it cancels the count.
 * Well below the 3 s holds of safety.c and power.c. */
#define CLICK_MAX_PRESS_MS 600

/* sw0 is configured as an input by safety.c (SYS_INIT); only read here. */
static const struct gpio_dt_spec button = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);

/* Timer (interrupt context) state. */
static bool stable_pressed;
static uint8_t same_count;
static uint32_t press_start;
static uint32_t last_release;
static uint8_t clicks;
/* The current press is not a click: held at start (the power on press) or
 * held too long. Cleared on release. */
static bool ignore_press;

/* Decided click count for button_poll(); 0 when none. */
static atomic_t decided;

static void sample(struct k_timer *timer)
{
	uint32_t now = k_uptime_get_32();
	bool pressed = gpio_pin_get_dt(&button) > 0;

	ARG_UNUSED(timer);

	if (pressed != stable_pressed) {
		if (++same_count >= DEBOUNCE_SAMPLES) {
			same_count = 0;
			stable_pressed = pressed;
			if (pressed) {
				press_start = now;
			} else {
				if (!ignore_press) {
					clicks++;
					last_release = now;
				}
				ignore_press = false;
			}
		}
	} else {
		same_count = 0;
	}

	if (stable_pressed && !ignore_press && now - press_start > CLICK_MAX_PRESS_MS) {
		ignore_press = true;
		clicks = 0;
	}

	if (!stable_pressed && clicks > 0 &&
	    now - last_release >= CONFIG_APP_CLICK_DECIDE_MS) {
		atomic_set(&decided, clicks);
		clicks = 0;
	}
}

static K_TIMER_DEFINE(sample_timer, sample, NULL);

void button_init(void)
{
	if (!gpio_is_ready_dt(&button)) {
		LOG_WRN("sw0 unavailable, clicks disabled");
		return;
	}

	/* The press that powered the device on is not a click. */
	stable_pressed = gpio_pin_get_dt(&button) > 0;
	ignore_press = stable_pressed;
	k_timer_start(&sample_timer, K_MSEC(SAMPLE_MS), K_MSEC(SAMPLE_MS));
}

void button_poll(void)
{
	atomic_val_t n = atomic_set(&decided, 0);

	switch (n) {
	case 0:
		break;
	case 2:
		LOG_INF("double click: rescan");
		ui_feedback(2);
		ui_sound(UI_SOUND_RESCAN);
		relay_rescan();
		break;
	case 3:
		ui_feedback(3);
		if (ui_mute_toggle()) {
			/* No sound when muting: silence means muted (FR-407). */
			LOG_INF("triple click: muted");
		} else {
			LOG_INF("triple click: unmuted");
			ui_sound(UI_SOUND_UNMUTE);
		}
		break;
	default:
		LOG_DBG("%ld clicks ignored", (long)n);
		break;
	}
}

#else /* !sw0 */

void button_init(void)
{
}

void button_poll(void)
{
}

#endif /* sw0 */
