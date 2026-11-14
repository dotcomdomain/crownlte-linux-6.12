/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte BCM47752 sensor hub, stage S2: 6.12 compatibility for the 4.9
 * Samsung SSP / Broadcom BBD sources (Documentation/crownlte/sensors-s2.md).
 * Force-included by drivers/sensorhub/brcm/Makefile for the S2 objects.
 *
 * Only API shims live here: the Android wake_lock API on top of wakeup
 * sources. Behavioural changes (power, guards, no file I/O) are made in the
 * sources themselves so they show in the adaptation diff.
 */
#ifndef __SSP_COMPAT_612_H
#define __SSP_COMPAT_612_H

#include <linux/jiffies.h>
#include <linux/device.h>
#include <linux/pm_wakeup.h>

#define WAKE_LOCK_SUSPEND	0

struct wake_lock {
	struct wakeup_source *ws;
};

static inline void wake_lock_init(struct wake_lock *lock, int type,
				  const char *name)
{
	lock->ws = wakeup_source_register(NULL, name);
}

static inline void wake_lock_destroy(struct wake_lock *lock)
{
	wakeup_source_unregister(lock->ws);
	lock->ws = NULL;
}

static inline void wake_lock(struct wake_lock *lock)
{
	if (lock->ws)
		__pm_stay_awake(lock->ws);
}

static inline void wake_lock_timeout(struct wake_lock *lock, long timeout)
{
	if (lock->ws)
		__pm_wakeup_event(lock->ws, jiffies_to_msecs(timeout));
}

static inline void wake_unlock(struct wake_lock *lock)
{
	if (lock->ws)
		__pm_relax(lock->ws);
}

static inline int wake_lock_active(struct wake_lock *lock)
{
	return lock->ws && lock->ws->active;
}

#endif /* __SSP_COMPAT_612_H */
