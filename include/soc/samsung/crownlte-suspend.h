/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte (Exynos 9810) suspend stage S1: state that device drivers report
 * to the suspend driver (drivers/soc/samsung/exynos9810-pm.c), which
 * refuses the real firmware sleep unless both say "safe".
 * Documentation/crownlte/suspend-s1.md.
 */
#ifndef __SOC_SAMSUNG_CROWNLTE_SUSPEND_H
#define __SOC_SAMSUNG_CROWNLTE_SUSPEND_H

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>

#if IS_ENABLED(CONFIG_EXYNOS9810_ACPM_TMU)
/*
 * True while the APM TMU plugin has acknowledged TMU_IPC_AP_SUSPEND (DT
 * samsung,suspend-ipc) and no AP_RESUME was sent since. @reply (may be
 * NULL) gets the 4 reply words of the last AP_SUSPEND.
 */
bool exynos9810_acpm_tmu_suspend_acked(u32 reply[4]);
#else
static inline bool exynos9810_acpm_tmu_suspend_acked(u32 reply[4])
{
	return false;
}
#endif

#if IS_ENABLED(CONFIG_FB_EXYNOS9810_DECON_HANDOVER)
/*
 * DECON-F scanout state for the real-sleep gate (DT samsung,stop-on-suspend
 * on the display-handover node): 1 stopped (RUN_STATUS read 0 after the 4.9
 * stop sequence, or the DPU domain is off), 0 still running or never
 * stopped, -ENODEV no handover device. @gc (may be NULL) gets the last
 * GLOBAL_CONTROL read.
 */
int exynos9810_decon_handover_stopped(u32 *gc);
#else
static inline int exynos9810_decon_handover_stopped(u32 *gc)
{
	return -ENODEV;
}
#endif

#endif /* __SOC_SAMSUNG_CROWNLTE_SUSPEND_H */
