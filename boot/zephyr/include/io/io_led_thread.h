/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

#ifndef H_IO_LED_THREAD_
#define H_IO_LED_THREAD_

#ifdef __cplusplus
extern "C" {
#endif

void io_led_blink_thread_start(void);
void io_led_blink_thread_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* H_IO_LED_THREAD_ */