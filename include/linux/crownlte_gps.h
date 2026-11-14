/* SPDX-License-Identifier: GPL-2.0 */
/* crownlte BCM47752 GPS_PWR_EN (nSTANDBY), see drivers/gps/sec_gps_bcm47531.c */
#ifndef __LINUX_CROWNLTE_GPS_H
#define __LINUX_CROWNLTE_GPS_H

#include <linux/errno.h>

#ifdef CONFIG_CROWNLTE_GPS_BCM47531
/* -EPROBE_DEFER before probe; -EBUSY if userspace may write or already claimed */
int crownlte_gps_pwr_en_claim(const char *who);
int crownlte_gps_pwr_en_set(const char *who, int value);
int crownlte_gps_pwr_en_get(void);
/* drives the pin 0 (standby) and drops the claim */
void crownlte_gps_pwr_en_release(const char *who);
#else
static inline int crownlte_gps_pwr_en_claim(const char *who) { return -ENODEV; }
static inline int crownlte_gps_pwr_en_set(const char *who, int value) { return -ENODEV; }
static inline int crownlte_gps_pwr_en_get(void) { return -ENODEV; }
static inline void crownlte_gps_pwr_en_release(const char *who) { }
#endif

#endif /* __LINUX_CROWNLTE_GPS_H */
