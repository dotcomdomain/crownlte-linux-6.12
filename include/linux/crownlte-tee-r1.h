/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte TEE R1 sticky STOP latch (drivers/gud/gud-exynos9810/
 * MobiCoreDriver/r1_stop.h): kernel triggers outside the TEE driver (the
 * read-only RPMB relay, the UFS read-only guard). A no-op unless the TEE
 * driver is built in and its DT node has samsung,tee-r1-stop.
 */
#ifndef _LINUX_CROWNLTE_TEE_R1_H
#define _LINUX_CROWNLTE_TEE_R1_H

#if IS_BUILTIN(CONFIG_TRUSTONIC_TEE)
void crownlte_tee_r1_stop(const char *what, const char *detail);
#else
static inline void crownlte_tee_r1_stop(const char *what, const char *detail)
{
}
#endif

#endif
