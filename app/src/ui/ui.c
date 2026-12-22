/*
 * LED patterns. See ui.h.
 *
 * Every pattern is made of short flashes (about 50 ms on) to save power
 * (docs/design.md 6.2, NFR-402); a one-shot timer ends each flash, so the
 * flash length does not depend on the 100 ms main loop period. The power
 * off request is the only steady light.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#include "ui/ui.h"
#include "system/battery.h"
#include "system/safety.h"
#include "system/storage.h"
#include "ui/buzzer.h"

#include <errno.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(ui, CONFIG_APP_LOG_LEVEL);

/* Every board must provide the app-specific LED aliases (app/boards/). */
#if !DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(led_red)) || \
	!DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(led_green)) || \
	!DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(led_blue))
#error "Board overlay must define led-red, led-green and led-blue aliases"
#endif

#define FLASH_MS      50
#define SLOW_BLINK_MS 2000
#define FAST_BLINK_MS 500
/* Low battery: a red flash this often, on top of the state pattern, and
 * not within LOW_BATT_GAP_MS of a state flash so that both stay visible. */
#define LOW_BATT_FLASH_MS 10000
#define LOW_BATT_GAP_MS   300
/* Button feedback: quick blue blinks, each FEEDBACK_STEP_MS on, then off. */
#define FEEDBACK_STEP_MS 120

enum led_channel {
	LED_RED,
	LED_GREEN,
	LED_BLUE,
	LED_COUNT,
};

/* Colours as bit masks of enum led_channel. White is never used: the
 * bootloader shows white in DFU (FR-402). */
#define COLOUR_OFF    0
#define COLOUR_RED    BIT(LED_RED)
#define COLOUR_GREEN  BIT(LED_GREEN)
#define COLOUR_BLUE   BIT(LED_BLUE)
#define COLOUR_YELLOW (BIT(LED_RED) | BIT(LED_GREEN))
#define COLOUR_CYAN   (BIT(LED_GREEN) | BIT(LED_BLUE))

static const struct gpio_dt_spec leds[LED_COUNT] = {
	[LED_RED] = GPIO_DT_SPEC_GET(DT_ALIAS(led_red), gpios),
	[LED_GREEN] = GPIO_DT_SPEC_GET(DT_ALIAS(led_green), gpios),
	[LED_BLUE] = GPIO_DT_SPEC_GET(DT_ALIAS(led_blue), gpios),
};

static bool led_ok[LED_COUNT];

/* One pattern per state: a colour and how it is shown. */
enum pattern_kind {
	/* Flash every period_ms. */
	PATTERN_BLINK,
	/* Flash once per notification sent downstream. */
	PATTERN_PER_NOTIFICATION,
	/* On until the state changes. */
	PATTERN_STEADY,
};

struct pattern {
	const char *name;
	uint8_t colour;
	enum pattern_kind kind;
	uint16_t period_ms;
};

static const struct pattern pat_advertising = { "blue slow", COLOUR_BLUE, PATTERN_BLINK,
						SLOW_BLINK_MS };
static const struct pattern pat_searching = { "blue fast", COLOUR_BLUE, PATTERN_BLINK,
					      FAST_BLINK_MS };
/* RELAYING on a new upstream link before its first notification: the
 * phone is connected but sends nothing yet (AirHRM keeps its link while not
 * sending). */
static const struct pattern pat_waiting_data = { "cyan fast", COLOUR_CYAN, PATTERN_BLINK,
						 FAST_BLINK_MS };
static const struct pattern pat_relaying = { "green per notification", COLOUR_GREEN,
					     PATTERN_PER_NOTIFICATION, 0 };
static const struct pattern pat_no_signal = { "yellow fast", COLOUR_YELLOW, PATTERN_BLINK,
					      FAST_BLINK_MS };
static const struct pattern pat_holding = { "yellow slow", COLOUR_YELLOW, PATTERN_BLINK,
					    SLOW_BLINK_MS };
static const struct pattern pat_power_off = { "red steady", COLOUR_RED, PATTERN_STEADY, 0 };

static const struct pattern *current;
/* Remaining on/off steps of a button feedback; ui_update() leaves the
 * LEDs alone while it is not 0. Changed by the feedback timer. */
static atomic_t feedback_steps;
/* 1 when muted; stored as MUTE_KEY (one byte, 0 or 1). */
#define MUTE_KEY "hrm/mute"
static atomic_t muted;
static int64_t last_flash;
static int64_t last_low_flash;
static uint32_t last_sent;
static bool was_low;
/* Previous relay state, and whether a notification has been sent since a
 * new upstream link entered RELAYING. */
static enum relay_state last_rs = RELAY_ADVERTISING;
static uint32_t relaying_base;
static bool data_seen;

/* Light the channels in mask; COLOUR_OFF turns the LED off. Also called
 * from the flash timer (interrupt context): gpio_pin_set_dt() on the nRF
 * GPIO driver does not block. */
static void leds_set(uint8_t mask)
{
	for (int i = 0; i < LED_COUNT; i++) {
		if (led_ok[i]) {
			(void)gpio_pin_set_dt(&leds[i], (mask & BIT(i)) ? 1 : 0);
		}
	}
}

static void flash_end(struct k_timer *timer)
{
	ARG_UNUSED(timer);
	leds_set(COLOUR_OFF);
}

static K_TIMER_DEFINE(flash_timer, flash_end, NULL);

/* Odd steps light the LED, even steps turn it off; the last one ends with
 * the LED off and the state pattern shown again by ui_update(). */
static void feedback_step(struct k_timer *timer)
{
	atomic_val_t left = atomic_dec(&feedback_steps) - 1;

	if (left <= 0) {
		atomic_clear(&feedback_steps);
		leds_set(COLOUR_OFF);
		k_timer_stop(timer);
		return;
	}
	leds_set((left % 2) ? COLOUR_OFF : COLOUR_BLUE);
}

static K_TIMER_DEFINE(feedback_timer, feedback_step, NULL);

static void flash(uint8_t colour, int64_t now)
{
	leds_set(colour);
	k_timer_start(&flash_timer, K_MSEC(FLASH_MS), K_NO_WAIT);
	last_flash = now;
}

static const struct pattern *pattern_for(enum relay_state rs, enum power_state ps)
{
	if (ps == POWER_OFF_PENDING) {
		return &pat_power_off;
	}

	switch (rs) {
	case RELAY_ADVERTISING:
		return &pat_advertising;
	case RELAY_SCANNING:
	case RELAY_CONNECTING:
		return &pat_searching;
	case RELAY_RELAYING:
		return data_seen ? &pat_relaying : &pat_waiting_data;
	case RELAY_NO_SIGNAL:
		return &pat_no_signal;
	case RELAY_HOLDING:
	default:
		return &pat_holding;
	}
}

void ui_init(void)
{
	for (int i = 0; i < LED_COUNT; i++) {
		led_ok[i] = gpio_is_ready_dt(&leds[i]) &&
			    gpio_pin_configure_dt(&leds[i], GPIO_OUTPUT_INACTIVE) == 0;
		if (!led_ok[i]) {
			LOG_WRN("LED channel %d unavailable", i);
		}
	}

	uint8_t stored = 0;
	int len = storage_load(MUTE_KEY, &stored, sizeof(stored));

	if (len == sizeof(stored) && stored == 1) {
		atomic_set(&muted, 1);
		LOG_INF("muted (stored)");
		ui_feedback(3);
	} else if (len < 0 && len != -ENODEV) {
		LOG_WRN("mute not read (%d)", len);
	}
}

void ui_feedback(uint8_t count)
{
	if (count == 0) {
		return;
	}
	k_timer_stop(&flash_timer);
	k_timer_stop(&feedback_timer);
	/* On, off, on, off, ...: two steps per blink. */
	atomic_set(&feedback_steps, 2 * count);
	leds_set(COLOUR_BLUE);
	k_timer_start(&feedback_timer, K_MSEC(FEEDBACK_STEP_MS), K_MSEC(FEEDBACK_STEP_MS));
	/* Show the state pattern from its start afterwards. */
	current = NULL;
}

bool ui_mute_toggle(void)
{
	/* atomic_xor() returns the old value. */
	uint8_t now = (atomic_xor(&muted, 1) & 1) ? 0 : 1;
	int err = storage_save(MUTE_KEY, &now, sizeof(now));

	if (err) {
		LOG_WRN("mute not stored (%d), lasts until power off", err);
	}
	return now == 1;
}

bool ui_muted(void)
{
	return atomic_get(&muted) != 0;
}

/*
 * Event sounds. They differ by count and length, not by pitch (FR-405),
 * and stay in the 2-4 kHz band where the buzzer is loud, except the low
 * battery sound (about 1 kHz, still clearly audible on the X1).
 */
#define TONE_HZ 3136 /* G7 */

static const struct buzzer_tone snd_rescan[] = {
	{ 4186, 15 },
};
static const struct buzzer_tone snd_unmute[] = {
	{ TONE_HZ, 150 },
};
static const struct buzzer_tone snd_hr_back[] = {
	{ TONE_HZ, 120 },
};
static const struct buzzer_tone snd_relay_started[] = {
	{ TONE_HZ, 80 }, { 0, 80 }, { TONE_HZ, 80 }, { 0, 80 }, { TONE_HZ, 80 },
};
static const struct buzzer_tone snd_hr_lost[] = {
	{ 2093, 400 }, { 0, 200 }, { 2093, 400 },
};
/* The one low sound, so that it is not mistaken for the others; the
 * default low battery power off melody (buzzer.c) is the same. */
static const struct buzzer_tone snd_low_battery[] = {
	{ 1047, 200 }, { 0, 150 }, { 1047, 200 }, { 0, 150 }, { 1047, 200 },
};

static const struct {
	const char *name;
	const struct buzzer_tone *tones;
	size_t count;
} sounds[] = {
	[UI_SOUND_RESCAN] = { "rescan", snd_rescan, ARRAY_SIZE(snd_rescan) },
	[UI_SOUND_UNMUTE] = { "unmute", snd_unmute, ARRAY_SIZE(snd_unmute) },
	[UI_SOUND_HR_BACK] = { "heart rate back", snd_hr_back, ARRAY_SIZE(snd_hr_back) },
	[UI_SOUND_RELAY_STARTED] = { "relay started", snd_relay_started,
				     ARRAY_SIZE(snd_relay_started) },
	[UI_SOUND_HR_LOST] = { "heart rate lost", snd_hr_lost, ARRAY_SIZE(snd_hr_lost) },
	[UI_SOUND_LOW_BATTERY] = { "low battery", snd_low_battery,
				   ARRAY_SIZE(snd_low_battery) },
};

void ui_sound(enum ui_sound sound)
{
	if (sound <= 0 || sound >= ARRAY_SIZE(sounds) || sounds[sound].tones == NULL) {
		return;
	}
	/* The low battery warning plays even when muted: the rider must know
	 * that the device will switch off soon (D-05). */
	if (ui_muted() && sound != UI_SOUND_UNMUTE && sound != UI_SOUND_LOW_BATTERY) {
		LOG_DBG("sound %s muted", sounds[sound].name);
		return;
	}
	LOG_DBG("sound %s", sounds[sound].name);
	buzzer_request(sounds[sound].tones, sounds[sound].count, (uint8_t)sound);
}

/* Low battery: the sound once when it starts (FR-404), then a red flash
 * every LOW_BATT_FLASH_MS between the state flashes. */
static void low_battery_update(const struct pattern *p, int64_t now)
{
	bool low = battery_low();

	if (low && !was_low) {
		ui_sound(UI_SOUND_LOW_BATTERY);
		/* First flash after a full period: the sound comes first. */
		last_low_flash = now;
	}
	was_low = low;

	if (!low || p->kind == PATTERN_STEADY || atomic_get(&feedback_steps) != 0) {
		return;
	}
	if (now - last_low_flash >= LOW_BATT_FLASH_MS && now - last_flash >= LOW_BATT_GAP_MS) {
		leds_set(COLOUR_RED);
		k_timer_start(&flash_timer, K_MSEC(FLASH_MS), K_NO_WAIT);
		last_low_flash = now;
	}
}

static void state_update(const struct pattern *p, int64_t now)
{
	uint32_t sent = relay_sent_count();

	/* The power off request wins over a button feedback. */
	if (atomic_get(&feedback_steps) != 0) {
		if (p != &pat_power_off) {
			return;
		}
		k_timer_stop(&feedback_timer);
		atomic_clear(&feedback_steps);
	}

	if (p != current) {
		k_timer_stop(&flash_timer);
		leds_set(COLOUR_OFF);
		current = p;
		LOG_DBG("led %s", p->name);

		if (p->kind == PATTERN_STEADY) {
			leds_set(p->colour);
		} else if (p->kind == PATTERN_BLINK) {
			/* Show the new state at once. */
			flash(p->colour, now);
		}
		last_sent = sent;
		return;
	}

	switch (p->kind) {
	case PATTERN_BLINK:
		if (now - last_flash >= p->period_ms) {
			flash(p->colour, now);
		}
		break;
	case PATTERN_PER_NOTIFICATION:
		/* Several notifications within one loop period give one flash. */
		if (sent != last_sent) {
			last_sent = sent;
			flash(p->colour, now);
		}
		break;
	case PATTERN_STEADY:
		break;
	}
}

/*
 * Track whether data has flowed in RELAYING. Only a new upstream link
 * (from SCANNING or CONNECTING) waits for its first notification; back
 * from NO_SIGNAL (data arrived) or HOLDING (same link) counts as flowing.
 */
static void data_update(enum relay_state rs)
{
	uint32_t sent = relay_sent_count();

	if (rs == RELAY_RELAYING && last_rs != RELAY_RELAYING) {
		data_seen = (last_rs == RELAY_NO_SIGNAL || last_rs == RELAY_HOLDING);
		relaying_base = sent;
	}
	if (rs == RELAY_RELAYING && sent != relaying_base) {
		data_seen = true;
	}
	last_rs = rs;
}

void ui_update(enum relay_state rs, enum power_state ps)
{
	int64_t now = k_uptime_get();

	data_update(rs);

	const struct pattern *p = pattern_for(rs, ps);

	state_update(p, now);
	/* After the state pattern, so that a state flash in this same call
	 * cannot hide the red one. */
	low_battery_update(p, now);
}
