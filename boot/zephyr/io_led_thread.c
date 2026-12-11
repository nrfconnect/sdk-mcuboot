/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include "io/io_led_thread.h"

#if defined(CONFIG_MCUBOOT_INDICATION_LED_BLINKI)

#if DT_NODE_EXISTS(DT_ALIAS(mcuboot_led0))
#define LED0_NODE DT_ALIAS(mcuboot_led0)
#endif

static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(LED0_NODE, gpios);

#define LED_BLINK_MS 500

static atomic_t led_blink_active;
static atomic_t led_gpio_ready;

/*
 * MCUboot main runs as a cooperative thread (typically priority 0). While it
 * spins in boot_serial_read_console(), preemptive worker threads are not
 * scheduled, so a k_thread toggler can appear stuck on. A kernel timer runs
 * from the timer ISR and is not affected by that loop.
 */
static void led_blink_timer_expiry(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	if (atomic_get(&led_blink_active) == 0) {
		return;
	}

	gpio_pin_toggle_dt(&led);
}

static K_TIMER_DEFINE(led_blink_timer, led_blink_timer_expiry, NULL);

static int led_gpio_init(void)
{
	if (!gpio_is_ready_dt(&led)) {
		return -ENODEV;
	}

	return gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);
}

void io_led_blink_thread_start(void)
{
	if (atomic_cas(&led_gpio_ready, 0, 1)) {
		if (led_gpio_init() != 0) {
			atomic_set(&led_gpio_ready, 0);
			return;
		}
	}

	atomic_set(&led_blink_active, 1);
	k_timer_start(&led_blink_timer, K_MSEC(LED_BLINK_MS), K_MSEC(LED_BLINK_MS));
}

void io_led_blink_thread_stop(void)
{
	atomic_set(&led_blink_active, 0);
	k_timer_stop(&led_blink_timer);

	if (atomic_get(&led_gpio_ready) != 0) {
		gpio_pin_set_dt(&led, 0);
	}
}

#endif /* CONFIG_MCUBOOT_INDICATION_LED_BLINKI */
