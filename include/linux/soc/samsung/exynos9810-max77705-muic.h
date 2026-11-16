/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Exynos9810 diagnostic MAX77705 USB-C path switch: write accounting, so the
 * read-only battery monitor can report every MAX77705 write since boot.
 */
#ifndef __LINUX_SOC_SAMSUNG_EXYNOS9810_MAX77705_MUIC_H
#define __LINUX_SOC_SAMSUNG_EXYNOS9810_MAX77705_MUIC_H

#if IS_ENABLED(CONFIG_EXYNOS9810_DIAGNOSTIC_MUIC)
/* Number of I2C write transactions the MUIC driver issued since boot. */
int exynos9810_max77705_muic_write_count(void);
/*
 * int15 (G-OTG x G-CHG-RESTART): the one lock around every read-modify-write
 * of the charger's CNFG_00 (0x69 reg 0xb7), from the read through the write
 * to the read-back. The USB-C driver's boost (OTG|BOOST) takes it; a second
 * CNFG_00 writer (the battery monitor's G-CHG-RESTART CHG bit) must take it
 * too, or the two RMWs can interleave and one loses the other's bit. A leaf
 * lock: nothing else is taken while it is held. Process context.
 */
void exynos9810_max77705_chg_cnfg00_lock(void);
void exynos9810_max77705_chg_cnfg00_unlock(void);
#else
static inline int exynos9810_max77705_muic_write_count(void)
{
	return -1;	/* driver not built: no writes possible */
}
static inline void exynos9810_max77705_chg_cnfg00_lock(void) { }
static inline void exynos9810_max77705_chg_cnfg00_unlock(void) { }
#endif

#endif
