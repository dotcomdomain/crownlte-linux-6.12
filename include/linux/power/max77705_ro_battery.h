/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte MAX77705 read-only battery monitor: the sensor hub's overheat
 * notify (4.9 POWER_SUPPLY_EXT_PROP_OVERHEAT_NOTIFY on "battery"). Refreshes
 * the battery sample and uevent at once, at most once a second. Any context.
 * A no-op until the battery driver has probed. Documentation/crownlte/sensors-s3.md.
 */
#ifndef _LINUX_POWER_MAX77705_RO_BATTERY_H
#define _LINUX_POWER_MAX77705_RO_BATTERY_H

#if IS_REACHABLE(CONFIG_BATTERY_MAX77705_RO)
void max77705_ro_battery_overheat_notify(void);
#else
static inline void max77705_ro_battery_overheat_notify(void) { }
#endif

#endif
