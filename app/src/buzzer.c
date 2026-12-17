/*
 * Buzzer tones. See buzzer.h.
 *
 * The buzzer is assumed to be passive (driven at the tone frequency), as
 * the Meshtastic X1 firmware plays RTTTL melodies on it. Not verified on
 * hardware.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#include "buzzer.h"

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include <hal/nrf_power.h>

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(buzzer)) && DT_NODE_EXISTS(DT_NODELABEL(sensor_power))

#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pwm.h>

/* Longest single tone allowed (AGENTS.md: at most 1 s). */
#define TONE_MAX_MS 1000

/* Time for the rail to come up (board definition: startup-delay-us). */
#define RAIL_STARTUP_US DT_PROP_OR(DT_NODELABEL(sensor_power), startup_delay_us, 5000)

struct tone {
	uint32_t freq_hz; /* 0: silence */
	uint16_t ms;
};

/* Notes in the 2-4 kHz band, where small buzzers are loudest. */
#define NOTE_C7 2093
#define NOTE_E7 2637
#define NOTE_G7 3136
#define NOTE_C8 4186
#define REST    0

/* Short gap between notes so that each note stands out. */
#define GAP_MS 20

static const struct pwm_dt_spec buzzer = PWM_DT_SPEC_GET(DT_ALIAS(buzzer));
static const struct gpio_dt_spec rail =
	GPIO_DT_SPEC_GET(DT_NODELABEL(sensor_power), enable_gpios);

static bool ready;

static void buzzer_stop(void)
{
	(void)pwm_set_dt(&buzzer, buzzer.period, 0);
	(void)gpio_pin_set_dt(&rail, 0);
}

/* Safety net: stops the buzzer even if the playing thread does not. */
static void guard_expired(struct k_timer *timer)
{
	ARG_UNUSED(timer);
	buzzer_stop();
}

static K_TIMER_DEFINE(guard_timer, guard_expired, NULL);

static bool buzzer_ready(void)
{
	if (!ready) {
		ready = pwm_is_ready_dt(&buzzer) && gpio_is_ready_dt(&rail);
		if (!ready) {
			printk("buzzer: not ready\n");
		}
	}
	return ready;
}

static void play(const struct tone *tones, size_t count)
{
	if (!buzzer_ready()) {
		return;
	}

	(void)gpio_pin_configure_dt(&rail, GPIO_OUTPUT_ACTIVE);
	k_busy_wait(RAIL_STARTUP_US);

	for (size_t i = 0; i < count; i++) {
		uint16_t ms = MIN(tones[i].ms, TONE_MAX_MS);

		/* Re-arm the guard for every tone: none may sound past 1 s. */
		k_timer_start(&guard_timer, K_MSEC(TONE_MAX_MS), K_NO_WAIT);

		if (tones[i].freq_hz != 0) {
			uint32_t period = (uint32_t)(NSEC_PER_SEC / tones[i].freq_hz);

			/* Duty 50 %. */
			(void)pwm_set_dt(&buzzer, period, period / 2);
		} else {
			(void)pwm_set_dt(&buzzer, buzzer.period, 0);
		}
		k_msleep(ms);
	}

	k_timer_stop(&guard_timer);
	buzzer_stop();
}

/* Reset causes after which no power-on tone is played. */
#define NO_TONE_RESETREAS \
	(POWER_RESETREAS_DOG_Msk | POWER_RESETREAS_SREQ_Msk | POWER_RESETREAS_LOCKUP_Msk)

void buzzer_power_on(void)
{
	/* Rising C major arpeggio, ending on a held high C: "ready". */
	static const struct tone rising[] = {
		{ NOTE_C7, 70 },  { REST, GAP_MS },
		{ NOTE_E7, 70 },  { REST, GAP_MS },
		{ NOTE_G7, 70 },  { REST, GAP_MS },
		{ NOTE_C8, 160 },
	};
	uint32_t reas = nrf_power_resetreas_get(NRF_POWER);

	/*
	 * The bootloader leaves RESETREAS to the application; clear it so that
	 * the next boot does not see this boot's cause.
	 */
	nrf_power_resetreas_clear(NRF_POWER, reas);
	printk("buzzer: reset reason 0x%08x\n", reas);

	if (reas & NO_TONE_RESETREAS) {
		return;
	}
	play(rising, ARRAY_SIZE(rising));
}

void buzzer_power_off(void)
{
	/* Falling arpeggio, slowing down to a held low C: "good night". */
	static const struct tone falling[] = {
		{ NOTE_G7, 90 },  { REST, GAP_MS },
		{ NOTE_E7, 110 }, { REST, GAP_MS },
		{ NOTE_C7, 220 },
	};

	play(falling, ARRAY_SIZE(falling));
}

#else /* no buzzer */

void buzzer_power_on(void)
{
}

void buzzer_power_off(void)
{
}

#endif
