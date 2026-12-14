/* SPDX-License-Identifier: Apache-2.0 */
#ifndef EPD_BSP_TOUCH_FT5446_H
#define EPD_BSP_TOUCH_FT5446_H

#include <stdbool.h>
#include <rtthread.h>

/* Nonblocking snapshot after verified configuration and IRQ enable. */
bool bsp_touch_ft5446_active(void);

/* Register an ISR-safe wakeup callback invoked when PA02 low-level IRQ wakes
 * the SoC from DEEP sleep during touch standby. */
void bsp_touch_ft5446_set_standby_wake_cb(void (*cb)(void));

/* Switch between active trigger-IRQ mode (G_MODE=1, falling edge) and DEEP
 * interrupt-wakeup standby (G_MODE=0, PA02 low-level GPIO1 IRQ). Call from
 * thread context with IRQs enabled while HCPU is in active run mode so I2C
 * runs at full speed. */
rt_err_t bsp_touch_ft5446_set_poll_standby(bool enabled, bool notify_contact);
/* Nonblocking snapshot of whether touch is parked in G_MODE=0 standby. */
bool bsp_touch_ft5446_in_poll_standby(void);
/* Lock-free, zero-I2C check of standby wakeup flag or live CTP_INT (PA02). */
bool bsp_touch_ft5446_poll_contact(void);

#endif
