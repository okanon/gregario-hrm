/*
 * Safety net: watchdog and reboot-into-bootloader paths.
 *
 * See safety.h for the rationale.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

#include "system/safety.h"

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/reboot.h>

#include <hal/nrf_power.h>
#include <hal/nrf_wdt.h>

LOG_MODULE_REGISTER(safety, CONFIG_APP_LOG_LEVEL);

/*
 * GPREGRET value understood by the Adafruit nRF52 UF2 bootloader (and its
 * Seeed / Meshtastic forks) as "start UF2 DFU" (DFU_MAGIC_UF2_RESET).
 * GPREGRET survives a soft reset; Zephyr's sys_reboot() on nRF ignores the
 * reboot type, so the register is written here directly.
 */
#define BOOTLOADER_MAGIC_UF2 0x57

/* Baud rate that signals "reboot into the bootloader" (Arduino convention). */
#define DFU_TOUCH_BAUD 1200

/* ---------- Watchdog ---------- */

static const struct device *const wdt_dev = DEVICE_DT_GET(DT_NODELABEL(wdt0));
static int wdt_channel = -1;

/* Diagnostics for safety_wdt_status(). */
static bool wdt_inherited;  /* WDT was already running when we booted. */
static int wdt_init_err;    /* Result of watchdog_init(). */

static int watchdog_init(void)
{
	struct wdt_timeout_cfg cfg = {
		.window.min = 0,
		.window.max = SAFETY_WDT_TIMEOUT_MS,
		.callback = NULL,
		.flags = WDT_FLAG_RESET_SOC,
	};
	int ret;

	if (!device_is_ready(wdt_dev)) {
		return -ENODEV;
	}

	ret = wdt_install_timeout(wdt_dev, &cfg);
	if (ret < 0) {
		return ret;
	}
	wdt_channel = ret;

	/* Keep counting while the CPU sleeps; only pause under a debugger. */
	ret = wdt_setup(wdt_dev, WDT_OPT_PAUSE_HALTED_BY_DBG);
	if (ret < 0) {
		wdt_channel = -1;
	}

	return ret;
}

static void watchdog_feed(void)
{
	if (wdt_channel >= 0) {
		wdt_feed(wdt_dev, wdt_channel);
	}

	/*
	 * The nRF52 WDT is not stopped by a soft reset, so it may already be
	 * running with a configuration left by an earlier firmware (UNVERIFIED
	 * on real hardware). Such a configuration cannot be changed and
	 * wdt_setup() then fails. Reload every enabled channel directly so that
	 * an inherited watchdog never resets a healthy application. This runs
	 * only from safety_poll(), i.e. only while the main loop progresses.
	 */
	if (nrf_wdt_started_check(NRF_WDT)) {
		for (int i = 0; i < NRF_WDT_CHANNEL_NUMBER; i++) {
			nrf_wdt_rr_register_t rr = (nrf_wdt_rr_register_t)i;

			if (nrf_wdt_reload_request_enable_check(NRF_WDT, rr)) {
				nrf_wdt_reload_request_set(NRF_WDT, rr);
			}
		}
	}
}

/* ---------- Button hold (boards with sw0 only) ---------- */

#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(sw0))
#define HAS_DFU_BUTTON 1
static const struct gpio_dt_spec dfu_button = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);
static int64_t button_pressed_since = -1;

static void button_init(void)
{
	if (!gpio_is_ready_dt(&dfu_button) ||
	    gpio_pin_configure_dt(&dfu_button, GPIO_INPUT) < 0) {
		LOG_WRN("sw0 unavailable, button DFU entry disabled");
	}
}

static bool button_hold_expired(void)
{
	int64_t now = k_uptime_get();

	/*
	 * Only with USB power: the UF2 bootloader returns to the app when USB is
	 * not enumerated within 3 s (bootloader 2.6.3, main.c), so a DFU request
	 * on battery is useless, and the hold then means power off (power.c).
	 * USB DFU stays available through the 1200 bps touch and the hardware
	 * reset (button held while plugging USB in).
	 */
	if (!safety_usb_powered() || gpio_pin_get_dt(&dfu_button) <= 0) {
		button_pressed_since = -1;
		return false;
	}

	if (button_pressed_since < 0) {
		button_pressed_since = now;
	}

	return (now - button_pressed_since) >= SAFETY_DFU_HOLD_MS;
}
#else
#define HAS_DFU_BUTTON 0
#endif

/* ---------- USB 1200 bps touch (CDC ACM console only) ---------- */

#if DT_HAS_CHOSEN(zephyr_console) && \
	DT_NODE_HAS_COMPAT(DT_CHOSEN(zephyr_console), zephyr_cdc_acm_uart)
#define HAS_DFU_TOUCH 1
static const struct device *const console_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));

static bool dfu_touch_requested(void)
{
	uint32_t baud = 0;
	uint32_t dtr = 1;

	if (!device_is_ready(console_dev)) {
		return false;
	}

	if (uart_line_ctrl_get(console_dev, UART_LINE_CTRL_BAUD_RATE, &baud) < 0 ||
	    uart_line_ctrl_get(console_dev, UART_LINE_CTRL_DTR, &dtr) < 0) {
		return false;
	}

	/* Host opened the port at 1200 baud and then closed it (DTR low). */
	return baud == DFU_TOUCH_BAUD && dtr == 0;
}
#else
#define HAS_DFU_TOUCH 0
#endif

/* ---------- Public API ---------- */

bool safety_usb_powered(void)
{
	return nrf_power_usbregstatus_vbusdet_get(NRF_POWER);
}

void safety_enter_dfu(void)
{
	LOG_INF("rebooting into UF2 bootloader");
	/* Give the console a moment to flush the message. */
	k_msleep(50);

	nrf_power_gpregret_set(NRF_POWER, 0, BOOTLOADER_MAGIC_UF2);
	sys_reboot(SYS_REBOOT_COLD);
}

/*
 * Arm the safety net from SYS_INIT so that it is active before main() and
 * before any application-level initialization that could hang. The WDT
 * and GPIO drivers are initialized at PRE_KERNEL_1, so they are ready here.
 * A failure is reported but never stops the boot (see AGENTS.md).
 */
static uint32_t reset_reason;

uint32_t safety_reset_reason(void)
{
	return reset_reason;
}

static int safety_sys_init(void)
{
	int ret;

	/*
	 * Read and clear the reset reason once, here, for all modules
	 * (safety_reset_reason()). RESETREAS bits are cleared by writing 1.
	 */
	reset_reason = nrf_power_resetreas_get(NRF_POWER);
	nrf_power_resetreas_clear(NRF_POWER, reset_reason);

	/* Record whether a previous firmware left the WDT running. */
	wdt_inherited = nrf_wdt_started_check(NRF_WDT);

	ret = watchdog_init();
	wdt_init_err = ret;
	if (ret < 0) {
		LOG_ERR("watchdog init failed (%d)", ret);
	}

#if HAS_DFU_BUTTON
	button_init();
#endif

	return 0;
}

SYS_INIT(safety_sys_init, POST_KERNEL, 0);

const char *safety_wdt_status(void)
{
	static char buf[48];
	const char *state;
	uint32_t timeout_ms;

	if (!nrf_wdt_started_check(NRF_WDT)) {
		snprintk(buf, sizeof(buf), "off(err=%d)", wdt_init_err);
		return buf;
	}

	if (wdt_inherited) {
		/* Running configuration was set by an earlier firmware. */
		state = "inherited";
	} else if (wdt_channel >= 0) {
		state = "armed";
	} else {
		/* Running, but not by our setup: should not happen. */
		state = "unknown";
	}

	/* CRV counts 32.768 kHz ticks; timeout = (CRV + 1) / 32768 s. */
	timeout_ms = (uint32_t)(((uint64_t)nrf_wdt_reload_value_get(NRF_WDT) + 1U) *
				1000U / 32768U);

	snprintk(buf, sizeof(buf), "%s(%ums,err=%d)", state, timeout_ms, wdt_init_err);
	return buf;
}

void safety_poll(void)
{
	watchdog_feed();

#if HAS_DFU_BUTTON
	if (button_hold_expired()) {
		safety_enter_dfu();
	}
#endif

#if HAS_DFU_TOUCH
	if (dfu_touch_requested()) {
		safety_enter_dfu();
	}
#endif
}
