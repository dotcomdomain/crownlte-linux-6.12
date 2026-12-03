/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte audio stage A3 (codec DCVDD rail + probe self-test): what the
 * A4a headset tone (exynos9810-audio-a4a.c) reuses. See
 * Documentation/crownlte/audio-a3.md and audio-a4.md.
 */
#ifndef __SOC_SAMSUNG_EXYNOS9810_AUDIO_A3_H
#define __SOC_SAMSUNG_EXYNOS9810_AUDIO_A3_H

#include <linux/errno.h>
#include <linux/types.h>

/* A codec register whose enable bits must read 0 when no path runs. */
struct exynos9810_audio_a3_reg {
	unsigned int reg;
	unsigned int must_be_zero;
	const char *name;
};

/* Every enable bit of a codec path that can make sound (the A3 read-back). */
extern const struct exynos9810_audio_a3_reg exynos9810_audio_a3_off_regs[];
extern const unsigned int exynos9810_audio_a3_nr_off_regs;

#ifdef CONFIG_EXYNOS9810_AUDIO_A3
/* true once the A3 self-test reported PASS in this boot (never reset) */
bool exynos9810_audio_a3_passed(void);
/*
 * int10 r1 (Sol R1-S2): 1 = passed; 0 = pending (not run yet, or a
 * recoverable failure being retried with a backoff); <0 = a permanent
 * failure (policy refusal, wrong codec, an output enabled, an unconfirmed
 * rail): the card gives up then.
 */
int exynos9810_audio_a3_status(void);
/*
 * Emergency codec power cut: close the codec rail for this boot (every
 * later LDO34 "on" refused) and run the transport's bounded, verified
 * LDO34 off directly. 0 = off confirmed. For a caller that cannot confirm
 * the codec silent any other way; the boot must end afterwards.
 */
int exynos9810_audio_a3_codec_force_off(void);
/*
 * End this boot: CL0 watchdog final stop, else the diagnostic emergency
 * restart from a work item, else an orderly reboot. Once per boot.
 * @why must be a string with static storage.
 */
void exynos9810_audio_a3_end_trial(const char *why);
#else
static inline bool exynos9810_audio_a3_passed(void)
{
	return false;
}

static inline int exynos9810_audio_a3_status(void)
{
	return -ENODEV;
}

static inline int exynos9810_audio_a3_codec_force_off(void)
{
	return -ENODEV;
}

static inline void exynos9810_audio_a3_end_trial(const char *why)
{
}
#endif

#endif /* __SOC_SAMSUNG_EXYNOS9810_AUDIO_A3_H */
