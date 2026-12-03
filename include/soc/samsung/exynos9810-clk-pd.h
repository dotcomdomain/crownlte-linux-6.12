/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte sleep-2 (Sol R1-S10): the CAL clocks of a block whose power
 * domain a driver switches off (BLK_DPU with the screen). While fenced,
 * the clock provider serves the state recorded at the fence instead of
 * reading the powered-off CMU (clk_summary, clk_is_enabled(), rates), and
 * enable/disable requests are recorded and applied when the fence lifts.
 * Fence before the domain goes off, lift after it is back.
 */
#ifndef __SOC_SAMSUNG_EXYNOS9810_CLK_PD_H
#define __SOC_SAMSUNG_EXYNOS9810_CLK_PD_H

#include <linux/types.h>

#define EXYNOS9810_CLK_PD_DPU	1

#if IS_ENABLED(CONFIG_EXYNOS9810_LEGACY_CAL)
/* number of clocks fenced / released */
int exynos9810_clk_pd_fence(unsigned int pd, bool off);
/* sleep-3 R3: fence a domain found already off (no CMU read; clocks recorded off) */
int exynos9810_clk_pd_fence_lost(unsigned int pd);
#else
static inline int exynos9810_clk_pd_fence(unsigned int pd, bool off)
{
	return 0;
}
static inline int exynos9810_clk_pd_fence_lost(unsigned int pd)
{
	return 0;
}
#endif

#endif /* __SOC_SAMSUNG_EXYNOS9810_CLK_PD_H */
