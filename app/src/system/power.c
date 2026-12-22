/*
 * Power button and System OFF. See power.h.
 *
 * Peripherals this firmware does not use are switched off at boot and stay
 * off. The off sequence follows ZephCore's zephyr_poweroff.c (MIT): the
 * power-enable GPIOs stay low and the LoRa radio in reset, because nRF52
 * GPIO output latches persist across System OFF, then SENSE is armed on sw0
 * so that a press wakes the chip.
 *
 * Verified on the X1 with the stock Meshtastic firmware (2026-12-16): the
 * button press and plugging in USB both wake it from System OFF. Not yet
 * verified with this firmware.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#include "relay/relay.h"
#include "system/battery.h"
#include "system/power.h"
#include "system/safety.h"
#include "ui/buzzer.h"
#include "ui/ui.h"

#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/logging/log.h>

#include <zephyr/init.h>

/*
 * Peripherals this firmware does not use, kept off from boot and through
 * System OFF. Without this their enable pins float (no driver configures
 * them) and the state of each rail depends on board pull resistors that the
 * public block diagram does not show. All are inactive-low except the LoRa
 * reset, which is held asserted.
 *
 * RTC power (P0.09) is a gpio-hog in the board definition; the app overlay
 * changes it to output-low.
 */
#define UNUSED_GPIO(node, prop) \
	COND_CODE_1(DT_NODE_EXISTS(node), (GPIO_DT_SPEC_GET(node, prop),), ())

static const struct gpio_dt_spec unused_gpios[] = {
	/* P1.07: barometer, haptic driver and buzzer rail. buzzer.c switches it
	 * on only while a tone plays. */
	UNUSED_GPIO(DT_NODELABEL(sensor_power), enable_gpios)
	/* P1.05: haptic driver (DRV2605) enable. Held low so that the driver
	 * stays in standby while the rail is on for the buzzer. */
	UNUSED_GPIO(DT_NODELABEL(haptic), en_gpios)
	/* P1.06: battery ADC divider. battery.c switches it on only while it
	 * measures; kept low here at start and before System OFF. */
	UNUSED_GPIO(DT_NODELABEL(vbat_enable), enable_gpios)
	/* P0.15: QSPI flash rail. */
	UNUSED_GPIO(DT_NODELABEL(flash_power), enable_gpios)
	/* GNSS: power (P1.11), RTC domain power (P1.13), reset (P0.08), sleep
	 * (P0.30) and RTC interrupt (P0.29). Signal pins go low with the rails so
	 * that they do not back-power the unpowered module. */
	UNUSED_GPIO(DT_NODELABEL(gps_enable_pin), gpios)
	UNUSED_GPIO(DT_NODELABEL(gps_vrtc_pin), gpios)
	UNUSED_GPIO(DT_NODELABEL(gps_reset_pin), gpios)
	UNUSED_GPIO(DT_NODELABEL(gps_sleep_pin), gpios)
	UNUSED_GPIO(DT_NODELABEL(gps_rtcint_pin), gpios)
};

static void unused_peripherals_off(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(unused_gpios); i++) {
		if (gpio_is_ready_dt(&unused_gpios[i])) {
			(void)gpio_pin_configure_dt(&unused_gpios[i], GPIO_OUTPUT_INACTIVE);
		}
	}

#if DT_NODE_EXISTS(DT_ALIAS(lora0)) && DT_NODE_HAS_PROP(DT_ALIAS(lora0), reset_gpios)
	/*
	 * Hold the LoRa radio in reset (reset-gpios is active low, so "active"
	 * drives the pin low). The latch also persists across System OFF.
	 */
	static const struct gpio_dt_spec lora_reset =
		GPIO_DT_SPEC_GET(DT_ALIAS(lora0), reset_gpios);

	if (gpio_is_ready_dt(&lora_reset)) {
		(void)gpio_pin_configure_dt(&lora_reset, GPIO_OUTPUT_ACTIVE);
	}
#endif
}

static int unused_peripherals_init(void)
{
	unused_peripherals_off();
	return 0;
}

/* After safety.c (POST_KERNEL 0); GPIO drivers are ready at PRE_KERNEL_1. */
SYS_INIT(unused_peripherals_init, POST_KERNEL, 1);

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(sw0))

#include <hal/nrf_gpio.h>

LOG_MODULE_REGISTER(power, CONFIG_APP_LOG_LEVEL);

#define SW0_NODE  DT_ALIAS(sw0)
#define SW0_PORT  DT_PROP(DT_GPIO_CTLR(SW0_NODE, gpios), port)
#define SW0_PIN   DT_GPIO_PIN(SW0_NODE, gpios)
#define SW0_FLAGS DT_GPIO_FLAGS(SW0_NODE, gpios)

/* sw0 is configured as an input by safety.c (SYS_INIT); only read here. */
static const struct gpio_dt_spec power_button = GPIO_DT_SPEC_GET(SW0_NODE, gpios);

/* LEDs: output latches persist, so a lit LED would stay lit while off. */
static const struct gpio_dt_spec led_gpios[] = {
	UNUSED_GPIO(DT_ALIAS(led_red), gpios)
	UNUSED_GPIO(DT_ALIAS(led_green), gpios)
	UNUSED_GPIO(DT_ALIAS(led_blue), gpios)
};

#define AUTO_OFF_MS ((int64_t)CONFIG_APP_AUTO_OFF_MIN * 60 * 1000)

static enum power_state state = POWER_IDLE;
static int64_t pressed_since = -1;
/* Since when the relay waits for a bike computer on battery; -1 if not. */
static int64_t idle_since = -1;
static int64_t pending_since;
/* After a cancelled power off, wait for a release before arming again. */
static bool wait_release;
/* enum power_off_reason from power_request_off(), 0 if none. */
static atomic_t off_request;

static bool button_pressed(void)
{
	return gpio_pin_get_dt(&power_button) > 0;
}

static void peripherals_off(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(led_gpios); i++) {
		if (gpio_is_ready_dt(&led_gpios[i])) {
			(void)gpio_pin_configure_dt(&led_gpios[i], GPIO_OUTPUT_INACTIVE);
		}
	}

	/* Already off since boot; driven again in case anything changed them. */
	unused_peripherals_off();
}

/*
 * USB plugged in after the decision (between here and System OFF, about
 * 2.5 s at most) is not checked again: the device then enters System OFF
 * on USB power. It is not locked out: a button press or plugging USB in
 * again wakes it.
 */
static FUNC_NORETURN void power_off(bool low_battery)
{
	int err;

	LOG_INF("powering off%s", low_battery ? " (low battery)" : "");

	/* Disconnect first, so the bike computer notices at once (FR-502). On
	 * timeout, System OFF stops the radio anyway. */
	err = relay_shutdown(K_MSEC(POWER_OFF_BT_TIMEOUT_MS));
	if (err) {
		LOG_WRN("Bluetooth shutdown not finished (err %d), powering off anyway", err);
	}

	/* The wait and the melody below block the main loop; feed once in
	 * between so that each stays well within the watchdog timeout. */
	safety_poll();

	/* Before the rails go off: the buzzer runs from the sensor rail. */
	buzzer_power_off(low_battery, ui_muted());

	/* No measurement may switch the battery divider on after this. */
	battery_shutdown();

	peripherals_off();

	/*
	 * Arm SENSE on sw0 so that a press wakes the chip. The nRF GPIO driver
	 * does not apply the devicetree wakeup-source property, so this is done
	 * with the HAL. sw0 is released at this point (checked by the caller);
	 * a pressed button would assert DETECT and wake the chip at once.
	 */
	nrf_gpio_cfg_sense_input(NRF_GPIO_PIN_MAP(SW0_PORT, SW0_PIN),
				 (SW0_FLAGS & GPIO_PULL_UP)   ? NRF_GPIO_PIN_PULLUP :
				 (SW0_FLAGS & GPIO_PULL_DOWN) ? NRF_GPIO_PIN_PULLDOWN :
								NRF_GPIO_PIN_NOPULL,
				 (SW0_FLAGS & GPIO_ACTIVE_LOW) ? NRF_GPIO_PIN_SENSE_LOW :
								 NRF_GPIO_PIN_SENSE_HIGH);

	/* Waking from System OFF is a reset; the watchdog does not run. */
	sys_poweroff();
}

/* FR-503: on battery, power off after waiting long for a bike computer. */
static void auto_off_poll(int64_t now, bool waiting_for_bike, bool pressed)
{
	if (!waiting_for_bike || safety_usb_powered()) {
		idle_since = -1;
		return;
	}
	if (idle_since < 0) {
		idle_since = now;
		return;
	}
	/* A held button would wake the chip at once (SENSE); wait for release. */
	if (now - idle_since >= AUTO_OFF_MS && !pressed) {
		LOG_INF("no bike computer for %d min on battery", CONFIG_APP_AUTO_OFF_MIN);
		power_off(false);
	}
}

void power_request_off(enum power_off_reason reason)
{
	atomic_set(&off_request, reason);
}

/* A request from another module (low battery). */
static void request_poll(bool pressed)
{
	if (atomic_get(&off_request) == 0) {
		return;
	}
	/* FR-505; battery.c asks again after unplugging if still low. */
	if (safety_usb_powered()) {
		LOG_INF("USB power, low battery power off dropped");
		atomic_clear(&off_request);
		return;
	}
	/* A held button would wake the chip at once (SENSE); wait for release. */
	if (!pressed) {
		power_off(true);
	}
}

enum power_state power_poll(bool waiting_for_bike)
{
	int64_t now = k_uptime_get();
	bool pressed = button_pressed();

	switch (state) {
	case POWER_IDLE:
		request_poll(pressed);
		auto_off_poll(now, waiting_for_bike, pressed);
		if (!pressed) {
			pressed_since = -1;
			wait_release = false;
			break;
		}
		/* On USB power the hold belongs to the DFU request (safety.c). */
		if (wait_release || safety_usb_powered() || now < POWER_OFF_GUARD_MS) {
			pressed_since = -1;
			break;
		}
		if (pressed_since < 0) {
			pressed_since = now;
		}
		if (now - pressed_since >= POWER_OFF_HOLD_MS) {
			LOG_INF("release the button to power off");
			state = POWER_OFF_PENDING;
			pending_since = now;
		}
		break;

	case POWER_OFF_PENDING:
		if (safety_usb_powered() || now - pending_since >= POWER_OFF_RELEASE_TIMEOUT_MS) {
			LOG_INF("power off cancelled");
			state = POWER_IDLE;
			pressed_since = -1;
			wait_release = pressed;
			break;
		}
		if (!pressed) {
			/* A low battery request meanwhile keeps its own melody. */
			power_off(atomic_get(&off_request) != 0);
		}
		break;
	}

	return state;
}

#else /* !sw0 */

enum power_state power_poll(bool waiting_for_bike)
{
	/* No button to turn the device on again: no auto power off either. */
	ARG_UNUSED(waiting_for_bike);
	return POWER_IDLE;
}

void power_request_off(enum power_off_reason reason)
{
	/* No button to power on again: ignored (power.h). */
	ARG_UNUSED(reason);
}

#endif /* sw0 */
