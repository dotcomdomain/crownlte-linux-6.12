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
/* Sol R11: RX link reset serialised with power operations (patch download) */
void crownlte_shub_s2_hub_restarted(const char *why);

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
 * Sol R1 #3a / R2 #4: /dev/ttyBCM and /dev/bbd_* open only for the pinned
 * vendor lhd: euid gps, its executable the exact inode the ROM-RAM setup
 * task hashed (handed over once through <spi20.0>/trusted_lhd by that task,
 * which global pid 1 authorised through <spi20.0>/setup_task) on a
 * read-only mount, a direct child of that task (Android init), not traced
 * (then made non-dumpable), one lhd process at a time. 0 or -EPERM (logged).
 */
struct s2_session;
/* ERR_PTR(-EPERM), or the session the new file belongs to (one reference) */
struct s2_session *crownlte_shub_s2_trusted_open(const char *node);
/* Sol R14-S4: call after a hub node open fully succeeded */
void crownlte_shub_s2_open_done(struct s2_session *s);
/* R16 (Sol R15-S1): no new session, retire the current one (removal) */
void crownlte_shub_s2_teardown(void);
/*
 * R17 (Sol R16): the hub-stack teardown gate (crownlte_shub_s2.c). Every
 * externally entered producer runs inside it: enter() (false once the
 * stack is torn down: refuse) ... exit(); a release uses hold() (always
 * admitted, still drained). close() drains everything admitted, refuses
 * everything after and returns with the gate held; close_done() drops it.
 */
bool crownlte_shub_gate_enter(void);
void crownlte_shub_gate_hold(void);
void crownlte_shub_gate_exit(void);
void crownlte_shub_gate_close(void);
void crownlte_shub_gate_close_done(void);
/* release: live = close_begin(s); if (live) tear down; close_end(s) (Sol R4) */
bool crownlte_shub_s2_close_begin(struct s2_session *s);
void crownlte_shub_s2_close_end(struct s2_session *s);
/* drop a file reference without tear-down (failed open paths) */
void crownlte_shub_s2_trusted_close(struct s2_session *s);
/* false for a stale file (its session was retired or ended) */
bool crownlte_shub_s2_session_current(struct s2_session *s);
/*
 * Sol R2 #4 / R4: every read/write on a hub file re-checks that the file's
 * session is the current one and the caller is its execution (thread group
 * and mm), the executable is pinned, the ptrace scope is >= 2 and nothing is
 * traced; s NULL (sysfs stores) means the current session. 0 or -EPERM.
 */
int crownlte_shub_s2_trusted_io(struct s2_session *s, const char *node);
/*
 * Sol R5 #4: a /sys/bbd store holds the current session like an open file
 * for the duration of its action; release with crownlte_shub_s2_trusted_close().
 * NULL: refused.
 */
struct s2_session *crownlte_shub_s2_io_hold(const char *node);

/*
 * passive S2 report (IIO record sizes, patch pin, counters), once at 150 s,
 * only with DT samsung,shub-s2-report on the hub node (integration-8)
 */
void crownlte_shub_s2_report_iio(struct iio_dev *indio_dev,
				 unsigned int report_data_len);
void crownlte_shub_s2_schedule_report(struct device *dev, void *ssp_data);

#endif /* __CROWNLTE_SHUB_S2_H */
