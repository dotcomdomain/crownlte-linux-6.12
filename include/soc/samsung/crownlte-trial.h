/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte integration-11: one timed trial at a time.
 *
 * The trial DTB runs several timed self-tests (the audio PM trial, the GPU
 * PM trial, the idle-stats windows). Their DT times are earliest starts;
 * each trial claims this token before it starts its measured part and
 * releases it at its end. A trial that finds the token held re-arms its
 * own (delayed) work and tries again, so no trial runs during another's
 * window, whatever the durations. Process context; @who is a string with
 * static storage, compared by address. No other effect.
 */
#ifndef __SOC_SAMSUNG_CROWNLTE_TRIAL_H
#define __SOC_SAMSUNG_CROWNLTE_TRIAL_H

#include <linux/types.h>

#if IS_ENABLED(CONFIG_SOC_SAMSUNG)
/* true: @who holds the token now (also if it already did) */
bool crownlte_trial_claim(const char *who);
/* gives the token back if @who holds it */
void crownlte_trial_release(const char *who);
/* the current holder, or NULL (for log lines only) */
const char *crownlte_trial_holder(void);
#else
static inline bool crownlte_trial_claim(const char *who)
{
	return true;
}

static inline void crownlte_trial_release(const char *who)
{
}

static inline const char *crownlte_trial_holder(void)
{
	return NULL;
}
#endif

#endif /* __SOC_SAMSUNG_CROWNLTE_TRIAL_H */
