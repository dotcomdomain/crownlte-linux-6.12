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
 * int15: the shared CHG_CNFG lock (CNFG_00, CNFG_02): the one lock around
 * every read-modify-write of the charger's CNFG_00 (0x69 reg 0xb7) and
 * CNFG_02 (0x69 reg 0xb9), from the read through the write to the
 * read-back, the byte written computed from the read made under it. The
 * USB-C driver takes it for its boost (CNFG_00 OTG|BOOST, CNFG_02 OTG_ILIM
 * 7:6); every other writer of these registers (the battery monitor's
 * G-CHG-RESTART CNFG_00 CHG bit, a charger driver's CNFG_02 CHG_CC 5:0) must
 * take it too, or two RMWs can interleave and one loses the other's bits.
 * A leaf lock: nothing else is taken while it is held (only the I2C
 * adapter). Process context. The names keep "cnfg00" (a41ef37b3).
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
