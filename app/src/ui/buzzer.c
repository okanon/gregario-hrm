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

#include "ui/buzzer.h"
#include "system/safety.h"

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/util.h>

#include <hal/nrf_power.h>

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(buzzer)) && DT_NODE_EXISTS(DT_NODELABEL(sensor_power))

#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pwm.h>

LOG_MODULE_REGISTER(buzzer, CONFIG_APP_LOG_LEVEL);

/* Longest single tone allowed (AGENTS.md: at most 1 s). */
#define TONE_MAX_MS 1000

/* Time for the rail to come up (board definition: startup-delay-us). */
#define RAIL_STARTUP_US DT_PROP_OR(DT_NODELABEL(sensor_power), startup_delay_us, 5000)

/*
 * Longest power on and power off melodies. Both block the main thread,
 * which feeds the 4 s watchdog, so a melody file must not be able to make
 * them longer.
 * - Power on plays before the first feed, after the boot and before
 *   relay_init() (Bluetooth and settings): that time is not measured, so
 *   it keeps the tighter limit.
 * - Power off plays right after a feed (power.c) and is followed only by
 *   a few ms of shutdown before System OFF: 2.5 s leaves about 1.4 s.
 */
#define MELODY_ON_MAX_MS  2000
#define MELODY_OFF_MAX_MS 2500

/* Frequencies outside this range play as silence (typo guard). */
#define TONE_MIN_HZ 100
#define TONE_MAX_HZ 10000

/* Power on and power off melodies, from CONFIG_APP_MELODY_FILE
 * (app/CMakeLists.txt passes its full path). */
#include APP_MELODY_FILE

/* A melody file may define melody_low_battery[] (with #define
 * MELODY_HAS_LOW_BATTERY); otherwise the low battery power off plays the
 * warning sound of ui.c: three low tones. */
#ifndef MELODY_HAS_LOW_BATTERY
static const struct buzzer_tone melody_low_battery[] = {
	{ 1047, 200 }, { 0, 150 }, { 1047, 200 }, { 0, 150 }, { 1047, 200 },
};
#endif

static const struct pwm_dt_spec buzzer = PWM_DT_SPEC_GET(DT_ALIAS(buzzer));
static const struct gpio_dt_spec rail =
	GPIO_DT_SPEC_GET(DT_NODELABEL(sensor_power), enable_gpios);

static bool ready;

static void buzzer_stop(void);

/* Safety net: stops the buzzer even if the playing thread does not. */
static void guard_expired(struct k_timer *timer)
{
	ARG_UNUSED(timer);
	buzzer_stop();
}

static K_TIMER_DEFINE(guard_timer, guard_expired, NULL);

/* Set the PWM for one tone (duty 50 %) and re-arm the guard: no tone may
 * sound past 1 s, whoever plays it. Returns the tone length, cut to 1 s. */
static uint16_t tone_start(const struct buzzer_tone *t)
{
	k_timer_start(&guard_timer, K_MSEC(TONE_MAX_MS), K_NO_WAIT);

	if (t->freq_hz >= TONE_MIN_HZ && t->freq_hz <= TONE_MAX_HZ) {
		uint32_t period = (uint32_t)(NSEC_PER_SEC / t->freq_hz);

		(void)pwm_set_dt(&buzzer, period, period / 2);
	} else {
		(void)pwm_set_dt(&buzzer, buzzer.period, 0);
	}
	return MIN(t->ms, TONE_MAX_MS);
}

static void buzzer_stop(void)
{
	(void)pwm_set_dt(&buzzer, buzzer.period, 0);
	(void)gpio_pin_set_dt(&rail, 0);
}


static bool buzzer_ready(void)
{
	if (!ready) {
		ready = pwm_is_ready_dt(&buzzer) && gpio_is_ready_dt(&rail);
		if (!ready) {
			LOG_WRN("not ready");
		}
	}
	return ready;
}

static void play(const struct buzzer_tone *tones, size_t count, uint32_t max_ms)
{
	if (!buzzer_ready()) {
		return;
	}

	(void)gpio_pin_configure_dt(&rail, GPIO_OUTPUT_ACTIVE);
	k_busy_wait(RAIL_STARTUP_US);

	uint32_t total = 0;

	for (size_t i = 0; i < count && total < max_ms; i++) {
		/* Not inside MIN(): the macro evaluates its arguments twice.
		 * The last tone is cut so that the melody ends at the limit. */
		uint32_t ms = tone_start(&tones[i]);

		ms = MIN(ms, max_ms - total);

		k_msleep(ms);
		total += ms;
	}

	k_timer_stop(&guard_timer);
	buzzer_stop();
}

/*
 * Background sounds. Both work items run on the system work queue, so the
 * player state below has a single user; only the pending request is shared
 * with the callers (spinlock). buzzer_power_off() stops the player before
 * it plays, so the PWM and the rail have one owner at a time.
 */
static struct k_spinlock req_lock;
static const struct buzzer_tone *req_tones;
static size_t req_count;
static uint8_t req_prio;
static bool shut_down;

static const struct buzzer_tone *cur_tones;
static size_t cur_count;
static size_t cur_idx;
static uint8_t cur_prio;
static bool cur_playing;

static void step_handler(struct k_work *work);
static void request_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(step_work, step_handler);
static K_WORK_DEFINE(request_work, request_handler);

static void step_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (!cur_playing) {
		return;
	}
	if (cur_idx >= cur_count) {
		LOG_DBG("sound done");
		k_timer_stop(&guard_timer);
		buzzer_stop();
		cur_playing = false;
		return;
	}
	LOG_DBG("tone %u: %u Hz %u ms", (unsigned int)cur_idx, cur_tones[cur_idx].freq_hz,
		cur_tones[cur_idx].ms);
	/* Not inside K_MSEC(): the macro evaluates its argument more than once. */
	uint16_t ms = tone_start(&cur_tones[cur_idx]);

	cur_idx++;
	k_work_reschedule(&step_work, K_MSEC(ms));
}

static void request_handler(struct k_work *work)
{
	const struct buzzer_tone *tones;
	size_t count;
	uint8_t prio;
	k_spinlock_key_t key = k_spin_lock(&req_lock);

	ARG_UNUSED(work);

	tones = req_tones;
	count = req_count;
	prio = req_prio;
	req_tones = NULL;
	k_spin_unlock(&req_lock, key);

	if (tones == NULL || shut_down || !buzzer_ready()) {
		return;
	}
	if (cur_playing && prio <= cur_prio) {
		LOG_DBG("sound (prio %u) dropped, prio %u playing", prio, cur_prio);
		return;
	}

	LOG_DBG("sound prio %u: %u tones%s", prio, (unsigned int)count,
		cur_playing ? ", replacing" : "");
	/* Same queue as step_work: it is not running now. */
	(void)k_work_cancel_delayable(&step_work);
	cur_tones = tones;
	cur_count = count;
	cur_idx = 0;
	cur_prio = prio;
	if (!cur_playing) {
		cur_playing = true;
		(void)gpio_pin_configure_dt(&rail, GPIO_OUTPUT_ACTIVE);
		/* Let the rail come up before the first tone. */
		k_work_reschedule(&step_work, K_USEC(RAIL_STARTUP_US));
	} else {
		k_work_reschedule(&step_work, K_NO_WAIT);
	}
}

void buzzer_request(const struct buzzer_tone *tones, size_t count, uint8_t prio)
{
	k_spinlock_key_t key = k_spin_lock(&req_lock);

	if (tones == NULL || count == 0 || shut_down ||
	    (req_tones != NULL && prio <= req_prio)) {
		k_spin_unlock(&req_lock, key);
		return;
	}
	req_tones = tones;
	req_count = count;
	req_prio = prio;
	k_spin_unlock(&req_lock, key);

	k_work_submit(&request_work);
}

/* Stop background sounds for good; waits until neither work item runs.
 * Not for the system work queue (it would wait for itself). */
static void player_shut_down(void)
{
	struct k_work_sync sync;
	k_spinlock_key_t key = k_spin_lock(&req_lock);

	shut_down = true;
	req_tones = NULL;
	k_spin_unlock(&req_lock, key);

	(void)k_work_cancel_sync(&request_work, &sync);
	(void)k_work_cancel_delayable_sync(&step_work, &sync);
	cur_playing = false;
	k_timer_stop(&guard_timer);
	buzzer_stop();
}

/* Reset causes after which no power-on tone is played. */
#define NO_TONE_RESETREAS \
	(POWER_RESETREAS_DOG_Msk | POWER_RESETREAS_SREQ_Msk | POWER_RESETREAS_LOCKUP_Msk)

void buzzer_power_on(bool muted)
{
	/* Read and cleared once at boot by safety.c. */
	uint32_t reas = safety_reset_reason();

	if (muted || (reas & NO_TONE_RESETREAS)) {
		return;
	}
	play(melody_power_on, ARRAY_SIZE(melody_power_on), MELODY_ON_MAX_MS);
}

void buzzer_power_off(bool low_battery, bool muted)
{
	player_shut_down();
	if (low_battery) {
		play(melody_low_battery, ARRAY_SIZE(melody_low_battery), MELODY_OFF_MAX_MS);
	} else if (!muted) {
		play(melody_power_off, ARRAY_SIZE(melody_power_off), MELODY_OFF_MAX_MS);
	}
}

#else /* no buzzer */

void buzzer_request(const struct buzzer_tone *tones, size_t count, uint8_t prio)
{
	ARG_UNUSED(tones);
	ARG_UNUSED(count);
	ARG_UNUSED(prio);
}

void buzzer_power_on(bool muted)
{
	ARG_UNUSED(muted);
}

void buzzer_power_off(bool low_battery, bool muted)
{
	ARG_UNUSED(low_battery);
	ARG_UNUSED(muted);
}

#endif
