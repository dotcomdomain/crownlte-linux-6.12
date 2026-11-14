// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos9810 (crownlte) audio stage A4a: the first audible output, a
 * codec-only 1 kHz tone into the 3.5 mm headset (owner gate G2, approved
 * 2026-11-14: headset held away from the ears, fixed low level, no amp
 * write, no speaker/earpiece path). See Documentation/crownlte/audio-a4.md.
 *
 * Three tones at fixed boot times (DT samsung,audio-a4a-tone-ms, e.g.
 * 150/190/230 s), each announced 5 s before with "tone in 5 s", each a
 * complete cycle on its own:
 *
 *  1. refuse unless the audio A2 guard holds, the A3 self-test passed in
 *     this boot, the codec rail is not latched unsafe and no earlier tone
 *     failed; the codec must be runtime suspended with LDO34 off;
 *  2. runtime resume the codec (madera: reset, LDO34 on, boot, cache sync),
 *     read ID/BOOT_DONE, the A3 enable registers (all clear), the
 *     registers this test writes (saved) and their preconditions, the
 *     HPOUT2 short-circuit flags and the FLL1 lock bit;
 *  3. MCLK1: AP CLKOUT0 = TCXO 26 MHz, the PMU register 4.9 programs for
 *     the star-madera "xclkout" clock (OSC_AUD, cal-if ra_enable_clkout()):
 *     select field then the disable bit, read back;
 *  4. codec writes, all through the madera regmap with the register cache
 *     bypassed (the cache keeps the pre-test values, so the next power
 *     cycle can only restore them), each read back: SAMPLE_RATE_1 48 kHz,
 *     FLL1 from MCLK1 26 MHz exactly as mainline/4.9 madera_fllhj_enable()
 *     computes it, lock wait, SYSCLK = FLL1 98.304 MHz on, Tone Generator 1
 *     on, HPOUT2 DRE and EDRE off (only the OUT2 bits of 0x440/0x448, so
 *     the analogue gain is fixed), HPOUT2L/R digital volume = the
 *     compile-time cap (muted), OUT2L/R
 *     mixer input 1 = Tone Generator 1, OUT2L/R enable, unmute;
 *  5. 3 s tone, polling every 100 ms: HPOUT2 short-circuit flags, FLL1
 *     lock, SYSCLK_FAIL, output enables, volume registers; any fault ends
 *     the tone at once;
 *  6. teardown in the reverse order (mute, outputs off, mixer none, tone
 *     off, SYSCLK off, FLL1 off as madera_fllhj_disable()), then every
 *     saved register (DRE/EDRE included) restored and read back, the A3
 *     enable registers read clear again, CLKOUT0 restored;
 *  7. runtime put: the codec suspends, LDO34 off verified (transport), the
 *     LDO34 "on" count must have grown by exactly one.
 *
 * A failed tone ends the series. A codec whose silence cannot be
 * confirmed (teardown not verified and not powered off) gets its rail cut
 * and the boot ends via the watchdog (audio A3 end-trial path).
 *
 * Writes nothing to the amps (no driver), nothing to any PMIC register
 * except the A3 LDO34 policy writes through the madera resume/suspend,
 * nothing to /efs.
 */

#include <linux/atomic.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/build_bug.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mfd/madera/core.h>
#include <linux/mfd/madera/registers.h>
#include <linux/mfd/syscon.h>
#include <linux/minmax.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/spi/spi.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include <soc/samsung/acpm_mfd.h>
#include <soc/samsung/exynos9810-abox-a2.h>
#include <soc/samsung/exynos9810-audio-a3.h>

#define A4 "audio selftest A4a: "

/* ---- timeline ------------------------------------------------------------ */

#define A4A_NR_TONES		3
#define A4A_TONE_MS		3000
#define A4A_ANNOUNCE_MS		5000	/* "tone in 5 s" */
#define A4A_FIRST_MIN_MS	130000	/* A3 runs at 115 s */
#define A4A_LAST_MAX_MS		300000	/* PID1 deadline 600 s, watchdog deadline 700 s */
#define A4A_GAP_MIN_MS		20000
#define A4A_LATE_WARN_MS	2000
#define A4A_POLL_MS		100
#define A4A_LOCK_WAIT_MS	300	/* mainline madera_wait_for_fll(): ~300 ms */
#define A4A_SUSPEND_WAIT_MS	2000
#define A4A_OUT_UP_US		12000	/* madera_out_ev(): 6 ms per HP output (CS47L92/93) */
#define A4A_OUT_DOWN_US		2000	/* madera_out_ev(): 1 ms per HP output */

/* ---- HPOUT2 digital volume: the compile-time cap ------------------------- */

/*
 * DAC_DIGITAL_VOLUME_2L/2R (0x419/0x41d), OUT2x_VOL bits 7:0: cs47l92.c
 * "HPOUT2 Digital Volume" uses madera_digital_tlv = DECLARE_TLV_DB_SCALE(
 * -6400, 50, 0) with max 0xbf, i.e. dB = -64 + 0.5 * code: 0x80 = 0 dB
 * (Lineage never sets this control, so 0 dB is its headset level),
 * 0xbf = +31.5 dB, 0x30 = -40.0 dB. Bit 8 = OUT2x_MUTE, bit 9 = OUT_VU.
 * Every write to 0x419/0x41d goes through a4a_update(), which refuses a
 * value that is unmuted with a code above the cap; the outputs are only
 * enabled after both registers read back at or below the cap.
 */
#define A4A_HP2_VOL_CAP		0x30	/* -40.0 dB: never exceeded */
#define A4A_HP2_VOL		0x30	/* the level used */
#define A4A_HP2_CDB(code)	(-6400 + 50 * (int)(code))	/* centi-dB */
static_assert(A4A_HP2_VOL <= A4A_HP2_VOL_CAP);
static_assert(A4A_HP2_CDB(A4A_HP2_VOL_CAP) <= -4000);

#define A4A_OUT_VU		MADERA_OUT1L_VU		/* same bit in 2L/2R */
#define A4A_OUT2_MUTE		MADERA_OUT2L_MUTE	/* same bit in 2R */
#define A4A_OUT2_VOL_MASK	MADERA_OUT2L_VOL_MASK	/* same field in 2R */
#define A4A_OUT2_ENA		(MADERA_OUT2L_ENA | MADERA_OUT2R_ENA)

/* ---- other codec values -------------------------------------------------- */

#define A4A_MIX_SRC_MASK	0x00ff	/* madera.h MADERA_MIXER_ENUMS: source enum bits 7:0 */
#define A4A_MIX_SRC_TONE1	0x04	/* madera_mixer_values[]: Tone Generator 1 */
#define A4A_MIX_VOL_MASK	0x00fe	/* MADERA_MIXER_VOL_MASK */
#define A4A_MIX_VOL_0DB		0x0080	/* code 0x40 = 0 dB (0x20 = -32 dB .. 0x50 = +16 dB) */
#define A4A_SR_48K		0x03	/* madera_sr_vals[3] = 48000 */
#define A4A_SYSCLK_FIELDS	(MADERA_SYSCLK_FRAC | MADERA_SYSCLK_FREQ_MASK | \
				 MADERA_SYSCLK_SRC_MASK)
#define A4A_SYSCLK_98M_FLL1	0x0404	/* FREQ 4 = 98.304 MHz, SRC 4 = FLL1, FRAC 0 */
#define A4A_SYSCLK_HZ		98304000
#define A4A_HP2_SC		(MADERA_HP2L_SC_EINT1 | MADERA_HP2R_SC_EINT1)
#define A4A_IRQ1_RAW_STATUS_12	(MADERA_IRQ1_STATUS_12 + 0x80)	/* same bits, live state */
#define A4A_JD_ENA		(MADERA_JD1_ENA | MADERA_JD2_ENA)

/*
 * FLL1 (CS47L92/93 "FLLHJ", base 0x170). madera_fllhj_apply() (mainline
 * and 4.9 madera.c, identical) for the 4.9 DT cirrus,fll1-refclk =
 * <1 0 26000000> (FLL1, source MCLK1, 26 MHz) and cirrus,sysclk =
 * <1 4 98304000>; madera_fllhj_set_refclk() halves fout: 49.152 MHz.
 *   refdiv 1: 26 MHz / 2 = 13 MHz <= MADERA_FLLHJ_MAX_THRESH (13 MHz)
 *   fref >= MID_THRESH: lockdet_thr 8, gains HIGH 0x21f0, fbdiv 1
 *   49.152 MHz % 13 MHz != 0: fractional -> fast_clk 3 (VCO = fout x 6 =
 *   294.912 MHz), hp 3, N range 4..255
 *   gcd(294912000, 13000000) = 8000: num 36864, lambda 1625,
 *   N = 22, theta = 1114
 * Check: 13 MHz x (22 + 1114/1625) = 294.912 MHz; / 6 = 49.152 MHz;
 * SYSCLK = 2 x 49.152 = 98.304 MHz.
 */
#define A4A_FLL_BASE		(MADERA_FLL1_CONTROL_1 - 1)
#define A4A_FLL_CTRL1		(A4A_FLL_BASE + 0x1)
#define A4A_FLL_CTRL2		(A4A_FLL_BASE + 0x2)
#define A4A_FLL_CTRL3		(A4A_FLL_BASE + 0x3)
#define A4A_FLL_CTRL4		(A4A_FLL_BASE + 0x4)
#define A4A_FLL_CTRL5		(A4A_FLL_BASE + 0x5)
#define A4A_FLL_CTRL6		(A4A_FLL_BASE + 0x6)
#define A4A_FLL_GAIN		(A4A_FLL_BASE + 0x8)
#define A4A_FLL_CTRL10		(A4A_FLL_BASE + 0xa)
#define A4A_FLL_CTRL11		(A4A_FLL_BASE + 0xb)
#define A4A_FLL_DTEST1		(A4A_FLL_BASE + 0xd)

#define A4A_MCLK1_HZ		26000000ULL
#define A4A_FLL_REFDIV		1
#define A4A_FLL_N		22
#define A4A_FLL_THETA		1114
#define A4A_FLL_LAMBDA		1625
#define A4A_FLL_FBDIV		1
#define A4A_FLL_GAINS		0x21f0	/* MADERA_FLLHJ_HIGH_GAINS */
#define A4A_FLL_HP		0x3
#define A4A_FLL_LOCKDET_THR	8
#define A4A_FLL_FAST_CLK	0x3
#define A4A_FLL_VCO_DIV		6	/* fast_clk 3: output = VCO / 6 */
#define A4A_FLL_SRC_MCLK1	0	/* MADERA_FLL_SRC_MCLK1 */
#define A4A_FLL_DTEST1_MASK	(MADERA_FLL1_SYNC_EFS_ENA_MASK | MADERA_FLL1_CLK_VCO_FAST_SRC_MASK)

#define A4A_SYSCLK_OF(refdiv, fbdiv, n, theta, lambda) \
	div64_u64(2 * (A4A_MCLK1_HZ >> (refdiv)) * (fbdiv) * \
		  ((u64)(n) * (lambda) + (theta)), (u64)(lambda) * A4A_FLL_VCO_DIV)
static_assert(2 * (A4A_MCLK1_HZ >> A4A_FLL_REFDIV) * A4A_FLL_FBDIV *
	      ((u64)A4A_FLL_N * A4A_FLL_LAMBDA + A4A_FLL_THETA) ==
	      (u64)A4A_SYSCLK_HZ * A4A_FLL_LAMBDA * A4A_FLL_VCO_DIV);
static_assert((A4A_MCLK1_HZ >> A4A_FLL_REFDIV) <= 13000000);

/* ---- MCLK1 = AP CLKOUT0 (PMU) -------------------------------------------- */

/*
 * 4.9: star_madera.c clk_enable(xclkout) at BIAS_STANDBY, xclkout = DT
 * clocks <26 921> = OSC_AUD = VCLK(OSC_AUD, VCLK_CLKOUT0) ->
 * cal-if ra_enable_clkout(): exynos_pmu_update(0xa00, sel field bits
 * 13:8, 0x1 = TCXO) then exynos_pmu_update(0xa00, bit 0, 0) (bit 0 = 1
 * disables). clk_disable() sets bit 0 again. No pin setup: the 4.9 DT
 * pin group aud-codec-mclk (gpb0-0) has no user. CLKOUT1 (0xa0c) is
 * OSC_NFC and not touched.
 */
#define A4A_PMU_CLKOUT0		0x0a00
#define A4A_CLKOUT0_SEL_MASK	GENMASK(13, 8)
#define A4A_CLKOUT0_SEL_TCXO	FIELD_PREP(A4A_CLKOUT0_SEL_MASK, 0x1)
#define A4A_CLKOUT0_DISABLE	BIT(0)
#define A4A_CLKOUT0_MASK	(A4A_CLKOUT0_SEL_MASK | A4A_CLKOUT0_DISABLE)

/* ---- HPOUT2 DRE / EDRE ---------------------------------------------------- */

/*
 * Dynamic range enhancement moves gain between the digital and analogue
 * stages of an output depending on the signal level. Bit maps from the
 * 4.9 Cirrus tree (include/linux/mfd/madera/registers.h, cs47l92.c
 * "HPOUT2 DRE Switch" / "HPOUT2 EDRE Switch"): DRE_ENABLE 0x440 DRE2L_ENA
 * bit 2, DRE2R_ENA bit 3; EDRE_ENABLE 0x448 EDRE_OUT2R_THR1_ENA bit 2,
 * EDRE_OUT2L_THR1_ENA bit 3. 4.9 cs47l92-tables.c lists both registers
 * with default 0x003f (DRE/EDRE on for OUT1-3) and Lineage sets both
 * HPOUT2 switches to 1. Mainline cs47l92 has no DRE controls. For the
 * tone A4a clears exactly the two OUT2 bits in each register before the
 * outputs are enabled (fixed analogue gain, so the -40 dB digital cap is
 * the whole gain story) and restores them after the outputs are off.
 */
#define A4A_DRE_OUT2		(MADERA_DRE2L_ENA | MADERA_DRE2R_ENA)	/* 0x000c */
#define A4A_EDRE_OUT2		(MADERA_EDRE_OUT2L_THR1_ENA | MADERA_EDRE_OUT2R_THR1_ENA)	/* 0x000c */

/* ---- registers this test writes (saved, restored, verified) ------------- */

enum {
	S_SR1, S_FLL1, S_FLL2, S_FLL3, S_FLL4, S_FLL5, S_FLL6, S_FLLG, S_FLL10,
	S_FLL11, S_FLLT1, S_SYSCLK, S_TONE, S_DRE, S_EDRE, S_VOL2L, S_VOL2R,
	S_MIX2L, S_MIX2R, S_OUTEN, S_NR
};

/*
 * The only codec registers a4a_update() writes, and in each the only bits
 * a write may change (old ^ new); anything else is refused.
 */
static const struct {
	unsigned int reg;
	unsigned int bits;
	const char *name;
} a4a_saved_regs[S_NR] = {
	[S_SR1]		= { MADERA_SAMPLE_RATE_1, MADERA_SAMPLE_RATE_1_MASK, "SAMPLE_RATE_1" },
	[S_FLL1]	= { A4A_FLL_CTRL1, CS47L92_FLL1_REFCLK_SRC_MASK | MADERA_FLL1_HOLD_MASK |
			    MADERA_FLL1_ENA_MASK, "FLL1_CTRL_1" },
	[S_FLL2]	= { A4A_FLL_CTRL2, MADERA_FLL1_CTRL_UPD_MASK | MADERA_FLL1_N_MASK,
			    "FLL1_CTRL_2" },
	[S_FLL3]	= { A4A_FLL_CTRL3, MADERA_FLL1_THETA_MASK, "FLL1_CTRL_3" },
	[S_FLL4]	= { A4A_FLL_CTRL4, MADERA_FLL1_LAMBDA_MASK, "FLL1_CTRL_4" },
	[S_FLL5]	= { A4A_FLL_CTRL5, MADERA_FLL1_FB_DIV_MASK, "FLL1_CTRL_5" },
	[S_FLL6]	= { A4A_FLL_CTRL6, MADERA_FLL1_REFCLK_DIV_MASK, "FLL1_CTRL_6" },
	[S_FLLG]	= { A4A_FLL_GAIN, 0xffff, "FLL1_GAIN" },
	[S_FLL10]	= { A4A_FLL_CTRL10, MADERA_FLL1_HP_MASK | MADERA_FLL1_PHASEDET_ENA_MASK,
			    "FLL1_CTRL_10" },
	[S_FLL11]	= { A4A_FLL_CTRL11, MADERA_FLL1_LOCKDET_THR_MASK | MADERA_FLL1_LOCKDET_MASK,
			    "FLL1_CTRL_11" },
	[S_FLLT1]	= { A4A_FLL_DTEST1, A4A_FLL_DTEST1_MASK, "FLL1_DTEST_1" },
	[S_SYSCLK]	= { MADERA_SYSTEM_CLOCK_1, A4A_SYSCLK_FIELDS | MADERA_SYSCLK_ENA, "SYSCLK_1" },
	[S_TONE]	= { MADERA_TONE_GENERATOR_1, MADERA_TONE1_ENA, "TONE_GEN_1" },
	[S_DRE]		= { MADERA_DRE_ENABLE, A4A_DRE_OUT2, "DRE_ENABLE" },
	[S_EDRE]	= { MADERA_EDRE_ENABLE, A4A_EDRE_OUT2, "EDRE_ENABLE" },
	[S_VOL2L]	= { MADERA_DAC_DIGITAL_VOLUME_2L, A4A_OUT2_MUTE | A4A_OUT2_VOL_MASK,
			    "DAC_VOL_2L" },
	[S_VOL2R]	= { MADERA_DAC_DIGITAL_VOLUME_2R, A4A_OUT_VU | A4A_OUT2_MUTE |
			    A4A_OUT2_VOL_MASK, "DAC_VOL_2R" },
	[S_MIX2L]	= { MADERA_OUT2LMIX_INPUT_1_SOURCE, A4A_MIX_SRC_MASK, "OUT2LMIX_SRC1" },
	[S_MIX2R]	= { MADERA_OUT2RMIX_INPUT_1_SOURCE, A4A_MIX_SRC_MASK, "OUT2RMIX_SRC1" },
	[S_OUTEN]	= { MADERA_OUTPUT_ENABLES_1, A4A_OUT2_ENA, "OUTPUT_EN_1" },
};

/* read-only preconditions besides the saved registers */
static const struct {
	unsigned int reg, mask, val;
	const char *name;
} a4a_pre_regs[] = {
	{ MADERA_OUT2LMIX_INPUT_1_VOLUME, 0xffff, A4A_MIX_VOL_0DB, "OUT2LMIX_VOL1 0 dB" },
	{ MADERA_OUT2RMIX_INPUT_1_VOLUME, 0xffff, A4A_MIX_VOL_0DB, "OUT2RMIX_VOL1 0 dB" },
	{ MADERA_OUT2LMIX_INPUT_1_SOURCE + 2, A4A_MIX_SRC_MASK, 0, "OUT2LMIX_SRC2 none" },
	{ MADERA_OUT2LMIX_INPUT_1_SOURCE + 4, A4A_MIX_SRC_MASK, 0, "OUT2LMIX_SRC3 none" },
	{ MADERA_OUT2LMIX_INPUT_1_SOURCE + 6, A4A_MIX_SRC_MASK, 0, "OUT2LMIX_SRC4 none" },
	{ MADERA_OUT2RMIX_INPUT_1_SOURCE + 2, A4A_MIX_SRC_MASK, 0, "OUT2RMIX_SRC2 none" },
	{ MADERA_OUT2RMIX_INPUT_1_SOURCE + 4, A4A_MIX_SRC_MASK, 0, "OUT2RMIX_SRC3 none" },
	{ MADERA_OUT2RMIX_INPUT_1_SOURCE + 6, A4A_MIX_SRC_MASK, 0, "OUT2RMIX_SRC4 none" },
	{ MADERA_IRQ1_STATUS_12, A4A_HP2_SC, 0, "HP2 SC latched flags clear" },
	{ A4A_IRQ1_RAW_STATUS_12, A4A_HP2_SC, 0, "HP2 SC live flags clear" },
	{ MADERA_IRQ1_RAW_STATUS_2, MADERA_FLL1_LOCK_STS1, 0, "FLL1 not locked" },
};

/* ---- state --------------------------------------------------------------- */

struct a4a_tone {
	struct madera *m;
	int idx;
	unsigned int saved[S_NR];
	bool have_saved;
	unsigned int writes;
	bool wrote;		/* at least one codec write attempted */
	u32 clk_orig;
	bool clk_read, clk_written;
	bool fll_locked;
	u32 lock_us;
	u64 sysclk;
	u32 tone_ms;
	bool hp2_on;
	const char *fail;	/* first failure */
	bool torn_down_ok;
	bool clk_restored;
};

struct a4a {
	struct device *dev;
	struct device_node *codec_np;
	struct regmap *pmu;
	u32 tone_ms[A4A_NR_TONES];
	int step;		/* 2*i: announce tone i, 2*i+1: play tone i */
	bool stopped;		/* a tone failed, or shutdown: no more tones */
	bool stopping;		/* shutdown under way */
	struct delayed_work work;
	struct mutex lock;	/* result, stopped/stopping */
	unsigned int passed;
	u32 lock_us_max, writes_total, ldo34_on;
	char tone_res[A4A_NR_TONES][192];
	char result[320];
};

static u64 a4a_boot_ms(void)
{
	return div_u64(ktime_get_boottime_ns(), NSEC_PER_MSEC);
}

static void a4a_set_result(struct a4a *a, const char *s)
{
	mutex_lock(&a->lock);
	strscpy(a->result, s, sizeof(a->result));
	mutex_unlock(&a->lock);
}

static void a4a_fail(struct a4a_tone *t, const char *why)
{
	if (!t->fail)
		t->fail = why;
}

/* hardware read; the regmap cache is bypassed for the whole tone session */
static int a4a_rd(struct a4a_tone *t, unsigned int reg, unsigned int *val)
{
	int ret = regmap_read(t->m->regmap, reg, val);

	if (ret)
		pr_err(A4 "tone %d: read R%#06x failed: %d\n", t->idx + 1, reg, ret);
	return ret;
}

static bool a4a_vol_ok(unsigned int reg, unsigned int v)
{
	if (reg != MADERA_DAC_DIGITAL_VOLUME_2L && reg != MADERA_DAC_DIGITAL_VOLUME_2R)
		return true;
	return (v & A4A_OUT2_MUTE) || (v & A4A_OUT2_VOL_MASK) <= A4A_HP2_VOL_CAP;
}

/* bits a write to @reg may change, 0 = not an A4a register */
static unsigned int a4a_allowed_bits(unsigned int reg)
{
	unsigned int i;

	for (i = 0; i < S_NR; i++)
		if (a4a_saved_regs[i].reg == reg)
			return a4a_saved_regs[i].bits;
	return 0;
}

/*
 * Read-modify-write of one codec register, read back under @check.
 * The only codec write path of this driver (the restore uses it too).
 * Refuses a register outside a4a_saved_regs[], a change of any bit outside
 * that register's allowed bits, and an unmuted HPOUT2 volume above the cap.
 */
static int a4a_update(struct a4a_tone *t, unsigned int reg, unsigned int mask,
		      unsigned int val, unsigned int check)
{
	unsigned int old, new, rb, allowed = a4a_allowed_bits(reg);
	int ret;

	if (!allowed) {
		pr_emerg(A4 "tone %d: REFUSED write to R%#06x: not an A4a register\n",
			 t->idx + 1, reg);
		return -EPERM;
	}
	ret = a4a_rd(t, reg, &old);
	if (ret)
		return ret;
	new = (old & ~mask) | (val & mask);
	if ((old ^ new) & ~allowed) {
		pr_emerg(A4 "tone %d: REFUSED R%#06x %#06x -> %#06x: changes bits %#06x outside %#06x\n",
			 t->idx + 1, reg, old, new, (old ^ new) & ~allowed, allowed);
		return -EPERM;
	}
	if (!a4a_vol_ok(reg, new)) {
		pr_emerg(A4 "tone %d: REFUSED R%#06x = %#06x: HPOUT2 above the -40 dB cap\n",
			 t->idx + 1, reg, new);
		return -EPERM;
	}
	t->wrote = true;
	ret = regmap_write(t->m->regmap, reg, new);
	if (ret) {
		pr_err(A4 "tone %d: write R%#06x = %#06x failed: %d\n", t->idx + 1, reg, new, ret);
		return ret;
	}
	t->writes++;
	ret = a4a_rd(t, reg, &rb);
	if (ret)
		return ret;
	pr_info(A4 "tone %d: R%#06x %#06x -> %#06x (read back %#06x)\n",
		t->idx + 1, reg, old, new, rb);
	if ((rb & check) != (new & check)) {
		pr_err(A4 "tone %d: R%#06x read back %#06x, expected %#06x under %#06x\n",
		       t->idx + 1, reg, rb, new, check);
		return -EIO;
	}
	return 0;
}

/* ---- MCLK1 (CLKOUT0) ----------------------------------------------------- */

static int a4a_clkout_on(struct a4a *a, struct a4a_tone *t)
{
	u32 v;
	int ret;

	ret = regmap_read(a->pmu, A4A_PMU_CLKOUT0, &t->clk_orig);
	if (ret)
		return ret;
	t->clk_read = true;
	pr_info(A4 "tone %d: PMU CLKOUT0 0x%x = %#010x (sel %lu, %s)\n", t->idx + 1,
		A4A_PMU_CLKOUT0, t->clk_orig, FIELD_GET(A4A_CLKOUT0_SEL_MASK, t->clk_orig),
		t->clk_orig & A4A_CLKOUT0_DISABLE ? "disabled" : "ENABLED");
	/* someone else's clock on the pad: do not re-route it */
	if (!(t->clk_orig & A4A_CLKOUT0_DISABLE) &&
	    (t->clk_orig & A4A_CLKOUT0_SEL_MASK) != A4A_CLKOUT0_SEL_TCXO)
		return -EBUSY;

	/* 4.9 ra_enable_clkout(): select, then clear the disable bit */
	t->clk_written = true;
	ret = regmap_update_bits(a->pmu, A4A_PMU_CLKOUT0, A4A_CLKOUT0_SEL_MASK,
				 A4A_CLKOUT0_SEL_TCXO);
	if (!ret)
		ret = regmap_update_bits(a->pmu, A4A_PMU_CLKOUT0, A4A_CLKOUT0_DISABLE, 0);
	if (!ret)
		ret = regmap_read(a->pmu, A4A_PMU_CLKOUT0, &v);
	if (ret)
		return ret;
	pr_info(A4 "tone %d: PMU CLKOUT0 %#010x -> %#010x (TCXO 26 MHz to codec MCLK1)\n",
		t->idx + 1, t->clk_orig, v);
	if ((v & A4A_CLKOUT0_MASK) != A4A_CLKOUT0_SEL_TCXO)
		return -EIO;
	return 0;
}

/* back to the value found (4.9 clk_disable() = disable bit 1) */
static void a4a_clkout_restore(struct a4a *a, struct a4a_tone *t)
{
	u32 v = 0;
	int ret = 0;

	if (!t->clk_written) {
		t->clk_restored = true;
		return;
	}
	if (t->clk_orig & A4A_CLKOUT0_DISABLE)
		ret = regmap_update_bits(a->pmu, A4A_PMU_CLKOUT0, A4A_CLKOUT0_DISABLE,
					 A4A_CLKOUT0_DISABLE);
	if (!ret)
		ret = regmap_update_bits(a->pmu, A4A_PMU_CLKOUT0, A4A_CLKOUT0_SEL_MASK,
					 t->clk_orig & A4A_CLKOUT0_SEL_MASK);
	if (!ret)
		ret = regmap_read(a->pmu, A4A_PMU_CLKOUT0, &v);
	t->clk_restored = !ret && (v & A4A_CLKOUT0_MASK) == (t->clk_orig & A4A_CLKOUT0_MASK);
	pr_info(A4 "tone %d: PMU CLKOUT0 restored to %#010x (found %#010x): %s\n",
		t->idx + 1, v, t->clk_orig, t->clk_restored ? "ok" : "NOT CONFIRMED");
}

/* ---- codec sequence ------------------------------------------------------ */

static int a4a_check_off_regs(struct a4a_tone *t, const char *when)
{
	unsigned int i, v, bad = 0;

	for (i = 0; i < exynos9810_audio_a3_nr_off_regs; i++) {
		const struct exynos9810_audio_a3_reg *r = &exynos9810_audio_a3_off_regs[i];

		if (a4a_rd(t, r->reg, &v))
			return -EIO;
		if (v & r->must_be_zero) {
			pr_err(A4 "tone %d %s: R%#06x %s = %#06x (enable bits %#06x SET)\n",
			       t->idx + 1, when, r->reg, r->name, v, r->must_be_zero);
			bad++;
		}
	}
	pr_info(A4 "tone %d %s: %u A3 enable registers read, %u with enable bits set\n",
		t->idx + 1, when, exynos9810_audio_a3_nr_off_regs, bad);
	return bad ? -EBUSY : 0;
}

static void a4a_log_jack(struct a4a_tone *t)
{
	unsigned int jd = 0, raw7 = 0, hpd0 = 0, sc = 0;

	if (a4a_rd(t, MADERA_JACK_DETECT_ANALOGUE, &jd) ||
	    a4a_rd(t, MADERA_IRQ1_RAW_STATUS_7, &raw7) ||
	    a4a_rd(t, MADERA_HEADPHONE_DETECT_0, &hpd0) ||
	    a4a_rd(t, MADERA_HP2_SHORT_CIRCUIT_CTRL, &sc))
		return;
	/* 4.9 extcon-madera madera_jack_present() with cirrus,jd-use-jd2 */
	if (jd & A4A_JD_ENA)
		pr_info(A4 "jack (read only): JACK_DETECT_ANALOGUE %#06x IRQ1_RAW_STATUS_7 %#06x: %s (jd2: present = MICD_CLAMP_RISE clear) HEADPHONE_DETECT_0 %#06x HP2_SC_CTRL %#06x\n",
			jd, raw7, raw7 & MADERA_MICD_CLAMP_RISE_STS1 ? "no jack" : "jack present",
			hpd0, sc);
	else
		pr_info(A4 "jack (read only): JACK_DETECT_ANALOGUE %#06x: detection circuit off (no accessory detect driver in 6.12), state unknown; IRQ1_RAW_STATUS_7 %#06x HEADPHONE_DETECT_0 %#06x HP2_SC_CTRL %#06x\n",
			jd, raw7, hpd0, sc);
}

/* Read and check everything before the first write. */
static int a4a_pre(struct a4a_tone *t)
{
	unsigned int i, v;

	for (i = 0; i < S_NR; i++)
		if (a4a_rd(t, a4a_saved_regs[i].reg, &t->saved[i]))
			return -EIO;
	t->have_saved = true;
	for (i = 0; i < S_NR; i++)
		pr_info(A4 "tone %d before: R%#06x %-13s = %#06x\n", t->idx + 1,
			a4a_saved_regs[i].reg, a4a_saved_regs[i].name, t->saved[i]);
	pr_info(A4 "tone %d before: DRE_ENABLE 0x440 = %#06x (HPOUT2 DRE %s), EDRE_ENABLE 0x448 = %#06x (HPOUT2 EDRE %s); 4.9 default 0x003f\n",
		t->idx + 1, t->saved[S_DRE],
		!(t->saved[S_DRE] & A4A_DRE_OUT2) ? "off" :
		(t->saved[S_DRE] & A4A_DRE_OUT2) == A4A_DRE_OUT2 ? "on" : "partly on",
		t->saved[S_EDRE],
		!(t->saved[S_EDRE] & A4A_EDRE_OUT2) ? "off" :
		(t->saved[S_EDRE] & A4A_EDRE_OUT2) == A4A_EDRE_OUT2 ? "on" : "partly on");

	if (t->saved[S_TONE] & (MADERA_TONE1_ENA | MADERA_TONE2_ENA) ||
	    t->saved[S_SYSCLK] & MADERA_SYSCLK_ENA ||
	    t->saved[S_FLL1] & MADERA_FLL1_ENA ||
	    t->saved[S_OUTEN] ||
	    t->saved[S_MIX2L] & A4A_MIX_SRC_MASK || t->saved[S_MIX2R] & A4A_MIX_SRC_MASK ||
	    !a4a_vol_ok(MADERA_DAC_DIGITAL_VOLUME_2L, t->saved[S_VOL2L]) ||
	    !a4a_vol_ok(MADERA_DAC_DIGITAL_VOLUME_2R, t->saved[S_VOL2R])) {
		pr_err(A4 "tone %d: codec not in the idle state (see the before: lines)\n",
		       t->idx + 1);
		return -EBUSY;
	}
	for (i = 0; i < ARRAY_SIZE(a4a_pre_regs); i++) {
		if (a4a_rd(t, a4a_pre_regs[i].reg, &v))
			return -EIO;
		if ((v & a4a_pre_regs[i].mask) != a4a_pre_regs[i].val) {
			pr_err(A4 "tone %d: precondition %s failed: R%#06x = %#06x\n",
			       t->idx + 1, a4a_pre_regs[i].name, a4a_pre_regs[i].reg, v);
			return -EBUSY;
		}
	}
	return a4a_check_off_regs(t, "before");
}

static int a4a_wait_lock(struct a4a_tone *t, bool locked)
{
	ktime_t start = ktime_get(), end = ktime_add_ms(start, A4A_LOCK_WAIT_MS);
	unsigned int v;

	for (;;) {
		if (a4a_rd(t, MADERA_IRQ1_RAW_STATUS_2, &v))
			return -EIO;
		if (!!(v & MADERA_FLL1_LOCK_STS1) == locked) {
			if (locked)	/* lock time only; the unlock wait is not reported */
				t->lock_us = ktime_us_delta(ktime_get(), start);
			return 0;
		}
		if (ktime_after(ktime_get(), end))
			return -ETIMEDOUT;
		usleep_range(500, 1000);
	}
}

/* madera_spin_sysclk(): a few reads so the internal oscillator clocks */
static void a4a_spin_sysclk(struct a4a_tone *t)
{
	unsigned int v;
	int i;

	for (i = 0; i < 4; i++)
		a4a_rd(t, MADERA_SOFTWARE_RESET, &v);
	udelay(300);
}

/* Steps 4.: everything up to the unmuted tone. Stops at the first error. */
static int a4a_start(struct a4a_tone *t)
{
	unsigned int v, vl, vr;
	int ret;

#define UPD(reg, mask, val, check) do {					\
		ret = a4a_update(t, reg, mask, val, check);		\
		if (ret)						\
			return ret;					\
	} while (0)

	/* sample rate 1 = 48 kHz (POR 8 kHz); tone, mixers, OUT2 run at it */
	UPD(MADERA_SAMPLE_RATE_1, MADERA_SAMPLE_RATE_1_MASK, A4A_SR_48K, MADERA_SAMPLE_RATE_1_MASK);

	/* madera_fllhj_enable(): FLLn_HOLD before configuring */
	UPD(A4A_FLL_CTRL1, MADERA_FLL1_HOLD_MASK, MADERA_FLL1_HOLD_MASK, MADERA_FLL1_HOLD_MASK);
	/* madera_fllhj_apply(): N (whole register, CTRL_UPD cleared) ... */
	UPD(A4A_FLL_CTRL2, 0xffff, A4A_FLL_N << MADERA_FLL1_N_SHIFT, MADERA_FLL1_N_MASK);
	UPD(A4A_FLL_CTRL3, MADERA_FLL1_THETA_MASK, A4A_FLL_THETA << MADERA_FLL1_THETA_SHIFT,
	    MADERA_FLL1_THETA_MASK);
	UPD(A4A_FLL_CTRL4, MADERA_FLL1_LAMBDA_MASK, A4A_FLL_LAMBDA << MADERA_FLL1_LAMBDA_SHIFT,
	    MADERA_FLL1_LAMBDA_MASK);
	UPD(A4A_FLL_CTRL5, MADERA_FLL1_FB_DIV_MASK, A4A_FLL_FBDIV << MADERA_FLL1_FB_DIV_SHIFT,
	    MADERA_FLL1_FB_DIV_MASK);
	UPD(A4A_FLL_CTRL6, MADERA_FLL1_REFCLK_DIV_MASK,
	    A4A_FLL_REFDIV << MADERA_FLL1_REFCLK_DIV_SHIFT, MADERA_FLL1_REFCLK_DIV_MASK);
	UPD(A4A_FLL_GAIN, 0xffff, A4A_FLL_GAINS, 0xffff);
	UPD(A4A_FLL_CTRL10, MADERA_FLL1_HP_MASK | MADERA_FLL1_PHASEDET_ENA_MASK,
	    A4A_FLL_HP << MADERA_FLL1_HP_SHIFT | 1 << MADERA_FLL1_PHASEDET_ENA_SHIFT,
	    MADERA_FLL1_HP_MASK | MADERA_FLL1_PHASEDET_ENA_MASK);
	UPD(A4A_FLL_CTRL11, MADERA_FLL1_LOCKDET_THR_MASK,
	    A4A_FLL_LOCKDET_THR << MADERA_FLL1_LOCKDET_THR_SHIFT, MADERA_FLL1_LOCKDET_THR_MASK);
	UPD(A4A_FLL_DTEST1, A4A_FLL_DTEST1_MASK, A4A_FLL_FAST_CLK, A4A_FLL_DTEST1_MASK);
	/* ... reference = MCLK1, enable, lock detect, CTRL_UPD, release hold */
	UPD(A4A_FLL_CTRL1, CS47L92_FLL1_REFCLK_SRC_MASK,
	    A4A_FLL_SRC_MCLK1 << CS47L92_FLL1_REFCLK_SRC_SHIFT, CS47L92_FLL1_REFCLK_SRC_MASK);
	UPD(A4A_FLL_CTRL1, MADERA_FLL1_ENA_MASK, MADERA_FLL1_ENA, MADERA_FLL1_ENA_MASK);
	UPD(A4A_FLL_CTRL11, MADERA_FLL1_LOCKDET_MASK, MADERA_FLL1_LOCKDET_MASK,
	    MADERA_FLL1_LOCKDET_MASK);
	/* CTRL_UPD read-back is not relied on: N is checked */
	UPD(A4A_FLL_CTRL2, MADERA_FLL1_CTRL_UPD_MASK, MADERA_FLL1_CTRL_UPD, MADERA_FLL1_N_MASK);
	UPD(A4A_FLL_CTRL1, MADERA_FLL1_HOLD_MASK, 0, MADERA_FLL1_HOLD_MASK);

	ret = a4a_wait_lock(t, true);
	if (ret) {
		pr_err(A4 "tone %d: FLL1 did not lock within %d ms (no MCLK1?)\n",
		       t->idx + 1, A4A_LOCK_WAIT_MS);
		return -ENOLCK;
	}
	t->fll_locked = true;
	pr_info(A4 "tone %d: FLL1 locked after %u us\n", t->idx + 1, t->lock_us);

	/* SYSCLK from the FLL1 settings as read back */
	{
		unsigned int c2, c3, c4, c5, c6;

		if (a4a_rd(t, A4A_FLL_CTRL2, &c2) || a4a_rd(t, A4A_FLL_CTRL3, &c3) ||
		    a4a_rd(t, A4A_FLL_CTRL4, &c4) || a4a_rd(t, A4A_FLL_CTRL5, &c5) ||
		    a4a_rd(t, A4A_FLL_CTRL6, &c6))
			return -EIO;
		c4 &= MADERA_FLL1_LAMBDA_MASK;
		c5 &= MADERA_FLL1_FB_DIV_MASK;
		if (!c4 || !c5)
			return -EINVAL;
		t->sysclk = A4A_SYSCLK_OF((c6 & MADERA_FLL1_REFCLK_DIV_MASK) >>
					  MADERA_FLL1_REFCLK_DIV_SHIFT, c5,
					  c2 & MADERA_FLL1_N_MASK,
					  c3 & MADERA_FLL1_THETA_MASK, c4);
		pr_info(A4 "tone %d: SYSCLK from FLL1 = %llu Hz (MCLK1 26 MHz assumed)\n",
			t->idx + 1, t->sysclk);
		if (t->sysclk != A4A_SYSCLK_HZ)
			return -EINVAL;
	}

	/* madera_set_sysclk(SYSCLK, FLL1, 98304000), then the SYSCLK supply */
	UPD(MADERA_SYSTEM_CLOCK_1, A4A_SYSCLK_FIELDS, A4A_SYSCLK_98M_FLL1, A4A_SYSCLK_FIELDS);
	UPD(MADERA_SYSTEM_CLOCK_1, MADERA_SYSCLK_ENA, MADERA_SYSCLK_ENA, MADERA_SYSCLK_ENA);
	a4a_spin_sysclk(t);
	if (a4a_rd(t, MADERA_IRQ1_RAW_STATUS_1, &v))
		return -EIO;
	pr_info(A4 "tone %d: SYSCLK on, IRQ1_RAW_STATUS_1 %#06x (SYSCLK_FAIL %s)\n",
		t->idx + 1, v, v & MADERA_SYSCLK_FAIL_STS1 ? "SET" : "clear");
	if (v & MADERA_SYSCLK_FAIL_STS1)
		return -EIO;

	/* Tone Generator 1 (1 kHz) */
	UPD(MADERA_TONE_GENERATOR_1, MADERA_TONE1_ENA, MADERA_TONE1_ENA, MADERA_TONE1_ENA);

	/*
	 * HPOUT2 DRE and EDRE off (only the OUT2 bits), outputs still off:
	 * fixed analogue gain for the tone
	 */
	UPD(MADERA_DRE_ENABLE, A4A_DRE_OUT2, 0, A4A_DRE_OUT2);
	UPD(MADERA_EDRE_ENABLE, A4A_EDRE_OUT2, 0, A4A_EDRE_OUT2);

	/* HPOUT2 volume = cap, muted (left first, VU on the right latches both) */
	UPD(MADERA_DAC_DIGITAL_VOLUME_2L, A4A_OUT2_MUTE | A4A_OUT2_VOL_MASK,
	    A4A_OUT2_MUTE | A4A_HP2_VOL, A4A_OUT2_MUTE | A4A_OUT2_VOL_MASK);
	UPD(MADERA_DAC_DIGITAL_VOLUME_2R, A4A_OUT_VU | A4A_OUT2_MUTE | A4A_OUT2_VOL_MASK,
	    A4A_OUT_VU | A4A_OUT2_MUTE | A4A_HP2_VOL, A4A_OUT2_MUTE | A4A_OUT2_VOL_MASK);

	/* OUT2L/R mixer input 1 = Tone Generator 1 (input 1 volume 0 dB: checked) */
	UPD(MADERA_OUT2LMIX_INPUT_1_SOURCE, A4A_MIX_SRC_MASK, A4A_MIX_SRC_TONE1, A4A_MIX_SRC_MASK);
	UPD(MADERA_OUT2RMIX_INPUT_1_SOURCE, A4A_MIX_SRC_MASK, A4A_MIX_SRC_TONE1, A4A_MIX_SRC_MASK);

	/* the cap, read from the hardware, before any output exists */
	if (a4a_rd(t, MADERA_DAC_DIGITAL_VOLUME_2L, &vl) ||
	    a4a_rd(t, MADERA_DAC_DIGITAL_VOLUME_2R, &vr))
		return -EIO;
	if ((vl & A4A_OUT2_VOL_MASK) > A4A_HP2_VOL_CAP || (vr & A4A_OUT2_VOL_MASK) > A4A_HP2_VOL_CAP) {
		pr_emerg(A4 "tone %d: HPOUT2 volume reads %#06x/%#06x, above the cap: no output\n",
			 t->idx + 1, vl, vr);
		return -EPERM;
	}

	/* madera_hp_ev(): OUT2L/R enable (HPOUT2 only), then the up delay */
	UPD(MADERA_OUTPUT_ENABLES_1, A4A_OUT2_ENA, A4A_OUT2_ENA, 0xffff);
	fsleep(A4A_OUT_UP_US);
	t->hp2_on = true;

	/* short circuit after the outputs came up, still muted */
	if (a4a_rd(t, MADERA_IRQ1_STATUS_12, &v) || a4a_rd(t, A4A_IRQ1_RAW_STATUS_12, &vl) ||
	    a4a_rd(t, MADERA_RAW_OUTPUT_STATUS_1, &vr))
		return -EIO;
	pr_info(A4 "tone %d: HPOUT2 enabled (muted): IRQ1_STATUS_12 %#06x RAW_12 %#06x RAW_OUTPUT_STATUS_1 %#06x\n",
		t->idx + 1, v, vl, vr);
	if ((v | vl) & A4A_HP2_SC)
		return -EIO;

	/* unmute: left, then right with VU */
	UPD(MADERA_DAC_DIGITAL_VOLUME_2L, A4A_OUT2_MUTE, 0, A4A_OUT2_MUTE | A4A_OUT2_VOL_MASK);
	UPD(MADERA_DAC_DIGITAL_VOLUME_2R, A4A_OUT_VU | A4A_OUT2_MUTE, A4A_OUT_VU,
	    A4A_OUT2_MUTE | A4A_OUT2_VOL_MASK);
#undef UPD
	return 0;
}

/* Step 5: the tone. Returns 0 after A4A_TONE_MS without a fault. */
static int a4a_play(struct a4a_tone *t)
{
	ktime_t start = ktime_get(), end = ktime_add_ms(start, A4A_TONE_MS);
	unsigned int st12 = 0, raw12 = 0, raw2, raw1, outen, vl, vr, polls = 0;
	s64 left;
	int ret = 0;

	pr_info(A4 "tone %d: 1 kHz tone ON (HPOUT2L/R %d.%d dB) at %llu ms\n", t->idx + 1,
		A4A_HP2_CDB(A4A_HP2_VOL) / 100, abs(A4A_HP2_CDB(A4A_HP2_VOL) % 100) / 10,
		a4a_boot_ms());
	while ((left = ktime_ms_delta(end, ktime_get())) > 0) {
		msleep(min_t(s64, left, A4A_POLL_MS));
		polls++;
		if (a4a_rd(t, MADERA_IRQ1_STATUS_12, &st12) ||
		    a4a_rd(t, A4A_IRQ1_RAW_STATUS_12, &raw12) ||
		    a4a_rd(t, MADERA_IRQ1_RAW_STATUS_2, &raw2) ||
		    a4a_rd(t, MADERA_IRQ1_RAW_STATUS_1, &raw1) ||
		    a4a_rd(t, MADERA_OUTPUT_ENABLES_1, &outen) ||
		    a4a_rd(t, MADERA_DAC_DIGITAL_VOLUME_2L, &vl) ||
		    a4a_rd(t, MADERA_DAC_DIGITAL_VOLUME_2R, &vr)) {
			ret = -EIO;
			break;
		}
		if ((st12 | raw12) & A4A_HP2_SC) {
			pr_err(A4 "tone %d: HPOUT2 SHORT CIRCUIT flag: IRQ1_STATUS_12 %#06x RAW_12 %#06x\n",
			       t->idx + 1, st12, raw12);
			ret = -EIO;
			break;
		}
		if (!(raw2 & MADERA_FLL1_LOCK_STS1) || raw1 & MADERA_SYSCLK_FAIL_STS1) {
			pr_err(A4 "tone %d: clock fault: IRQ1_RAW_STATUS_2 %#06x (FLL1 lock) RAW_STATUS_1 %#06x (SYSCLK_FAIL)\n",
			       t->idx + 1, raw2, raw1);
			ret = -ENOLCK;
			break;
		}
		if (outen != A4A_OUT2_ENA || (vl & A4A_OUT2_VOL_MASK) > A4A_HP2_VOL_CAP ||
		    (vr & A4A_OUT2_VOL_MASK) > A4A_HP2_VOL_CAP) {
			pr_err(A4 "tone %d: output state changed: OUTPUT_EN_1 %#06x VOL %#06x/%#06x\n",
			       t->idx + 1, outen, vl, vr);
			ret = -EIO;
			break;
		}
	}
	t->tone_ms = ktime_ms_delta(ktime_get(), start);
	pr_info(A4 "tone %d: tone %s after %u ms (%u polls, last IRQ1_STATUS_12 %#06x RAW_12 %#06x)\n",
		t->idx + 1, ret ? "STOPPED by a fault" : "done", t->tone_ms, polls, st12, raw12);
	return ret;
}

/*
 * Step 6: always runs once a codec write was attempted. Best effort for
 * every step (a failed step does not skip the next), then the restore of
 * every saved register and the verification.
 */
static void a4a_teardown(struct a4a_tone *t)
{
	unsigned int i, v;
	int err = 0;

#define TRY(x) do { if (x) err++; } while (0)
	/* mute (VU latches both) */
	TRY(a4a_update(t, MADERA_DAC_DIGITAL_VOLUME_2L, A4A_OUT2_MUTE, A4A_OUT2_MUTE,
		       A4A_OUT2_MUTE));
	TRY(a4a_update(t, MADERA_DAC_DIGITAL_VOLUME_2R, A4A_OUT_VU | A4A_OUT2_MUTE,
		       A4A_OUT_VU | A4A_OUT2_MUTE, A4A_OUT2_MUTE));
	/* outputs off, down delay */
	TRY(a4a_update(t, MADERA_OUTPUT_ENABLES_1, A4A_OUT2_ENA, 0, A4A_OUT2_ENA));
	fsleep(A4A_OUT_DOWN_US);
	TRY(a4a_update(t, MADERA_OUT2LMIX_INPUT_1_SOURCE, A4A_MIX_SRC_MASK, 0, A4A_MIX_SRC_MASK));
	TRY(a4a_update(t, MADERA_OUT2RMIX_INPUT_1_SOURCE, A4A_MIX_SRC_MASK, 0, A4A_MIX_SRC_MASK));
	TRY(a4a_update(t, MADERA_TONE_GENERATOR_1, MADERA_TONE1_ENA, 0, MADERA_TONE1_ENA));
	/* madera_sysclk_ev(PRE_PMD): spin, then the supply off */
	a4a_spin_sysclk(t);
	TRY(a4a_update(t, MADERA_SYSTEM_CLOCK_1, MADERA_SYSCLK_ENA, 0, MADERA_SYSCLK_ENA));
	/* madera_fllhj_disable() */
	TRY(a4a_update(t, A4A_FLL_CTRL11, MADERA_FLL1_LOCKDET_MASK, 0, MADERA_FLL1_LOCKDET_MASK));
	TRY(a4a_update(t, A4A_FLL_CTRL1, MADERA_FLL1_HOLD_MASK, MADERA_FLL1_HOLD_MASK,
		       MADERA_FLL1_HOLD_MASK));
	TRY(a4a_update(t, A4A_FLL_CTRL1, MADERA_FLL1_ENA_MASK, 0, MADERA_FLL1_ENA_MASK));
	if (a4a_wait_lock(t, false)) {
		pr_err(A4 "tone %d: FLL1 lock bit did not clear\n", t->idx + 1);
		err++;
	}
	TRY(a4a_update(t, A4A_FLL_CTRL2, MADERA_FLL1_CTRL_UPD_MASK, 0, MADERA_FLL1_CTRL_UPD_MASK));

	/* every saved register back to the value found, last written first */
	if (t->have_saved)
		for (i = S_NR; i-- > 0;)
			TRY(a4a_update(t, a4a_saved_regs[i].reg, 0xffff, t->saved[i], 0xffff));
#undef TRY

	/* verify: saved values, enable registers, FLL1 lock */
	if (t->have_saved) {
		for (i = 0; i < S_NR; i++) {
			if (a4a_rd(t, a4a_saved_regs[i].reg, &v) || v != t->saved[i]) {
				pr_err(A4 "tone %d after: R%#06x %s = %#06x, saved %#06x\n",
				       t->idx + 1, a4a_saved_regs[i].reg, a4a_saved_regs[i].name,
				       v, t->saved[i]);
				err++;
			}
		}
	} else {
		err++;
	}
	if (a4a_check_off_regs(t, "after"))
		err++;
	if (a4a_rd(t, MADERA_IRQ1_RAW_STATUS_2, &v) || v & MADERA_FLL1_LOCK_STS1)
		err++;
	t->torn_down_ok = !err;
	pr_info(A4 "tone %d: teardown %s (%u codec writes this tone)\n", t->idx + 1,
		err ? "NOT VERIFIED" : "verified: every written register restored, all enables clear",
		t->writes);
}

/* Bound madera SPI device for @np, with a reference, or NULL. */
static struct device *a4a_find_codec(struct device_node *np)
{
	return bus_find_device_by_of_node(&spi_bus_type, np);
}

static const char a4a_emerg_why[] = "audio A4a: codec silence not confirmed after a tone";

/* One tone, steps 1-7. Returns true on PASS. */
static bool a4a_tone(struct a4a *a, int idx)
{
	struct a4a_tone t = { .idx = idx };
	struct device *cdev = NULL;
	unsigned int on_before = 0, on_after;
	u8 l34_pre = 0, l34_post = 0;
	bool resumed = false, suspended = false, unsafe, quiet;
	unsigned long end;
	u64 now = a4a_boot_ms();
	int ret;

	pr_info(A4 "tone %d/%d start at %llu ms (planned %u ms)\n", idx + 1, A4A_NR_TONES,
		now, a->tone_ms[idx]);
	if (now > a->tone_ms[idx] + A4A_LATE_WARN_MS)
		pr_warn(A4 "tone %d starts %llu ms late\n", idx + 1, now - a->tone_ms[idx]);

	if (exynos9810_abox_a2_guard(a->dev)) {
		a4a_fail(&t, "guard");
		goto out;
	}
	if (!exynos9810_audio_a3_passed()) {
		a4a_fail(&t, "a3-not-passed");
		goto out;
	}
	if (exynos_acpm_mfd_codec_rail_unsafe()) {
		a4a_fail(&t, "rail-unsafe");
		goto out;
	}

	cdev = a4a_find_codec(a->codec_np);
	if (!cdev) {
		a4a_fail(&t, "no-codec-device");
		goto out;
	}
	device_lock(cdev);
	if (cdev->driver && !strcmp(cdev->driver->name, "madera"))
		t.m = dev_get_drvdata(cdev);
	if (!t.m) {
		a4a_fail(&t, "codec-not-bound");
		goto unlock;
	}
	if (exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, ACPM_MFD_CODEC_L34_REG, &l34_pre)) {
		a4a_fail(&t, "pmic-read");
		goto unlock;
	}
	on_before = exynos_acpm_mfd_codec_rail_on_count();
	if (!pm_runtime_suspended(cdev) || l34_pre != ACPM_MFD_CODEC_L34_VSEL) {
		pr_err(A4 "tone %d: codec %s, L34 0x6b=%#04x before the tone\n", idx + 1,
		       pm_runtime_suspended(cdev) ? "suspended" : "ACTIVE", l34_pre);
		a4a_fail(&t, "codec-not-off-before");
		goto unlock;
	}

	/* step 2: madera_runtime_resume(): reset, LDO34 on, release, boot, cache sync */
	ret = pm_runtime_resume_and_get(cdev);
	if (ret) {
		pr_err(A4 "tone %d: runtime resume of the codec failed: %d\n", idx + 1, ret);
		a4a_fail(&t, "resume");
		goto unlock;
	}
	resumed = true;
	regcache_cache_bypass(t.m->regmap, true);
	{
		unsigned int id = 0, raw1 = 0;

		if (a4a_rd(&t, MADERA_SOFTWARE_RESET, &id) ||
		    a4a_rd(&t, MADERA_IRQ1_RAW_STATUS_1, &raw1)) {
			a4a_fail(&t, "spi-read");
			goto bypass_off;
		}
		pr_info(A4 "tone %d: codec resumed: id %#06x IRQ1_RAW_STATUS_1 %#06x (BOOT_DONE %s), LDO34 on requests %u\n",
			idx + 1, id, raw1, raw1 & MADERA_BOOT_DONE_STS1 ? "set" : "NOT set",
			exynos_acpm_mfd_codec_rail_on_count());
		if (id != 0x6371 || !(raw1 & MADERA_BOOT_DONE_STS1)) {
			a4a_fail(&t, "id-or-boot-done");
			goto bypass_off;
		}
	}
	if (idx == 0)
		a4a_log_jack(&t);
	ret = a4a_pre(&t);
	if (ret) {
		a4a_fail(&t, ret == -EIO ? "spi-read" : "pre-state");
		goto bypass_off;
	}

	/* step 3: MCLK1 */
	ret = a4a_clkout_on(a, &t);
	if (ret) {
		pr_err(A4 "tone %d: CLKOUT0 (MCLK1) on failed: %d\n", idx + 1, ret);
		a4a_fail(&t, ret == -EBUSY ? "clkout0-in-use" : "clkout0");
		goto clk_restore;
	}

	/* step 4 */
	ret = a4a_start(&t);
	if (ret) {
		a4a_fail(&t, ret == -ENOLCK ? "fll1-no-lock" :
			 ret == -EPERM ? "volume-cap" : "start");
		goto teardown;
	}
	/* step 5 */
	ret = a4a_play(&t);
	if (ret)
		a4a_fail(&t, ret == -ENOLCK ? "clock-fault" : "fault-during-tone");
	else if (t.tone_ms < A4A_TONE_MS)
		a4a_fail(&t, "tone-short");

teardown:
	/* step 6 */
	if (t.wrote)
		a4a_teardown(&t);
	else
		t.torn_down_ok = true;
	if (!t.torn_down_ok)
		a4a_fail(&t, "teardown-not-verified");
clk_restore:
	a4a_clkout_restore(a, &t);
	if (!t.clk_restored)
		a4a_fail(&t, "clkout0-restore");
bypass_off:
	regcache_cache_bypass(t.m->regmap, false);
	/* step 7: the madera autosuspend delay is 100 ms; DCVDD then goes off */
	pm_runtime_mark_last_busy(cdev);
	pm_runtime_put_autosuspend(cdev);
	end = jiffies + msecs_to_jiffies(A4A_SUSPEND_WAIT_MS);
	while (!(suspended = pm_runtime_suspended(cdev)) && time_before(jiffies, end))
		msleep(50);
	if (exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, ACPM_MFD_CODEC_L34_REG, &l34_post))
		a4a_fail(&t, "pmic-read");
	else if (!suspended || l34_post != ACPM_MFD_CODEC_L34_VSEL)
		a4a_fail(&t, "dcvdd-not-off-after");
unlock:
	/*
	 * Silence: either the teardown was verified (every output and clock
	 * enable reads 0) or the codec is unpowered (suspended, LDO34 0x28).
	 * Neither: cut the rail and end the boot.
	 */
	quiet = !t.wrote || t.torn_down_ok ||
		(suspended && l34_post == ACPM_MFD_CODEC_L34_VSEL);
	if (resumed && !quiet) {
		pr_emerg(A4 "tone %d: %s: cutting the codec rail\n", idx + 1, a4a_emerg_why);
		ret = exynos9810_audio_a3_codec_force_off();
		pr_emerg(A4 "tone %d: codec rail forced off: %d\n", idx + 1, ret);
		exynos9810_audio_a3_end_trial(a4a_emerg_why);
		a4a_fail(&t, "codec-not-quiet");
	}
	device_unlock(cdev);
	put_device(cdev);
out:
	on_after = exynos_acpm_mfd_codec_rail_on_count();
	unsafe = exynos_acpm_mfd_codec_rail_unsafe();
	if (unsafe)
		a4a_fail(&t, "rail-unconfirmed");
	if (resumed && on_after != on_before + 1)
		a4a_fail(&t, "ldo34-on-count");

	a->ldo34_on = on_after;
	a->writes_total += t.writes;
	a->lock_us_max = max_t(u32, a->lock_us_max, t.fll_locked ? t.lock_us : 0);
	mutex_lock(&a->lock);
	snprintf(a->tone_res[idx], sizeof(a->tone_res[idx]),
		 "%s fll1=%s sysclk=%llu hpout2=%s tone_ms=%u vol=%d.%ddB writes=%u l34=%#04x/%#04x ldo34_on=%u clkout0=%s%s%s",
		 t.fail ? "FAIL" : "PASS", t.fll_locked ? "locked" : "unlocked", t.sysclk,
		 t.hp2_on ? "on" : "off", t.tone_ms, A4A_HP2_CDB(A4A_HP2_VOL) / 100,
		 abs(A4A_HP2_CDB(A4A_HP2_VOL) % 100) / 10, t.writes, l34_pre, l34_post,
		 on_after, t.clk_read ? (t.clk_restored ? "restored" : "NOT-restored") : "untouched",
		 t.fail ? " fails: " : "", t.fail ? t.fail : "");
	mutex_unlock(&a->lock);
	if (t.fail)
		pr_err(A4 "tone %d/%d %s\n", idx + 1, A4A_NR_TONES, a->tone_res[idx]);
	else
		pr_info(A4 "tone %d/%d %s\n", idx + 1, A4A_NR_TONES, a->tone_res[idx]);
	return !t.fail;
}

static void a4a_finish(struct a4a *a, const char *why)
{
	char res[320];

	if (a->passed == A4A_NR_TONES)
		snprintf(res, sizeof(res),
			 "PASS fll1=locked sysclk=%d hpout2=on tones=%dx%dms vol=%d.%ddB ldo34_on=%u writes=%u lock_us_max=%u",
			 A4A_SYSCLK_HZ, A4A_NR_TONES, A4A_TONE_MS,
			 A4A_HP2_CDB(A4A_HP2_VOL) / 100, abs(A4A_HP2_CDB(A4A_HP2_VOL) % 100) / 10,
			 a->ldo34_on, a->writes_total, a->lock_us_max);
	else
		snprintf(res, sizeof(res), "FAIL tones_passed=%u/%d ldo34_on=%u writes=%u%s%s",
			 a->passed, A4A_NR_TONES, a->ldo34_on, a->writes_total,
			 why ? " stopped: " : "", why ? why : "");
	a4a_set_result(a, res);
	if (a->passed == A4A_NR_TONES)
		pr_info(A4 "%s\n", res);
	else
		pr_err(A4 "%s\n", res);
}

static void a4a_queue_at(struct a4a *a, u64 at_ms)
{
	u64 now = a4a_boot_ms();

	queue_delayed_work(system_long_wq, &a->work,
			   at_ms > now ? msecs_to_jiffies(at_ms - now) : 0);
}

static void a4a_work_fn(struct work_struct *w)
{
	struct a4a *a = container_of(to_delayed_work(w), struct a4a, work);
	int idx = a->step / 2;
	bool stop;

	mutex_lock(&a->lock);
	stop = a->stopped || a->stopping;
	mutex_unlock(&a->lock);
	if (stop)
		return;

	if (!(a->step & 1)) {
		/* announce */
		if (!exynos9810_audio_a3_passed()) {
			pr_err(A4 "refused: the audio A3 self-test did not pass in this boot (no tone, no write)\n");
			mutex_lock(&a->lock);
			a->stopped = true;
			mutex_unlock(&a->lock);
			a4a_finish(a, "a3-not-passed");
			return;
		}
		pr_info(A4 "tone in 5 s (%d/%d at ~%u ms): 1 kHz, HPOUT2L/R only, %d.%d dB digital, %d ms. Headset AWAY from the ears.\n",
			idx + 1, A4A_NR_TONES, a->tone_ms[idx],
			A4A_HP2_CDB(A4A_HP2_VOL) / 100, abs(A4A_HP2_CDB(A4A_HP2_VOL) % 100) / 10,
			A4A_TONE_MS);
		a->step++;
		a4a_queue_at(a, a->tone_ms[idx]);
		return;
	}

	/* play */
	if (a4a_tone(a, idx)) {
		a->passed++;
	} else {
		mutex_lock(&a->lock);
		a->stopped = true;
		mutex_unlock(&a->lock);
		a4a_finish(a, a->tone_res[idx]);
		return;
	}
	a->step++;
	if (idx + 1 == A4A_NR_TONES) {
		a4a_finish(a, NULL);
		return;
	}
	a4a_queue_at(a, a->tone_ms[idx + 1] - A4A_ANNOUNCE_MS);
}

static ssize_t a4a_result_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct a4a *a = dev_get_drvdata(dev);
	ssize_t n;

	mutex_lock(&a->lock);
	n = sysfs_emit(buf, "%s\n", a->result[0] ? a->result : "pending");
	mutex_unlock(&a->lock);
	return n;
}
static DEVICE_ATTR_RO(a4a_result);

static struct attribute *a4a_attrs[] = {
	&dev_attr_a4a_result.attr,
	NULL
};
ATTRIBUTE_GROUPS(a4a);

static void a4a_cancel(void *data)
{
	struct a4a *a = data;

	cancel_delayed_work_sync(&a->work);
}

static void a4a_node_put(void *data)
{
	of_node_put(data);
}

static int a4a_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct a4a *a;
	u32 clk = 0;
	int ret, i;

	a = devm_kzalloc(dev, sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	a->dev = dev;
	mutex_init(&a->lock);

	ret = of_property_read_u32_array(dev->of_node, "samsung,audio-a4a-tone-ms",
					 a->tone_ms, A4A_NR_TONES);
	if (ret || of_property_count_u32_elems(dev->of_node, "samsung,audio-a4a-tone-ms") !=
		   A4A_NR_TONES)
		return dev_err_probe(dev, -EINVAL, "samsung,audio-a4a-tone-ms needs %d values\n",
				     A4A_NR_TONES);
	for (i = 0; i < A4A_NR_TONES; i++) {
		u32 min = i ? a->tone_ms[i - 1] + A4A_GAP_MIN_MS : A4A_FIRST_MIN_MS;

		if (a->tone_ms[i] < min || a->tone_ms[i] > A4A_LAST_MAX_MS)
			return dev_err_probe(dev, -EINVAL,
					     "tone %d at %u ms: allowed %u..%u ms (>= %u ms apart)\n",
					     i + 1, a->tone_ms[i], min, A4A_LAST_MAX_MS,
					     A4A_GAP_MIN_MS);
	}

	a->pmu = syscon_regmap_lookup_by_phandle(dev->of_node, "samsung,pmu-syscon");
	if (IS_ERR(a->pmu))
		return dev_err_probe(dev, PTR_ERR(a->pmu), "PMU syscon\n");
	a->codec_np = of_parse_phandle(dev->of_node, "samsung,codec", 0);
	if (!a->codec_np)
		return dev_err_probe(dev, -EINVAL, "samsung,codec phandle missing\n");
	ret = devm_add_action_or_reset(dev, a4a_node_put, a->codec_np);
	if (ret)
		return ret;
	if (!of_device_is_compatible(a->codec_np, "cirrus,cs47l93"))
		return dev_err_probe(dev, -EINVAL, "samsung,codec is not a cirrus,cs47l93 node\n");

	INIT_DELAYED_WORK(&a->work, a4a_work_fn);
	ret = devm_add_action_or_reset(dev, a4a_cancel, a);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, a);

	if (!regmap_read(a->pmu, A4A_PMU_CLKOUT0, &clk))
		dev_info(dev, "PMU CLKOUT0 0x%x at probe: %#010x (read only)\n", A4A_PMU_CLKOUT0, clk);
	a4a_queue_at(a, a->tone_ms[0] - A4A_ANNOUNCE_MS);
	dev_info(dev, "audio A4a headset tone armed: %d x %d ms 1 kHz at ~%u/%u/%u ms, HPOUT2 %d.%d dB (cap %d.%d dB), needs A3 PASS; codec %pOF\n",
		 A4A_NR_TONES, A4A_TONE_MS, a->tone_ms[0], a->tone_ms[1], a->tone_ms[2],
		 A4A_HP2_CDB(A4A_HP2_VOL) / 100, abs(A4A_HP2_CDB(A4A_HP2_VOL) % 100) / 10,
		 A4A_HP2_CDB(A4A_HP2_VOL_CAP) / 100,
		 abs(A4A_HP2_CDB(A4A_HP2_VOL_CAP) % 100) / 10, a->codec_np);
	return 0;
}

/* no tone across a reboot: stop the series and wait for a running tone */
static void a4a_shutdown(struct platform_device *pdev)
{
	struct a4a *a = platform_get_drvdata(pdev);

	if (!a)
		return;
	mutex_lock(&a->lock);
	a->stopping = true;
	mutex_unlock(&a->lock);
	cancel_delayed_work_sync(&a->work);
}

static const struct of_device_id a4a_match[] = {
	{ .compatible = "samsung,exynos9810-audio-a4a" },
	{ }
};

static struct platform_driver a4a_driver = {
	.driver = {
		.name = "exynos9810-audio-a4a",
		.of_match_table = a4a_match,
		.dev_groups = a4a_groups,
		.suppress_bind_attrs = true,
	},
	.probe = a4a_probe,
	.shutdown = a4a_shutdown,
};
builtin_platform_driver(a4a_driver);

MODULE_DESCRIPTION("crownlte audio stage A4a: codec-only headset tone self-test");
MODULE_LICENSE("GPL");
