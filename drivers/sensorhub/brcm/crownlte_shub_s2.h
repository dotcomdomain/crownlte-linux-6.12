/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte BCM47752 sensor hub, stage S2: 6.12 glue between the 4.9 SSP/BBD
 * sources and the crownlte power, GPIO and calibration policies.
 * See Documentation/crownlte/sensors-s2.md.
 */
#ifndef __CROWNLTE_SHUB_S2_H
#define __CROWNLTE_SHUB_S2_H

#include <linux/types.h>

struct device;
struct spi_device;
struct iio_dev;

/* bus: SW_CONF = SPI and USI_CON out of reset, else -ENODEV (no access) */
int crownlte_shub_s2_bus_check(struct device *dev);
/* -EPROBE_DEFER until GPS_PWR_EN and the ACPM write policy are there */
int crownlte_shub_s2_deps_ready(struct device *dev);

/*
 * /sys/class/sec/sensorhub/mcu_power (lhd GpioNPowerPath): LDO37 through
 * the ACPM exact-rail policy only (4.9 regulator vdd_mcu_1p8).
 * GPS_PWR_EN (lhd GpioNStdbyPath) follows it through the in-kernel claimant.
 */
int crownlte_shub_s2_power_init(struct device *dev);
int crownlte_shub_s2_mcu_power_set(bool on);
int crownlte_shub_s2_mcu_power_get(void);

/*
 * Read-only RAM copy of /efs/FactoryApp sensor calibration, imported once
 * at boot by the ROM-RAM PID1 through write-once sysfs files (no kernel
 * file I/O). Slots, file names as on /efs/FactoryApp.
 */
enum shub_cal_slot {
	SHUB_CAL_GYRO_MAG,	/* gyro_cal_data: 12 B gyro (3 x s32) + 13 B AKM mag param */
	SHUB_CAL_ACCEL,		/* calibration_data: 3 x s32 (+ optional tail) */
	SHUB_CAL_BARO,		/* baro_delta: decimal text */
	SHUB_CAL_MAG_HWOFFSET,	/* hw_offset: 3 x s8 */
	SHUB_CAL_SLOTS
};

int crownlte_shub_s2_cal_init(struct device *dev);
/* copies up to @len bytes from @off; -ENOENT if the slot was never imported */
int crownlte_shub_s2_cal_read(enum shub_cal_slot slot, unsigned int off,
			      void *buf, unsigned int len);
/* the hub sent new calibration: keep it in RAM only (never /efs) */
int crownlte_shub_s2_cal_update(enum shub_cal_slot slot, unsigned int off,
				const void *buf, unsigned int len);
/* closes the import (first hub init, or PID1 writes "seal") */
void crownlte_shub_s2_cal_seal(const char *why);

/*
 * Sol R1 #3a: /dev/ttyBCM and /dev/bbd_* open only for the pinned vendor
 * lhd: euid gps, its executable the exact inode PID1 hashed (handed over
 * once through <spi20.0>/trusted_lhd, by global pid 1 only) on a read-only
 * mount, and one lhd process at a time. 0 or -EPERM (logged).
 */
int crownlte_shub_s2_trusted_open(const char *node);
void crownlte_shub_s2_trusted_close(void);

/*
 * Sol R1 #3a: /dev/ttyBCM and /dev/bbd_* open only for the pinned vendor
 * lhd: euid gps, its executable the exact inode PID1 hashed (handed over
 * once through <spi20.0>/trusted_lhd, by global pid 1 only) on a read-only
 * mount, and one lhd process at a time. 0 or -EPERM (logged).
 */
int crownlte_shub_s2_trusted_open(const char *node);
void crownlte_shub_s2_trusted_close(void);

/* passive S2 report (IIO record sizes, patch pin, counters), once */
void crownlte_shub_s2_report_iio(struct iio_dev *indio_dev,
				 unsigned int report_data_len);
void crownlte_shub_s2_schedule_report(void *ssp_data);

#endif /* __CROWNLTE_SHUB_S2_H */
