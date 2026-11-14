/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte hw2: S Pen -> touchscreen scan-mode hook (4.9 set_spen_mode(),
 * drivers/input/touchscreen/sec_ts/y771/sec_ts_fn.c, called from
 * drivers/input/wacom/wacom_i2c.c).
 *
 * The W9018 driver reports the pen state; the sec_ts Y771 driver writes
 * SEC_TS_CMD_SET_SPENMODE (0xF3) with the mode, from its own work item
 * (any calling context, either probe order). The touch IC then scans
 * locally / rejects palms while the pen is in range (4.9 behaviour).
 */
#ifndef __LINUX_CROWNLTE_TOUCH_PEN_H
#define __LINUX_CROWNLTE_TOUCH_PEN_H

#include <linux/types.h>

#define CROWNLTE_SPEN_GLOBAL_SCAN	0x00	/* 4.9 EPEN_GLOBAL_SCAN_MODE */
#define CROWNLTE_SPEN_LOCAL_SCAN	0x01	/* 4.9 EPEN_LOCAL_SCAN_MODE */
#define CROWNLTE_SPEN_HIGH_NOISE	0x02	/* 4.9 EPEN_HIGH_NOISE_MODE */

#if IS_REACHABLE(CONFIG_TOUCHSCREEN_SEC_TS_Y771)
void crownlte_touch_spen_mode(u8 mode);
#else
static inline void crownlte_touch_spen_mode(u8 mode) { }
#endif

#endif /* __LINUX_CROWNLTE_TOUCH_PEN_H */
