/*
 * Battery voltage. See battery.h.
 *
 * Every BATT_PERIOD_MS on the system work queue: switch the divider on,
 * wait for it to settle (power-on-sample-delay-us), take BATT_SAMPLES ADC
 * readings, switch the divider off, scale by the divider ratio.
 *
 * The divider switch is on only during a measurement:
 *   - read_handler() switches it off on every path, before anything else;
 *   - a k_timer switches it off after BATT_SWITCH_GUARD_MS even if the
 *     work queue never runs read_handler();
 *   - it is never switched on if the ADC could not be set up, or after
 *     battery_shutdown().
 *
 * Low battery: a reading below a threshold starts a recheck every
 * BATT_RECHECK_MS; BATT_CONFIRM_COUNT low readings in a row decide, one
 * reading above starts over (back to BATT_PERIOD_MS). Failed or invalid
 * readings neither count nor start over. On USB power nothing is decided
 * and the counts and the warning are cleared (FR-505); after unplugging,
 * counting starts again.
 *   - warning (CONFIG_APP_BATT_WARN_MV, below): battery_low() turns true
 *     and stays true until USB power is seen;
 *   - cut-off (CONFIG_APP_BATT_CUTOFF_MV, at or below): power_request_off()
 *     once; power.c carries it out on the main thread.
 *
 * Battery Service (CONFIG_APP_BAS, FR-207): every valid reading is turned
 * into the percentage left until the cut-off (0 % at
 * CONFIG_APP_BATT_CUTOFF_MV) with the board's curve (the
 * "gregario-hrm,battery" node, ocv-capacity-table-0) and reported with bt_bas_set_battery_level(),
 * which notifies every subscribed peer (normally the bike computer). A
 * change is reported at most once per BATT_PERIOD_MS, also while rechecks
 * run every BATT_RECHECK_MS: a link that stops acknowledging is dropped by
 * its supervision timeout (32 s at most) before the next report, so this
 * module never has more than one ATT buffer in flight per link
 * (relay_fwd.c counts them). Readings on USB power
 * are reported too; they are higher while charging. Runs on the system work
 * queue, where Zephyr never waits for an ATT buffer (it fails instead).
 *
 * The ratio comes from the board (vbatt). On the MeshTracker X1 it is 2:1
 * according to ZephCore and Meshtastic; the resistor values are not known
 * and the ratio is not yet checked against a known voltage.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#include "system/battery.h"
#include "system/power.h"
#include "system/safety.h"

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

#define VBATT DT_NODELABEL(vbatt)

#if DT_NODE_HAS_STATUS_OKAY(VBATT)

#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/adc/voltage_divider.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor/battery.h>

#if defined(CONFIG_APP_BAS)
#include <zephyr/bluetooth/services/bas.h>
#endif

#define BATTERY_CURVE DT_COMPAT_GET_ANY_STATUS_OKAY(gregario_hrm_battery)
BUILD_ASSERT(DT_HAS_COMPAT_STATUS_OKAY(gregario_hrm_battery),
	     "a board with vbatt needs a \"gregario-hrm,battery\" node with its curve");

LOG_MODULE_REGISTER(battery, CONFIG_APP_LOG_LEVEL);

/* Measurement period, and the first one after start. */
#define BATT_PERIOD_MS 60000
#define BATT_FIRST_MS  1000
/* After a reading below a threshold: recheck this often, and decide after
 * this many low readings in a row (design 7.3). */
#define BATT_RECHECK_MS    10000
#define BATT_CONFIRM_COUNT 3
/* ADC readings averaged per measurement. */
#define BATT_SAMPLES 8
/* The divider is switched off by the guard after this, whatever happens. */
#define BATT_SWITCH_GUARD_MS 50
#define BATT_SETTLE_US       DT_PROP(VBATT, power_on_sample_delay_us)
BUILD_ASSERT(BATT_SETTLE_US / 1000 + 10 < BATT_SWITCH_GUARD_MS,
	     "the guard must leave time to settle and read");

/* Readings outside this range are invalid and ignored (design 7.3). */
#define BATT_VALID_MIN_MV 500
#define BATT_VALID_MAX_MV 5000

static const struct voltage_divider_dt_spec divider = VOLTAGE_DIVIDER_DT_SPEC_GET(VBATT);
static const struct gpio_dt_spec divider_switch = GPIO_DT_SPEC_GET(VBATT, power_gpios);

static const int32_t ocv_table[BATTERY_OCV_TABLE_LEN] =
	BATTERY_OCV_TABLE_DT_GET(BATTERY_CURVE, ocv_capacity_table_0);

static atomic_t last_mv = ATOMIC_INIT(-1);
static atomic_t last_pct = ATOMIC_INIT(-1);
/* The last valid reading without USB power, and k_uptime_get_32() then. */
static atomic_t battery_only_mv = ATOMIC_INIT(-1);
static atomic_t battery_only_at;
static atomic_t stopped;
static atomic_t low;
/* Consecutive low readings; used by read_handler() only. */
static uint8_t warn_count;
static uint8_t cutoff_count;
static bool cutoff_requested;
#if defined(CONFIG_APP_BAS)
/* The level last given to the Battery Service (-1: none yet) and
 * k_uptime_get_32() then; used by read_handler() only. */
static int bas_pct = -1;
static uint32_t bas_at;
#endif
/* Set by the guard timer; logged from the work queue. */
static atomic_t guard_fired;
static bool adc_ready;

static void start_handler(struct k_work *work);
static void read_handler(struct k_work *work);
static void guard_expiry(struct k_timer *timer);

static K_WORK_DELAYABLE_DEFINE(start_work, start_handler);
static K_WORK_DELAYABLE_DEFINE(read_work, read_handler);
static K_TIMER_DEFINE(guard_timer, guard_expiry, NULL);

static void divider_off(void)
{
	(void)gpio_pin_set_dt(&divider_switch, 0);
	k_timer_stop(&guard_timer);
}

/* Interrupt context. */
static void guard_expiry(struct k_timer *timer)
{
	ARG_UNUSED(timer);
	(void)gpio_pin_set_dt(&divider_switch, 0);
	atomic_set(&guard_fired, 1);
}

/* Recheck soon while a low reading waits for confirmation. */
static void schedule_next(void)
{
	bool confirming = (warn_count > 0 && !atomic_get(&low)) ||
			  (cutoff_count > 0 && !cutoff_requested);

	if (!atomic_get(&stopped)) {
		k_work_reschedule(&start_work,
				  K_MSEC(confirming ? BATT_RECHECK_MS : BATT_PERIOD_MS));
	}
}

/*
 * Percentage left until the cut-off, 0..100: the board's curve gives the
 * charge in milli-percent, and the charge at CONFIG_APP_BATT_CUTOFF_MV is
 * taken as 0 %, so that the rider sees 0 % when the device is about to
 * power off (design 7.3). A cut-off at or above the top of the curve (test
 * builds) gives 100 % above it and 0 % otherwise.
 */
static int to_percent(int32_t mv)
{
	int32_t soc = battery_soc_lookup(ocv_table, (uint32_t)mv * 1000U);
	int32_t soc_cut = battery_soc_lookup(ocv_table, CONFIG_APP_BATT_CUTOFF_MV * 1000U);
	int32_t span = 100000 - soc_cut;

	if (span <= 0) {
		return mv > CONFIG_APP_BATT_CUTOFF_MV ? 100 : 0;
	}
	return CLAMP(((soc - soc_cut) * 100 + span / 2) / span, 0, 100);
}

/* Report a changed level to the Battery Service, at most once per
 * BATT_PERIOD_MS (see the top of the file). */
static void report_level(int pct)
{
#if defined(CONFIG_APP_BAS)
	uint32_t now = k_uptime_get_32();
	int err;

	if (pct == bas_pct || (bas_pct >= 0 && now - bas_at < BATT_PERIOD_MS)) {
		return;
	}
	err = bt_bas_set_battery_level((uint8_t)pct);
	if (err) {
		/* Retried with the next reading. */
		LOG_WRN("battery level not reported (err %d)", err);
		return;
	}
	bas_pct = pct;
	bas_at = now;
#else
	ARG_UNUSED(pct);
#endif
}

/* Count a valid reading against the thresholds (see the top of the file). */
static void judge(int32_t mv)
{
	if (safety_usb_powered()) {
		if (atomic_set(&low, 0) != 0) {
			LOG_INF("USB power, low battery warning cleared");
		}
		warn_count = 0;
		cutoff_count = 0;
		cutoff_requested = false;
		return;
	}

	warn_count = (mv < CONFIG_APP_BATT_WARN_MV) ? MIN(warn_count + 1, BATT_CONFIRM_COUNT) : 0;
	cutoff_count =
		(mv <= CONFIG_APP_BATT_CUTOFF_MV) ? MIN(cutoff_count + 1, BATT_CONFIRM_COUNT) : 0;

	if (warn_count >= BATT_CONFIRM_COUNT && !atomic_get(&low)) {
		atomic_set(&low, 1);
		LOG_WRN("battery low: %d mV (below %d mV)", (int)mv, CONFIG_APP_BATT_WARN_MV);
	}
	if (cutoff_count >= BATT_CONFIRM_COUNT && !cutoff_requested) {
		cutoff_requested = true;
		LOG_WRN("battery empty: %d mV (at or below %d mV), powering off", (int)mv,
			CONFIG_APP_BATT_CUTOFF_MV);
		power_request_off(POWER_OFF_LOW_BATTERY);
	}
}

static void start_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (atomic_get(&stopped) || !adc_ready) {
		return;
	}

	k_timer_start(&guard_timer, K_MSEC(BATT_SWITCH_GUARD_MS), K_NO_WAIT);
	if (gpio_pin_set_dt(&divider_switch, 1) != 0) {
		divider_off();
		LOG_WRN("divider switch failed");
		schedule_next();
		return;
	}
	k_work_reschedule(&read_work, K_USEC(BATT_SETTLE_US));
}

/* Average of BATT_SAMPLES readings in mV at the ADC pin, or a negative
 * error. */
static int read_adc_mv(int32_t *mv)
{
	int16_t sample;
	int32_t sum = 0;
	struct adc_sequence seq = {
		.buffer = &sample,
		.buffer_size = sizeof(sample),
	};
	int err;

	err = adc_sequence_init_dt(&divider.port, &seq);
	if (err) {
		return err;
	}

	for (int i = 0; i < BATT_SAMPLES; i++) {
		err = adc_read_dt(&divider.port, &seq);
		if (err) {
			return err;
		}
		/* The SAADC can report small negative values near 0 V. */
		sum += MAX(sample, 0);
	}

	*mv = sum / BATT_SAMPLES;
	return adc_raw_to_millivolts_dt(&divider.port, mv);
}

static void read_handler(struct k_work *work)
{
	int32_t mv = 0;
	int err;

	ARG_UNUSED(work);

	if (atomic_get(&stopped)) {
		divider_off();
		return;
	}

	if (atomic_cas(&guard_fired, 1, 0)) {
		/* Switched off before the reading: skip it, it would be low. */
		divider_off();
		LOG_WRN("divider switched off by the guard, reading skipped");
		schedule_next();
		return;
	}

	err = read_adc_mv(&mv);
	/* Off on every path, before anything else. */
	divider_off();

	if (err == 0) {
		err = voltage_divider_scale_dt(&divider, &mv);
	}
	if (err) {
		LOG_WRN("battery reading failed (err %d)", err);
	} else if (mv < BATT_VALID_MIN_MV || mv >= BATT_VALID_MAX_MV) {
		LOG_WRN("battery reading %d mV out of range, ignored", (int)mv);
	} else {
		int pct = to_percent(mv);

		atomic_set(&last_mv, mv);
		atomic_set(&last_pct, pct);
		if (!safety_usb_powered()) {
			atomic_set(&battery_only_at, (atomic_val_t)k_uptime_get_32());
			atomic_set(&battery_only_mv, mv);
		}
		LOG_DBG("battery %d mV, %d %%", (int)mv, pct);
		report_level(pct);
		judge(mv);
	}

	schedule_next();
}

void battery_init(void)
{
	int err;

	/* Off first, so that no failure below leaves it on. */
	err = gpio_is_ready_dt(&divider_switch)
		      ? gpio_pin_configure_dt(&divider_switch, GPIO_OUTPUT_INACTIVE)
		      : -ENODEV;
	if (err) {
		LOG_WRN("divider switch not ready (err %d), no battery measurement", err);
		return;
	}

	err = adc_is_ready_dt(&divider.port) ? adc_channel_setup_dt(&divider.port) : -ENODEV;
	if (err) {
		LOG_WRN("ADC not ready (err %d), no battery measurement", err);
		return;
	}

	adc_ready = true;
	k_work_reschedule(&start_work, K_MSEC(BATT_FIRST_MS));
}

int battery_mv(void)
{
	return (int)atomic_get(&last_mv);
}

int battery_percent(void)
{
	return (int)atomic_get(&last_pct);
}

int battery_mv_on_battery(uint32_t *age_s)
{
	int mv = (int)atomic_get(&battery_only_mv);

	*age_s = (k_uptime_get_32() - (uint32_t)atomic_get(&battery_only_at)) / 1000U;
	return mv;
}

bool battery_low(void)
{
	return atomic_get(&low) != 0;
}

void battery_shutdown(void)
{
	atomic_set(&stopped, 1);
	(void)k_work_cancel_delayable_sync(&start_work, &(struct k_work_sync){});
	(void)k_work_cancel_delayable_sync(&read_work, &(struct k_work_sync){});
	divider_off();
}

#else /* !vbatt */

void battery_init(void)
{
}

int battery_mv(void)
{
	return -1;
}

int battery_percent(void)
{
	return -1;
}

int battery_mv_on_battery(uint32_t *age_s)
{
	*age_s = 0;
	return -1;
}

void battery_shutdown(void)
{
}

bool battery_low(void)
{
	return false;
}

#endif /* vbatt */
