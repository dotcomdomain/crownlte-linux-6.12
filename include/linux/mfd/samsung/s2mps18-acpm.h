/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Samsung S2MPS18 main PMIC on Exynos9810 (Galaxy Note9, crownlte), reached
 * through the ACPM IPC channel 2 "PMIC" transport (drivers/soc/samsung/acpm/
 * acpm_mfd.c). The APM firmware runs the SPEEDY transaction; the AP never
 * drives the SPEEDY controller for this chip.
 *
 * Register map from the 4.9 vendor kernel:
 *   include/linux/mfd/samsung/s2mps18-private.h (TOP/PMIC blocks)
 *   include/linux/mfd/samsung/rtc-s2mp.h, !CONFIG_RTC_DRV_S2MP branch (RTC)
 */
#ifndef __LINUX_MFD_S2MPS18_ACPM_H
#define __LINUX_MFD_S2MPS18_ACPM_H

#include <linux/bits.h>
#include <linux/mutex.h>
#include <linux/types.h>

/* TOP block (type 0) */
#define S2MPS18_TOP_PMICID		0x00
#define S2MPS18_TOP_INTSRC		0x01
#define S2MPS18_TOP_INTSRC_MASK		0x02

/*
 * PMIC block (type 1). INT1..INT7 (0x00..0x06) are clear-on-read: only the
 * PMIC interrupt handler reads them, and only with samsung,rtc-wake-alarm
 * (sleep-1 OWNER GATE S-RTC), as the 4.9 s2mps18_irq_thread() did.
 */
#define S2MPS18_PMIC_INT1		0x00
#define S2MPS18_PMIC_NR_INT		7
#define S2MPS18_PMIC_INT1M		0x07
#define S2MPS18_PMIC_INT2M		0x08
#define S2MPS18_PMIC_INT7M		0x0d
#define S2MPS18_TOP_INTSRC_PMIC		BIT(0)
#define S2MPS18_INT2_RTCA0		BIT(2)
#define S2MPS18_PMIC_STATUS1		0x0e
#define S2MPS18_PMIC_STATUS2		0x0f
#define S2MPS18_PMIC_PWRONSRC		0x10
#define S2MPS18_PMIC_OFFSRC		0x11
#define S2MPS18_PMIC_CTRL3		0x16
#define S2MPS18_PMIC_B1CTRL		0x1c
#define S2MPS18_PMIC_BUCK7_DVS		0x48
#define S2MPS18_PMIC_L1CTRL		0x49
#define S2MPS18_PMIC_L45CTRL		0x76
#define S2MPS18_PMIC_STATUS2_RTCA0E	BIT(2)

/* RTC block (type 2) */
#define S2MPS18_RTC_CTRL		0x00
#define S2MPS18_RTC_WTSR_SMPL		0x01
#define S2MPS18_RTC_UPDATE		0x02
#define S2MPS18_RTC_CAPSEL		0x03
#define S2MPS18_RTC_MSEC		0x04
#define S2MPS18_RTC_SEC			0x05	/* SEC MIN HOUR WEEK DAY MON YEAR */
#define S2MPS18_RTC_YEAR		0x0b
#define S2MPS18_RTC_A0SEC		0x0c	/* alarm 0, same 7-byte layout */
#define S2MPS18_RTC_A0YEAR		0x12
#define S2MPS18_RTC_A1SEC		0x13	/* alarm 1 = power-on alarm (never written) */
#define S2MPS18_RTC_OSCCTRL		0x1a
#define S2MPS18_RTC_NR_TIME		7

#define S2MPS18_RTC_CTRL_BCD_EN		BIT(0)
#define S2MPS18_RTC_CTRL_MODEL24	BIT(1)
#define S2MPS18_RTC_UPDATE_RUDR		BIT(0)	/* latch counters into read buffer */
#define S2MPS18_RTC_UPDATE_WUDR		BIT(1)	/* commit time write buffer */
#define S2MPS18_RTC_UPDATE_FREEZE	BIT(2)
#define S2MPS18_RTC_UPDATE_WAKE		BIT(3)	/* alarm-boot enable (4.9 RTC_WAKE) */
#define S2MPS18_RTC_UPDATE_AUDR		BIT(4)	/* commit alarm write buffer */
#define S2MPS18_RTC_HOUR_PM		BIT(6)
#define S2MPS18_RTC_ALARM_EN		BIT(7)

struct rtc_device;

struct s2mps18_acpm {
	struct device *dev;
	struct mutex io_lock;		/* one ACPM PMIC transaction at a time */
	u8 chip_id;
	bool rtc_latch;			/* DT samsung,rtc-read-latch */
	bool rtc_write;			/* DT samsung,rtc-write-enable */
	u8 rtc_ctrl;			/* RTC CTRL at probe */
	u8 rtc_update_base;		/* UPDATE & ~(RUDR|WUDR|FREEZE|AUDR) at probe */
	atomic_t writes;		/* successful write IPCs issued by us */
	struct rtc_device *rtc;		/* set by the RTC cell once registered */

	/* sleep-1 OWNER GATE S-RTC: DT samsung,rtc-wake-alarm */
	bool rtc_wake;			/* alarm 0 + IRQ masks allowed (sealed) */
	bool irq_ok;			/* PMIC IRQ armed: masks installed, handler on */
	int irq;			/* gpa0-1 EINT, level low */
	bool irq_wake_on;		/* enable_irq_wake() done for this suspend */
	unsigned int arm_seq;		/* r10 trial: successful wake arms (wake_mutex) */
	unsigned int noirq_arm;		/* r12 trial: the arm whose noirq phase ran */
	bool wake_lost;			/* the last enable_irq_wake() failed (Sol R1-S4) */
	struct mutex wake_mutex;	/* irq_wake_on, wake_lost, irq wake depth (Sol R2-S1) */
	unsigned int irq_fail_streak;	/* handler threads in a row with a failed read */
	atomic_t irq_events, irq_alarms;
	u8 boot_masks[8];		/* INTSRC_MASK, INT1M..INT7M as found at probe */
	spinlock_t cb_lock;
	void (*alarm_cb)(void *data);	/* the RTC cell's alarm 0 handler */
	void *alarm_data;
};

int s2mps18_acpm_read(struct s2mps18_acpm *pmic, u8 type, u8 reg, u8 *val);
int s2mps18_acpm_bulk_read(struct s2mps18_acpm *pmic, u8 type, u8 reg,
			   int count, u8 *buf);
int s2mps18_acpm_rtc_write(struct s2mps18_acpm *pmic, u8 reg, u8 val);
int s2mps18_acpm_rtc_bulk_write(struct s2mps18_acpm *pmic, u8 reg, int count,
				const u8 *buf);
struct rtc_time;
int s2mps18_acpm_rtc_read_time_regs(struct s2mps18_acpm *pmic,
				    u8 data[S2MPS18_RTC_NR_TIME], bool *latched);
void s2mps18_acpm_rtc_decode(const u8 data[S2MPS18_RTC_NR_TIME],
			     struct rtc_time *tm);
bool s2mps18_acpm_rtc_mode_ok(struct s2mps18_acpm *pmic);
/* sleep-1: alarm 0 interrupts for the RTC cell (NULL @cb: none) */
void s2mps18_acpm_set_alarm_handler(struct s2mps18_acpm *pmic,
				    void (*cb)(void *data), void *data);
/* true while alarm 0 can be delivered (wake alarm opted in, IRQ armed) */
bool s2mps18_acpm_rtc_alarm_ok(struct s2mps18_acpm *pmic);
/*
 * Sol R2-S1: after a failed wake arm, try again now (balanced enable +
 * disable of the IRQ wake) and clear wake_lost on success. True when the
 * wake works (or was never lost). Sleeps.
 */
bool s2mps18_acpm_wake_recover(struct s2mps18_acpm *pmic);

#endif /* __LINUX_MFD_S2MPS18_ACPM_H */
