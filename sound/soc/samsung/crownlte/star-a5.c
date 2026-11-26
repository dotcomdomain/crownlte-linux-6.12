// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte audio stage A5: the "Star-Madera" sound card (Documentation/
 * crownlte/audio-a5.md), a port of the 4.9 machine driver
 * sound/soc/samsung/star_madera.c (samsung,star-madera) to 6.12.
 *
 * The DAI links are the 4.9 star_dai[] table in the same order, so the PCM
 * device numbers the Lineage HAL opens are the 4.9 ones:
 *   0-7 RDMA0-7 (5 = compress, offload not ported), 8-12 WDMA0-4,
 *   13 VTS-Trigger, 14 VTS-Record, 15 DP Audio (placeholders, refuse to
 *   open), 16-19 UAIF0-3, 20 DSIF, 21-23 SIFS0-2 (back ends, no PCM),
 *   24 CPU-DSP trace (codec compress).
 * UAIF0 -> CS47L93 AIF1, UAIF2 -> CS47L93 AIF3, UAIF1 -> dummy codec
 * where the MAX98512 amps were (unbound until A6), UAIF3 -> dummy (BT).
 * Codec clocks as 4.9: SYSCLK = FLL1 from MCLK1 (AP CLKOUT0, TCXO 26 MHz,
 * enabled while the codec is out of BIAS_OFF), ASYNCCLK = FLL2 from the
 * AIF1 bit clock (ABOX UAIF0 is the clock master), AIF1 on ASYNCCLK.
 *
 * Safety (amps stay unbound; nothing audible except the headset at the
 * A4a level):
 *  - HPOUT2 volume cap: every HPOUT2 volume the HAL can set is limited at
 *    the -40 dB A4a level (compile-time): "HPOUT2 Digital Volume" <= 0x30,
 *    "HPOUT2L/R Input 1..4 Volume" <= 0 dB, "HPOUT2L/R Impedance Volume"
 *    (the 4.9 machine control, step 0 without jack detection) <= 0x30.
 *    Enforced on the write path (ASoC platform_max + a put wrapper that
 *    refuses and counts) and checked against the codec registers before
 *    every DAPM power-up (a PRE widget clamps and counts).
 *  - Output gate: HPOUT1, HPOUT3 (4.9 "RECEIVER") and SPKDAT1 mixers
 *    accept only "None"; refusals count as speaker_routes_dropped, and a
 *    POST widget clears any non-HPOUT2 output enable it finds.
 *  - The ABOX side gates UAIF1/UAIF4 and the DSM controls (abox-a5.c).
 * The card registers once the A3 self-test passed in this boot, while the
 * A2 ABOX service is pending or running (A5b: the ABOX side caches its
 * registers and configuration until the service runs, abox-a5.c); it then
 * keeps the codec runtime-resumed (one LDO34 on for the rest of the boot
 * instead of one per stream).
 *
 * A5b (Documentation/crownlte/audio-a5b.md): accessory detection through
 * extcon-madera (the 4.9 mechanism: extcon cables + input switch/key
 * events), the 4.9 headphone impedance step (still under the cap), the 4.9
 * MICBIAS configuration, /sys/class/audio/earjack, and the jack/capture
 * lines of the self-test.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/extcon/extcon-madera.h>
#include <linux/input.h>
#include <linux/irq.h>
#include <dt-bindings/sound/madera.h>
#include <linux/mfd/madera/core.h>
#include <linux/mfd/madera/registers.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>
#include <sound/compress_driver.h>
#include <sound/control.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/tlv.h>
#include <soc/samsung/crownlte_loglimit.h>
#include <soc/samsung/exynos9810-abox-a2.h>
#include <soc/samsung/exynos9810-audio-a3.h>
#include <soc/samsung/exynos9810-sleep.h>

#include "../../codecs/madera.h"
#include "crownlte-a5.h"

#define A5T "audio selftest A5: "

/* integration-10 (int8 loglimit rule): per stream / per plug, the first N at info */
static struct crownlte_loglimit star_a5_stream_ll =
	CROWNLTE_LOGLIMIT_INIT("Star-Madera A5 UAIF0 stream setup", 64);
static struct crownlte_loglimit star_a5_jack_ll =
	CROWNLTE_LOGLIMIT_INIT("Star-Madera A5 jack HPDET/MICDET", 32);
#define A5 "audio A5: "

/* the A4a level, compile time: lifting it needs a rebuild (later stage) */
#define A5_HPOUT2_VOL_CAP	0x30	/* DAC digital volume: (0x30 - 0x80) / 2 = -40 dB */
#define A5_MIX_VOL_CAP		0x40	/* mixer input volume register field: 0 dB */
static_assert(A5_HPOUT2_VOL_CAP <= 0x30, "HPOUT2 cap above the A4a -40 dB level");
static_assert(A5_MIX_VOL_CAP <= 0x40, "HPOUT2 mixer input cap above 0 dB");

#define MADERA_OUT_VOL_MASK	0x00ff
#define A5_HP_ENA		(MADERA_OUT2L_ENA | MADERA_OUT2R_ENA)
#define A5_OTHER_OUT_ENA	(MADERA_OUT1L_ENA | MADERA_OUT1R_ENA | MADERA_OUT3L_ENA | \
				 MADERA_OUT3R_ENA | MADERA_OUT5L_ENA | MADERA_OUT5R_ENA)

/* MCLK1 = AP CLKOUT0 (PMU 0x14060a00), the 4.9 xclkout (OSC_AUD), as A4a */
#define PMU_CLKOUT0		0x0a00
#define CLKOUT0_SEL		GENMASK(13, 8)
#define CLKOUT0_SEL_TCXO	FIELD_PREP(CLKOUT0_SEL, 0x1)
#define CLKOUT0_DISABLE		BIT(0)

/* 4.9 DT sound node: cirrus,sysclk/asyncclk/dspclk/outclk/fll*-refclk */
#define A5_SYSCLK_RATE		98304000
#define A5_SYSCLK_RATE_44K	90316800
#define A5_DSPCLK_RATE		147456000
#define A5_MCLK1_RATE		26000000

#define A5_NUM_LINKS		25

static struct platform_driver star_a5_driver;
#define A5_POLL_MS		500
#define A5_GIVE_UP_MS		600000	/* int10 r1: after this, polled every A5_SLOW_POLL_MS */
#define A5_SLOW_POLL_MS		10000
#define A5_RESUME_RETRY_MS	10000	/* int10: the LDO34 base backoff */
/* int10 r1: after a system resume, how long the card waits for the ABOX service */
#define A5_PM_CHECK_POLL_MS	500
#define A5_PM_CHECK_MAX_MS	60000

struct star_a5 {
	struct device *dev;
	struct snd_soc_card card;
	struct snd_soc_dai_link links[A5_NUM_LINKS];
	struct snd_soc_codec_conf conf;
	struct device_node *abox_np;	/* the abox-a5 ASoC node */
	struct device *abox_svc;	/* the A2 ABOX boot device */
	struct regmap *pmu;
	struct snd_soc_component *codec;
	struct device *madera;		/* runtime PM held while the card is up */
	bool madera_held;
	u32 clkout_orig;
	bool clkout_on;
	unsigned int fll2_ref, asyncclk;
	struct delayed_work reg_work, test_work;
	struct delayed_work pm_work;	/* int10 r1: the service check after a resume */
	ktime_t pm_t0;
	bool pm_deep;			/* madera-a: a deep resume, codec IRQ line pending */
	bool waits_logged;		/* int10 r1: the slow poll was announced */
	ktime_t t0;
	u32 selftest_ms;		/* 0: no self-test (int10) */
	int resume_err;			/* int10: the late_probe codec resume */
	bool registered;
	atomic_t cap_clamped, out_cleared;
	bool blocked;			/* cap not verified: codec cut, audio off for the boot */
	atomic_t blocked_refusals;	/* opens/prepares refused while blocked */
	char result[400];

	/* A5b: accessory detection (extcon-madera notifier) and MICBIAS */
	struct madera *mfd;
	struct notifier_block madera_nb;
	bool nb_registered;
	bool jack_det, ear_mic;		/* 4.9 madera_jack_det / madera_ear_mic */
	int hp_imp_ohms;		/* last HPDET, -1 = none yet */
	unsigned int mic_imp_ohms;	/* last MICDET */
	unsigned int imp_step;		/* 4.9 hp_impedance_step (0.5 dB) */
	atomic_t imp_clamped;		/* impedance volume + step cut at the cap */
	int micbias_err;		/* 4.9 MICBIAS configuration result */
	const char *accdet;		/* extcon-madera state for the self-test */
	bool shutting_down;		/* A5b R1: no output restore from now on */
	struct device *earjack;
};

/* ---- MCLK1 ------------------------------------------------------------ */

static int a5_clkout(struct star_a5 *s, bool on)
{
	u32 v = 0;
	int ret;

	if (on == s->clkout_on)
		return 0;
	if (on) {
		ret = regmap_read(s->pmu, PMU_CLKOUT0, &s->clkout_orig);
		if (ret)
			return ret;
		if (!(s->clkout_orig & CLKOUT0_DISABLE) &&
		    (s->clkout_orig & CLKOUT0_SEL) != CLKOUT0_SEL_TCXO) {
			dev_err(s->dev, A5 "CLKOUT0 in use with another source (%#x): MCLK1 not enabled\n",
				s->clkout_orig);
			return -EBUSY;
		}
		/* 4.9 ra_enable_clkout(): select, then clear the disable bit */
		ret = regmap_update_bits(s->pmu, PMU_CLKOUT0, CLKOUT0_SEL, CLKOUT0_SEL_TCXO);
		if (!ret)
			ret = regmap_update_bits(s->pmu, PMU_CLKOUT0, CLKOUT0_DISABLE, 0);
		if (!ret)
			ret = regmap_read(s->pmu, PMU_CLKOUT0, &v);
		if (ret || (v & (CLKOUT0_SEL | CLKOUT0_DISABLE)) != CLKOUT0_SEL_TCXO) {
			dev_err(s->dev, A5 "CLKOUT0 %#x -> %#x: MCLK1 not confirmed (%d)\n",
				s->clkout_orig, v, ret);
			regmap_update_bits(s->pmu, PMU_CLKOUT0, CLKOUT0_SEL | CLKOUT0_DISABLE,
					   s->clkout_orig);
			return ret ? ret : -EIO;
		}
	} else {
		ret = regmap_update_bits(s->pmu, PMU_CLKOUT0, CLKOUT0_SEL | CLKOUT0_DISABLE,
					 s->clkout_orig);
	}
	s->clkout_on = on;
	dev_dbg(s->dev, A5 "MCLK1 (CLKOUT0) %s\n", on ? "on" : "restored");
	return ret;
}

static int a5_enforce(struct star_a5 *s, const char *when);
static int a5_blocked(struct star_a5 *s, struct snd_soc_pcm_runtime *rtd, const char *op);

/* ---- codec clocks (4.9 star_set_bias_level / uaif0 ops) ----------------- */

/*
 * BIAS_STANDBY from OFF: MCLK1, SYSCLK = FLL1, FLL1 from MCLK1; the first
 * error is returned and what was set up is undone (Sol R1 A5 S7). BIAS_OFF
 * runs every step and returns the first error.
 */
static int a5_set_bias_level(struct snd_soc_card *card, struct snd_soc_dapm_context *dapm,
			     enum snd_soc_bias_level level)
{
	struct star_a5 *s = snd_soc_card_get_drvdata(card);
	struct snd_soc_component *c = s->codec;
	int ret, ret2;

	if (!c || dapm != snd_soc_component_get_dapm(c))
		return 0;
	switch (level) {
	case SND_SOC_BIAS_STANDBY:
		if (dapm->bias_level != SND_SOC_BIAS_OFF)
			break;
		if (READ_ONCE(s->blocked))
			return -EIO;
		ret = a5_clkout(s, true);
		if (ret)
			return ret;
		ret = snd_soc_component_set_sysclk(c, MADERA_CLK_SYSCLK_1, MADERA_CLK_SRC_FLL1,
						   A5_SYSCLK_RATE, SND_SOC_CLOCK_IN);
		if (ret) {
			dev_err(s->dev, A5 "SYSCLK to FLL1: %d\n", ret);
			goto undo_clkout;
		}
		ret = snd_soc_component_set_pll(c, MADERA_FLL1_REFCLK, MADERA_FLL_SRC_MCLK1,
						A5_MCLK1_RATE, A5_SYSCLK_RATE);
		if (ret) {
			dev_err(s->dev, A5 "FLL1 from MCLK1: %d\n", ret);
			goto undo_sysclk;
		}
		break;
undo_sysclk:
		if (snd_soc_component_set_sysclk(c, MADERA_CLK_SYSCLK_1, 0, 0, 0))
			dev_err(s->dev, A5 "SYSCLK off (unwind) failed\n");
		if (snd_soc_component_set_pll(c, MADERA_FLL1_REFCLK, 0, 0, 0))
			dev_err(s->dev, A5 "FLL1 off (unwind) failed\n");
undo_clkout:
		a5_clkout(s, false);
		return ret;
	case SND_SOC_BIAS_OFF:
		ret = snd_soc_component_set_sysclk(c, MADERA_CLK_SYSCLK_1, 0, 0, 0);
		if (ret)
			dev_err(s->dev, A5 "SYSCLK off: %d\n", ret);
		ret2 = snd_soc_component_set_pll(c, MADERA_FLL1_REFCLK, 0, 0, 0);
		if (ret2)
			dev_err(s->dev, A5 "FLL1 off: %d\n", ret2);
		ret = ret ? ret : ret2;
		ret2 = a5_clkout(s, false);
		if (ret2)
			dev_err(s->dev, A5 "CLKOUT0 restore: %d\n", ret2);
		return ret ? ret : ret2;
	default:
		break;
	}
	return 0;
}

/*
 * The codec links run stereo I2S only (Sol R1 A5 S8): madera frames I2S as
 * two slots, the 4.9 HAL uses 2 channels on UAIF0/UAIF2, and FLL2's
 * reference must equal the BCLK the UAIF drives (rate x channels x width).
 */
static int a5_codec_link_check(struct star_a5 *s, const char *link,
			       struct snd_pcm_hw_params *params)
{
	if (params_channels(params) != 2) {
		dev_err(s->dev, A5 "%s: %u channels refused (stereo I2S only)\n", link,
			params_channels(params));
		return -EINVAL;
	}
	return 0;
}

static int a5_uaif0_hw_params(struct snd_pcm_substream *ss, struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(ss);
	struct star_a5 *s = snd_soc_card_get_drvdata(rtd->card);
	unsigned int rate = params_rate(params);
	int ret = a5_codec_link_check(s, "UAIF0", params);

	if (ret)
		return ret;
	/* = the UAIF0 bit clock abox-a5.c programs: rate x channels x width */
	s->fll2_ref = rate * params_channels(params) * params_width(params);
	s->asyncclk = rate % 8000 ? A5_SYSCLK_RATE_44K : A5_SYSCLK_RATE;
	if (crownlte_loglimit(&star_a5_stream_ll))
		dev_info(s->dev, A5 "UAIF0 %c: %u Hz %d bit %u ch, FLL2 ref (AIF1 BCLK) %u Hz\n",
			 ss->stream ? 'C' : 'P', rate, params_width(params), params_channels(params),
			 s->fll2_ref);
	return 0;
}

static int a5_uaif0_prepare(struct snd_pcm_substream *ss)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(ss);
	struct star_a5 *s = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_component *c = snd_soc_rtd_to_codec(rtd, 0)->component;
	int ret;

	ret = a5_blocked(s, rtd, "prepare");
	if (ret)
		return ret;
	/* the cap verified before the stream, else no stream (Sol R1 A5 S1) */
	ret = a5_enforce(s, "UAIF0 prepare");
	if (ret)
		return ret;
	/* the ABOX bit clock must run before FLL2 locks to it (4.9) */
	ret = crownlte_abox_a5_uaif_tristate(rtd, 0);
	if (ret) {
		dev_err(s->dev, A5 "UAIF0 bit clock on: %d\n", ret);
		return ret;
	}
	ret = snd_soc_component_set_sysclk(c, MADERA_CLK_ASYNCCLK_1, MADERA_CLK_SRC_FLL2,
					   s->asyncclk, SND_SOC_CLOCK_IN);
	if (ret) {
		dev_err(s->dev, A5 "ASYNCCLK to FLL2: %d\n", ret);
		goto undo_tristate;
	}
	ret = snd_soc_component_set_pll(c, MADERA_FLL2_REFCLK, MADERA_FLL_SRC_AIF1BCLK,
					s->fll2_ref, s->asyncclk);
	if (ret) {
		dev_err(s->dev, A5 "FLL2 from AIF1 BCLK: %d\n", ret);
		goto undo_sysclk;
	}
	return 0;
undo_sysclk:
	if (snd_soc_component_set_sysclk(c, MADERA_CLK_ASYNCCLK_1, 0, 0, 0))
		dev_err(s->dev, A5 "ASYNCCLK off (unwind) failed\n");
undo_tristate:
	if (crownlte_abox_a5_uaif_tristate(rtd, 1))
		dev_err(s->dev, A5 "UAIF0 bit clock off (unwind) failed\n");
	return ret;
}

static void a5_uaif0_shutdown(struct snd_pcm_substream *ss)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(ss);
	struct star_a5 *s = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cd = snd_soc_rtd_to_codec(rtd, 0);
	struct snd_soc_component *c = cd->component;

	if (!snd_soc_dai_active(cd) && !snd_soc_component_active(c)) {
		snd_soc_component_update_bits(c, MADERA_OUTPUT_ENABLES_1, A5_HP_ENA, 0);
		usleep_range(1000, 1500);
		if (snd_soc_component_set_sysclk(c, MADERA_CLK_ASYNCCLK_1, 0, 0, 0))
			dev_err(s->dev, A5 "ASYNCCLK off failed\n");
		if (snd_soc_component_set_pll(c, MADERA_FLL2_REFCLK, 0, 0, 0))
			dev_err(s->dev, A5 "FLL2 off failed\n");
	}
	crownlte_abox_a5_uaif_tristate(rtd, 1);
}

static int a5_link_startup(struct snd_pcm_substream *ss);
static int a5_link_prepare(struct snd_pcm_substream *ss);

static const struct snd_soc_ops a5_uaif0_ops = {
	.startup = a5_link_startup,
	.hw_params = a5_uaif0_hw_params,
	.prepare = a5_uaif0_prepare,
	.shutdown = a5_uaif0_shutdown,
};

static int a5_uaif2_hw_params(struct snd_pcm_substream *ss, struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(ss);

	return a5_codec_link_check(snd_soc_card_get_drvdata(rtd->card), "UAIF2", params);
}

static const struct snd_soc_ops a5_uaif2_ops = {
	.startup = a5_link_startup,
	.hw_params = a5_uaif2_hw_params,
	.prepare = a5_link_prepare,
};

/* 4.9 star_uaif0_init(): codec clocks, AIF1 on ASYNCCLK */
static int a5_uaif0_init(struct snd_soc_pcm_runtime *rtd)
{
	struct star_a5 *s = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cd = snd_soc_rtd_to_codec(rtd, 0);
	struct snd_soc_component *c = cd->component;
	int ret;

	s->codec = c;
	s->asyncclk = A5_SYSCLK_RATE;
	ret = snd_soc_component_set_sysclk(c, MADERA_CLK_SYSCLK_1, MADERA_CLK_SRC_FLL1,
					   A5_SYSCLK_RATE, SND_SOC_CLOCK_IN);
	if (!ret)
		ret = snd_soc_component_set_sysclk(c, MADERA_CLK_ASYNCCLK_1, MADERA_CLK_SRC_FLL2,
						   A5_SYSCLK_RATE, SND_SOC_CLOCK_IN);
	if (!ret)
		ret = snd_soc_component_set_sysclk(c, MADERA_CLK_DSPCLK, MADERA_CLK_SRC_FLL1,
						   A5_DSPCLK_RATE, SND_SOC_CLOCK_IN);
	if (!ret)
		ret = snd_soc_component_set_sysclk(c, MADERA_CLK_OUTCLK, MADERA_OUTCLK_ASYNCCLK,
						   0, SND_SOC_CLOCK_IN);
	if (!ret)
		ret = snd_soc_dai_set_sysclk(cd, MADERA_CLK_ASYNCCLK_1, 0, 0);
	if (ret)
		dev_err(s->dev, A5 "codec clock setup: %d\n", ret);
	return ret;
}

/* 4.9 star_uaif2_init(): AIF3 on SYSCLK */
static int a5_uaif2_init(struct snd_soc_pcm_runtime *rtd)
{
	return snd_soc_dai_set_sysclk(snd_soc_rtd_to_codec(rtd, 0), MADERA_CLK_SYSCLK_1, 0, 0);
}

/* ---- HPOUT2 cap and output gate ---------------------------------------- */

enum a5_rule { RULE_VOL, RULE_NONE_ONLY };

struct a5_wrap {
	const char *name;
	enum a5_rule rule;
	/*
	 * A6 r2: a DAPM widget kcontrol (the codec's mixer source muxes,
	 * MADERA_MIXER_WIDGETS() "<out> Input n"): it exists only once
	 * snd_soc_dapm_new_widgets() ran, which ASoC does after late_probe;
	 * a5_late_probe() creates the widgets itself before it wraps these.
	 * The others are component controls (cs47l92_snd_controls[]).
	 */
	bool dapm;
	unsigned int max;	/* RULE_VOL: control units (value - min) */
	struct snd_kcontrol *kctl;
	snd_kcontrol_put_t *orig_put;
};

#define WRAP_VOL(n, m)	{ .name = n, .rule = RULE_VOL, .max = m }
#define WRAP_NONE(n)	{ .name = n, .rule = RULE_NONE_ONLY, .dapm = true }
#define WRAP_MIX(o) \
	WRAP_NONE(o " Input 1"), WRAP_NONE(o " Input 2"), \
	WRAP_NONE(o " Input 3"), WRAP_NONE(o " Input 4")
#define WRAP_MIXVOL(o) \
	WRAP_VOL(o " Input 1 Volume", A5_MIX_VOL_CAP - 0x20), \
	WRAP_VOL(o " Input 2 Volume", A5_MIX_VOL_CAP - 0x20), \
	WRAP_VOL(o " Input 3 Volume", A5_MIX_VOL_CAP - 0x20), \
	WRAP_VOL(o " Input 4 Volume", A5_MIX_VOL_CAP - 0x20)

static struct a5_wrap a5_wraps[] = {
	WRAP_VOL("HPOUT2 Digital Volume", A5_HPOUT2_VOL_CAP),
	WRAP_MIXVOL("HPOUT2L"), WRAP_MIXVOL("HPOUT2R"),
	WRAP_MIX("HPOUT1L"), WRAP_MIX("HPOUT1R"),
	WRAP_MIX("HPOUT3L"), WRAP_MIX("HPOUT3R"),
	WRAP_MIX("SPKDAT1L"), WRAP_MIX("SPKDAT1R"),
};

static struct star_a5 *a5_card_drv;	/* for the put wrapper and the PRE/POST events */

static int a5_wrap_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct star_a5 *s = READ_ONCE(a5_card_drv);
	unsigned int i, j;

	for (i = 0; i < ARRAY_SIZE(a5_wraps); i++) {
		struct a5_wrap *w = &a5_wraps[i];

		if (w->kctl != k)
			continue;
		if (w->rule == RULE_VOL) {
			struct soc_mixer_control *mc = (void *)k->private_value;

			for (j = 0; j < (snd_soc_volsw_is_stereo(mc) ? 2 : 1); j++)
				if (u->value.integer.value[j] < 0 ||
				    u->value.integer.value[j] > w->max) {
					dev_warn_ratelimited(s->dev, A5 "%s %ld refused: above the A5 HPOUT2 cap\n",
							     w->name, u->value.integer.value[j]);
					return -EINVAL;
				}
		} else if (u->value.enumerated.item[0] != 0) {
			crownlte_a5_speaker_route_dropped(s->dev, w->name);
			return -EPERM;
		}
		return w->orig_put(k, u);
	}
	return -EINVAL;	/* not a wrapped control: cannot happen */
}

/*
 * A6: read a capped volume control back after the limit (its own get, i.e.
 * the regmap cache) and verify every channel is within [0, max]. 0, -EIO
 * (above the cap) or the get's error. The cache cannot show a write the
 * codec ignored: the hardware is checked at registration (A5_HW_EXACT).
 */
static int a5_limit_readback(struct star_a5 *s, struct snd_kcontrol *k, struct a5_wrap *w)
{
	struct soc_mixer_control *mc = (void *)k->private_value;
	struct snd_ctl_elem_value *v;
	unsigned int j, n = snd_soc_volsw_is_stereo(mc) ? 2 : 1;
	int ret;

	v = kzalloc(sizeof(*v), GFP_KERNEL);
	if (!v)
		return -ENOMEM;
	ret = k->get(k, v);
	for (j = 0; ret >= 0 && j < n; j++) {
		if (v->value.integer.value[j] < 0 || v->value.integer.value[j] > w->max) {
			dev_emerg(s->dev, A5 "%s: channel %u reads %ld after the limit, above the cap %u\n",
				  w->name, j, v->value.integer.value[j], w->max);
			ret = -EIO;
		}
	}
	kfree(v);
	return ret < 0 ? ret : 0;
}

/*
 * Wrap (and for RULE_VOL limit and read back) the entries of one phase:
 * @dapm false = the component controls, true = the DAPM mux kcontrols
 * (after snd_soc_dapm_new_widgets()). A missing name fails (-ENOENT): the
 * caller fails closed. tools/testing/crownlte/a6-names-check.py checks every
 * name against the cs47l92 tables at build time, with its phase.
 */
static int a5_wrap_controls(struct star_a5 *s, bool dapm)
{
	struct snd_soc_card *card = &s->card;
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(a5_wraps); i++) {
		struct a5_wrap *w = &a5_wraps[i];
		struct snd_kcontrol *k;

		if (w->dapm != dapm)
			continue;
		k = snd_soc_card_get_kcontrol(card, w->name);
		if (!k) {
			dev_err(s->dev, A5 "control \"%s\" not found: cap/gate missing\n", w->name);
			return -ENOENT;
		}
		if (w->rule == RULE_VOL) {
			/*
			 * ASoC's own limit (info + put), also clips the current
			 * value. A6: in 6.12 snd_soc_limit_volume() returns what
			 * snd_soc_clip_to_platform_max() returns, i.e. the
			 * control's put(): 1 when the clip changed the value (the
			 * boot value was above the cap, as the CS47L93 reset
			 * default 0x80 = 0 dB is). Only < 0 is a failure; the
			 * value is then read back and must be within the cap.
			 */
			ret = snd_soc_limit_volume(card, w->name, w->max);
			if (ret < 0) {
				dev_err(s->dev, A5 "%s: limit %u failed: %d\n", w->name, w->max,
					ret);
				return ret;
			}
			if (ret > 0)
				dev_info(s->dev, A5 "%s: boot value above the cap, clipped to %u\n",
					 w->name, w->max);
			ret = a5_limit_readback(s, k, w);
			if (ret) {
				dev_err(s->dev, A5 "%s: not within the cap %u after the limit: %d\n",
					w->name, w->max, ret);
				return ret;
			}
		}
		w->kctl = k;
		w->orig_put = k->put;
		k->put = a5_wrap_put;
	}
	return 0;
}

/* "HPOUT2L/R Impedance Volume" (4.9 machine control): capped, step 0 */
static int a5_imp_vol_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct star_a5 *s = snd_soc_card_get_drvdata(snd_kcontrol_chip(k));
	unsigned int reg = k->private_value;

	if (!s->codec)
		return -ENODEV;
	u->value.integer.value[0] = snd_soc_component_read(s->codec, reg) & MADERA_OUT_VOL_MASK;
	return 0;
}

static int a5_imp_vol_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct star_a5 *s = snd_soc_card_get_drvdata(snd_kcontrol_chip(k));
	unsigned int reg = k->private_value;
	long v = u->value.integer.value[0];
	unsigned int step = READ_ONCE(s->imp_step), val;

	if (!s->codec)
		return -ENODEV;
	if (v < 0 || v > A5_HPOUT2_VOL_CAP) {
		dev_warn_ratelimited(s->dev, A5 "%s %ld refused: above the A5 HPOUT2 cap\n",
				     k->id.name, v);
		return -EINVAL;
	}
	/* 4.9 madera_put_impedance_volsw(): value + impedance step; A5b: capped */
	val = v + step;
	if (val > A5_HPOUT2_VOL_CAP) {
		atomic_inc(&s->imp_clamped);
		dev_info_ratelimited(s->dev, A5 "%s %ld + impedance step %u = %#x: held at the cap %#x\n",
				     k->id.name, v, step, val, A5_HPOUT2_VOL_CAP);
		val = A5_HPOUT2_VOL_CAP;
	}
	return snd_soc_component_update_bits(s->codec, reg, MADERA_OUT_VOL_MASK, val);
}

/*
 * 4.9 star_madera.c imp_table (the crownlte DT has no "imp_table"): ohms
 * range -> step added to the "HPOUT2L/R Impedance Volume" value. The last
 * matching row wins, as 4.9 star_madera_hpdet_cb().
 */
static const struct {
	int min, max;
	unsigned int step;
} a5_imp_table[] = {
	{ 0, 13, 0 }, { 14, 25, 5 }, { 26, 42, 7 }, { 43, 100, 14 }, { 101, 200, 18 },
	{ 201, 450, 20 }, { 451, 1000, 20 }, { 1001, INT_MAX, 16 },
};

/* 4.9 madera_notify(): HPDET -> jack + impedance step, MICDET -> headset mic */
static int a5_madera_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	struct star_a5 *s = container_of(nb, struct star_a5, madera_nb);
	unsigned int i, step = 0;
	int meas;

	switch (event) {
	case MADERA_NOTIFY_HPDET: {
		const struct madera_hpdet_notify_data *d = data;

		meas = d->impedance_x100 / 100;
		for (i = 0; i < ARRAY_SIZE(a5_imp_table); i++)
			if (meas >= a5_imp_table[i].min && meas <= a5_imp_table[i].max)
				step = a5_imp_table[i].step;
		WRITE_ONCE(s->jack_det, meas != INT_MAX / 100);
		WRITE_ONCE(s->hp_imp_ohms, meas);
		WRITE_ONCE(s->imp_step, step);
		if (crownlte_loglimit(&star_a5_jack_ll))
			dev_info(s->dev, A5 "HPDET %d.%02u ohms: jack %s, impedance step %u (applied at the next Impedance Volume write, capped at %#x)\n",
			 meas, d->impedance_x100 % 100, meas != INT_MAX / 100 ? "in" : "out",
			 step, A5_HPOUT2_VOL_CAP);
		break;
	}
	case MADERA_NOTIFY_MICDET: {
		const struct madera_micdet_notify_data *d = data;

		WRITE_ONCE(s->ear_mic, d->present);
		WRITE_ONCE(s->mic_imp_ohms, d->impedance_x100 / 100);
		if (crownlte_loglimit(&star_a5_jack_ll))
			dev_info(s->dev, A5 "MICDET: headset mic %s (%u ohms)\n",
			 d->present ? "present" : "absent", d->impedance_x100 / 100);
		break;
	}
	default:
		break;
	}
	return NOTIFY_DONE;
}

static int a5_imp_vol_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = A5_HPOUT2_VOL_CAP;
	return 0;
}

static const struct snd_kcontrol_new a5_imp_controls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = "HPOUT2L Impedance Volume",
		.access = SNDRV_CTL_ELEM_ACCESS_READWRITE | SNDRV_CTL_ELEM_ACCESS_TLV_READ,
		.info = a5_imp_vol_info, .get = a5_imp_vol_get, .put = a5_imp_vol_put,
		.tlv.p = madera_digital_tlv, .private_value = MADERA_DAC_DIGITAL_VOLUME_2L,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = "HPOUT2R Impedance Volume",
		.access = SNDRV_CTL_ELEM_ACCESS_READWRITE | SNDRV_CTL_ELEM_ACCESS_TLV_READ,
		.info = a5_imp_vol_info, .get = a5_imp_vol_get, .put = a5_imp_vol_put,
		.tlv.p = madera_digital_tlv, .private_value = MADERA_DAC_DIGITAL_VOLUME_2R,
	},
};

/*
 * 4.9 cs47l92 controls the Lineage mixer_paths sets and mainline cs47l92
 * does not have (definitions as 4.9 sound/soc/codecs/cs47l92.c/madera.c):
 *  - "Output Rate 1" = "ASYNCCLK rate 1": the output path runs in the AIF1
 *    (ASYNCCLK) rate domain; madera_rate_put() refuses while in use.
 *  - "ASYNC Sample Rate 2" = 44.1kHz (the ASRC's second domain).
 *  - "HPOUT2 DRE Switch" / "HPOUT2 EDRE Switch" (DRE_ENABLE 0x440 bits 3:2,
 *    EDRE_ENABLE 0x448 bits 3:2; register defaults on): no gain, noise
 *    floor only. DRE under the DAPM lock as 4.9 madera_dre_put().
 */
#define A5_OUT_RATE_SHIFT	11	/* 4.9 MADERA_OUT_RATE_SHIFT, mask 0xf800 */
static const char * const a5_sample_rate_text[MADERA_SAMPLE_RATE_ENUM_SIZE] = {
	"12kHz", "24kHz", "48kHz", "96kHz", "192kHz", "384kHz",
	"11.025kHz", "22.05kHz", "44.1kHz", "88.2kHz", "176.4kHz", "352.8kHz",
	"4kHz", "8kHz", "16kHz", "32kHz",
};
static const unsigned int a5_sample_rate_val[MADERA_SAMPLE_RATE_ENUM_SIZE] = {
	0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
	0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e,
	0x10, 0x11, 0x12, 0x13,
};
static const struct soc_enum a5_async_rate2 =
	SOC_VALUE_ENUM_SINGLE(MADERA_ASYNC_SAMPLE_RATE_2, MADERA_ASYNC_SAMPLE_RATE_2_SHIFT, 0x1f,
			      MADERA_SAMPLE_RATE_ENUM_SIZE, a5_sample_rate_text,
			      a5_sample_rate_val);
static const struct soc_enum a5_output_rate =
	SOC_VALUE_ENUM_SINGLE(MADERA_OUTPUT_RATE_1, A5_OUT_RATE_SHIFT, 0x1f,
			      MADERA_RATE_ENUM_SIZE, madera_rate_text, madera_rate_val);

static int a5_dre_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct snd_soc_component *c = snd_soc_kcontrol_component(k);
	struct snd_soc_dapm_context *dapm = snd_soc_component_get_dapm(c);
	int ret;

	snd_soc_dapm_mutex_lock(dapm);
	ret = snd_soc_put_volsw(k, u);
	snd_soc_dapm_mutex_unlock(dapm);
	return ret;
}

static const struct snd_kcontrol_new a5_codec_controls[] = {
	SOC_ENUM("ASYNC Sample Rate 2", a5_async_rate2),
	MADERA_RATE_ENUM("Output Rate 1", a5_output_rate),
	SOC_DOUBLE_EXT("HPOUT2 DRE Switch", MADERA_DRE_ENABLE, 2, 3, 1, 0,
		       snd_soc_get_volsw, a5_dre_put),
	SOC_DOUBLE("HPOUT2 EDRE Switch", MADERA_EDRE_ENABLE, 3, 2, 1, 0),
};

static const unsigned int a5_mix_base[] = {
	MADERA_OUT2LMIX_INPUT_1_SOURCE, MADERA_OUT2RMIX_INPUT_1_SOURCE,
};
static const unsigned int a5_gated_mix_base[] = {
	MADERA_OUT1LMIX_INPUT_1_SOURCE, MADERA_OUT1RMIX_INPUT_1_SOURCE,
	MADERA_OUT3LMIX_INPUT_1_SOURCE, MADERA_OUT3RMIX_INPUT_1_SOURCE,
	MADERA_OUT5LMIX_INPUT_1_SOURCE, MADERA_OUT5RMIX_INPUT_1_SOURCE,
};

/*
 * How a capped field is checked (A6 r1, Sol A6 R1-S1). The madera regmap
 * caches these registers and updates the cache before the SPI write, so a
 * cached read (regmap_read(), a control's get()) cannot see a write the
 * codec ignored: the hardware is read with the cache bypassed for that.
 *  A5_CHK_CACHE  cached value within the limit (counted in *bad)
 *  A5_CHK_FIX    as CACHE; a value above is written down and read back
 *  A5_HW_EXACT   the hardware field (cache bypassed) equals the cached one
 *                and is within the limit: only where nothing can write
 *                concurrently (card registration, before snd_card_register()
 *                creates any device node and before DAPM runs)
 *  A5_HW_LIMIT   the hardware field is within the limit: safe next to
 *                concurrent writers, which are all held to the limits
 * regmap_read_bypassed() reads under the regmap lock, so it never races a
 * cached write, and it does not touch the global bypass flag. It also lifts
 * cache-only for that read, so the hardware modes run only while the card
 * holds the codec powered and it is not quarantined (a5_check_codec()).
 */
enum a5_chk { A5_CHK_CACHE, A5_CHK_FIX, A5_HW_EXACT, A5_HW_LIMIT };

/*
 * One field (mask/shift) of one register against @limit. 0 = within the
 * limit (now), -errno = I/O error, a value still above the limit, or (HW
 * modes) the hardware above the limit / not equal to the cache.
 */
static int a5_cap_field(struct star_a5 *s, struct regmap *rm, unsigned int reg,
			unsigned int mask, unsigned int shift, unsigned int limit,
			enum a5_chk mode, int *bad)
{
	unsigned int v, hw;
	int ret;

	ret = regmap_read(rm, reg, &v);
	if (ret)
		return ret;
	if (mode == A5_HW_EXACT || mode == A5_HW_LIMIT) {
		ret = regmap_read_bypassed(rm, reg, &hw);
		if (ret) {
			dev_emerg(s->dev, A5 "R%#x: hardware read (cache bypassed) failed: %d\n",
				  reg, ret);
			return ret;
		}
		if (((hw & mask) >> shift) > limit) {
			(*bad)++;
			dev_emerg(s->dev, A5 "R%#x: hardware %#x above the limit %#x (cache %#x)\n",
				  reg, (hw & mask) >> shift, limit, (v & mask) >> shift);
			return -EIO;
		}
		if (mode == A5_HW_EXACT && (hw & mask) != (v & mask)) {
			dev_emerg(s->dev, A5 "R%#x: hardware %#x differs from the cache %#x (a write the codec did not take)\n",
				  reg, (hw & mask) >> shift, (v & mask) >> shift);
			return -EIO;
		}
		return 0;
	}
	if (((v & mask) >> shift) <= limit)
		return 0;
	(*bad)++;
	if (mode != A5_CHK_FIX)
		return 0;
	ret = regmap_update_bits(rm, reg, mask, limit << shift);
	if (ret)
		return ret;
	ret = regmap_read(rm, reg, &v);
	if (ret)
		return ret;
	return ((v & mask) >> shift) <= limit ? 0 : -EIO;
}

/*
 * Every register behind the cap and the output gate: HPOUT2 DAC volumes,
 * HPOUT2 mixer input volumes, the HPOUT1/HPOUT3/SPKDAT1 mixer sources and
 * the non-HPOUT2 output enables, in @mode (above). *bad = fields found
 * above the limit (or routed / enabled). Returns 0, or the first error.
 * The hardware modes need the codec held and not quarantined (-EBUSY).
 */
static int a5_check_codec(struct star_a5 *s, enum a5_chk mode, int *bad)
{
	struct regmap *rm = s->codec ? s->codec->regmap : NULL;
	unsigned int i, j, reg;
	int ret;

	*bad = 0;
	if (!rm)
		return -ENODEV;
	if ((mode == A5_HW_EXACT || mode == A5_HW_LIMIT) &&
	    (!s->madera_held || READ_ONCE(s->blocked)))
		return -EBUSY;
	for (reg = MADERA_DAC_DIGITAL_VOLUME_2L; reg <= MADERA_DAC_DIGITAL_VOLUME_2R; reg += 4) {
		ret = a5_cap_field(s, rm, reg, MADERA_OUT_VOL_MASK, 0, A5_HPOUT2_VOL_CAP, mode,
				   bad);
		if (ret)
			return ret;
	}
	for (i = 0; i < ARRAY_SIZE(a5_mix_base); i++)
		for (j = 0; j < 4; j++) {
			ret = a5_cap_field(s, rm, a5_mix_base[i] + 2 * j + 1,	/* INPUT_n_VOLUME */
					   MADERA_MIXER_VOL_MASK, MADERA_MIXER_VOL_SHIFT,
					   A5_MIX_VOL_CAP, mode, bad);
			if (ret)
				return ret;
		}
	for (i = 0; i < ARRAY_SIZE(a5_gated_mix_base); i++)
		for (j = 0; j < 4; j++) {
			ret = a5_cap_field(s, rm, a5_gated_mix_base[i] + 2 * j,	/* INPUT_n_SOURCE */
					   0xff, 0, 0, mode, bad);
			if (ret)
				return ret;
		}
	return a5_cap_field(s, rm, MADERA_OUTPUT_ENABLES_1, A5_OTHER_OUT_ENA, 0, 0, mode, bad);
}

/*
 * Quarantine of the codec before its rail goes (Sol R3 A5 S1): nothing may
 * reach the unpowered CS47L93 over SPI afterwards. Every bus path of the
 * madera MFD goes through its two regmaps (16-bit: core, codec, FLLs,
 * pinctrl, MICVDD regulator, the regmap-irq chip; 32-bit: the DSP, cs_dsp /
 * wm_adsp firmware download and coefficient controls); both go cache-only,
 * which completes the operation in flight (map lock) and turns every later
 * write into a cache update and every volatile read into -EBUSY. Async
 * paths (audit in audio-a5.md section 6):
 *  - the madera host IRQ (regmap-irq thread, DSP IRQ, bus error IRQ):
 *    disabled without waiting (disable_irq_nosync(): a handler in flight
 *    can only reach the regmaps, which are cache-only from here on; waiting
 *    here could deadlock under the DAPM lock);
 *  - wm_adsp boot work (firmware download, queued by the DSP PRE_PMU):
 *    cancelled and waited for (it never takes the DAPM lock: wm_adsp_event()
 *    flushes it under that lock);
 *  - arizona-micsupp CP check work: takes the DAPM lock, so it is not
 *    waited for here; its regmap access is cache-only;
 *  - madera runtime PM: the card holds a reference (no callback runs; a
 *    resume would fail at the closed DCVDD rail before any SPI);
 *  - DAPM power changes, FLL lock polls, control writes: regmap only;
 *  - extcon-madera (A5b): madera_extcon_quarantine() first: a later probe
 *    refuses, every IRQ handler and detection work returns before any
 *    access, the pending works are cancelled (not waited for: they take
 *    the DAPM lock); one already past the check reaches cache-only regmaps.
 */
static void a5_quarantine_codec(struct star_a5 *s)
{
	struct madera *madera = s->codec ? dev_get_drvdata(s->codec->dev->parent) : NULL;
	struct madera_priv *priv = s->codec ? snd_soc_component_get_drvdata(s->codec) : NULL;

	if (!madera)
		return;
	/* A5b: no detection handler or work starts an access from here on */
	madera_extcon_quarantine(madera);
	if (madera->irq > 0)
		disable_irq_nosync(madera->irq);
	regcache_cache_only(madera->regmap, true);
	if (madera->regmap_32bit)
		regcache_cache_only(madera->regmap_32bit, true);
	if (priv)
		cancel_work_sync(&priv->adsp[0].boot_work);	/* CS47L92/93: one DSP */
	dev_emerg(s->dev, A5 "codec quarantined: accessory detection stopped, IRQ off, 16/32-bit regmaps cache-only, DSP boot work drained\n");
}

/*
 * The cap or the output gate cannot be verified (int10 r1: or the ABOX
 * service did not come back after a system resume): fail closed, without
 * ending the boot for a recoverable audio failure (Sol R2 A5 S1). Best
 * effort first (HPOUT2 muted, every codec output enable off), then the
 * codec quarantine (no SPI to the codec any more, Sol R3 A5 S1), then the
 * A3 codec power cut: the codec rail is closed for the rest of the boot
 * (every later LDO34 on refused) and LDO34 is switched off with the bounded,
 * verified off. Audio stays blocked for the boot: every open, prepare and
 * compressed open on the card is refused and counted (a5_blocked()). Only
 * if the LDO34 off cannot be confirmed (the A3 unsafe latch) does the boot
 * end (A3 end-trial path), as in A3/A4a.
 */
static void a5_fail_closed(struct star_a5 *s, const char *why)
{
	struct regmap *rm = s->codec ? s->codec->regmap : NULL;
	int ret;

	if (xchg(&s->blocked, true))
		return;
	/* int10 r2: opens waiting for the ABOX fail now instead of at their bound */
	crownlte_abox_a5_quarantine();
	dev_emerg(s->dev, A5 "%s: fail closed: muting, codec power cut, audio blocked for this boot\n",
		  why);
	if (rm) {
		regmap_update_bits(rm, MADERA_DAC_DIGITAL_VOLUME_2L, MADERA_OUT2L_MUTE,
				   MADERA_OUT2L_MUTE);
		regmap_update_bits(rm, MADERA_DAC_DIGITAL_VOLUME_2R, MADERA_OUT2L_MUTE,
				   MADERA_OUT2L_MUTE);
		regmap_update_bits(rm, MADERA_OUTPUT_ENABLES_1, A5_HP_ENA | A5_OTHER_OUT_ENA, 0);
	}
	a5_quarantine_codec(s);
	ret = exynos9810_audio_a3_codec_force_off();
	if (ret) {
		dev_emerg(s->dev, A5 "codec power cut NOT confirmed (%d): the LDO34 rail is unsafe, ending the boot\n",
			  ret);
		exynos9810_audio_a3_end_trial("audio A5: codec rail off not confirmed");
		return;
	}
	dev_emerg(s->dev, A5 "codec power cut confirmed (LDO34 off, rail closed): audio stays off for this boot, every open/prepare is refused\n");
}

/*
 * Every open (startup) and prepare on the card, front ends, both codec links
 * and the other back ends: refused once the card failed closed. One log
 * line, then only the counter.
 */
static int a5_blocked(struct star_a5 *s, struct snd_soc_pcm_runtime *rtd, const char *op)
{
	int n;

	if (!READ_ONCE(s->blocked))
		return 0;
	n = atomic_inc_return(&s->blocked_refusals);
	if (n == 1)
		dev_err(s->dev, A5 "audio blocked for this boot (HPOUT2 cap / output gate failure): %s %s refused; further refusals only counted (blocked_refusals)\n",
			rtd->dai_link->name, op);
	return -EIO;
}

static int a5_link_startup(struct snd_pcm_substream *ss)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(ss);

	return a5_blocked(snd_soc_card_get_drvdata(rtd->card), rtd, "open");
}

static int a5_link_prepare(struct snd_pcm_substream *ss)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(ss);

	return a5_blocked(snd_soc_card_get_drvdata(rtd->card), rtd, "prepare");
}

/* every link that has no other ops (front ends, UAIF1/3, DSIF, SIFS, trace) */
static const struct snd_soc_ops a5_link_ops = {
	.startup = a5_link_startup,
	.prepare = a5_link_prepare,
};

/*
 * The compressed links (RDMA5 offload, 24 CPU-DSP trace) open through
 * snd_soc_link_compr_startup() / _set_params(), i.e. .compr_ops, not .ops
 * (Sol R3 A5 S2).
 */
static int a5_compr_startup(struct snd_compr_stream *cs)
{
	struct snd_soc_pcm_runtime *rtd = cs->private_data;

	return a5_blocked(snd_soc_card_get_drvdata(rtd->card), rtd, "compressed open");
}

static int a5_compr_set_params(struct snd_compr_stream *cs)
{
	struct snd_soc_pcm_runtime *rtd = cs->private_data;

	return a5_blocked(snd_soc_card_get_drvdata(rtd->card), rtd, "compressed set_params");
}

static const struct snd_soc_compr_ops a5_link_compr_ops = {
	.startup = a5_compr_startup,
	.set_params = a5_compr_set_params,
};

/*
 * For abox-a5.c: soc_compr_open_fe() calls the component .open before the
 * link compr_ops, so the RDMA5 offload open checks the block here (Sol R4
 * A5 S1). Same accounting as every other refused open.
 */
int crownlte_a5_card_blocked(struct snd_soc_pcm_runtime *rtd, const char *op)
{
	if (!rtd || !rtd->card || rtd->card->dev->driver != &star_a5_driver.driver)
		return 0;
	return a5_blocked(snd_soc_card_get_drvdata(rtd->card), rtd, op);
}
EXPORT_SYMBOL_GPL(crownlte_a5_card_blocked);

/*
 * Before every UAIF0 stream (prepare) and before each HPOUT2 output powers
 * up (the guard supplies): anything above the cap is written back and
 * counted; if that cannot be verified the codec is cut (a5_fail_closed())
 * and the caller gets an error.
 */
static int a5_enforce(struct star_a5 *s, const char *when)
{
	int bad, ret;

	if (READ_ONCE(s->blocked))
		return -EIO;
	ret = a5_check_codec(s, A5_CHK_FIX, &bad);
	if (bad) {
		atomic_add(bad, &s->cap_clamped);
		dev_err(s->dev, A5 "%s: %d codec field(s) above the HPOUT2 cap, routed to a gated output or enabled there: %s\n",
			when, bad, ret ? "NOT brought back" : "written back and verified");
	}
	if (ret) {
		dev_err(s->dev, A5 "%s: cap check failed: %d\n", when, ret);
		a5_fail_closed(s, when);
		return ret;
	}
	return 0;
}

/*
 * HPOUT2 guards (Sol R1 A5 S2): card supplies of the codec's OUT2L/OUT2R
 * PGAs. DAPM powers supplies before PGAs in every power-up sequence, also
 * one driven by a control change, so the cap is verified before the codec
 * writes the HPOUT2 enable bit. DAPM only logs an event error, so a failed
 * verification cuts the codec (a5_enforce() -> a5_fail_closed()).
 */
static int a5_hpout2_guard_event(struct snd_soc_dapm_widget *w, struct snd_kcontrol *k,
				 int event)
{
	struct star_a5 *s = snd_soc_card_get_drvdata(w->dapm->card);

	return a5_enforce(s, w->name);
}

/*
 * Output gate supply of OUT1L/R, OUT3L/R, OUT5L/R: these outputs only power
 * up if a route reached them past the mixer gate. Fail closed before their
 * enable bit is written.
 */
static int a5_gate_event(struct snd_soc_dapm_widget *w, struct snd_kcontrol *k, int event)
{
	struct star_a5 *s = snd_soc_card_get_drvdata(w->dapm->card);

	crownlte_a5_speaker_route_dropped(s->dev, "codec output other than HPOUT2 powering up");
	atomic_inc(&s->out_cleared);
	a5_fail_closed(s, "a gated codec output (HPOUT1/HPOUT3/SPKDAT1) powering up");
	return -EPERM;
}

/* after the headphone endpoint is on: a last look (also counts) */
static int a5_hp_event(struct snd_soc_dapm_widget *w, struct snd_kcontrol *k, int event)
{
	struct star_a5 *s = snd_soc_card_get_drvdata(w->dapm->card);

	return a5_enforce(s, event == SND_SOC_DAPM_POST_PMU ? "headphone on" : "headphone off");
}

/* ---- card ------------------------------------------------------------- */

static const struct snd_soc_dapm_widget a5_widgets[] = {
	SND_SOC_DAPM_OUTPUT("VOUTPUT"),
	SND_SOC_DAPM_INPUT("VINPUT1"),
	SND_SOC_DAPM_INPUT("VINPUT2"),
	SND_SOC_DAPM_OUTPUT("VOUTPUTCALL"),
	SND_SOC_DAPM_INPUT("VINPUTCALL"),
	SND_SOC_DAPM_MIC("DMIC1", NULL),
	SND_SOC_DAPM_MIC("DMIC2", NULL),
	SND_SOC_DAPM_MIC("DMIC3", NULL),
	SND_SOC_DAPM_MIC("DMIC4", NULL),
	SND_SOC_DAPM_MIC("HEADSETMIC", NULL),
	SND_SOC_DAPM_MIC("FM", NULL),
	SND_SOC_DAPM_HP("HEADPHONE", a5_hp_event),
	SND_SOC_DAPM_SUPPLY("A5 HPOUT2L Guard", SND_SOC_NOPM, 0, 0, a5_hpout2_guard_event,
			    SND_SOC_DAPM_PRE_PMU),
	SND_SOC_DAPM_SUPPLY("A5 HPOUT2R Guard", SND_SOC_NOPM, 0, 0, a5_hpout2_guard_event,
			    SND_SOC_DAPM_PRE_PMU),
	SND_SOC_DAPM_SUPPLY("A5 Output Gate", SND_SOC_NOPM, 0, 0, a5_gate_event,
			    SND_SOC_DAPM_PRE_PMU),
	SND_SOC_DAPM_MIC("BLUETOOTH MIC", NULL),
	SND_SOC_DAPM_SPK("BLUETOOTH SPK", NULL),
};

static const struct snd_kcontrol_new a5_card_controls[] = {
	SOC_DAPM_PIN_SWITCH("DMIC1"),
	SOC_DAPM_PIN_SWITCH("DMIC2"),
	SOC_DAPM_PIN_SWITCH("DMIC3"),
	SOC_DAPM_PIN_SWITCH("DMIC4"),
	SOC_DAPM_PIN_SWITCH("FM"),
};

/*
 * The 4.9 samsung,routing list with the mainline CS47L93 pin names (IN1BL
 * -> IN1BLN/IN1BLP, IN2AL -> IN2ALN/IN2ALP; IN3/IN4 are DMIC inputs, the
 * route ends at their PGAs). Left out: RECEIVER <- HPOUT3L/R (never route
 * HPOUT3), SPEAKER <- "HiFi Playback" (no amp codec), VTS (not ported).
 */
static const struct snd_soc_dapm_route a5_routes[] = {
	{ "HEADSETMIC", NULL, "MICBIAS2A" },
	{ "IN1BLN", NULL, "HEADSETMIC" },
	{ "IN1BLP", NULL, "HEADSETMIC" },
	{ "DMIC1", NULL, "MICBIAS1A" },
	{ "IN3L", NULL, "DMIC1" },
	{ "DMIC2", NULL, "MICBIAS1B" },
	{ "IN2ALN", NULL, "DMIC2" },
	{ "IN2ALP", NULL, "DMIC2" },
	{ "DMIC3", NULL, "MICBIAS1C" },
	{ "IN3R", NULL, "DMIC3" },
	{ "DMIC4", NULL, "MICBIAS1B" },
	{ "IN4L", NULL, "DMIC4" },
	{ "IN2BL", NULL, "FM" },
	{ "IN2BR", NULL, "FM" },
	{ "HEADPHONE", NULL, "HPOUT2L" },
	{ "HEADPHONE", NULL, "HPOUT2R" },
	/* guards in front of the codec output PGAs (Sol R1 A5 S2) */
	{ "OUT2L", NULL, "A5 HPOUT2L Guard" },
	{ "OUT2R", NULL, "A5 HPOUT2R Guard" },
	{ "OUT1L", NULL, "A5 Output Gate" },
	{ "OUT1R", NULL, "A5 Output Gate" },
	{ "OUT3L", NULL, "A5 Output Gate" },
	{ "OUT3R", NULL, "A5 Output Gate" },
	{ "OUT5L", NULL, "A5 Output Gate" },
	{ "OUT5R", NULL, "A5 Output Gate" },
	{ "BLUETOOTH SPK", NULL, "ABOX UAIF3 Playback" },
	{ "ABOX UAIF3 Capture", NULL, "BLUETOOTH MIC" },
	{ "VOUTPUT", NULL, "ABOX UAIF0 Playback" },
	{ "ABOX UAIF1 Capture", NULL, "VINPUT1" },
	{ "VOUTPUTCALL", NULL, "ABOX UAIF2 Playback" },
	{ "ABOX UAIF2 Capture", NULL, "VINPUTCALL" },
};

/*
 * extcon-madera re-enables HPOUT2 after its clamp (jack inserted and
 * measured) outside DAPM: the cap is verified first, under the DAPM lock as
 * the guard supplies (a failure cuts the codec, a5_enforce()).
 */
static int a5_out_restore_check(struct madera *madera)
{
	struct star_a5 *s = READ_ONCE(a5_card_drv);

	if (!s || !s->codec)
		return -ENODEV;
	if (READ_ONCE(s->shutting_down))
		return -ESHUTDOWN;	/* Sol R1 A5b S4: HPOUT2 stays off */
	return a5_enforce(s, "headphone output restored after the jack clamp");
}

/*
 * 4.9 madera_configure_micbias() with the crownlte DT (mainline madera has
 * no micbias regulators): MICBIAS1 1.8 V (DMICs), MICBIAS2 2.8 V soft start
 * (headset mic), no bypass, no external cap (4.9 read "wlf,ext-cap", the DT
 * has "cirrus,ext-cap": 0), active discharge on 1A/1B/1C and 2A (register
 * defaults already). Before any micbias is enabled (card registration, no
 * stream, extcon not started); each write read back.
 */
static const struct {
	unsigned int reg, mask, val;
} a5_micbias[] = {
	{ MADERA_MIC_BIAS_CTRL_1, 0x81ea, 0x0060 },	/* LVL 3, EXT_CAP/BYPASS/RATE 0 */
	{ MADERA_MIC_BIAS_CTRL_2, 0x81ea, 0x01a8 },	/* LVL 0xd, RATE */
	{ MADERA_MIC_BIAS_CTRL_5, 0x0222, 0x0222 },	/* MICB1A/1B/1C DISCH */
	{ MADERA_MIC_BIAS_CTRL_6, 0x0002, 0x0002 },	/* MICB2A DISCH */
};

static int a5_micbias_config(struct star_a5 *s)
{
	struct regmap *rm = s->codec->regmap;
	unsigned int i, v;
	int ret;

	for (i = 0; i < 2; i++) {
		ret = regmap_read(rm, a5_micbias[i].reg, &v);
		if (ret)
			return ret;
		if (v & MADERA_MICB1_ENA) {
			dev_err(s->dev, A5 "MICBIAS%u already enabled (%#x): not reconfigured\n",
				i + 1, v);
			return -EBUSY;
		}
	}
	for (i = 0; i < ARRAY_SIZE(a5_micbias); i++) {
		ret = regmap_update_bits(rm, a5_micbias[i].reg, a5_micbias[i].mask,
					 a5_micbias[i].val);
		if (!ret)
			ret = regmap_read(rm, a5_micbias[i].reg, &v);
		if (!ret && (v & a5_micbias[i].mask) != a5_micbias[i].val)
			ret = -EIO;
		if (ret) {
			dev_err(s->dev, A5 "MICBIAS register %#x not set (%d, %#x)\n",
				a5_micbias[i].reg, ret, v);
			return ret;
		}
	}
	dev_info(s->dev, A5 "MICBIAS1 1.8 V, MICBIAS2 2.8 V soft start, no bypass (4.9 values)\n");
	return 0;
}

/*
 * ---- the 4.9 input mux controls (A6 r2) ----------------------------------
 * The HAL (4.9 mixer_paths) sets "IN1L Mux", "IN2L Mux", "IN2R Mux" (A/B).
 * Mainline cs47l92 has no such controls: each 4.9 mux is a DAPM mux "INnX
 * Analog Mux" (A/B), and the input mode (Analog/Digital, the IN_MODE bit of
 * the input pair) is the mode muxes "INnL Mode" and "INnR Mode". Both use
 * the same template (&madera_inmode[n-1]), so ASoC shares one control named
 * after the template: "IN1 Mode", "IN2 Mode" (A6 r3, Sol A6 R3-S1; 6.12
 * dapm_create_or_share_kcontrol()). That matches the hardware and 4.9: one
 * IN_MODE bit per input pair, and 4.9 madera_inmux_put() (CS47L92/93) wrote
 * it from the left mux only (digital on A when that side is a digital mic,
 * cirrus,inmode 2; analogue on B), the right mux only its source. These
 * card controls do the same through the DAPM controls' own put(), so DAPM's
 * routing (and the micbias it powers) follows the hardware.
 */
struct a5_inmux_alias {
	const char *name, *mux, *mode;	/* 4.9 name, mainline mux, mainline mode */
	int in;				/* index into pdata.codec.inmode */
	struct snd_kcontrol *kmux, *kmode;	/* set at registration */
};

static struct a5_inmux_alias a5_inmux_aliases[] = {
	{ "IN1L Mux", "IN1L Analog Mux", "IN1 Mode", 0 },
	{ "IN1R Mux", "IN1R Analog Mux", NULL, 0 },
	{ "IN2L Mux", "IN2L Analog Mux", "IN2 Mode", 1 },
	{ "IN2R Mux", "IN2R Analog Mux", NULL, 1 },
};

static const char * const a5_ab_texts[] = { "A", "B" };

static int a5_inmux_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, ARRAY_SIZE(a5_ab_texts), a5_ab_texts);
}

static int a5_inmux_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct a5_inmux_alias *al = &a5_inmux_aliases[k->private_value];

	if (!al->kmux)
		return -ENODEV;
	return al->kmux->get(al->kmux, u);	/* same items: A, B */
}

static int a5_inmux_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct star_a5 *s = snd_soc_card_get_drvdata(snd_kcontrol_chip(k));
	struct a5_inmux_alias *al = &a5_inmux_aliases[k->private_value];
	unsigned int mux = u->value.enumerated.item[0];
	struct madera *m = s->madera ? dev_get_drvdata(s->madera) : NULL;
	struct snd_ctl_elem_value *v;
	int ret, changed = 0;

	if (mux >= ARRAY_SIZE(a5_ab_texts))
		return -EINVAL;
	if (!al->kmux || !m)
		return -ENODEV;
	v = kzalloc(sizeof(*v), GFP_KERNEL);
	if (!v)
		return -ENOMEM;
	if (al->kmode) {
		/* madera_dmode_texts: 0 Analog, 1 Digital */
		v->value.enumerated.item[0] =
			!mux && m->pdata.codec.inmode[al->in][0] == MADERA_INMODE_DMIC;
		ret = al->kmode->put(al->kmode, v);
		if (ret < 0)
			goto out;
		changed |= ret > 0;
	}
	memset(v, 0, sizeof(*v));
	v->value.enumerated.item[0] = mux;
	ret = al->kmux->put(al->kmux, v);
	if (ret < 0)
		goto out;
	changed |= ret > 0;
	ret = changed;
out:
	kfree(v);
	return ret;
}

#define A5_INMUX(i) { .iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = NULL, \
	.info = a5_inmux_info, .get = a5_inmux_get, .put = a5_inmux_put, .private_value = i }

/* after snd_soc_dapm_new_widgets(): the mainline controls exist now */
static void a5_add_inmux_aliases(struct star_a5 *s)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(a5_inmux_aliases); i++) {
		struct a5_inmux_alias *al = &a5_inmux_aliases[i];
		struct snd_kcontrol_new kc = A5_INMUX(i);
		int ret;

		al->kmux = snd_soc_card_get_kcontrol(&s->card, al->mux);
		al->kmode = al->mode ? snd_soc_card_get_kcontrol(&s->card, al->mode) : NULL;
		if (!al->kmux || (al->mode && !al->kmode)) {
			dev_err(s->dev, A5 "\"%s\": \"%s\"/\"%s\" not found, not added\n", al->name,
				al->mux, al->mode ? al->mode : "-");
			al->kmux = al->kmode = NULL;
			continue;
		}
		kc.name = al->name;
		ret = snd_soc_add_card_controls(&s->card, &kc, 1);
		if (ret) {
			dev_err(s->dev, A5 "\"%s\" not added: %d\n", al->name, ret);
			al->kmux = al->kmode = NULL;
		}
	}
}

static int a5_late_probe(struct snd_soc_card *card)
{
	struct star_a5 *s = snd_soc_card_get_drvdata(card);
	int ret, bad, bad2, hwbad;

	if (!s->codec)
		return -ENODEV;
	/* one LDO34 on for the rest of the boot (A3 budget), not one per stream */
	s->madera = s->codec->dev->parent;
	ret = pm_runtime_resume_and_get(s->madera);
	if (ret) {
		/*
		 * integration-10: -EBUSY (LDO34 on-request backoff, nothing sent)
		 * and -EAGAIN (a transient ACPM failure, rail confirmed off) are
		 * retried by a5_register(); every other error keeps failing.
		 */
		s->resume_err = ret;
		dev_err(s->dev, A5 "codec runtime resume failed: %d\n", ret);
		return ret;
	}
	s->madera_held = true;
	ret = snd_soc_add_card_controls(card, a5_imp_controls, ARRAY_SIZE(a5_imp_controls));
	if (ret)
		return ret;
	ret = snd_soc_add_component_controls(s->codec, a5_codec_controls,
					     ARRAY_SIZE(a5_codec_controls));
	if (ret)
		return ret;
	WRITE_ONCE(a5_card_drv, s);
	/*
	 * A6: the cap is limited and read back (a5_wrap_controls()), then
	 * every capped register is checked, brought down and verified
	 * (a5_check_codec()). A real failure (an I/O error, a value still
	 * above the cap, a capped control missing) fails closed as during
	 * use: codec quarantined, its rail cut, audio blocked for the boot,
	 * and the card is not registered.
	 *
	 * A6 r2: in two phases. The capped volumes are component controls
	 * and exist now; they are limited and verified (cache and hardware)
	 * before any DAPM pass. The output gate wraps the codec's mixer
	 * source muxes, DAPM kcontrols that ASoC only creates after
	 * late_probe (snd_soc_bind_card(): late_probe, then
	 * snd_soc_dapm_new_widgets()): they are created here, then wrapped,
	 * then everything is checked again, all before snd_card_register().
	 */
	ret = a5_wrap_controls(s, false);
	if (ret) {
		a5_fail_closed(s, "card registration: volume limit");
		return ret < 0 ? ret : -EIO;
	}
	/* the codec default is 0 dB: bring every register below the cap now */
	ret = a5_check_codec(s, A5_CHK_FIX, &bad);
	if (ret) {
		dev_err(s->dev, A5 "HPOUT2 cap not verified at registration (%d): card refused\n",
			ret);
		a5_fail_closed(s, "card registration: register check");
		return ret;
	}
	/*
	 * A6 r1 (Sol A6 R1-S1): the hardware itself, cache bypassed: every
	 * capped field equals the cache and is within the limit. No device
	 * node and no DAPM yet, so nothing writes these registers now.
	 */
	ret = a5_check_codec(s, A5_HW_EXACT, &hwbad);
	if (ret) {
		dev_err(s->dev, A5 "HPOUT2 cap not verified in the codec hardware at registration (%d): card refused\n",
			ret);
		a5_fail_closed(s, "card registration: hardware check");
		return ret;
	}
	/*
	 * A6 r2: the DAPM widgets and their kcontrols now (ASoC's own call
	 * after late_probe then finds them created: w->new). Its power pass
	 * runs with every capped register verified; nothing is streaming.
	 */
	ret = snd_soc_dapm_new_widgets(card);
	if (ret) {
		dev_err(s->dev, A5 "DAPM widgets: %d\n", ret);
		a5_fail_closed(s, "card registration: DAPM widgets");
		return ret;
	}
	ret = a5_wrap_controls(s, true);
	if (ret) {
		a5_fail_closed(s, "card registration: output gate");
		return ret < 0 ? ret : -EIO;
	}
	ret = a5_check_codec(s, A5_CHK_FIX, &bad2);
	if (!ret)
		ret = a5_check_codec(s, A5_HW_EXACT, &hwbad);
	if (ret) {
		dev_err(s->dev, A5 "cap / output gate not verified after the DAPM widgets (%d): card refused\n",
			ret);
		a5_fail_closed(s, "card registration: check after the DAPM widgets");
		return ret;
	}
	bad += bad2;
	dev_info(s->dev, A5 "HPOUT2 cap %#x (-40 dB) and mixer input cap 0 dB in place and verified in cache and hardware (%d field(s) brought down), HPOUT1/HPOUT3/SPKDAT1 gated\n",
		 A5_HPOUT2_VOL_CAP, bad);
	/* A6 r2: the 4.9 input mux names the HAL sets (not a safety item) */
	a5_add_inmux_aliases(s);
	/* not a safety item: a failure is reported by the self-test */
	s->micbias_err = a5_micbias_config(s);
	/* A5b: before extcon-madera can probe (it waits for card->instantiated) */
	s->mfd = dev_get_drvdata(s->madera);
	s->mfd->out_restore_check = a5_out_restore_check;
	if (!s->nb_registered) {
		s->madera_nb.notifier_call = a5_madera_notify;
		ret = blocking_notifier_chain_register(&s->mfd->notifier, &s->madera_nb);
		if (ret)
			return ret;
		s->nb_registered = true;
	}
	return 0;
}

static int a5_card_remove(struct snd_soc_card *card)
{
	struct star_a5 *s = snd_soc_card_get_drvdata(card);
	unsigned int i;

	/*
	 * madera-a (Sol R1 F1): the resume check reads the codec's regmap
	 * (a5_deep_irq_line()) and can fail the card closed. A madera unbind
	 * reaches here from mfd_remove_devices() and frees the regmaps and
	 * the struct madera only after it returns: drain the check first.
	 * It is not queued again: a5_pm_resume() needs an instantiated card,
	 * ASoC clears that before this callback (snd_soc_unbind_card()), and
	 * an unbind (sysfs, module removal) does not overlap a system resume
	 * (its task is frozen or the freeze waits for it).
	 * Nothing the check calls takes client_mutex or a device lock.
	 */
	cancel_delayed_work_sync(&s->pm_work);
	/* A6: the card frees its kcontrols: forget the wrapped ones */
	for (i = 0; i < ARRAY_SIZE(a5_wraps); i++) {
		a5_wraps[i].kctl = NULL;
		a5_wraps[i].orig_put = NULL;
	}
	for (i = 0; i < ARRAY_SIZE(a5_inmux_aliases); i++)
		a5_inmux_aliases[i].kmux = a5_inmux_aliases[i].kmode = NULL;
	if (s->mfd)
		s->mfd->out_restore_check = NULL;
	if (s->nb_registered) {
		blocking_notifier_chain_unregister(&s->mfd->notifier, &s->madera_nb);
		s->nb_registered = false;
	}
	/*
	 * A6: after a fail-closed the codec is quarantined (cache-only, rail
	 * cut): keep the runtime-PM hold, so no suspend callback runs on it.
	 */
	if (s->madera_held && !READ_ONCE(s->blocked)) {
		pm_runtime_put(s->madera);
		s->madera_held = false;
	}
	return 0;
}

/* ---- the 4.9 star_dai[] table ------------------------------------------- */

static struct snd_soc_dai_link_component *a5_dlc(struct star_a5 *s, struct device_node *np,
						 const char *name, const char *dai)
{
	struct snd_soc_dai_link_component *c = devm_kzalloc(s->dev, sizeof(*c), GFP_KERNEL);

	if (c) {
		c->of_node = np;
		c->name = name;
		c->dai_name = dai;
	}
	return c;
}

static int a5_link(struct star_a5 *s, int i, const char *name, const char *cpu_dai,
		   struct snd_soc_dai_link_component *codec)
{
	struct snd_soc_dai_link *l = &s->links[i];

	l->name = name;
	l->stream_name = name;
	l->cpus = a5_dlc(s, s->abox_np, NULL, cpu_dai);
	if (!l->cpus)
		return -ENOMEM;
	l->num_cpus = 1;
	l->codecs = codec ? codec : &snd_soc_dummy_dlc;
	l->num_codecs = 1;
	l->ignore_suspend = 1;
	l->nonatomic = 1;	/* ABOX IPC sleeps (process context, 4.9 queued it) */
	l->ops = &a5_link_ops;	/* refuses once audio is blocked (Sol R2 A5 S1) */
	l->compr_ops = &a5_link_compr_ops;	/* compress links (Sol R3 A5 S2) */
	return 0;
}

static int a5_build_links(struct star_a5 *s)
{
	static const char * const fe[] = {
		"RDMA0", "RDMA1", "RDMA2", "RDMA3", "RDMA4", "RDMA5", "RDMA6", "RDMA7",
		"WDMA0", "WDMA1", "WDMA2", "WDMA3", "WDMA4",
	};
	static const char * const be[] = {
		"UAIF0", "UAIF1", "UAIF2", "UAIF3", "DSIF", "SIFS0", "SIFS1", "SIFS2",
	};
	struct snd_soc_dai_link *l;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(fe); i++) {
		ret = a5_link(s, i, fe[i], fe[i], NULL);
		if (ret)
			return ret;
		l = &s->links[i];
		l->dynamic = 1;
		if (i < 8) {
			l->dpcm_playback = 1;
			l->trigger[SNDRV_PCM_STREAM_PLAYBACK] = SND_SOC_DPCM_TRIGGER_POST;
		} else {
			l->dpcm_capture = 1;
			l->trigger[SNDRV_PCM_STREAM_CAPTURE] = SND_SOC_DPCM_TRIGGER_PRE;
		}
	}
	/* 13-15: placeholders that keep the 4.9 numbering (VTS, DP) */
	ret = a5_link(s, 13, "VTS-Trigger", "vts-tri", NULL);
	if (!ret)
		ret = a5_link(s, 14, "VTS-Record", "vts-rec", NULL);
	if (!ret)
		ret = a5_link(s, 15, "DP Audio", "audio_cpu_dummy", NULL);
	if (ret)
		return ret;
	for (i = 13; i <= 15; i++)
		s->links[i].ignore_pmdown_time = 1;
	/* 16-23: back ends */
	for (i = 0; i < ARRAY_SIZE(be); i++) {
		struct snd_soc_dai_link_component *codec = NULL;

		if (i == 0)
			codec = a5_dlc(s, NULL, "cs47l92-codec", "cs47l92-aif1");
		else if (i == 2)
			codec = a5_dlc(s, NULL, "cs47l92-codec", "cs47l92-aif3");
		if ((i == 0 || i == 2) && !codec)
			return -ENOMEM;
		ret = a5_link(s, 16 + i, be[i], be[i], codec);
		if (ret)
			return ret;
		l = &s->links[16 + i];
		l->no_pcm = 1;
		l->ignore_pmdown_time = 1;
		l->be_hw_params_fixup = crownlte_abox_a5_be_fixup;
		l->dpcm_playback = 1;
		l->dpcm_capture = i != 4;	/* DSIF: playback only */
		if (i <= 3)	/* UAIF0-3: ABOX is the I2S clock master (4.9) */
			l->dai_fmt = SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
				     SND_SOC_DAIFMT_CBC_CFC;
	}
	s->links[16].init = a5_uaif0_init;
	s->links[16].ops = &a5_uaif0_ops;
	s->links[18].init = a5_uaif2_init;
	s->links[18].ops = &a5_uaif2_ops;
	/* 24: CPU-DSP trace (codec compress, 4.9 pcm dump interface) */
	l = &s->links[24];
	l->name = "CPU-DSP trace";
	l->stream_name = "CPU-DSP trace";
	l->cpus = a5_dlc(s, NULL, "cs47l92-codec", "cs47l92-cpu-trace");
	l->codecs = a5_dlc(s, NULL, "cs47l92-codec", "cs47l92-dsp-trace");
	l->platforms = a5_dlc(s, NULL, "cs47l92-codec", NULL);
	if (!l->cpus || !l->codecs || !l->platforms)
		return -ENOMEM;
	l->num_cpus = l->num_codecs = l->num_platforms = 1;
	l->ops = &a5_link_ops;
	l->compr_ops = &a5_link_compr_ops;
	return 0;
}

/* ---- self-test A5 ------------------------------------------------------ */

enum { K_PCM, K_COMPR, K_INTERNAL, K_COMPR_FE };

static const struct {
	const char *id;		/* /proc/asound/pcm id (4.9 soc_new_pcm() naming) */
	u8 kind, play, cap;
} a5_expect[A5_NUM_LINKS] = {
	{ "RDMA0 (*)", K_PCM, 1, 0 }, { "RDMA1 (*)", K_PCM, 1, 0 },
	{ "RDMA2 (*)", K_PCM, 1, 0 }, { "RDMA3 (*)", K_PCM, 1, 0 },
	{ "RDMA4 (*)", K_PCM, 1, 0 }, { "RDMA5", K_COMPR_FE, 1, 0 },
	{ "RDMA6 (*)", K_PCM, 1, 0 }, { "RDMA7 (*)", K_PCM, 1, 0 },
	{ "WDMA0 (*)", K_PCM, 0, 1 }, { "WDMA1 (*)", K_PCM, 0, 1 },
	{ "WDMA2 (*)", K_PCM, 0, 1 }, { "WDMA3 (*)", K_PCM, 0, 1 },
	{ "WDMA4 (*)", K_PCM, 0, 1 },
	{ "VTS-Trigger snd-soc-dummy-dai-13", K_PCM, 0, 1 },
	{ "VTS-Record snd-soc-dummy-dai-14", K_PCM, 0, 1 },
	{ "DP Audio snd-soc-dummy-dai-15", K_PCM, 1, 0 },
	{ "UAIF0", K_INTERNAL }, { "UAIF1", K_INTERNAL }, { "UAIF2", K_INTERNAL },
	{ "UAIF3", K_INTERNAL }, { "DSIF", K_INTERNAL }, { "SIFS0", K_INTERNAL },
	{ "SIFS1", K_INTERNAL }, { "SIFS2", K_INTERNAL },
	{ "CPU-DSP trace", K_COMPR },
};

/* VABI raw/mixer-ctls.txt: every control name the Lineage mixer_paths uses */
static const char * const a5_hal_ctls[] = {
	"ABOX Audio Mode", "ABOX ERAP info Bypass On", "ABOX ERAP info DSM On",
	"ABOX ERAP info FM Radio On", "ABOX ERAP info USB On", "ABOX NSRC0", "ABOX NSRC1",
	"ABOX NSRC2", "ABOX NSRC3", "ABOX OEM AP Call BW", "ABOX OEM AP Call type",
	"ABOX OEM Bargein type", "ABOX OEM NXP Mode", "ABOX PCM ext VPCMIN ON",
	"ABOX RECP PIFS0", "ABOX RECP PIFS1", "ABOX RSRC0",
	"ABOX Sampling Rate Inmux0 Min", "ABOX Sampling Rate Inmux1 Min",
	"ABOX Sampling Rate Inmux2 Min", "ABOX Sampling Rate Inmux3 Min",
	"ABOX Sampling Rate Inmux4 Min", "ABOX Sampling Rate Mixer Min",
	"ABOX Sampling Rate Out1 Min", "ABOX Sampling Rate Out2 Min",
	"ABOX Sampling Rate Recp Min", "ABOX SIFM0", "ABOX SIFM1", "ABOX SIFM2",
	"ABOX SIFM3", "ABOX SIFS1", "ABOX SIFS2", "ABOX Sound Type", "ABOX Speech Param",
	"ABOX Speech Update Flag", "ABOX SPUM ASRC0", "ABOX SPUM ASRC1", "ABOX SPUM ASRC2",
	"ABOX SPUM ASRC3", "ABOX SPUS ASRC0", "ABOX SPUS ASRC1", "ABOX SPUS ASRC2",
	"ABOX SPUS ASRC3", "ABOX SPUS ASRC4", "ABOX SPUS ASRC5", "ABOX SPUS ASRC6",
	"ABOX SPUS ASRC7", "ABOX SPUS OUT0", "ABOX SPUS OUT1", "ABOX SPUS OUT2",
	"ABOX SPUS OUT3", "ABOX SPUS OUT4", "ABOX SPUS OUT5", "ABOX SPUS OUT6",
	"ABOX SPUS OUT7", "ABOX UAIF0 channel", "ABOX UAIF0 rate", "ABOX UAIF0 SPK",
	"ABOX UAIF0 width", "ABOX UAIF1 channel", "ABOX UAIF1 rate", "ABOX UAIF1 SPK",
	"ABOX UAIF1 width", "ABOX UAIF2 channel", "ABOX UAIF2 rate", "ABOX UAIF2 SPK",
	"ABOX UAIF2 width", "ABOX UAIF3 channel", "ABOX UAIF3 rate", "ABOX UAIF3 SPK",
	"ABOX UAIF3 width", "ABOX UAIF4 SPK", "AIF1TX1 Input 1", "AIF1TX2 Input 1",
	"AIF3TX1 Input 1", "AIF3TX2 Input 1", "ASRC1IN1L Input 1", "ASRC1IN1R Input 1",
	"ASRC1 Rate 1", "ASRC1 Rate 2", "ASYNC Sample Rate 2", "DMIC1 Switch",
	"DMIC2 Switch", "DMIC3 Switch", "DMIC4 Switch", "EQ1 B1 Volume", "EQ1 B2 Volume",
	"EQ1 B3 Volume", "EQ1 B4 Volume", "EQ1 B5 Volume", "EQ1 Coefficients",
	"EQ2 B1 Volume", "EQ2 B2 Volume", "EQ2 B3 Volume", "EQ2 B4 Volume", "EQ2 B5 Volume",
	"EQ2 Coefficients", "EQ3 B1 Volume", "EQ3 B2 Volume", "EQ3 B3 Volume",
	"EQ3 B4 Volume", "EQ3 B5 Volume", "EQ3 Coefficients", "EQ4 B1 Volume",
	"EQ4 B2 Volume", "EQ4 B3 Volume", "EQ4 B4 Volume", "EQ4 B5 Volume",
	"EQ4 Coefficients", "HPOUT2 Digital Switch", "HPOUT2 DRE Switch",
	"HPOUT2 EDRE Switch", "HPOUT2L Impedance Volume", "HPOUT2L Input 1",
	"HPOUT2L Input 1 Volume", "HPOUT2R Impedance Volume", "HPOUT2R Input 1",
	"HPOUT2R Input 1 Volume", "IN1L Digital Volume", "IN1L Mux", "IN1L Volume",
	"IN2L Mux", "IN2 OSR", "IN2R Mux", "IN3L Digital Volume", "IN3L HPF Switch",
	"IN3 OSR", "IN4L Digital Volume", "IN4L HPF Switch", "IN4 OSR",
	"IN HPF Cutoff Frequency", "Input Ramp Up", "LHPF1 Input 1", "LHPF2 Input 1",
	"MICBias Bypass Mode", "One Stop Mode", "Output Ramp Up", "Output Rate 1",
	"Rcv Digital Gain", "SPK Analog Left Gain", "SPK Analog Right Gain",
};
static_assert(ARRAY_SIZE(a5_hal_ctls) == 141);

/* absent by design until A6 (MAX98512 driver), and one the 4.9 kernel never had */
static const char * const a5_amp_ctls[] = {
	"One Stop Mode", "Rcv Digital Gain", "SPK Analog Left Gain", "SPK Analog Right Gain",
	"MICBias Bypass Mode",	/* not in the 4.9 kernel either (mixer_paths: commented out) */
};

static bool a5_is_amp_ctl(const char *name)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(a5_amp_ctls); i++)
		if (!strcmp(name, a5_amp_ctls[i]))
			return true;
	return false;
}

/* amp=unbound: no available MAX98512 node anywhere in the DT */
static bool a5_amp_unbound(void)
{
	struct device_node *np;

	for_each_compatible_node(np, NULL, "maxim,max98512") {
		if (of_device_is_available(np)) {
			of_node_put(np);
			return false;
		}
	}
	return true;
}

/*
 * The 4.9 capture paths (mixer_paths + the card routes) as mainline 6.12
 * cs47l92 widgets (A6 r2: the A5b list named "INnX PGA" widgets, which are
 * "INnX" in mainline), source to the UAIF0 capture DAI: card mic widget,
 * codec input pin / mode mux / input PGA, the "AIF1TXn Input 1" source mux
 * (a HAL control), the AIF1TXn mixer and channel, "AIF1 Capture", and over
 * the UAIF0-AIF1 DAI link "ABOX UAIF0 Capture". @bias feeds w[0]. Every
 * name and every hop is checked against the driver tables at build time
 * (tools/testing/crownlte/a6-names-check.py).
 */
#define A5_CAP_TAIL(tx) tx " Input 1", tx " Mixer", tx, "AIF1 Capture", "ABOX UAIF0 Capture"
static const struct {
	const char *name;
	const char *bias;
	const char *w[12];		/* NULL-terminated */
} a5_capture[] = {
	{ "headset mic", "MICBIAS2A", { "HEADSETMIC", "IN1BLN", "IN1L Analog Mux", "IN1L Mode",
					"IN1L", A5_CAP_TAIL("AIF1TX1") } },
	{ "main mic (DMIC1)", "MICBIAS1A", { "DMIC1", "IN3L", A5_CAP_TAIL("AIF1TX1") } },
	{ "sub mic (DMIC2)", "MICBIAS1B", { "DMIC2", "IN2ALN", "IN2L Mode", "IN2L",
					    A5_CAP_TAIL("AIF1TX2") } },
	{ "DMIC3", "MICBIAS1C", { "DMIC3", "IN3R", A5_CAP_TAIL("AIF1TX2") } },
	{ "DMIC4", "MICBIAS1B", { "DMIC4", "IN4L", A5_CAP_TAIL("AIF1TX2") } },
};

static bool a5_widget(struct snd_soc_card *card, const char *name)
{
	struct snd_soc_dapm_widget *w;

	for_each_card_widgets(card, w)
		if (w->name && !strcmp(w->name, name))
			return true;
	return false;
}

/*
 * A6 r3 (Sol A6 R3-S2): the card's actual kcontrol names, so a hardware run
 * gives the ground truth for tools/testing/crownlte/a6-names-check.py
 * (--kcontrols <log>). Names only, " | "-separated, about 220 characters per
 * line, then the total.
 */
static void a5_dump_kcontrols(struct snd_soc_card *card)
{
	struct snd_card *sc = card->snd_card;
	struct snd_kcontrol *k;
	char line[232];
	int len = 0, n = 0;

	down_read(&sc->controls_rwsem);
	list_for_each_entry(k, &sc->controls, list) {
		size_t l = strlen(k->id.name);

		n++;
		if (len && len + l + 3 >= sizeof(line)) {
			pr_info(A5T "kcontrols: %s\n", line);
			len = 0;
		}
		len += scnprintf(line + len, sizeof(line) - len, "%s%s", len ? " | " : "",
				 k->id.name);
	}
	up_read(&sc->controls_rwsem);
	if (len)
		pr_info(A5T "kcontrols: %s\n", line);
	pr_info(A5T "kcontrols: %d total\n", n);
}

static void a5_selftest(struct work_struct *w)
{
	struct star_a5 *s = container_of(to_delayed_work(w), struct star_a5, test_work);
	struct snd_soc_card *card = &s->card;
	struct snd_soc_pcm_runtime *rtd;
	unsigned int links = 0, pcm_bad = 0, missing = 0, unexpected = 0, i, fwc, fwctl;
	bool seen[A5_NUM_LINKS] = { };
	const char *why = NULL;
	bool amp_unbound, pass;
	int cap_bad, cap_err, hw_bad, hw_err;
	unsigned int cap_ok = 0, j;

	pr_info(A5T "start uptime=%lld ms\n", ktime_to_ms(ktime_get_boottime()));
	if (!s->registered || !card->instantiated) {
		snprintf(s->result, sizeof(s->result), "FAIL card=not-registered");
		pr_err(A5T "%s\n", s->result);
		return;
	}

	/* the /proc/asound/pcm table, compared with the 4.9 star_dai[] order */
	for_each_card_rtds(card, rtd) {
		int id = rtd->num;
		const char *kind;
		int play = 0, cap = 0;

		links++;
		if (id < 0 || id >= A5_NUM_LINKS) {
			pr_err(A5T "pcm %d (%s): beyond the 4.9 table\n", id, rtd->dai_link->name);
			pcm_bad++;
			continue;
		}
		seen[id] = true;
		if (rtd->compr) {
			kind = rtd->pcm ? "compress (dpcm fe)" : "compress";
		} else if (rtd->pcm && rtd->pcm->internal) {
			kind = "internal (back end)";
		} else if (rtd->pcm) {
			kind = "pcm";
			play = rtd->pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream_count;
			cap = rtd->pcm->streams[SNDRV_PCM_STREAM_CAPTURE].substream_count;
			pr_info(A5T "%02d-00: %s :  : %s%s%s\n", id, rtd->pcm->id,
				play ? "playback 1" : "", play && cap ? " : " : "",
				cap ? "capture 1" : "");
		} else {
			kind = "none";
		}
		if (strcmp(rtd->dai_link->stream_name,
			   a5_expect[id].kind == K_PCM ? rtd->dai_link->stream_name :
			   a5_expect[id].id))
			goto mismatch;
		switch (a5_expect[id].kind) {
		case K_PCM:
			if (strcmp(kind, "pcm") || strcmp(rtd->pcm->id, a5_expect[id].id) ||
			    !!play != a5_expect[id].play || !!cap != a5_expect[id].cap)
				goto mismatch;
			break;
		case K_COMPR_FE:
			if (!rtd->compr || !rtd->pcm)
				goto mismatch;
			break;
		case K_COMPR:
			if (!rtd->compr)
				goto mismatch;
			break;
		case K_INTERNAL:
			if (!rtd->pcm || !rtd->pcm->internal)
				goto mismatch;
			break;
		}
		continue;
mismatch:
		pcm_bad++;
		pr_err(A5T "pcm %02d MISMATCH: link \"%s\" is %s (id \"%s\" p%d c%d), 4.9 has \"%s\" kind %u p%u c%u\n",
		       id, rtd->dai_link->name, kind, rtd->pcm ? rtd->pcm->id : "-", play, cap,
		       a5_expect[id].id, a5_expect[id].kind, a5_expect[id].play,
		       a5_expect[id].cap);
	}
	for (i = 0; i < A5_NUM_LINKS; i++)
		if (!seen[i]) {
			pcm_bad++;
			pr_err(A5T "pcm %02u (\"%s\") MISSING\n", i, a5_expect[i].id);
		}

	/* control names: VABI raw/mixer-ctls.txt */
	for (i = 0; i < ARRAY_SIZE(a5_hal_ctls); i++) {
		if (snd_soc_card_get_kcontrol(card, a5_hal_ctls[i]))
			continue;
		missing++;
		if (!a5_is_amp_ctl(a5_hal_ctls[i]))
			unexpected++;
		pr_info(A5T "missing control \"%s\"%s\n", a5_hal_ctls[i],
			a5_is_amp_ctl(a5_hal_ctls[i]) ? " (expected: amp until A6 / not in 4.9)" : "");
	}
	fwc = crownlte_abox_a5_fw_components(&fwctl);
	amp_unbound = a5_amp_unbound();

	/* A5b: capture paths (widgets only, nothing powered) */
	for (i = 0; i < ARRAY_SIZE(a5_capture); i++) {
		const char *gone = a5_widget(card, a5_capture[i].bias) ? NULL : a5_capture[i].bias;
		char line[200];
		int len = 0;

		for (j = 0; j < ARRAY_SIZE(a5_capture[i].w) && a5_capture[i].w[j]; j++) {
			if (!gone && !a5_widget(card, a5_capture[i].w[j]))
				gone = a5_capture[i].w[j];
			len += scnprintf(line + len, sizeof(line) - len, "%s%s", j ? " -> " : "",
					 a5_capture[i].w[j]);
		}
		if (!gone)
			cap_ok++;
		pr_info(A5T "capture path %s (%s): %s: %s%s\n", a5_capture[i].name,
			a5_capture[i].bias, line, gone ? "MISSING " : "ok", gone ? gone : "");
	}
	/* A5b: jack state, read-only (last extcon-madera reports) */
	s->accdet = !s->mfd ? "no-codec" : READ_ONCE(s->mfd->accdet_off) ? "quarantined" :
		    s->mfd->extcon_info ? "running" : "not-bound";
	a5_dump_kcontrols(card);
	pr_info(A5T "jack: accessory detection %s, headphone %s (%d ohms, step %u), headset mic %s (%u ohms), MICBIAS config %d\n",
		s->accdet, READ_ONCE(s->jack_det) ? "in" : "out", READ_ONCE(s->hp_imp_ohms),
		READ_ONCE(s->imp_step), READ_ONCE(s->ear_mic) ? "present" : "absent",
		READ_ONCE(s->mic_imp_ohms), s->micbias_err);
	cap_err = a5_check_codec(s, A5_CHK_CACHE, &cap_bad);
	/*
	 * A6 r1: the hardware too (concurrent writers are held to the
	 * limits); not after a fail-closed (quarantined: "hpout2-cap" below)
	 */
	hw_bad = 0;
	hw_err = READ_ONCE(s->blocked) ? 0 : a5_check_codec(s, A5_HW_LIMIT, &hw_bad);

	if (pcm_bad)
		why = "pcm-order";
	else if (links != A5_NUM_LINKS)
		why = "links";
	else if (unexpected)
		why = "missing-ctls";
	else if (!amp_unbound)
		why = "amp-bound";
	else if (cap_err)
		why = "hpout2-cap (codec read failed)";
	else if (hw_err)
		why = "hpout2-cap (hardware)";
	else if (cap_bad || atomic_read(&s->out_cleared) || READ_ONCE(s->blocked))
		why = "hpout2-cap";
	else if (exynos9810_abox_svc_state(s->abox_svc, NULL) != ABOX_SVC_RUNNING)
		why = "abox-service";
	else if (crownlte_abox_a5_svc_up() != 1)
		why = "abox-sync";
	else if (cap_ok != ARRAY_SIZE(a5_capture))
		why = "capture-paths";
	else if (s->micbias_err)
		why = "micbias";
	else if (strcmp(s->accdet, "running"))
		why = "accdet";
	pass = !why;
	snprintf(s->result, sizeof(s->result),
		 "%s amp=%s links=%u missing_ctls=%u speaker_routes_dropped=%u pcm_mismatch=%u unexpected_missing=%u fw_components=%u fw_ctls=%u hpout2_cap=%#x over_cap=%d hw_cap=%d/%d clamped=%d audio_blocked=%d blocked_refusals=%d capture_paths=%u/%zu accdet=%s jack=%s mic=%s hp_ohms=%d imp_step=%u imp_clamped=%d%s%s",
		 pass ? "PASS" : "FAIL", amp_unbound ? "unbound" : "BOUND", links, missing,
		 crownlte_a5_speaker_routes_dropped(), pcm_bad, unexpected, fwc, fwctl,
		 A5_HPOUT2_VOL_CAP, cap_bad, hw_err, hw_bad, atomic_read(&s->cap_clamped), READ_ONCE(s->blocked),
		 atomic_read(&s->blocked_refusals), cap_ok, ARRAY_SIZE(a5_capture), s->accdet,
		 READ_ONCE(s->jack_det) ? "in" : "out", READ_ONCE(s->ear_mic) ? "yes" : "no",
		 READ_ONCE(s->hp_imp_ohms), READ_ONCE(s->imp_step), atomic_read(&s->imp_clamped),
		 why ? " fails: " : "", why ? why : "");
	if (pass)
		pr_info(A5T "%s\n", s->result);
	else
		pr_err(A5T "%s\n", s->result);
}

/*
 * int10 r1: the platform device's drvdata is the card (set at probe, and
 * snd_soc_register_card() sets it to the card again, soc-core.c), which
 * snd_soc_suspend()/resume() need; the driver state is around it.
 */
static struct star_a5 *a5_of_dev(struct device *dev)
{
	return container_of(dev_get_drvdata(dev), struct star_a5, card);
}

static ssize_t a5_result_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct star_a5 *s = a5_of_dev(dev);

	return sysfs_emit(buf, "%s\n", s->result[0] ? s->result : "pending");
}
static DEVICE_ATTR_RO(a5_result);

static ssize_t speaker_routes_dropped_show(struct device *dev, struct device_attribute *attr,
					   char *buf)
{
	return sysfs_emit(buf, "%u\n", crownlte_a5_speaker_routes_dropped());
}
static DEVICE_ATTR_RO(speaker_routes_dropped);

static ssize_t audio_blocked_show(struct device *dev, struct device_attribute *attr,
				  char *buf)
{
	struct star_a5 *s = a5_of_dev(dev);

	return sysfs_emit(buf, "%d refusals=%d\n", READ_ONCE(s->blocked),
			  atomic_read(&s->blocked_refusals));
}
static DEVICE_ATTR_RO(audio_blocked);

static struct attribute *a5_attrs[] = {
	&dev_attr_audio_blocked.attr,
	&dev_attr_a5_result.attr,
	&dev_attr_speaker_routes_dropped.attr,
	NULL
};
ATTRIBUTE_GROUPS(a5);

/*
 * ---- /sys/class/audio/earjack (4.9 sec_audio_sysfs.c + jack_madera_sysfs_cb.c)
 * state: jack or headset mic (4.9 get_jack_status); key_state: 1 while the
 * MICD level is the KEY_MEDIA range (4.9 get_key_status, one codec register
 * read); mic_adc: the last MICDET impedance in ohms (4.9 ran a manual mic
 * measurement here; A5b reports the last automatic one, no codec write);
 * select_jack: accepted and ignored (4.9: "To be developed").
 */
static ssize_t state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct star_a5 *s = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(s->jack_det) || READ_ONCE(s->ear_mic));
}
static DEVICE_ATTR_RO(state);

static ssize_t key_state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct star_a5 *s = dev_get_drvdata(dev);
	struct madera *m = s->mfd;
	unsigned int val, lvl, n;
	int key = 0;

	if (m && READ_ONCE(s->ear_mic) && !READ_ONCE(s->blocked) && !READ_ONCE(m->accdet_off) &&
	    !regmap_read(m->regmap, MADERA_MIC_DETECT_1_CONTROL_3, &val) &&
	    (val & MADERA_MICD_LVL_0_TO_7)) {
		lvl = (val & MADERA_MICD_LVL_MASK) >> MADERA_MICD_LVL_SHIFT;
		n = lvl ? ffs(lvl) - 1 : 0;
		if (lvl && n < m->pdata.accdet[0].num_micd_ranges &&
		    m->pdata.accdet[0].micd_ranges &&
		    m->pdata.accdet[0].micd_ranges[n].key == KEY_MEDIA)
			key = 1;
	}
	return sysfs_emit(buf, "%d\n", key);
}
static DEVICE_ATTR_RO(key_state);

static ssize_t mic_adc_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct star_a5 *s = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(s->ear_mic) ? READ_ONCE(s->mic_imp_ohms) : 0);
}
static DEVICE_ATTR_RO(mic_adc);

static ssize_t select_jack_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t size)
{
	dev_info(dev, A5 "select_jack %c: ignored (4.9 had no implementation)\n",
		 size ? buf[0] : '-');
	return size;
}
static DEVICE_ATTR_WO(select_jack);

static struct attribute *a5_earjack_attrs[] = {
	&dev_attr_state.attr,
	&dev_attr_key_state.attr,
	&dev_attr_mic_adc.attr,
	&dev_attr_select_jack.attr,
	NULL
};
ATTRIBUTE_GROUPS(a5_earjack);

static const struct class a5_audio_class = {
	.name = "audio",
};

/*
 * After the card is instantiated: /sys/class/audio/earjack, then bind
 * extcon-madera (the madera MFD cell created at boot; its probe deferred
 * until the card is instantiated). Errors only reported: playback and the
 * cap do not depend on accessory detection.
 */
static void a5_accdet_start(struct star_a5 *s)
{
	struct device *ext;
	int ret;

	ret = class_register(&a5_audio_class);
	if (ret) {
		dev_err(s->dev, A5 "class audio: %d (no earjack sysfs)\n", ret);
	} else {
		s->earjack = device_create_with_groups(&a5_audio_class, s->dev, 0, s,
						       a5_earjack_groups, "earjack");
		if (IS_ERR(s->earjack)) {
			dev_err(s->dev, A5 "earjack device: %ld\n", PTR_ERR(s->earjack));
			s->earjack = NULL;
		}
	}
	if (READ_ONCE(s->blocked))
		return;
	ext = device_find_child_by_name(s->madera, "madera-extcon");
	if (!ext) {
		dev_err(s->dev, A5 "no madera-extcon device: accessory detection off\n");
		return;
	}
	ret = device_attach(ext);
	dev_info(s->dev, A5 "accessory detection (extcon-madera): %s (%d)\n",
		 ext->driver ? "bound" : "not bound", ret);
	put_device(ext);
}

/* ---- registration: after A3 passed (A5b: service pending or running) ---- */

/* int10 r1: poll again, slower after A5_GIVE_UP_MS (announced once) */
static void a5_register_wait(struct star_a5 *s, s64 waited, const char *what)
{
	unsigned int ms = A5_POLL_MS;

	if (waited > A5_GIVE_UP_MS) {
		ms = A5_SLOW_POLL_MS;
		if (!s->waits_logged) {
			s->waits_logged = true;
			snprintf(s->result, sizeof(s->result),
				 "pending: card waits for %s (%lld ms so far, polled every %u ms)",
				 what, waited, ms);
			pr_warn(A5T "%s\n", s->result);
		}
	}
	queue_delayed_work(system_freezable_wq, &s->reg_work, msecs_to_jiffies(ms));
}

static void a5_register(struct work_struct *w)
{
	struct star_a5 *s = container_of(to_delayed_work(w), struct star_a5, reg_work);
	s64 waited = ktime_ms_delta(ktime_get(), s->t0), now, at;
	const char *why = NULL;
	int st, ret, a3;

	st = exynos9810_abox_svc_state(s->abox_svc, &why);
	if (st == ABOX_SVC_FAILED || st == ABOX_SVC_OFF) {
		snprintf(s->result, sizeof(s->result), "FAIL card=not-registered abox-service=%s",
			 why ? why : "-");
		pr_err(A5T "%s\n", s->result);
		return;
	}
	/*
	 * int10 r1 (Sol R1-S2, owner rule): the card waits for the A3 PASS
	 * and for its components as long as they can still come (A3 retries
	 * recoverable failures with a backoff); after A5_GIVE_UP_MS it polls
	 * slower. Only a permanent A3 failure ends the wait.
	 */
	a3 = exynos9810_audio_a3_status();
	if (a3 < 0) {
		snprintf(s->result, sizeof(s->result),
			 "FAIL card=not-registered (A3 failed permanently: %d)", a3);
		pr_err(A5T "%s\n", s->result);
		return;
	}
	if (a3 == 0) {
		a5_register_wait(s, waited, "the A3 PASS");
		return;
	}
	s->resume_err = 0;
	ret = devm_snd_soc_register_card(s->dev, &s->card);
	if (ret == -EPROBE_DEFER) {
		a5_register_wait(s, waited, "a card component (probe deferred)");
		return;
	}
	/*
	 * integration-10 (owner rule: no limit ends a function for the boot):
	 * the codec's one "on" was refused by the LDO34 backoff or failed
	 * transiently. Nothing of the card stayed registered; retry, paced
	 * (the backoff itself bounds the LDO34 rate), with no give-up.
	 */
	if (ret && (s->resume_err == -EBUSY || s->resume_err == -EAGAIN)) {
		dev_warn_ratelimited(s->dev, A5 "card registration: codec power-up refused transiently (%d): retry in %u ms\n",
				     s->resume_err, A5_RESUME_RETRY_MS);
		queue_delayed_work(system_freezable_wq, &s->reg_work,
				   msecs_to_jiffies(A5_RESUME_RETRY_MS));
		return;
	}
	if (ret) {
		snprintf(s->result, sizeof(s->result), "FAIL card=not-registered (%d)", ret);
		pr_err(A5T "%s\n", s->result);
		return;
	}
	s->registered = true;
	dev_info(s->dev, A5 "card \"%s\" registered at %lld ms (A3 passed, ABOX service %s)\n",
		 s->card.name, ktime_to_ms(ktime_get_boottime()),
		 exynos9810_abox_svc_state(s->abox_svc, NULL) == ABOX_SVC_RUNNING ? "running" :
		 "pending: PCM opens refused until it runs");
	a5_accdet_start(s);
	if (!s->selftest_ms) {
		dev_info(s->dev, A5 "A5 self-test not armed (no samsung,audio-a5-selftest-ms)\n");
		return;
	}
	/* self-test at samsung,audio-a5-selftest-ms, at least 20 s after the card */
	now = ktime_to_ms(ktime_get_boottime());
	at = max_t(s64, s->selftest_ms, now + 20000);
	queue_delayed_work(system_freezable_wq, &s->test_work, msecs_to_jiffies(at - now));
	pr_info(A5T "scheduled at ~%lld ms\n", at);
}

static void a5_put_node(void *np)
{
	of_node_put(np);
}

static void a5_put_dev(void *dev)
{
	put_device(dev);
}

static void a5_pm_check(struct work_struct *w);

static int star_a5_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np;
	struct platform_device *svc;
	struct star_a5 *s;
	int ret;

	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->dev = dev;
	s->t0 = ktime_get();
	s->hp_imp_ohms = -1;
	platform_set_drvdata(pdev, &s->card);	/* int10 r1: what snd_soc_register_card() sets */
	/* integration-10: the self-test (a read-only report) is a DT opt-in; 0 = off */
	if (of_property_present(dev->of_node, "samsung,audio-a5-selftest-ms") &&
	    (of_property_read_u32(dev->of_node, "samsung,audio-a5-selftest-ms", &s->selftest_ms) ||
	     s->selftest_ms < 60000 || s->selftest_ms > 600000))
		return dev_err_probe(dev, -EINVAL, "samsung,audio-a5-selftest-ms\n");
	s->pmu = syscon_regmap_lookup_by_phandle(dev->of_node, "samsung,pmu-syscon");
	if (IS_ERR(s->pmu))
		return dev_err_probe(dev, PTR_ERR(s->pmu), "PMU\n");
	s->abox_np = of_parse_phandle(dev->of_node, "samsung,abox-a5", 0);
	if (!s->abox_np)
		return dev_err_probe(dev, -EINVAL, "samsung,abox-a5\n");
	ret = devm_add_action_or_reset(dev, a5_put_node, s->abox_np);
	if (ret)
		return ret;
	np = of_parse_phandle(s->abox_np, "samsung,abox", 0);
	svc = np ? of_find_device_by_node(np) : NULL;
	of_node_put(np);
	if (!svc)
		return -EPROBE_DEFER;
	s->abox_svc = &svc->dev;
	ret = devm_add_action_or_reset(dev, a5_put_dev, &svc->dev);
	if (ret)
		return ret;
	if (!a5_amp_unbound())
		return dev_err_probe(dev, -EPERM, "a MAX98512 node is enabled: the A5 card refuses (amps stay unbound until A6)\n");

	ret = a5_build_links(s);
	if (ret)
		return ret;
	s->conf.dlc.of_node = s->abox_np;
	s->conf.name_prefix = "ABOX";
	s->card.name = "Star-Madera";
	s->card.owner = THIS_MODULE;
	s->card.dev = dev;
	s->card.dai_link = s->links;
	s->card.num_links = A5_NUM_LINKS;
	s->card.codec_conf = &s->conf;
	s->card.num_configs = 1;
	s->card.dapm_widgets = a5_widgets;
	s->card.num_dapm_widgets = ARRAY_SIZE(a5_widgets);
	s->card.dapm_routes = a5_routes;
	s->card.num_dapm_routes = ARRAY_SIZE(a5_routes);
	s->card.controls = a5_card_controls;
	s->card.num_controls = ARRAY_SIZE(a5_card_controls);
	s->card.late_probe = a5_late_probe;
	s->card.remove = a5_card_remove;
	s->card.set_bias_level = a5_set_bias_level;
	snd_soc_card_set_drvdata(&s->card, s);
	INIT_DELAYED_WORK(&s->reg_work, a5_register);
	INIT_DELAYED_WORK(&s->test_work, a5_selftest);
	INIT_DELAYED_WORK(&s->pm_work, a5_pm_check);
	/* int10 r1: freezable, so nothing registers or tests while devices are suspended */
	queue_delayed_work(system_freezable_wq, &s->reg_work, msecs_to_jiffies(A5_POLL_MS));
	dev_info(dev, A5 "Star-Madera card waits for the A3 PASS; self-test at >= %u ms\n",
		 s->selftest_ms);
	return 0;
}

static void star_a5_shutdown(struct platform_device *pdev)
{
	struct star_a5 *s = a5_of_dev(&pdev->dev);

	cancel_delayed_work_sync(&s->reg_work);
	cancel_delayed_work_sync(&s->test_work);
	cancel_delayed_work_sync(&s->pm_work);
	/*
	 * A5b (Sol R1 A5b S4): no output restore from now on, detection
	 * stopped, then drained synchronously (IRQ thread, both works, manual
	 * readers; no DAPM lock held here), so nothing re-enables HPOUT2 after
	 * the write below.
	 */
	WRITE_ONCE(s->shutting_down, true);
	if (s->mfd) {
		madera_extcon_quarantine(s->mfd);
		madera_extcon_drain(s->mfd);
	}
	/* outputs off before the codec rail goes (the A3 shutdown runs after) */
	if (s->codec)
		snd_soc_component_update_bits(s->codec, MADERA_OUTPUT_ENABLES_1,
					      A5_HP_ENA | A5_OTHER_OUT_ENA, 0);
}

/*
 * madera-a (sleep-1.md 22): one line per resume from a deep suspend that
 * reached SYS_SLEEP, from the first service check (every device resumed by
 * then). Reads only: IRQ1_STATUS_1 from the codec (volatile), IRQ1_MASK_1
 * and IRQ1_CTRL from the regmap cache (no driver writes MASK_1: its default
 * 0x1200, BOOT_DONE unmasked; CTRL as irq-madera left it) and the host
 * IRQ's state. BOOT_DONE set means the codec was reset since its boot was
 * acked (madera_wait_for_boot()). Only that ack clears it: BOOT_DONE is in
 * bank 1, and the madera regmap-irq chip starts at IRQ1_STATUS_2/MASK_2
 * (irq-madera.c), so its thread never reads or acks bank 1. Unmasked by
 * default, BOOT_DONE then holds the line asserted while the thread finds
 * nothing and returns IRQ_NONE (r18, r20: "irq 109: nobody cared").
 * Serialized with a codec unbind by a5_card_remove().
 */
static void a5_deep_irq_line(struct star_a5 *s)
{
	struct madera *m = s->mfd;
	unsigned int st = 0, mask = 0, ctrl = 0;
	struct irq_data *d;
	int rs, rm, rc;

	if (!m || !s->madera_held)
		return;
	rs = regmap_read(m->regmap, MADERA_IRQ1_STATUS_1, &st);
	rm = regmap_read(m->regmap, MADERA_IRQ1_MASK_1, &mask);
	rc = regmap_read(m->regmap, MADERA_IRQ1_CTRL, &ctrl);
	d = m->irq > 0 ? irq_get_irq_data(m->irq) : NULL;
	dev_info(s->dev, A5 "codec IRQ after the deep sleep: IRQ1_STATUS_1 %#x (%d) BOOT_DONE %s; driver's IRQ1_MASK_1 %#x (%d) IRQ1_CTRL %#x (%d, %s); irq %d %s\n",
		 st, rs, rs ? "unread" :
		 st & MADERA_BOOT_DONE_EINT1 ? "set: codec reset in the sleep" : "clear",
		 mask, rm, ctrl, rc,
		 rc ? "unread" : ctrl & MADERA_IRQ_POL ? "active low" : "active high",
		 m->irq, !d ? "unmapped" : irqd_irq_disabled(d) ? "disabled" : "enabled");
}

/*
 * ---- system suspend (int10 r1, Sol R1-S1) --------------------------------
 * The card: snd_soc_suspend()/resume() as before (4.9 star_madera uses
 * snd_soc_pm_ops). The ABOX side (opens refused, DSP stopped, pd-aud off,
 * the service booted again at resume) is the A2 ABOX's PM; a stream that
 * is open makes it refuse the suspend in .prepare, before anything is
 * suspended (4.9 abox_pm_notifier()).
 *
 * The codec keeps its DCVDD (LDO34) over the sleep: 4.9 has no system-
 * sleep hook for madera either (madera-core.c: runtime PM ops only; DCVDD
 * follows runtime PM), and this card holds the codec's runtime PM for the
 * boot (one verified LDO34 on, A5). Releasing it per suspend would add two
 * verified rail operations to every suspend cycle against the LDO34 rate
 * limit (60 per 60 s, then a backoff up to 5 min: a burst of short
 * suspends could leave the codec unpowered after a resume), and the PM
 * core's prepare-time runtime-PM reference on the codec makes a release
 * during the suspend depend on the device order. The codec is idle over
 * the sleep (no stream: every output off, SYSCLK off, idle_bias_off), its
 * registers and the HPOUT2 cap stay as verified, and jack detection keeps
 * working as during run time.
 *
 * After the resume: the card checks that the ABOX service comes back
 * (A5_PM_CHECK_MAX_MS, polled on the freezable workqueue, i.e. after every
 * device resumed); FAILED is the audio-only quarantine (a5_fail_closed():
 * codec power cut, every open refused; the boot ends only if the LDO34 off
 * cannot be confirmed). Never a hang: the A2 resume boot is bounded.
 */
static void a5_pm_check(struct work_struct *w)
{
	struct star_a5 *s = container_of(to_delayed_work(w), struct star_a5, pm_work);
	const char *why = NULL;
	enum abox_svc_state st = exynos9810_abox_svc_state(s->abox_svc, &why);
	s64 waited = ktime_ms_delta(ktime_get(), s->pm_t0);

	if (s->pm_deep) {
		s->pm_deep = false;
		if (!READ_ONCE(s->blocked))
			a5_deep_irq_line(s);
	}
	if (READ_ONCE(s->blocked) || st == ABOX_SVC_RUNNING)
		return;
	if (st == ABOX_SVC_FAILED || st == ABOX_SVC_OFF) {
		dev_err(s->dev, A5 "ABOX service not back after a system resume (%s)\n", why);
		a5_fail_closed(s, "ABOX service failed at a system resume");
		return;
	}
	if (waited < A5_PM_CHECK_MAX_MS) {
		queue_delayed_work(system_freezable_wq, &s->pm_work,
				   msecs_to_jiffies(A5_PM_CHECK_POLL_MS));
		return;
	}
	/* the A2 resume boot is bounded (30 s): still pending means it never started */
	dev_err(s->dev, A5 "ABOX service still %s %lld ms after a system resume (%s): checked again at the next resume\n",
		st == ABOX_SVC_PENDING ? "pending" : "suspended", waited, why);
}

static int a5_pm_suspend(struct device *dev)
{
	struct star_a5 *s = a5_of_dev(dev);

	cancel_delayed_work_sync(&s->pm_work);
	return snd_soc_suspend(dev);
}

static int a5_pm_resume(struct device *dev)
{
	struct star_a5 *s = a5_of_dev(dev);
	int ret = snd_soc_resume(dev);

	/* madera-a (Sol R1 F1): not after a codec unbind (a5_card_remove()) */
	if (s->registered && snd_soc_card_is_instantiated(&s->card) &&
	    !READ_ONCE(s->blocked)) {
		s->pm_t0 = ktime_get();
		/*
		 * madera-a (Sol R1 F3): only a cycle that reached SYS_SLEEP.
		 * An aborted mem suspend also resumes with PM_SUSPEND_MEM;
		 * slept is cleared at each deep .begin and set in .enter.
		 */
		s->pm_deep = pm_suspend_target_state == PM_SUSPEND_MEM &&
			     exynos9810_sleep_deep_slept();
		queue_delayed_work(system_freezable_wq, &s->pm_work,
				   msecs_to_jiffies(A5_PM_CHECK_POLL_MS));
	}
	return ret;
}

static const struct dev_pm_ops star_a5_pm = {
	.suspend = a5_pm_suspend,
	.resume = a5_pm_resume,
	.freeze = snd_soc_suspend,
	.thaw = snd_soc_resume,
	.poweroff = snd_soc_poweroff,
	.restore = snd_soc_resume,
};

static const struct of_device_id star_a5_match[] = {
	{ .compatible = "samsung,exynos9810-star-madera-a5" },
	{ }
};
MODULE_DEVICE_TABLE(of, star_a5_match);

static struct platform_driver star_a5_driver = {
	.driver = {
		.name = "crownlte-star-madera-a5",
		.of_match_table = star_a5_match,
		.suppress_bind_attrs = true,
		.dev_groups = a5_groups,
		.pm = &star_a5_pm,
	},
	.probe = star_a5_probe,
	.shutdown = star_a5_shutdown,
};
module_platform_driver(star_a5_driver);

MODULE_DESCRIPTION("crownlte audio A5: Star-Madera card (4.9 star_madera port)");
MODULE_LICENSE("GPL");
