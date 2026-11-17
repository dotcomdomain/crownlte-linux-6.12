/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2014 Samsung Electronics Co.Ltd
 * http://www.samsung.com
 *
 * MCU IPC driver, private data (crownlte 6.12 port)
 */

#ifndef MCU_IPC_PRIV_H
#define MCU_IPC_PRIV_H

#include <linux/atomic.h>
#include <linux/spinlock.h>
#include <linux/types.h>

struct mcu_ipc_ipc_handler {
	void *data;
	void (*handler)(void *);
};

struct mcu_ipc_drv_data {
	const char *name;
	u32 id;
	int irq;

	void __iomem *ioaddr;
	u32 registered_irq;
	unsigned long unmasked_irq;

	struct device *mcu_ipc_dev;
	struct mcu_ipc_ipc_handler hd[16];
	spinlock_t lock;
	spinlock_t reg_lock;

	bool probed;		/* registers mapped, clock held */
	bool irq_installed;	/* interrupt requested (enabled once armed) */
	bool armed;		/* G-CP: writes allowed; implies irq_installed */
	bool wake_enabled;
	atomic_t refused_writes;
};

#endif
