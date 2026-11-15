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
#endif

#endif /* __SOC_SAMSUNG_CROWNLTE_MAX77705_PMIC_H */
