/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte MAX77705 PMIC block (I2C 0x66): the one owner of that address
 * (drivers/soc/samsung/crownlte-max77705-pmic.c, DT
 * "samsung,crownlte-max77705-pmic"). int13-fix B1: other drivers that need
 * 0x66 (the read-only battery monitor's PMIC ID, hw-4's G-USBC-IRQ top
 * level mask) go through this API instead of a second client or raw
 * transfers. Documentation/crownlte/int13-fix.md.
 */
#ifndef __SOC_SAMSUNG_CROWNLTE_MAX77705_PMIC_H
#define __SOC_SAMSUNG_CROWNLTE_MAX77705_PMIC_H

#include <linux/errno.h>
#include <linux/types.h>

struct pwm_device;

#define CROWNLTE_MAX77705_PMIC_ADDR	0x66

#if IS_ENABLED(CONFIG_CROWNLTE_MAX77705_PMIC)
/*
 * true: the DT has an available owner node, so 0x66 belongs to the owner
 * driver (its client exists from the adapter registration on). Any context
 * that may sleep; no bus access.
 */
bool crownlte_max77705_pmic_present(void);
/*
 * PMICID1/PMICREV as the owner read them at probe, before anything else
 * (cached for the boot, independent of the owner's later probe steps):
 * 0, -EPROBE_DEFER until the owner probed, or the owner's read error.
 */
int crownlte_max77705_pmic_id(u8 *id, u8 *rev);
/* one register read through the owner's client, under its I/O lock */
int crownlte_max77705_pmic_read(u8 reg, u8 *val);
/*
 * hw-4 gate G-USBC-IRQ: the top-level interrupt mask INTSRC_MASK (0x23),
 * read-modify-write of @mask with read-back, under the owner's I/O lock.
 * Refused unless the owner saw samsung,g-usbc-irq-armed on the MAX77705
 * USB-C node at probe. @before and @after receive the register around
 * the write.
 */
int crownlte_max77705_pmic_usbc_irq_mask(u8 mask, u8 val, u8 *before, u8 *after);
/*
 * int15 (G-HAPTIC): 4.9 haptic_homekey_press()/haptic_homekey_release()
 * (drivers/motor/sec_haptic.c:610-658), called by the 4.9 touch driver
 * (sec_ts y771 sec_ts.c:1458-1470) after it reported KEY_HOMEPAGE for a
 * force-touch home key event outside the normal power state: MOTOR_EN on
 * for 7 ms with the PWM as it is, through the gated run path. Process
 * context (sleeps: mutex + I2C). 0, -ENODEV when no vibrator is
 * registered (gate closed, before probe, after remove; 4.9 returned -1),
 * -ESHUTDOWN while suspended/shut down, or the write error.
 */
int crownlte_max77705_haptic_homekey(bool press);
#else
static inline bool crownlte_max77705_pmic_present(void)
{
	return false;
}

static inline int crownlte_max77705_pmic_id(u8 *id, u8 *rev)
{
	return -ENODEV;
}

static inline int crownlte_max77705_pmic_read(u8 reg, u8 *val)
{
	return -ENODEV;
}

static inline int crownlte_max77705_pmic_usbc_irq_mask(u8 mask, u8 val, u8 *before,
						       u8 *after)
{
	return -ENODEV;
}

static inline int crownlte_max77705_haptic_homekey(bool press)
{
	return -ENODEV;
}
#endif

/*
 * int15 self-test read-back of the AP PWM timer that drives the motor
 * (drivers/pwm/pwm-samsung.c). Raw registers of @pwm's channel and the
 * timer base clock rate, read under the PWM lock; no write. -EINVAL if
 * @pwm is not a pwm-samsung channel.
 */
struct crownlte_pwm_regs {
	u32 tcfg0;
	u32 tcfg1;
	u32 tcon;		/* whole TCON register */
	u32 tcon_shift;		/* this channel's 4 TCON bits start here */
	u32 tcntb;
	u32 tcmpb;
	u32 tcnto[2];		/* counter observation, two samples ~10 us apart */
	unsigned long rate;	/* "timers" clock, Hz */
};

#if IS_REACHABLE(CONFIG_PWM_SAMSUNG)
int crownlte_pwm_samsung_regs(struct pwm_device *pwm, struct crownlte_pwm_regs *r);
#else
static inline int crownlte_pwm_samsung_regs(struct pwm_device *pwm,
					    struct crownlte_pwm_regs *r)
{
	return -EOPNOTSUPP;
}
#endif

#endif /* __SOC_SAMSUNG_CROWNLTE_MAX77705_PMIC_H */
