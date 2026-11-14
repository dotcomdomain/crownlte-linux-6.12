/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte BCM47752 sensor hub: haptic motor state (4.9 API, sec_haptic.c).
 * A haptic driver calls setSensorCallback(true, duration_ms) when the motor
 * starts and setSensorCallback(false, 0) when it stops; the sensor hub
 * driver tells the hub. A no-op while no hub driver is registered. Any
 * context. See Documentation/crownlte/sensors-s3.md.
 */
#ifndef SSP_MOTORCALLBACK_H
#define SSP_MOTORCALLBACK_H

#include <linux/types.h>

#if IS_REACHABLE(CONFIG_SENSORS_SSP_BBD)
void setSensorCallback(bool flag, int duration);
#else
static inline void setSensorCallback(bool flag, int duration) { }
#endif

#endif /* SSP_MOTORCALLBACK_H */
