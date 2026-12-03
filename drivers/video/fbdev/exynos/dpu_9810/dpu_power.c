// SPDX-License-Identifier: GPL-2.0-only
/*
 * Galaxy Note9 (crownlte) display power: screen off / screen on as the 4.9
 * kernel does it, for Android's blank (FBIOBLANK) and for system suspend.
 * crownlte sleep-2, Documentation/crownlte/sleep-2.md. Opt-in: DT
 * samsung,display-power-control on decon_f.
 *
 * 4.9 (dpu_9810/decon_core.c _decon_disable()/_decon_enable(), dsim_drv.c
 * _dsim_disable()/_dsim_enable(), dsim_reg.c, the S6E3HA8 crown_a3_s0 panel
 * tables) and what is ported:
 *
 *  off  DECON interrupts/trigger off, decon_reg_stop()          -> trigger
 *       masked, frames drained, DECON_EN_F off, RUN_STATUS 0
 *       panel suspend: display off + exit (sleep in) tables      -> the same
 *       tables (panel_recovery.c dpu_panel_screen_off())
 *       dsim_reg_stop(): HS clock off, link clock OSC, lanes off,
 *       lane escape clocks off, word clock off, escape prescaler
 *       off, PLL off, software reset                             -> same
 *       phy_power_off(): PMU MIPI PHY isolation 0x70c bit 0 = 0   -> same
 *       panel power off (S2DOS05 rails, reset low)               -> NOT
 *         done: no PMIC write here (the S2DOS05 rails stay on,
 *         the panel stays in sleep mode); see sleep-2.md 3.3
 *       pm_runtime put: SysMMUs saved, genpd pd-dpu off =
 *       cal_pd_control(0xb1380004, 0): CMU_DPU save, DTZPC save SMC
 *       0x82000410(0, 0x16010204), DPU_CONFIGURATION 0            -> same
 *  on   pd-dpu on (CMU_DPU restore, DTZPC restore SMC), SysMMUs
 *       restored (page table), DPHY select in SYSREG_DPU, MIPI
 *       PHY isolation released, _dsim_enable(): link clock OSC,
 *       DPHY reset, software reset, dsim_reg_set_clocks() (escape
 *       prescaler, DPHY timing, BIAS/DTB/analog, PLL PMS + lock
 *       time, PLL enable + lock), lanes, DPHY reset release, word
 *       clock, lane escape clocks, dsim_reg_set_config()          -> same
 *         order; the values are SBoot's own, recorded from the
 *         running link at the first screen off (the same registers
 *         4.9 computes from the DT lcd_info/PMS)
 *       panel power on + reset pulse (LP-11)                     -> reset
 *         pulse only (rails stayed on)
 *       dsim_reg_start() (HS clock), panel sleep-out: init table
 *       incl. DSC/PPS and PANEL_SET_BL_SEQ, COPR                  -> same
 *       decon_reg_init() (DECON global, DSC encoders, data path,
 *       TE), DPP init, windows of the last commit, decon_reg_start -> DECON
 *         and DSC values recorded as above; DPP/windows re-applied
 *         from the commit still scanned (d->active) with this
 *         driver's own dpu_hw_dpp_config()/dpu_hw_win_config()
 *       first frame, then the display on table                   -> same
 *
 * Without samsung,display-power-off-domain the DPU domain, DSIM and DECON
 * configuration stay up and only the panel is put to sleep and DECON
 * stopped ("panel" level).
 *
 * Failure: any step that does not complete puts the display in a FAILED
 * state (dark), logs it, and a retry worker repeats the full off/on cycle
 * (1 s, 4 s, 16 s, 64 s, then every 5 min) while the screen should be on.
 * Every wait is bounded; nothing here can hang the system.
 */

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/ratelimit.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/pm_wakeup.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <soc/samsung/cal-if.h>
#include <soc/samsung/crownlte-trial.h>
#include <soc/samsung/crownlte_loglimit.h>
#include <soc/samsung/exynos9810-clk-pd.h>
#include <soc/samsung/exynos9810-display-model.h>
#include <soc/samsung/exynos9810-sleep.h>
#include <soc/samsung/exynos9810-sysmmu-sink.h>

#include "dpu9810.h"
#include "panel_bright.h"

#define DP_PFX			"display power: "
#define DP_DISP_SS		0x16011000	/* 4.9 samsung,exynos9-disp_ss reg */
#define DP_TRIAL_WAIT_MS	5000	/* int12: token retry */

/* integration-12: routine screen off/on lines (failures are never limited) */
static struct crownlte_loglimit dp_ll = CROWNLTE_LOGLIMIT_INIT("display power screen off/on", 32);
static const char dp_trial_who[] = "display power";

/* 4.9 regs-dsim.h (DSIM link, 0x16080000) */
#define DS_SWRST		0x04
#define  DS_SWRST_DPHY_RST	BIT(16)
#define  DS_SWRST_RESET		BIT(0)
#define DS_LINK_STATUS3		0x14
#define  DS_PLL_STABLE		BIT(0)
#define DS_DPHY_STATUS		0x1c
#define  DS_TX_READY_HS_CLK	BIT(10)
#define  DS_STOP_STATE_CLK	BIT(8)
#define DS_CLK_CTRL		0x20
#define  DS_CLOCK_SEL		BIT(26)
#define  DS_NONCONT_CLOCK	BIT(25)
#define  DS_CLKLANE_ONOFF	BIT(24)
#define  DS_TX_REQUEST_HSCLK	BIT(20)
#define  DS_WORDCLK_EN		BIT(17)
#define  DS_ESCCLK_EN		BIT(16)
#define  DS_LANE_ESCCLK_MASK	(0x1f << 8)
#define  DS_ESC_PRESCALER_MASK	0xff
#define DS_CONFIG		0x4c
#define  DS_LANES_EN_MASK	0x1f
#define DS_INTSRC		0x50
#define  DS_INTSRC_PLL_STABLE	BIT(31)
#define DS_INTMSK		0x54
#define DS_SFR_CTRL		0x64
#define  DS_SHADOW_EN		BIT(0)
#define DS_PLLCTRL		0xa0
#define  DS_PLL_EN		BIT(23)
#define DS_PLLTMR		0xac

/* dsim_reg_set_config(): plain configuration words, set in this order */
static const u16 dp_dsim_cfg1[] = {
	0x28 /* TIMEOUT */, 0x2c /* ESCMODE */, 0x30 /* NUM_OF_TRANSFER */,
	0x34 /* UNDERRUN_CTRL */, 0x38 /* THRESHOLD */, 0x3c /* RESOL */,
	0x40 /* VPORCH */, 0x44 /* HPORCH */, 0x48 /* SYNC */,
};
static const u16 dp_dsim_cfg2[] = {
	0x74 /* CPRS_CTRL */, 0x78 /* SLICE01 */, 0x7c /* SLICE23 */,
	0x80 /* CMD_CONFIG */, 0x84 /* CMD_TE_CTRL0 */, 0x88 /* CMD_TE_CTRL1 */,
	0x6c /* LP_SCATTER */, 0x24 /* DESKEW_CTRL */, 0x90 /* VIDEO_TIMER */,
};

/* DSIM DPHY (0x16160000), 4.9 regs-dsim.h: {first offset, words} */
struct dp_range {
	u16 off;
	u8 n;
};

/* dsim_reg_set_dphy_timing_values(): the DCTRL words of MC, MD0..MD3 */
static const struct dp_range dp_phy_timing[] = {
	{ 0x1080, 14 }, { 0x1480, 12 }, { 0x1880, 12 }, { 0x1c80, 12 }, { 0x2080, 12 },
};
/* BIAS 1..6, DTB 1..6, ACTRL MC 1..4, MD0 1..6, MD1..MD3 1..3 */
static const struct dp_range dp_phy_analog[] = {
	{ 0x0404, 6 }, { 0x0804, 6 }, { 0x1004, 4 }, { 0x1404, 6 },
	{ 0x1804, 3 }, { 0x1c04, 3 }, { 0x2004, 3 },
};
/* dsim_reg_set_pll_freq(): PMS (04..08) first, then 01..03, 09..0d */
static const struct dp_range dp_phy_pll[] = {
	{ 0x0c10, 5 }, { 0x0c04, 3 }, { 0x0c24, 5 },
};

/* decon_reg_init(): DECON-F global configuration, in this order */
static const u16 dp_decon_cfg[] = {
	CLOCK_CONTROL_0, SRAM_SHARE_ENABLE, INTERRUPT_ENABLE,
	EXTRA_INTERRUPT_ENABLE, TIME_OUT_VALUE, HW_SW_TRIG_TIMER,
	SCALED_SIZE_CONTROL_0, BLENDER_BG_IMAGE_SIZE_0, BLENDER_BG_IMAGE_COLOR_0,
	BLENDER_BG_IMAGE_COLOR_1, LRMERGER_MODE_CONTROL, SPLITTER_SIZE_CONTROL_0,
	SPLITTER_SPLIT_IDX_CONTROL, OUTFIFO_SIZE_CONTROL_0, OUTFIFO_SIZE_CONTROL_1,
	OUTFIFO_SIZE_CONTROL_2, OUTFIFO_TH_CONTROL_0, OUTFIFO_DATA_ORDER_CONTROL,
	READ_URGENT_CONTROL_0, READ_URGENT_CONTROL_1, READ_URGENT_CONTROL_2,
	DATA_PATH_CONTROL_0, DATA_PATH_CONTROL_1, DATA_PATH_CONTROL_2,
	DSIM_CONNECTION_CONTROL, DSIM0_TE_TIMEOUT_CONTROL, DSIM0_START_TIME_CONTROL,
};
#define DP_DSC_WORDS		32	/* DSC_CONTROL0 .. PPS, 0x00..0x7c */
static const u32 dp_dsc_base[] = { DSC0_OFFSET, DSC1_OFFSET };

/* DPU DMA common block */
static const u16 dp_dma_com[] = {
	DPU_DMA_QCH_EN, DPU_DMA_GLB_CGEN, DPU_DMA_IN_QOS_LUT07_00,
	DPU_DMA_IN_QOS_LUT15_08, DPU_DMA_RECOVERY_NUM_CTRL, DPU_DMA_PSLV_ERR_CTRL,
};

/* SYSREG_DPU (0x16010000): DPHY select (4.9 dpu_sysreg_set_dphy()), TE QACTIVE */
static const u16 dp_sysreg[] = { DISP_DPU_MIPI_PHY_CON, DISP_DPU_TE_QACTIVE_PLL_EN };

#define DP_WIN_WORDS		7	/* WIN_CONTROL_0 .. WIN_START_TIME_CONTROL */
#define DP_IDMA_FIRST		0x08	/* IDMA_IN_CON .. IDMA_RECOVERY_CTRL */
#define DP_IDMA_LAST		0x5c
#define DP_DPP_FIRST		0x08	/* DPP_IN_CON .. DPP_MAIN_V_RATIO */
#define DP_DPP_LAST		0x48

#define DP_NR_PHY		(14 + 12 * 4 + 6 + 6 + 4 + 6 + 3 * 3 + 5 + 3 + 5)
#define DP_NR_DECON		(ARRAY_SIZE(dp_decon_cfg) + DP_DSC_WORDS * 2)

/* bounded waits (4.9 values) */
#define DP_SWRST_US		10000	/* dsim_reg_sw_reset(): 1000 x 10 us */
#define DP_PLL_US		10000	/* dsim_reg_enable_pll(): 1000 x 10 us */
#define DP_HSCLK_US		10000	/* dsim_reg_wait_hs_clk_*(): 1000 x 10 us */
#define DP_RUN_US		20000	/* decon_reg_wait_run_status_timeout() */
#define DP_STOP_US		((1000 / 60 * 12 / 10 + 5) * 1000)
#define DP_FRAME_MS		500	/* first frame before the display on */


enum dp_state { DP_ON, DP_OFF, DP_FAILED };
static const char * const dp_state_name[] = { "on", "off", "FAILED" };

struct dpu_pwr {
	struct dpu_dev *d;
	struct mutex lock;		/* every transition; outside hw_lock */
	enum dp_state state;
	bool want_on;			/* what userspace/PM asked for */
	bool domain;			/* samsung,display-power-off-domain */
	bool suspended_on;		/* system PM turned an "on" display off */
	bool stopped;			/* driver stopping: no more transitions */
	/*
	 * Sol R3: the teardown could not establish DMA idle (domain on,
	 * translation kept; the SysMMUs refuse their suspend), a calibration
	 * recovery is pending (refused first off), the retry deadline (kept
	 * across suspend attempts) and the wakeup source held until it.
	 */
	bool dma_busy, calib_pending, retry_armed;
	/*
	 * sleep-3 R4 (Sol R4-S6): system suspends refused in a row with the
	 * domain stuck on, the fallback after E9810_DP_STUCK_REFUSALS of them
	 * (deep vetoed, s2idle with the domain on), and the window between an
	 * accepted system suspend and its resume (no retry, no register access)
	 */
	unsigned int stuck_refusals;
	bool fallback, sys_suspended;
	bool stuck_hold;	/* a stuck refusal not yet answered by a retry */
	u32 nr_fallback, nr_fallback_sleeps;
	u64 fallback_since_ms;
	unsigned long retry_at;
	struct wakeup_source *ws;
	unsigned int retries;
	struct delayed_work retry_work;

	u32 cal_id, need_smc, phy_iso;
	void __iomem *phy, *sysreg;
	/*
	 * sleep-3: 4.9 DECON/DSIM aclk (GATE_DPU; its parent is the CMU_DPU
	 * user mux UMUX_CLKCMU_DPU_BUS), held while the domain is on as 4.9
	 * runtime PM does; the readiness of each block, from readbacks
	 * (E9810_RDY_*): no step runs before what it touches is ready.
	 */
	struct clk *aclk, *aclk_mux;
	/*
	 * sleep-3 R3: our aclk reference, apart from E9810_RDY_CLK (the
	 * readback): a domain found off behind our back loses its readiness
	 * but the reference cannot be dropped on an unpowered CMU_DPU; the
	 * next dp_clk_on() reuses it instead of taking a second one.
	 */
	bool aclk_held;
	unsigned int ready;
	bool calib_ok;
	struct pb_calib calib;
	bool te_off;			/* TE IRQ disabled with the domain */
	bool have_off;			/* off_gc/off_trig recorded */
	u32 off_gc, off_trig;		/* DECON enables and trigger at screen off */

	/* SBoot's configuration, recorded at the first screen off */
	bool golden;
	u32 ds_clk_ctrl, ds_config, ds_intmsk, ds_sfr, ds_pllctrl, ds_plltmr;
	u32 ds_cfg1[ARRAY_SIZE(dp_dsim_cfg1)], ds_cfg2[ARRAY_SIZE(dp_dsim_cfg2)];
	u32 phy_val[DP_NR_PHY];
	u32 dc_gc, dc_trig, dc_val[DP_NR_DECON];
	u32 dma_val[ARRAY_SIZE(dp_dma_com)], sys_val[ARRAY_SIZE(dp_sysreg)];
	/* the frame on screen at each screen off (used when no commit is held) */
	u32 win_val[DECON_MAX_WIN][DP_WIN_WORDS];
	u32 idma_val[DPU_NR_DPP][(DP_IDMA_LAST - DP_IDMA_FIRST) / 4 + 1];
	u32 dpp_val[DPU_NR_DPP][(DP_DPP_LAST - DP_DPP_FIRST) / 4 + 1];
	u32 idma_en[DPU_NR_DPP], dpp_en[DPU_NR_DPP];

	/* counters (sysfs display_power) */
	u32 nr_off, nr_on, nr_fail, nr_retry, nr_domain_off, nr_domain_on;
	u32 nr_off_refused, nr_unwind, nr_unwind_fail;
	u32 last_off_us, last_on_us;
	const char *last_err;

	/* trial (samsung,display-power-trial-ms) */
	u32 trial_ms;
	struct delayed_work trial_work;
	u32 trial_pass, trial_fail;
	u32 trial_waits;		/* int12: token held by another trial */
};

static BLOCKING_NOTIFIER_HEAD(dp_notifier);
static struct dpu_pwr *dp_global;
/*
 * Sol R1-S11: notifications and registrations are serialised, and a new
 * subscriber gets the current state (OFF while the screen is off or
 * FAILED) from inside the registration, before any later event.
 */
static DEFINE_MUTEX(dp_nb_lock);
static bool dp_disp_on = true;

int exynos9810_display_register_notifier(struct notifier_block *nb)
{
	int ret;

	mutex_lock(&dp_nb_lock);
	ret = blocking_notifier_chain_register(&dp_notifier, nb);
	if (!ret && READ_ONCE(dp_global))
		nb->notifier_call(nb, dp_disp_on ? EXYNOS9810_DISPLAY_ON :
				  EXYNOS9810_DISPLAY_OFF, NULL);
	mutex_unlock(&dp_nb_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(exynos9810_display_register_notifier);

int exynos9810_display_unregister_notifier(struct notifier_block *nb)
{
	int ret;

	mutex_lock(&dp_nb_lock);
	ret = blocking_notifier_chain_unregister(&dp_notifier, nb);
	mutex_unlock(&dp_nb_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(exynos9810_display_unregister_notifier);

/* 1 on, 0 off or failed, -ENODEV no display power control */
int exynos9810_display_is_on(void)
{
	struct dpu_pwr *p = READ_ONCE(dp_global);

	return p ? READ_ONCE(p->state) == DP_ON : -ENODEV;
}
EXPORT_SYMBOL_GPL(exynos9810_display_is_on);

static u32 ds_rd(struct dpu_dev *d, u32 off)
{
	return readl(d->dsim + off);
}

static void ds_wr(struct dpu_dev *d, u32 off, u32 v)
{
	writel(v, d->dsim + off);
}

static void ds_wr_mask(struct dpu_dev *d, u32 off, u32 v, u32 mask)
{
	ds_wr(d, off, (ds_rd(d, off) & ~mask) | (v & mask));
}

static bool ds_wait(struct dpu_dev *d, u32 off, u32 mask, u32 want, u32 us)
{
	u32 t;

	for (t = 0; t <= us; t += 10) {
		if ((ds_rd(d, off) & mask) == want)
			return true;
		udelay(10);
	}
	return false;
}

/* ---- recording -------------------------------------------------------- */

static void dp_rec_ranges(void __iomem *base, const struct dp_range *r, int nr,
			  u32 *out, unsigned int *n)
{
	int i, j;

	for (i = 0; i < nr; i++)
		for (j = 0; j < r[i].n; j++)
			out[(*n)++] = readl(base + r[i].off + 4 * j);
}

static void dp_put_ranges(void __iomem *base, const struct dp_range *r, int nr,
			  const u32 *in, unsigned int *n)
{
	int i, j;

	for (i = 0; i < nr; i++)
		for (j = 0; j < r[i].n; j++)
			writel(in[(*n)++], base + r[i].off + 4 * j);
}

/* SBoot's link, DPHY, DECON and DSC configuration (running, hw_lock held) */
/*
 * sleep-3: one step of the screen on/off. The breadcrumb goes to the
 * reserved-RAM ring before anything else (it survives a bus hang and the
 * reset), a console line follows (rate-limited; pstore keeps it), then the
 * step is refused (-EIO, the caller unwinds) unless every block it touches
 * is confirmed ready.
 */
static DEFINE_RATELIMIT_STATE(dp_step_rs, 10 * HZ, 60);

static int dp_step(struct dpu_pwr *p, unsigned int st, u32 arg)
{
	dpu_bc_mark(st, arg);
	if (__ratelimit(&dp_step_rs))
		dev_info(p->d->dev, DP_PFX "step %s (ready %#x, arg %#x)\n",
			 e9810_dp_step_name(st), p->ready, arg);
	if (e9810_dp_step_ok(st, p->ready))
		return 0;
	dev_err(p->d->dev, DP_PFX "step %s REFUSED: needs %#x, confirmed ready %#x\n",
		e9810_dp_step_name(st), e9810_dp_step_needs(st), p->ready);
	return -EIO;
}

static void dp_record_golden(struct dpu_pwr *p)
{
	struct dpu_dev *d = p->d;
	unsigned int i, j, n = 0;

	p->ds_clk_ctrl = ds_rd(d, DS_CLK_CTRL);
	p->ds_config = ds_rd(d, DS_CONFIG);
	p->ds_intmsk = ds_rd(d, DS_INTMSK);
	p->ds_sfr = ds_rd(d, DS_SFR_CTRL);
	p->ds_pllctrl = ds_rd(d, DS_PLLCTRL);
	p->ds_plltmr = ds_rd(d, DS_PLLTMR);
	for (i = 0; i < ARRAY_SIZE(dp_dsim_cfg1); i++)
		p->ds_cfg1[i] = ds_rd(d, dp_dsim_cfg1[i]);
	for (i = 0; i < ARRAY_SIZE(dp_dsim_cfg2); i++)
		p->ds_cfg2[i] = ds_rd(d, dp_dsim_cfg2[i]);
	dp_rec_ranges(p->phy, dp_phy_timing, ARRAY_SIZE(dp_phy_timing), p->phy_val, &n);
	dp_rec_ranges(p->phy, dp_phy_analog, ARRAY_SIZE(dp_phy_analog), p->phy_val, &n);
	dp_rec_ranges(p->phy, dp_phy_pll, ARRAY_SIZE(dp_phy_pll), p->phy_val, &n);
	WARN_ON(n != DP_NR_PHY);

	p->dc_gc = decon_rd(d, GLOBAL_CONTROL);
	p->dc_trig = decon_rd(d, HW_SW_TRIG_CONTROL);
	n = 0;
	for (i = 0; i < ARRAY_SIZE(dp_decon_cfg); i++)
		p->dc_val[n++] = decon_rd(d, dp_decon_cfg[i]);
	for (i = 0; i < ARRAY_SIZE(dp_dsc_base); i++)
		for (j = 0; j < DP_DSC_WORDS; j++)
			p->dc_val[n++] = decon_rd(d, dp_dsc_base[i] + 4 * j);
	for (i = 0; i < ARRAY_SIZE(dp_dma_com); i++)
		p->dma_val[i] = readl(d->dma_com + dp_dma_com[i]);
	/* sleep-3: SYSREG_DPU (4.9 disp_ss 0x16011000), for the log only */
	for (i = 0; i < ARRAY_SIZE(dp_sysreg); i++)
		p->sys_val[i] = readl(p->sysreg + dp_sysreg[i]);
	p->golden = true;
	dev_info(d->dev, DP_PFX "SBoot configuration recorded: DSIM CLK_CTRL %#x CONFIG %#x PLLCTRL %#x, DECON GLOBAL_CONTROL %#x TRIG %#x, DPHY PMS %#x %#x %#x %#x %#x, SYSREG_DPU MIPI_PHY_CON %#x TE_QACTIVE_PLL_EN %#x\n",
		 p->ds_clk_ctrl, p->ds_config, p->ds_pllctrl, p->dc_gc, p->dc_trig,
		 p->phy_val[DP_NR_PHY - 13], p->phy_val[DP_NR_PHY - 12],
		 p->phy_val[DP_NR_PHY - 11], p->phy_val[DP_NR_PHY - 10],
		 p->phy_val[DP_NR_PHY - 9], p->sys_val[0], p->sys_val[1]);
	if (!(p->sys_val[0] & SEL_RESET_DPHY_MASK(0)))
		dev_warn(d->dev, DP_PFX "SYSREG_DPU MIPI_PHY_CON %#x without the DPHY0 reset select SBoot should have set\n",
			 p->sys_val[0]);
}

/* the frame on screen: windows and their DMA/DPP channels */
static void dp_record_frame(struct dpu_pwr *p)
{
	struct dpu_dev *d = p->d;
	unsigned int w, i, ch;

	for (w = 0; w < DECON_MAX_WIN; w++)
		for (i = 0; i < DP_WIN_WORDS; i++)
			p->win_val[w][i] = decon_rd(d, WIN_CONTROL_0(w) + 4 * i);
	for (ch = 0; ch < DPU_NR_DPP; ch++) {
		void __iomem *dma = d->dma_regs + 0x1000 * ch;
		void __iomem *dpp = d->dpp_regs + 0x1000 * ch;

		p->idma_en[ch] = readl(dma + IDMA_ENABLE);
		p->dpp_en[ch] = readl(dpp + DPP_ENABLE);
		for (i = 0; i <= (DP_IDMA_LAST - DP_IDMA_FIRST) / 4; i++)
			p->idma_val[ch][i] = readl(dma + DP_IDMA_FIRST + 4 * i);
		for (i = 0; i <= (DP_DPP_LAST - DP_DPP_FIRST) / 4; i++)
			p->dpp_val[ch][i] = readl(dpp + DP_DPP_FIRST + 4 * i);
	}
}

/* ---- DSIM: 4.9 dsim_reg_stop() / _dsim_enable() ----------------------- */

/*
 * Sol R3-S4: every readiness bit an action invalidates is cleared by that
 * action. Stopping the link ends LP-11 and HS (also on a timeout below);
 * isolating the PHY ends the isolation release and with it the link. The
 * DPHY reset select (SYSREG) and the rest stay valid while the domain is on.
 */
static int dp_phy_isolate(struct dpu_pwr *p)
{
	struct dpu_dev *d = p->d;
	int r;

	dp_step(p, E9810_ST_OFF_ISO, p->phy_iso);
	r = regmap_update_bits(d->pmu, p->phy_iso, BIT(0), 0);	/* phy_power_off(), PMU */
	/* also when the write failed: the isolation state is then unknown */
	p->ready &= ~(E9810_RDY_ISO | E9810_RDY_LINK | E9810_RDY_HS);
	return r;
}

static int dp_dsim_stop(struct dpu_pwr *p)
{
	struct dpu_dev *d = p->d;
	int err = 0;

	p->ready &= ~(E9810_RDY_LINK | E9810_RDY_HS);	/* from the first write on */
	ds_wr(d, DS_INTSRC, ~0U);
	ds_wr(d, DS_INTMSK, ~0U);				/* dsim_reg_set_int(0) */
	ds_wr_mask(d, DS_CLK_CTRL, 0, DS_TX_REQUEST_HSCLK);	/* HS clock off */
	if (!ds_wait(d, DS_DPHY_STATUS, DS_STOP_STATE_CLK, DS_STOP_STATE_CLK, DP_HSCLK_US))
		err = -ETIMEDOUT;	/* 4.9: logged, the stop goes on */
	ds_wr_mask(d, DS_CLK_CTRL, 0, DS_CLOCK_SEL);		/* link clock OSC */
	ds_wr_mask(d, DS_CONFIG, 0, DS_LANES_EN_MASK);		/* lanes off */
	udelay(400);
	ds_wr_mask(d, DS_CLK_CTRL, 0, DS_LANE_ESCCLK_MASK);
	ds_wr_mask(d, DS_CLK_CTRL, 0, DS_WORDCLK_EN);
	ds_wr_mask(d, DS_CLK_CTRL, 0xff, DS_ESCCLK_EN | DS_ESC_PRESCALER_MASK);
	ds_wr_mask(d, DS_PLLCTRL, 0, DS_PLL_EN);
	ds_wr_mask(d, DS_SWRST, DS_SWRST_RESET, DS_SWRST_RESET);
	if (!ds_wait(d, DS_SWRST, DS_SWRST_RESET, 0, DP_SWRST_US) && !err)
		err = -ETIMEDOUT;
	return err;
}

/*
 * 4.9 dsim_reg_dphy_resetn() exactly (dpu_9810/dsim_reg.c): val = en ? 1 : 0
 * written under the mask DSIM_DPHY_RST (BIT(16)) without a shift, so bit 16
 * is written 0 for en = 1 as well as for en = 0. Both 4.9 _dsim_enable()
 * calls ("DPHY reset start" before the software reset, "Release DPHY reset"
 * after the lanes) therefore clear it, and 4.9 never sets it on this path
 * (dsim_reg_dphy_reset(), the only writer of a 1, has no caller). sleep-3
 * set it until after the PLL lock and the lanes; R1 (Sol R1-S3) does what
 * 4.9 does, the known-good hardware sequence.
 */
static void dp_dphy_resetn(struct dpu_dev *d, u32 en)
{
	u32 val = en ? 1 : 0;

	ds_wr_mask(d, DS_SWRST, val, DS_SWRST_DPHY_RST);
}

/*
 * up to LP-11 with the HS clock not requested yet (panel reset window).
 * E9810_DP_DSIM goes into @done only at the DSIM reset, the first DSIM
 * register access, after the reset select and the isolation release were
 * read back (Sol R2-S4): a failure before it leaves the DSIM untouched.
 */
static int dp_dsim_init(struct dpu_pwr *p, unsigned int *done, const char **why)
{
	struct dpu_dev *d = p->d;
	unsigned int i, n = 0;
	u32 v = 0;

	/*
	 * sleep-3: 4.9 _dsim_enable() order. pd-dpu comes back with SYSREG_DPU
	 * at its reset value (CAL restores CMU_DPU only): the DPHY is held in
	 * reset until dpu_sysreg_set_dphy() writes the reset select, exactly
	 * this value, and nothing may touch the DPHY window before it reads
	 * back (the eff2-r2-hw1 hang: sleep-2 wrote the wrong SYSREG page).
	 */
	if (dp_step(p, E9810_ST_DPHY_RST, SEL_RESET_DPHY_MASK(0))) {
		*why = "DPHY reset select: SYSREG_DPU not ready";
		return -EIO;
	}
	/*
	 * Sol R3-S4: confirmations from an earlier attempt (a retried screen
	 * on, domain kept on) are void once the sequence is redone: DPHY comes
	 * back only with this readback, ISO, LINK and HS (which build on it)
	 * only with theirs below.
	 */
	p->ready &= ~(E9810_RDY_DPHY | E9810_RDY_ISO | E9810_RDY_LINK | E9810_RDY_HS);
	writel(SEL_RESET_DPHY_MASK(0), p->sysreg + DISP_DPU_MIPI_PHY_CON);
	v = readl(p->sysreg + DISP_DPU_MIPI_PHY_CON);
	if (!(v & SEL_RESET_DPHY_MASK(0))) {
		dev_err(d->dev, DP_PFX "SYSREG_DPU MIPI_PHY_CON reads %#x after writing %#x\n",
			v, (u32)SEL_RESET_DPHY_MASK(0));
		*why = "DPHY reset select not confirmed (SYSREG_DPU MIPI_PHY_CON)";
		return -EIO;
	}
	p->ready |= E9810_RDY_DPHY;
	/* phy_power_on(): PMU MIPI PHY isolation released, read back */
	if (dp_step(p, E9810_ST_PHY_ISO, p->phy_iso) ||
	    regmap_update_bits(d->pmu, p->phy_iso, BIT(0), BIT(0)) ||
	    regmap_read(d->pmu, p->phy_iso, &v) || !(v & BIT(0))) {
		*why = "MIPI PHY isolation release not confirmed";
		return -EIO;
	}
	p->ready |= E9810_RDY_ISO;
	if (dp_step(p, E9810_ST_DSIM_RST, 0)) {
		*why = "DSIM reset: not ready";
		return -EIO;
	}
	*done |= E9810_DP_DSIM;		/* from here on the DSIM may be half set up */
	ds_wr_mask(d, DS_CLK_CTRL, 0, DS_CLOCK_SEL);		/* OSC */
	dp_dphy_resetn(d, 1);		/* 4.9 "DPHY reset start": bit 16 written 0 */
	ds_wr_mask(d, DS_SWRST, DS_SWRST_RESET, DS_SWRST_RESET);	/* sw reset */
	if (!ds_wait(d, DS_SWRST, DS_SWRST_RESET, 0, DP_SWRST_US)) {
		*why = "DSIM software reset";
		return -ETIMEDOUT;
	}
	/* dsim_reg_set_clocks() */
	ds_wr_mask(d, DS_CLK_CTRL, p->ds_clk_ctrl, DS_ESCCLK_EN | DS_ESC_PRESCALER_MASK);
	if (dp_step(p, E9810_ST_DPHY_CFG, 0)) {
		*why = "DPHY configuration: DPHY not ready";
		return -EIO;
	}
	dp_put_ranges(p->phy, dp_phy_timing, ARRAY_SIZE(dp_phy_timing), p->phy_val, &n);
	dp_put_ranges(p->phy, dp_phy_analog, ARRAY_SIZE(dp_phy_analog), p->phy_val, &n);
	dp_put_ranges(p->phy, dp_phy_pll, ARRAY_SIZE(dp_phy_pll), p->phy_val, &n);
	if (dp_step(p, E9810_ST_PLL, p->ds_pllctrl)) {
		*why = "DPHY PLL: not ready";
		return -EIO;
	}
	ds_wr(d, DS_PLLTMR, p->ds_plltmr);
	ds_wr(d, DS_PLLCTRL, p->ds_pllctrl & ~DS_PLL_EN);
	ds_wr(d, DS_INTSRC, DS_INTSRC_PLL_STABLE);
	ds_wr(d, DS_PLLCTRL, p->ds_pllctrl | DS_PLL_EN);
	if (!ds_wait(d, DS_LINK_STATUS3, DS_PLL_STABLE, DS_PLL_STABLE, DP_PLL_US)) {
		*why = "DPHY PLL lock";
		return -ETIMEDOUT;
	}
	/* dsim_reg_set_lanes(), DPHY reset release, word clock, lane escape clocks */
	if (dp_step(p, E9810_ST_DSIM_CFG, p->ds_config)) {
		*why = "DSIM configuration: not ready";
		return -EIO;
	}
	ds_wr_mask(d, DS_CONFIG, p->ds_config, DS_LANES_EN_MASK);
	udelay(400);
	dp_dphy_resetn(d, 0);		/* 4.9 "Release DPHY reset" */
	ds_wr_mask(d, DS_CLK_CTRL, DS_CLOCK_SEL, DS_CLOCK_SEL);
	ds_wr_mask(d, DS_CLK_CTRL, p->ds_clk_ctrl, DS_LANE_ESCCLK_MASK);
	ds_wr_mask(d, DS_CLK_CTRL, DS_WORDCLK_EN, DS_WORDCLK_EN);
	/*
	 * dsim_reg_set_config(): first the persistent clock-lane setting
	 * (4.9 dsim_reg_enable_noncont_clock() in command mode: CLK_CTRL bits
	 * 25/24, which the masked writes above leave alone; Sol R1-S4), then
	 * the configuration words, CONFIG (video/DSC bits) under the shadow
	 */
	ds_wr_mask(d, DS_CLK_CTRL, p->ds_clk_ctrl, DS_NONCONT_CLOCK | DS_CLKLANE_ONOFF);
	if ((ds_rd(d, DS_CLK_CTRL) ^ p->ds_clk_ctrl) & (DS_NONCONT_CLOCK | DS_CLKLANE_ONOFF)) {
		*why = "DSIM clock-lane mode (CLK_CTRL bits 25/24)";
		return -EIO;
	}
	for (i = 0; i < ARRAY_SIZE(dp_dsim_cfg1); i++)
		ds_wr(d, dp_dsim_cfg1[i], p->ds_cfg1[i]);
	ds_wr_mask(d, DS_SFR_CTRL, DS_SHADOW_EN, DS_SHADOW_EN);
	ds_wr(d, DS_CONFIG, p->ds_config);
	ds_wr_mask(d, DS_SFR_CTRL, 0, DS_SHADOW_EN);
	for (i = 0; i < ARRAY_SIZE(dp_dsim_cfg2); i++)
		ds_wr(d, dp_dsim_cfg2[i], p->ds_cfg2[i]);
	ds_wr(d, DS_SFR_CTRL, p->ds_sfr);
	/* the lanes must be in LP-11 (stop state) before the panel reset */
	if (dp_step(p, E9810_ST_LP11, 0)) {
		*why = "LP-11: not ready";
		return -EIO;
	}
	if (!ds_wait(d, DS_DPHY_STATUS, DS_STOP_STATE_CLK, DS_STOP_STATE_CLK, DP_HSCLK_US)) {
		*why = "DPHY clock lane not in stop state";
		return -ETIMEDOUT;
	}
	p->ready |= E9810_RDY_LINK;
	return 0;
}

/* dsim_reg_start(): HS clock, interrupts as SBoot had them */
static int dp_dsim_start(struct dpu_pwr *p, const char **why)
{
	struct dpu_dev *d = p->d;

	if (dp_step(p, E9810_ST_HS, 0)) {
		*why = "DSIM HS clock: not ready";
		return -EIO;
	}
	ds_wr_mask(d, DS_CLK_CTRL, DS_TX_REQUEST_HSCLK, DS_TX_REQUEST_HSCLK);
	if (!(p->ds_clk_ctrl & DS_NONCONT_CLOCK) &&
	    !ds_wait(d, DS_DPHY_STATUS, DS_TX_READY_HS_CLK, DS_TX_READY_HS_CLK, DP_HSCLK_US)) {
		*why = "DSIM HS clock";
		return -ETIMEDOUT;
	}
	ds_wr(d, DS_INTSRC, ~0U);
	ds_wr(d, DS_INTMSK, p->ds_intmsk);
	p->ready |= E9810_RDY_HS;
	return 0;
}

/* ---- DECON ------------------------------------------------------------ */

static bool dp_wait_run(struct dpu_dev *d, bool run, u32 us, u32 *gc)
{
	u32 t;

	for (t = 0; t <= us; t += 10) {
		*gc = decon_rd(d, GLOBAL_CONTROL);
		if (!!(*gc & GLOBAL_CONTROL_RUN_STATUS) == run)
			return true;
		udelay(10);
	}
	return false;
}

/* 4.9 decon_reg_stop() per-frame off, instant off on a timeout */
static int dp_decon_stop(struct dpu_dev *d)
{
	u32 gc = decon_rd(d, GLOBAL_CONTROL);

	if (!(gc & (GLOBAL_CONTROL_DECON_EN | GLOBAL_CONTROL_DECON_EN_F)))
		return 0;
	decon_wr(d, GLOBAL_CONTROL, gc & ~GLOBAL_CONTROL_DECON_EN_F);
	decon_wr_mask(d, SHADOW_REG_UPDATE_REQ, ~0U, SHADOW_REG_UPDATE_REQ_GLOBAL);
	if (dp_wait_run(d, false, DP_STOP_US, &gc))
		return 0;
	decon_wr(d, GLOBAL_CONTROL, gc & ~(GLOBAL_CONTROL_DECON_EN | GLOBAL_CONTROL_DECON_EN_F));
	decon_wr_mask(d, SHADOW_REG_UPDATE_REQ, ~0U, SHADOW_REG_UPDATE_REQ_GLOBAL);
	return dp_wait_run(d, false, DP_STOP_US, &gc) ? 0 : -ETIMEDOUT;
}

/* decon_reg_init() with SBoot's values, trigger masked, DECON not enabled */
static int dp_decon_init(struct dpu_pwr *p)
{
	struct dpu_dev *d = p->d;
	unsigned int i, j, n = 0;

	if (dp_step(p, E9810_ST_DECON_INIT, 0))
		return -EIO;
	/* sleep-3: 4.9 decon_reg_init() -> dpu_reg_set_qactive_pll(true) */
	writel(readl(p->sysreg + DISP_DPU_TE_QACTIVE_PLL_EN) | TE_QACTIVE_PLL_EN,
	       p->sysreg + DISP_DPU_TE_QACTIVE_PLL_EN);

	decon_wr(d, GLOBAL_CONTROL, p->dc_gc & ~(GLOBAL_CONTROL_DECON_EN |
		 GLOBAL_CONTROL_DECON_EN_F | GLOBAL_CONTROL_RUN_STATUS |
		 GLOBAL_CONTROL_IDLE_STATUS | GLOBAL_CONTROL_SRESET));
	decon_wr(d, HW_SW_TRIG_CONTROL, (p->dc_trig & ~(HW_TRIG_EN | SW_TRIG_EN)) |
		 HW_TRIG_MASK_DECON);
	for (i = 0; i < ARRAY_SIZE(dp_decon_cfg); i++)
		decon_wr(d, dp_decon_cfg[i], p->dc_val[n++]);
	for (i = 0; i < ARRAY_SIZE(dp_dsc_base); i++)
		for (j = 0; j < DP_DSC_WORDS; j++)
			decon_wr(d, dp_dsc_base[i] + 4 * j, p->dc_val[n++]);
	for (i = 0; i < ARRAY_SIZE(dp_dma_com); i++)
		writel(p->dma_val[i], d->dma_com + dp_dma_com[i]);
	return 0;
}

/* the windows: the commit still scanned (d->active), else the recorded frame */
static int dp_windows(struct dpu_pwr *p)
{
	struct dpu_dev *d = p->d;
	struct dpu_commit *c = d->active;
	unsigned int w, i, ch;

	if (dp_step(p, E9810_ST_WINDOWS, c ? 1 : 0))
		return -EIO;

	for (ch = 0; ch < DPU_NR_DPP; ch++)
		dpu_hw_dpp_init(d, ch);		/* 4.9 dpp_reg_init() at enable */
	if (c) {
		for (w = 0; w < DECON_MAX_WIN; w++) {
			dma_addr_t cb = c->cofs[w] ? c->buf[w].addr + c->cofs[w] :
						     c->cbuf[w].addr;

			if (c->cfg[w].state == DECON_WIN_STATE_BUFFER &&
			    dpu_hw_dpp_config(d, c->cfg[w].idma_type, &c->cfg[w],
					      c->dpp_fmt[w], c->buf[w].addr, cb))
				c->cfg[w].state = DECON_WIN_STATE_DISABLED;
		}
		for (w = 0; w < DECON_MAX_WIN; w++)
			dpu_hw_win_config(d, w, &c->cfg[w],
					  c->cfg[w].state != DECON_WIN_STATE_DISABLED);
		return 0;
	}
	for (ch = 0; ch < DPU_NR_DPP; ch++) {
		void __iomem *dma = d->dma_regs + 0x1000 * ch;
		void __iomem *dpp = d->dpp_regs + 0x1000 * ch;

		for (i = 0; i <= (DP_IDMA_LAST - DP_IDMA_FIRST) / 4; i++)
			writel(p->idma_val[ch][i], dma + DP_IDMA_FIRST + 4 * i);
		for (i = 0; i <= (DP_DPP_LAST - DP_DPP_FIRST) / 4; i++)
			writel(p->dpp_val[ch][i], dpp + DP_DPP_FIRST + 4 * i);
		writel(p->idma_en[ch] & ~IDMA_SRSET, dma + IDMA_ENABLE);
		writel(p->dpp_en[ch], dpp + DPP_ENABLE);
	}
	for (w = 0; w < DECON_MAX_WIN; w++)
		for (i = 0; i < DP_WIN_WORDS; i++)
			decon_wr(d, WIN_CONTROL_0(w) + 4 * i, p->win_val[w][i]);
	return 0;
}

/* 4.9 decon_reg_start(): enable, update, wait for RUN_STATUS, trigger */
static int dp_decon_start(struct dpu_pwr *p, u32 trig, const char **why)
{
	struct dpu_dev *d = p->d;
	u32 gc;

	decon_wr_mask(d, GLOBAL_CONTROL, p->off_gc,
		      GLOBAL_CONTROL_DECON_EN | GLOBAL_CONTROL_DECON_EN_F);
	dpu_hw_update_req(d);
	if (!dp_wait_run(d, true, DP_RUN_US, &gc)) {
		*why = "DECON RUN_STATUS";
		return -ETIMEDOUT;
	}
	dpu_hw_trigger_restore(d, trig);
	return 0;
}

/* ---- the DPU power domain --------------------------------------------- */

/*
 * Sol R1-S1/S10. DECON-F stays runtime-active (its runtime-PM reference is
 * never given back: a device-link put only queues the SysMMU suspend, and
 * during a system suspend device_prepare() holds an extra reference). Off:
 * the SysMMUs are disabled synchronously by their driver
 * (exynos_iommu_master_pd_off_prepare(): 4.9 __sysmmu_disable(), clocks
 * off, IRQ masked; their PM callbacks keep off the registers while the
 * domain is off), the lockless register readers are gated and the CMU_DPU
 * clocks fenced in the clock provider (cached state while off), then
 * pd-dpu off. On: pd-dpu on, clocks and readers released, then the
 * SysMMUs programmed again: nothing touches a SysMMU before the domain is
 * back, also when the SysMMU driver's system resume runs first.
 */
/* DPP/IDMA channels with OP_STATUS busy (4.9 dpp/dma_reg_get_op_status()) */
static unsigned int dp_dma_busy(struct dpu_dev *d)
{
	unsigned int ch, busy = 0;

	for (ch = 0; ch < DPU_NR_DPP; ch++)
		if ((readl(d->dma_regs + 0x1000 * ch + IDMA_ENABLE) & IDMA_OP_STATUS) ||
		    (readl(d->dpp_regs + 0x1000 * ch + DPP_ENABLE) & DPP_OP_STATUS))
			busy |= BIT(ch);
	return busy;
}

/*
 * Sol R2-S1: before the SysMMU bypass, DECON stopped and every channel
 * idle (4.9 dpp_reg_wait_idle_status(), 10 us polls). A channel still busy
 * gets the 4.9 IDMA software reset (dma_reg_set_sw_reset(), translation
 * still on) and one more wait. hw_lock held, domain on.
 */
#define DP_DMA_IDLE_US		20000

static int dp_dma_idle(struct dpu_pwr *p)
{
	struct dpu_dev *d = p->d;
	unsigned int busy = 0, ch, t, pass;
	bool run = false;

	for (pass = 0; pass < 2; pass++) {
		for (t = 0; t <= DP_DMA_IDLE_US; t += 10) {
			run = decon_rd(d, GLOBAL_CONTROL) & GLOBAL_CONTROL_RUN_STATUS;
			busy = dp_dma_busy(d);
			if (e9810_dp_dma_idle(run, busy))
				return 0;
			udelay(10);
		}
		if (run || pass)
			break;		/* DECON itself still running: no reset */
		for (ch = 0; ch < DPU_NR_DPP; ch++)
			if (busy & BIT(ch))
				writel(readl(d->dma_regs + 0x1000 * ch + IDMA_ENABLE) | IDMA_SRSET,
				       d->dma_regs + 0x1000 * ch + IDMA_ENABLE);
		dev_warn(d->dev, DP_PFX "DMA channels %#x still busy: IDMA software reset\n", busy);
	}
	dev_err(d->dev, DP_PFX "DMA not idle (DECON %s, channels %#x busy): translation kept, domain stays on\n",
		run ? "running" : "stopped", busy);
	return -EBUSY;
}

/* Sol R3-S1: the teardown verdict, also for the SysMMU suspend callbacks */
static void dp_set_dma_busy(struct dpu_pwr *p, bool busy)
{
	if (p->dma_busy == busy)
		return;
	p->dma_busy = busy;
	if (p->d->iommu)
		exynos_iommu_master_dma_busy(p->d->dev, busy);
}

/*
 * sleep-3: pd-dpu off without the SysMMU/clock steps, for a screen on that
 * failed before the clock and the SysMMUs were confirmed (SysMMUs still
 * mpd_off, aclk not taken).
 */
/*
 * Sol R4-R6-S6: the refusal count and the fallback end only when a screen
 * off leaves the domain off (the stuck condition is over). No screen on,
 * blank request or resume ends them: the count only grows while the domain
 * stays stuck, so at most E9810_DP_STUCK_REFUSALS refusals, then every
 * suspend goes ahead (as s2idle).
 */
static void dp_fallback_clear(struct dpu_pwr *p, const char *what)
{
	if (p->fallback)
		dev_warn(p->d->dev, DP_PFX "suspend fallback ENDED after %llu ms: %s succeeded, deep sleep allowed again\n",
			 ktime_to_ms(ktime_get_boottime()) - p->fallback_since_ms, what);
	p->stuck_refusals = 0;
	p->stuck_hold = false;
	WRITE_ONCE(p->fallback, false);
}

/*
 * sleep-3 R3: aclk released, only on a powered domain or under the clock
 * fence (where the release is recorded, no CMU_DPU access)
 */
static void dp_clk_put(struct dpu_pwr *p)
{
	if (p->aclk_held) {
		clk_disable_unprepare(p->aclk);
		p->aclk_held = false;
	}
	p->ready &= ~E9810_RDY_CLK;
}

/*
 * Sol R3-S4: after a domain power-off attempt, the readiness must not claim
 * a domain that is gone: cal_pd_control() can fail and still leave the
 * domain off (PMU DPU_STATUS not 0xf), and then nothing is ready any more.
 */
static void dp_pd_off_settle(struct dpu_pwr *p)
{
	if (!dpu_hw_powered(p->d))
		p->ready = 0;
}

static int dp_domain_down_raw(struct dpu_pwr *p, const char **why)
{
	struct dpu_dev *d = p->d;
	int ret;

	/* our clock reference is released as on the full path (balanced aclk) */
	if (p->aclk_held)
		dp_step(p, E9810_ST_OFF_CLK, 1);
	dp_clk_put(p);
	dpu_regs_gate(d, true);
	exynos9810_clk_pd_fence(EXYNOS9810_CLK_PD_DPU, true);
	dp_step(p, E9810_ST_PD_OFF, 1);
	ret = cal_pd_control(p->cal_id, 0);
	if (!ret && dpu_hw_powered(d))
		ret = -EIO;
	if (ret)
		*why = "DPU domain off (cal_pd_control, raw)";
	else
		p->ready = 0;
	dp_pd_off_settle(p);
	return ret;
}

/*
 * sleep-3: aclk on as 4.9 runtime resume; the CMU_DPU user mux read back.
 * R3: a reference still held (domain found off behind our back) is reused.
 */
static int dp_clk_on(struct dpu_pwr *p)
{
	int ret;

	if (!p->aclk_held) {
		ret = clk_prepare_enable(p->aclk);
		if (ret)
			return ret;
		p->aclk_held = true;
	}
	if (!__clk_is_enabled(p->aclk_mux)) {
		dp_clk_put(p);
		return -EIO;
	}
	return 0;
}

/*
 * sleep-3 R1 (Sol R1-S2): the domain is powered (PMU read back) but its
 * clock is not confirmed: a failed domain off (aclk already released) or a
 * failed domain on/raw off. Nothing in BLK_DPU (DECON, DSIM, DPP/IDMA,
 * SysMMU, the lockless register readers) may run before the clock is back:
 * the clock fence is lifted only for the CMU_DPU access of aclk on + the
 * user-mux readback, and the register gate opens only once it is
 * confirmed. On a failure the fence goes back, the gate stays shut and
 * E9810_RDY_CLK stays clear: the caller takes the domain down raw (pd only,
 * no BLK_DPU access) or leaves it fenced for the next screen off.
 */
static int dp_recover_clk(struct dpu_pwr *p)
{
	struct dpu_dev *d = p->d;
	int ret;

	if (p->ready & E9810_RDY_CLK)
		return 0;
	if (dp_step(p, E9810_ST_RECOVER_CLK, p->ready))
		return -EIO;
	exynos9810_clk_pd_fence(EXYNOS9810_CLK_PD_DPU, false);
	ret = dp_clk_on(p);
	if (ret) {
		exynos9810_clk_pd_fence(EXYNOS9810_CLK_PD_DPU, true);
		dpu_regs_gate(d, true);
		dev_err(d->dev, DP_PFX "CMU_DPU clock (aclk / user mux) not confirmed on a powered domain: %d, no BLK_DPU access\n",
			ret);
		return ret;
	}
	p->ready |= E9810_RDY_CLK;
	dpu_regs_gate(d, false);
	return 0;
}

static int dp_domain(struct dpu_pwr *p, bool on, const char **why)
{
	struct dpu_dev *d = p->d;
	const char *w2 = NULL;
	int ret, r;

	if (!on) {
		/* Sol R2-S1: no bypass while a fetch may be outstanding */
		if (dp_step(p, E9810_ST_OFF_DMA, 0)) {
			*why = "DMA idle check: DPU not ready";
			return -EIO;
		}
		ret = dp_dma_idle(p);
		dp_set_dma_busy(p, ret != 0);
		if (ret) {
			*why = "DPU DMA not idle (translation kept, domain on)";
			return ret;
		}
		if (d->iommu) {
			dp_step(p, E9810_ST_OFF_SYSMMU, 0);
			ret = exynos_iommu_master_pd_off_prepare(d->dev);
			if (ret) {
				*why = "SysMMU power-off prepare";
				return ret;
			}
			p->ready &= ~E9810_RDY_MMU;
		}
		/* 4.9 DECON/DSIM runtime suspend: aclk off (user mux -> OSC) */
		dp_step(p, E9810_ST_OFF_CLK, 0);
		dp_clk_put(p);
		dpu_regs_gate(d, true);
		exynos9810_clk_pd_fence(EXYNOS9810_CLK_PD_DPU, true);
		dp_step(p, E9810_ST_PD_OFF, 0);
		ret = cal_pd_control(p->cal_id, 0);
		if (!ret && dpu_hw_powered(d))
			ret = -EIO;
		if (ret) {
			*why = "DPU domain off (cal_pd_control)";
			/*
			 * still powered: back to a working, translating DPU, but
			 * the clock first (Sol R1-S2). Without a confirmed clock
			 * the registers stay gated, the clocks fenced and the
			 * SysMMUs off; the retry's screen off recovers the clock
			 * or takes the domain down raw.
			 */
			if (dpu_hw_powered(d) && !dp_recover_clk(p)) {
				if (!d->iommu)
					p->ready |= E9810_RDY_MMU;
				else if (!dp_step(p, E9810_ST_SYSMMU, 1) &&
					 !exynos_iommu_master_pd_on_restore(d->dev))
					p->ready |= E9810_RDY_MMU;
				else
					dev_err(d->dev, DP_PFX "SysMMU restore after the failed domain off failed too\n");
			}
			dp_pd_off_settle(p);	/* failed, yet off: nothing ready (Sol R3-S4) */
			return ret;
		}
		p->ready = 0;
		p->nr_domain_off++;
		return 0;
	}

	/* sleep-3: 4.9 power-on order, each block confirmed before the next */
	dp_step(p, E9810_ST_PD_ON, p->cal_id);
	ret = cal_pd_control(p->cal_id, 1);
	if (!ret && !dpu_hw_powered(d))
		ret = -EIO;
	if (ret) {
		/* still off (or partly on: not readable): readers and clocks stay fenced */
		*why = "DPU domain on (cal_pd_control)";
		if (dpu_hw_powered(d) && dp_domain_down_raw(p, &w2))
			dev_err(d->dev, DP_PFX "domain off after the failed domain on: %s\n", w2);
		return ret;
	}
	p->ready = E9810_RDY_PD;
	p->nr_domain_on++;
	/* CMU_DPU (restored by CAL), then aclk: the user mux on, read back */
	dp_step(p, E9810_ST_CLK, 0);
	exynos9810_clk_pd_fence(EXYNOS9810_CLK_PD_DPU, false);
	ret = dp_clk_on(p);
	if (ret) {
		*why = "CMU_DPU clock (aclk / user mux) not confirmed";
		r = dp_domain_down_raw(p, &w2);
		if (r)
			dev_err(d->dev, DP_PFX "domain off after the clock failure: %s %d\n", w2, r);
		return ret;
	}
	p->ready |= E9810_RDY_CLK;
	dpu_regs_gate(d, false);
	if (d->iommu) {
		dp_step(p, E9810_ST_SYSMMU, 0);
		ret = exynos_iommu_master_pd_on_restore(d->dev);
		if (ret) {
			/* no scanout without translation: the domain off again, retried */
			*why = "SysMMU restore";
			r = dp_domain(p, false, &w2);
			if (r)
				dev_err(d->dev, DP_PFX "domain off after the failed SysMMU restore: %s %d\n",
					w2, r);
			return ret;
		}
	}
	p->ready |= E9810_RDY_MMU;
	return 0;
}

/* ---- transitions ------------------------------------------------------ */

static void dp_notify(unsigned long ev)
{
	mutex_lock(&dp_nb_lock);
	dp_disp_on = ev == EXYNOS9810_DISPLAY_ON;
	blocking_notifier_call_chain(&dp_notifier, ev, NULL);
	mutex_unlock(&dp_nb_lock);
}

/*
 * Screen off. p->lock held. A FAILED display (dark) goes through the same
 * steps; the panel tables only from a display that was on. hw_lock is held
 * for the whole sequence, with d->cmd_window set while panel commands go
 * out (dsim_cmd.c) and the TE trigger masked.
 */
static int dp_off(struct dpu_pwr *p, const char *who)
{
	struct dpu_dev *d = p->d;
	const char *why = NULL;
	struct pb_status sb;
	ktime_t t0 = ktime_get();
	int ret = 0, r;

	if (p->state == DP_OFF)
		return 0;
	mutex_lock(&d->commit_lock);	/* Sol R1-S3: no commit published meanwhile */
	mutex_lock(&d->panel_lock);
	mutex_lock(&d->hw_lock);
	dp_step(p, E9810_ST_OFF_START, p->state);
	if (!dpu_hw_powered(d)) {
		if (!p->domain) {
			why = "DPU domain unexpectedly off";
			ret = -EIO;
		}
		dp_set_dma_busy(p, false);	/* no DMA without power */
		/*
		 * Sol R3-S4: off, nothing is ready; the lockless readers stay out.
		 * Normally already so (our own domain off). Found off behind our
		 * back with aclk held: the reference stays (no CMU_DPU access on an
		 * unpowered domain) and the next screen on reuses it.
		 */
		dpu_regs_gate(d, true);
		if (p->domain)	/* no CMU_DPU read: the domain is off */
			exynos9810_clk_pd_fence_lost(EXYNOS9810_CLK_PD_DPU);
		if (p->aclk_held && (p->ready & E9810_RDY_CLK))
			dev_err(d->dev, DP_PFX "DPU domain found off with aclk held: reference kept for the next screen on\n");
		p->ready = 0;
		goto done;	/* domain level: already off */
	}
	p->ready = e9810_dp_off_ready(p->state == DP_ON, p->domain, p->ready);
	/*
	 * Sol R1-S2: a domain found on without a confirmed clock (a failed
	 * domain off/on): the clock before any BLK_DPU access (the trigger
	 * mask below is a DECON write), else the domain goes down raw without
	 * one. DECON is not running here: the clock is only lost after the
	 * DECON stop and the DMA idle check, or before any DECON start.
	 */
	if (!(p->ready & E9810_RDY_CLK) && dp_recover_clk(p)) {
		dp_phy_isolate(p);		/* PMU, not BLK_DPU */
		if (d->te_irq > 0 && !p->te_off) {
			disable_irq(d->te_irq);
			p->te_off = true;
		}
		ret = dp_domain_down_raw(p, &why);
		if (!ret) {
			dp_set_dma_busy(p, false);	/* no DMA without power */
			dev_warn(d->dev, DP_PFX "screen off (%s): clock not confirmed, domain taken off without BLK_DPU access\n",
				 who);
		}
		goto done;
	}
	if (p->state == DP_ON) {
		p->off_gc = decon_rd(d, GLOBAL_CONTROL);
		p->off_trig = decon_rd(d, HW_SW_TRIG_CONTROL);
		p->have_off = true;
	}
	dpu_hw_trigger(d, false);
	usleep_range(20000, 21000);	/* the frame in flight (60 Hz) */
	d->cmd_window = true;
	if (p->state == DP_ON) {
		struct pb_calib c;

		/*
		 * int12 (hw-2 key gate): level keys left on by an earlier
		 * sequence go off first; the screen off never waits for them.
		 */
		dpu_panel_keys_gate(d, true, "screen off");

		/*
		 * Brightness calibration while the panel is still awake, into a
		 * scratch copy: a failed read keeps the known-good one. Without
		 * any (Sol R1-S5) the screen stays on: every later screen on
		 * needs it. Retried while the screen should be off.
		 */
		pb_status_init(&sb);
		r = pb_prepare(d, &sb, &c);
		if (!r) {
			p->calib = c;
			p->calib_ok = true;
			p->calib_pending = false;
		}
		if (e9810_dp_off_gate(p->calib_ok, !r)) {
			p->calib_pending = true;	/* R3-S5: recovered by the retry */
			dpu_hw_trigger_restore(d, p->off_trig);
			d->cmd_window = false;
			mutex_unlock(&d->hw_lock);
			mutex_unlock(&d->panel_lock);
			mutex_unlock(&d->commit_lock);
			p->nr_off_refused++;
			p->last_err = "no panel calibration yet: screen kept on";
			dev_err(d->dev, DP_PFX "screen off (%s) REFUSED: no panel calibration (%d) yet, the screen stays on (retried)\n",
				who, r);
			return -EAGAIN;
		}
		/* brightness 0 through the 4.9 tables first, as Android's screen off */
		r = pb_send_off_level(d);
		if (r)
			dev_warn(d->dev, DP_PFX "brightness 0 before the screen off: %d (the screen off goes on)\n",
				 r);
		if (p->domain && !p->golden)
			dp_record_golden(p);
		if (p->domain)
			dp_record_frame(p);
	}
	r = dp_step(p, E9810_ST_OFF_DECON, 0);
	if (!r)
		r = dp_decon_stop(d);
	if (r) {
		why = "DECON stop";
		ret = r;
	}
	if (p->state == DP_ON && !dp_step(p, E9810_ST_OFF_PANEL, 0)) {
		r = dpu_panel_screen_off(d);	/* display off + sleep in (4.9 tables) */
		if (r && !ret) {
			why = "panel display off / sleep in";
			ret = r;
		}
	}
	d->cmd_window = false;
	pb_publish(0);
	if (!p->domain)
		goto done;
	/*
	 * Sol R2-S4: the DSIM stop (link writes, DPHY_STATUS polls) only with
	 * the reset select and the isolation release confirmed. Without them
	 * (a screen on that failed before them) the DSIM was not touched since
	 * the domain came on: nothing to stop, the PHY is isolated below (PMU).
	 */
	if (e9810_dp_step_ok(E9810_ST_OFF_DSIM, p->ready)) {
		r = dp_step(p, E9810_ST_OFF_DSIM, 0);
		if (!r)
			r = dp_dsim_stop(p);
		if (r && !ret) {
			why = "DSIM stop (clock lane / software reset)";
			ret = r;
		}
	}
	dp_phy_isolate(p);
	if (d->te_irq > 0 && !p->te_off) {
		disable_irq(d->te_irq);
		p->te_off = true;
	}
	/* sleep-3: SysMMUs and clock confirmed: the full off; else the raw one */
	r = (p->ready & E9810_RDY_MMU) ? dp_domain(p, false, &why) :
					 dp_domain_down_raw(p, &why);
	if (r && !ret)
		ret = r;
done:
	mutex_unlock(&d->hw_lock);
	mutex_unlock(&d->panel_lock);
	mutex_unlock(&d->commit_lock);
	p->last_off_us = ktime_us_delta(ktime_get(), t0);
	p->nr_off++;
	/* a display that did not go cleanly off is dark anyway: FAILED, retried */
	p->state = ret ? DP_FAILED : DP_OFF;
	if (!ret && (!p->domain || !dpu_hw_powered(d)))	/* the only clear: the domain is off */
		dp_fallback_clear(p, "a screen off");
	dpu_bc_mark(ret ? E9810_ST_OFF_FAIL : E9810_ST_OFF_DONE, ret);
	if (ret) {
		p->nr_fail++;
		p->last_err = why;
		dev_err(d->dev, DP_PFX "screen off (%s) FAILED at %s: %d (%u us, domain %s)\n",
			who, why, ret, p->last_off_us, dpu_hw_powered(d) ? "on" : "off");
	} else if (crownlte_loglimit(&dp_ll)) {
		dev_info(d->dev, DP_PFX "screen off (%s): %s level, %u us, domain %s\n",
			 who, p->domain ? "domain" : "panel", p->last_off_us,
			 dpu_hw_powered(d) ? "on" : "off");
	}
	dp_notify(EXYNOS9810_DISPLAY_OFF);
	return ret;
}

/* the trigger with TE triggering enabled, for the first frames */
static u32 dp_trig_run(u32 trig)
{
	return (trig | HW_TRIG_EN) & ~HW_TRIG_MASK_DECON;
}

/*
 * Sol R1-S6: after a failed screen on, undo the completed steps at once
 * (e9810_dp_unwind()): TE trigger masked, DECON stopped, the panel asleep,
 * DSIM stopped, the PHY isolated, TE IRQ off, SysMMUs off and the domain
 * off, then verify. The caller keeps the original error; cleanup failures
 * are logged and counted. hw_lock held.
 */
static void dp_unwind(struct dpu_pwr *p, unsigned int done)
{
	struct dpu_dev *d = p->d;
	unsigned int u = e9810_dp_unwind(done, p->domain, dpu_hw_powered(d));
	const char *w = NULL, *fail = NULL;
	int r, err = 0;

	dp_step(p, E9810_ST_UNWIND, u);
	/* sleep-3: undo only what a confirmed-ready block allows */
	if (!e9810_dp_step_ok(E9810_ST_OFF_DECON, p->ready))
		u &= ~(E9810_UNDO_TRIG | E9810_UNDO_DECON | E9810_UNDO_DSIM);
	if (!e9810_dp_step_ok(E9810_ST_OFF_PANEL, p->ready))
		u &= ~E9810_UNDO_PANEL;
	/* Sol R2-S4: no DSIM access without the reset select + isolation release */
	if (!e9810_dp_step_ok(E9810_ST_OFF_DSIM, p->ready))
		u &= ~E9810_UNDO_DSIM;
	if (u & E9810_UNDO_TRIG)
		dpu_hw_trigger(d, false);
	if (u & E9810_UNDO_DECON) {
		r = dp_decon_stop(d);
		if (r && !err) {
			err = r;
			fail = "DECON stop";
		}
	}
	if (u & E9810_UNDO_PANEL) {
		d->cmd_window = true;
		r = dpu_panel_screen_off(d);
		d->cmd_window = false;
		if (r && !err) {
			err = r;
			fail = "panel display off / sleep in";
		}
	}
	if (u & E9810_UNDO_DSIM) {
		r = dp_dsim_stop(p);
		if (r && !err) {
			err = r;
			fail = "DSIM stop";
		}
	}
	if (u & E9810_UNDO_PHY) {
		/* Sol R3-S4: ISO/LINK/HS cleared here too, as in dp_off() */
		r = dp_phy_isolate(p);
		if (r && !err) {
			err = r;
			fail = "MIPI PHY isolation";
		}
	}
	if ((u & E9810_UNDO_TE) && d->te_irq > 0 && !p->te_off) {
		disable_irq(d->te_irq);
		p->te_off = true;
	}
	if (u & E9810_UNDO_DOMAIN) {
		/* SysMMUs/clock confirmed: the full off; else the raw domain off */
		r = (p->ready & E9810_RDY_MMU) ? dp_domain(p, false, &w) :
						 dp_domain_down_raw(p, &w);
		if (r && !err) {
			err = r;
			fail = w;
		}
	}
	/* verified end state: domain off (domain level) / DECON not running */
	if (!err && (p->domain ? dpu_hw_powered(d) :
		     ((p->ready & E9810_RDY_CLK) &&
		      (decon_rd(d, GLOBAL_CONTROL) & GLOBAL_CONTROL_RUN_STATUS)))) {
		err = -EIO;
		fail = p->domain ? "domain still on" : "DECON still running";
	}
	p->nr_unwind++;
	if (err) {
		p->nr_unwind_fail++;
		dev_err(d->dev, DP_PFX "screen on unwind (steps %#x, undo %#x): cleanup FAILED at %s: %d (domain %s)\n",
			done, u, fail, err, dpu_hw_powered(d) ? "on" : "off");
	} else {
		dev_warn(d->dev, DP_PFX "screen on unwind (steps %#x, undo %#x): stopped, panel asleep%s\n",
			 done, u, p->domain ? ", PHY isolated, domain off" : "");
	}
}

static int dp_on(struct dpu_pwr *p, const char *who)
{
	struct dpu_dev *d = p->d;
	const char *why = NULL;
	struct pb_status sa;
	unsigned int done = 0;
	bool keyrec;
	u32 fc;
	ktime_t t0 = ktime_get();
	int ret, i;

	if (p->state == DP_ON)
		return 0;
	pb_status_init(&sa);
	if (!p->calib_ok || !p->have_off || (p->domain && !p->golden)) {
		why = "no recorded panel calibration / DECON state / SBoot configuration";
		ret = -ENODATA;
		goto fail_unlocked;
	}
	mutex_lock(&d->commit_lock);	/* Sol R1-S3: d->active stays put */
	mutex_lock(&d->panel_lock);
	mutex_lock(&d->hw_lock);
	dp_step(p, E9810_ST_ON_START, p->state);
	if (!p->domain) {
		p->ready = dpu_hw_powered(d) ? E9810_RDY_ALL : 0;	/* never cycled */
		if (p->ready)
			dpu_regs_gate(d, false);	/* R3: shut only if found off */
	}
	if (p->domain) {
		if (!dpu_hw_powered(d)) {
			ret = dp_domain(p, true, &why);
			if (ret)
				goto fail;
		} else if (!(p->ready & E9810_RDY_MMU)) {
			/* found on (a failed off): nothing confirmed, take it down first */
			why = "DPU domain found on without confirmed blocks";
			ret = -EIO;
			goto fail;
		}
		done |= E9810_DP_DOMAIN;
		done |= E9810_DP_TE;
		dp_step(p, E9810_ST_TE, d->te_irq);
		if (d->te_irq > 0 && p->te_off) {
			enable_irq(d->te_irq);
			p->te_off = false;
		}
		/*
		 * 4.9 _dsim_enable(): link up to LP-11, panel reset, HS clock.
		 * E9810_DP_DSIM is set inside, at the first DSIM access (Sol R2-S4).
		 */
		ret = dp_dsim_init(p, &done, &why);
		if (ret)
			goto fail;
		/*
		 * DECON/windows set up here, before the panel reset and sleep out;
		 * 4.9 runs decon_reg_init() after the panel sleepout and programs
		 * the windows at the first update. DECON is not enabled until
		 * decon-start, after the panel init, in both. Kept as is: this
		 * order passed on hardware (sleep3-r1 trial, sleep-3.md section 10).
		 */
		ret = dp_decon_init(p);
		if (!ret)
			ret = dp_windows(p);
		if (ret) {
			why = "DECON / windows: not ready";
			goto fail;
		}
		ret = dp_step(p, E9810_ST_PANEL_RESET, 0);
		if (!ret)
			ret = dpu_panel_screen_reset(d);
		if (ret) {
			why = "panel reset pulse";
			goto fail;
		}
		/* int12: the pulse cleared the level keys; a pending key recovery ends */
		dpu_panel_keys_after_reset(d);
		ret = dp_dsim_start(p, &why);
		if (ret)
			goto fail;
	} else if (!dpu_hw_powered(d)) {
		why = "DPU domain unexpectedly off";
		ret = -EIO;
		goto fail;
	}
	/* panel sleep out: init table with DSC/PPS, PANEL_SET_BL_SEQ, COPR */
	ret = dp_step(p, E9810_ST_PANEL_INIT, 0);
	if (ret) {
		why = "panel init: DSIM not ready";
		goto fail;
	}
	dpu_hw_trigger(d, false);
	done |= E9810_DP_PANEL;
	d->cmd_window = true;
	/* int12 (hw-2 key gate): panel level (no reset pulse) keys off first */
	dpu_panel_keys_gate(d, true, "screen on");
	ret = dpu_panel_screen_on_init(d, &p->calib);
	d->cmd_window = false;
	if (ret) {
		why = "panel init table";
		goto fail;
	}
	/* 4.9 decon_reg_start(), then the display on at the first frame */
	ret = dp_step(p, E9810_ST_DECON_START, 0);
	if (ret) {
		why = "DECON start: not ready";
		goto fail;
	}
	fc = dpu_hw_frame_count(d);
	done |= E9810_DP_DECON;
	ret = dp_decon_start(p, dp_trig_run(p->off_trig), &why);
	if (ret)
		goto fail;
	dp_step(p, E9810_ST_FRAME, fc);
	for (i = 0; i < DP_FRAME_MS / 2; i++) {
		if (dpu_hw_frame_count(d) != fc)
			break;
		usleep_range(2000, 2100);
	}
	if (dpu_hw_frame_count(d) == fc) {
		why = "no frame after the DECON start";
		ret = -ETIMEDOUT;
		goto fail;
	}
	dpu_hw_trigger(d, false);
	usleep_range(20000, 21000);	/* that frame completes */
	ret = dp_step(p, E9810_ST_DISPLAY_ON, 0);
	if (ret) {
		why = "display on: not ready";
		goto fail;
	}
	done |= E9810_DP_LIT;
	d->cmd_window = true;
	ret = dpu_panel_screen_on_display(d);
	if (!ret)
		ret = pb_status_read(d, &sa);
	d->cmd_window = false;
	if (ret) {
		why = "panel display on / status read";
		goto fail;
	}
	if ((sa.pm[0] & 0x7c) != 0x1c) {
		why = "panel RDDPM not normal display after the display on";
		ret = -EIO;
		goto fail;
	}
	dpu_hw_trigger_restore(d, p->off_trig);
	dpu_bc_mark(E9810_ST_ON_DONE, p->ready);
	/*
	 * Sol R5/R6-S6: no fallback clear here. A screen on (the retry's, a
	 * duplicate unblank, the resume's) succeeds on the retained domain and
	 * proves nothing about the stuck domain off; clearing then restarted
	 * the count at every suspend: never the fallback. Only a screen off
	 * that leaves the domain off clears it (dp_off()).
	 */
	mutex_unlock(&d->hw_lock);
	/* int12: a key recovery deferred while the screen was off runs now (panel level) */
	keyrec = d->pr_cause_keys;
	mutex_unlock(&d->panel_lock);
	mutex_unlock(&d->commit_lock);
	pb_publish(d->pb_level);
	p->state = DP_ON;
	p->retries = 0;
	p->nr_on++;
	p->last_on_us = ktime_us_delta(ktime_get(), t0);
	if (crownlte_loglimit(&dp_ll))
		dev_info(d->dev, DP_PFX "screen on (%s): %s level, %u us, RDDPM %#04x\n",
			 who, p->domain ? "domain" : "panel", p->last_on_us, sa.pm[0]);
	if (keyrec)
		mod_delayed_work(system_long_wq, &d->pr_work, 0);
	/*
	 * int12 (hw-2): 4.9 mdnie_enable() -> mdnie_update() after the display
	 * on: the panel went through sleep in/out (and a reset at the domain
	 * level), its mDNIe registers are at their defaults: resend (queued,
	 * runs after the locks; it waited quietly while the screen was off).
	 */
	dpu_panel_mdnie_event(d, DPU_MDNIE_EV_PANEL_RESET);
	dp_notify(EXYNOS9810_DISPLAY_ON);
	return 0;

fail:
	d->cmd_window = false;
	/* Sol R1-S6: back to stopped / asleep / isolated / domain off now */
	dp_unwind(p, done);
	mutex_unlock(&d->hw_lock);
	mutex_unlock(&d->panel_lock);
	mutex_unlock(&d->commit_lock);
fail_unlocked:
	dpu_bc_mark(E9810_ST_ON_FAIL, -ret);
	p->state = DP_FAILED;
	p->nr_fail++;
	p->last_err = why;
	dev_err(d->dev, DP_PFX "screen on (%s) FAILED at %s: %d (RDDPM %#04x, steps %#x); display dark, retry scheduled\n",
		who, why, ret, sa.pm[0], done);
	return ret;
}

/*
 * Sol R3-S5: the calibration alone (screen wanted on, a first off was
 * refused), in a DECON command window; p->lock held.
 */
static int dp_calibrate(struct dpu_pwr *p)
{
	struct dpu_dev *d = p->d;
	struct pb_status sb;
	struct pb_calib c;
	u32 trig = 0;
	int r;

	mutex_lock(&d->panel_lock);
	r = dpu_cmd_window_begin(d, &trig);
	if (!r) {
		r = dpu_dsim_check(d);
		if (!r) {
			dpu_dsim_clear_status(d);
			pb_status_init(&sb);
			r = pb_prepare(d, &sb, &c);
		}
		dpu_cmd_window_end(d, trig);
	}
	mutex_unlock(&d->panel_lock);
	if (!r) {
		p->calib = c;
		p->calib_ok = true;
		p->calib_pending = false;
	}
	dev_info(d->dev, DP_PFX "calibration recovery: %d%s\n", r,
		 r ? ", retried" : ": screen off possible again");
	return r;
}

#define DP_WS_SLACK_MS		200

/*
 * One deadline per backoff step (retry_at), kept across cancellations by
 * system suspend attempts (Sol R3-S5). While a recovery that keeps the
 * system from sleeping is pending (calibration, DMA not idle), a wakeup
 * source is held until just after that retry, so repeated suspend attempts
 * (autosleep, Android's suspend service) wait instead of spinning on the
 * DECON-F suspend refusal. p->lock held.
 */
static void dp_schedule_retry(struct dpu_pwr *p)
{
	unsigned long now = jiffies, delay;

	/*
	 * Sol R4-S6: between an accepted system suspend and its resume nothing
	 * is armed (timers run during s2idle, and the domain may be on in the
	 * fallback): dpu_power_resume() re-arms with the kept deadline. No
	 * wakeup source either: it would abort the suspend it was accepted for.
	 */
	if (p->sys_suspended) {
		if (p->ws)
			__pm_relax(p->ws);
		return;
	}
	if (p->stopped || !e9810_dp_retry_needed(p->state == DP_ON, p->state == DP_FAILED,
						 p->want_on, p->calib_pending)) {
		p->retry_armed = false;
		if (p->ws)
			__pm_relax(p->ws);
		return;
	}
	if (!p->retry_armed) {
		p->retry_at = now + msecs_to_jiffies(e9810_dp_retry_ms(p->retries));
		p->retry_armed = true;
	}
	delay = time_after(p->retry_at, now) ? p->retry_at - now : 0;
	mod_delayed_work(system_wq, &p->retry_work, delay);
	/*
	 * R4: a stuck domain holds only from a refusal to its retry (a failed
	 * retry does not renew it), released in the fallback (sleep wins); the
	 * retry still runs on its backoff
	 */
	if (p->ws && e9810_dp_hold_suspend(p->calib_pending,
					   p->stuck_hold && (p->dma_busy ||
					   (p->domain && p->state != DP_ON && dpu_hw_powered(p->d))),
					   p->fallback))
		pm_wakeup_ws_event(p->ws, jiffies_to_msecs(delay) + DP_WS_SLACK_MS, false);
	else if (p->ws)
		__pm_relax(p->ws);
}

/* FAILED with the screen wanted on: a full off/on cycle */
static void dp_retry_work(struct work_struct *work)
{
	struct dpu_pwr *p = container_of(to_delayed_work(work), struct dpu_pwr,
					 retry_work);

	mutex_lock(&p->lock);
	if (p->sys_suspended) {
		/* R4: never across a system suspend; the resume re-arms it */
		mutex_unlock(&p->lock);
		return;
	}
	p->retry_armed = false;		/* this deadline is consumed */
	p->stuck_hold = false;		/* R4: the refusal it held for is answered */
	if (p->state == DP_FAILED && p->want_on && !p->suspended_on && !p->stopped) {
		p->retries++;
		p->nr_retry++;
		dev_warn(p->d->dev, DP_PFX "retry %u of the screen on\n", p->retries);
		dp_off(p, "retry");	/* whatever is still up goes down first */
		dp_on(p, "retry");
		dp_schedule_retry(p);
	} else if (p->state != DP_OFF && !p->want_on && !p->stopped) {
		/* a refused (S5) or failed screen off: to a clean off */
		p->retries++;
		p->nr_retry++;
		dev_warn(p->d->dev, DP_PFX "retry %u of the screen off\n", p->retries);
		if (!dp_off(p, "retry"))
			p->retries = 0;
		dp_schedule_retry(p);
	} else if (p->state == DP_ON && p->calib_pending && !p->stopped) {
		/* R3-S5: the screen stays on (wanted): the calibration alone */
		p->retries++;
		p->nr_retry++;
		if (!dp_calibrate(p))
			p->retries = 0;
		dp_schedule_retry(p);
	} else {
		dp_schedule_retry(p);	/* re-evaluate (relaxes the wakeup source) */
	}
	mutex_unlock(&p->lock);
}

/* ---- entry points (decon_drv.c) --------------------------------------- */

int dpu_power_set(struct dpu_dev *d, bool on, const char *who)
{
	struct dpu_pwr *p = d->pwr;
	int ret;

	if (!p)
		return -ENODEV;
	cancel_delayed_work_sync(&p->retry_work);
	mutex_lock(&p->lock);
	if (p->stopped) {
		mutex_unlock(&p->lock);
		return -ENODEV;
	}
	p->want_on = on;
	/* from FAILED, whatever is still up goes down first (as the retry) */
	if (on && p->state == DP_FAILED)
		dp_off(p, who);
	ret = on ? dp_on(p, who) : dp_off(p, who);
	if (!ret)
		p->retries = 0;
	/*
	 * Sol R6-S6: no fallback clear for any screen on. The R5 "fresh"
	 * request (screen not on) was also every duplicate unblank after a
	 * refused suspend (fb_blank() forwards them), which restarted the
	 * count at every suspend. Only a screen off that leaves the domain
	 * off ends it (dp_off()).
	 */
	dp_schedule_retry(p);	/* FAILED, refused off, pending calibration, or nothing */
	mutex_unlock(&p->lock);
	/* a display-only failure: the caller (blank, PM) goes on */
	return ret;
}

/* the system PM screen off; the trial work is not cancelled (it calls this) */
/*
 * -EAGAIN: the screen off was refused (S5: no panel calibration yet), the
 * screen is still lit. -EBUSY (Sol R3-S1): the teardown could not
 * establish DMA idle, the domain stays on with translation (the SysMMUs
 * refuse their suspend too). Either way the system suspend is aborted, the
 * retry keeps its deadline and runs while awake, and a wakeup source holds
 * off further suspend attempts until it (R3-S5).
 *
 * Sol R4-S6 (owner policy: sleep wins over one failing subsystem): a domain
 * stuck on refuses at most E9810_DP_STUCK_REFUSALS suspends in a row. Then
 * the fallback: the sleep driver vetoes deep (display-domain-on, it asks
 * dpu_power_fallback() before anything suspends) and the s2idle it picks
 * goes ahead with the domain on. s2idle keeps every domain powered, so the
 * readiness and the aclk reference stay true; the screen off got as far as
 * its confirmed steps (panel asleep, DECON stopped, DSIM stopped, PHY
 * isolated); the SysMMUs bypass on an idle DMA or keep translating across
 * s2idle when it is not idle. A deep request with the domain on is still
 * refused. No retry and no register access until the resume.
 */
static int dp_suspend(struct dpu_pwr *p)
{
	int ret = 0, r = 0;
	bool left_on, s2idle = pm_suspend_target_state == PM_SUSPEND_TO_IDLE;

	cancel_delayed_work_sync(&p->retry_work);	/* retry_at is kept */
	mutex_lock(&p->lock);
	if (!p->stopped) {
		p->suspended_on = p->want_on;
		if (p->state != DP_OFF)
			r = dp_off(p, "system suspend");
		/* sleep-3 R3: any screen off that left the domain on (not only DMA busy) */
		left_on = p->domain && dpu_hw_powered(p->d);
		if (e9810_dp_suspend_abort(r == -EAGAIN, left_on, p->stuck_refusals, s2idle)) {
			p->suspended_on = false;	/* no resume callback follows */
			ret = r == -EAGAIN ? -EAGAIN : -EBUSY;
			if (r != -EAGAIN && left_on && !p->fallback) {
				p->stuck_refusals++;
				p->stuck_hold = true;	/* attempts wait for the retry */
				if (e9810_dp_fallback(p->stuck_refusals)) {
					WRITE_ONCE(p->fallback, true);
					p->nr_fallback++;
					p->fallback_since_ms = ktime_to_ms(ktime_get_boottime());
					dev_err(p->d->dev, DP_PFX "suspend FALLBACK: pd-dpu stuck on after %u refused system suspends (%s): deep sleep vetoed (display-domain-on), the next suspends go ahead as s2idle with the domain on; the domain off keeps retrying (backoff), the wakeup hold is released\n",
						p->stuck_refusals,
						p->last_err ? p->last_err : "-");
				}
			}
		} else if (left_on) {
			p->nr_fallback_sleeps++;
			dev_warn_ratelimited(p->d->dev, DP_PFX "system suspend with pd-dpu ON (fallback #%u, s2idle): screen off as far as confirmed (ready %#x), retried after the resume\n",
					     p->nr_fallback_sleeps, p->ready);
		}
		if (!ret)
			p->sys_suspended = true;	/* until dpu_power_resume() */
		dp_schedule_retry(p);
	}
	mutex_unlock(&p->lock);
	return ret;
}

/*
 * system suspend: the screen is always off before a system sleep (4.9). A
 * running trial is waited for (it ends with the screen on) and not re-run.
 */
int dpu_power_suspend(struct dpu_dev *d)
{
	struct dpu_pwr *p = d->pwr;
	int ret;

	if (!p)
		return 0;
	cancel_delayed_work_sync(&p->trial_work);
	/*
	 * Sol R2-S5: a refused screen off aborts the system suspend (the PM
	 * core resumes what already suspended) instead of sleeping lit
	 */
	ret = dp_suspend(p);
	if (ret) {
		dev_err(d->dev, DP_PFX "system suspend ABORTED: %s (%s; stuck refusals %u of %u, then s2idle fallback); retried while awake\n",
			ret == -EAGAIN ? "the screen cannot go off yet (no panel calibration)" :
			"the screen off left the DPU domain on",
			READ_ONCE(p->last_err) ? READ_ONCE(p->last_err) : "-",
			READ_ONCE(p->stuck_refusals), E9810_DP_STUCK_REFUSALS);
		return -EBUSY;
	}
	return 0;
}

int dpu_power_resume(struct dpu_dev *d)
{
	struct dpu_pwr *p = d->pwr;

	if (!p)
		return 0;
	mutex_lock(&p->lock);
	p->sys_suspended = false;	/* R4: retries and register access again */
	if (p->suspended_on && !p->stopped) {
		p->suspended_on = false;
		/* R6: the fallback outlives the resume while the domain stays stuck */
		if (dp_on(p, "system resume"))
			dp_schedule_retry(p);
	}
	dp_schedule_retry(p);	/* refused/failed off, pending calibration, or nothing */
	mutex_unlock(&p->lock);
	return 0;
}

/* 2: the display can power its domain off for a deep sleep (sleep driver) */
int dpu_power_deep_capable(struct dpu_dev *d)
{
	struct dpu_pwr *p = d->pwr;

	return p && p->domain ? 2 : 0;
}

bool dpu_power_off_now(struct dpu_dev *d)
{
	struct dpu_pwr *p = d->pwr;

	return p && READ_ONCE(p->state) != DP_ON;
}

/*
 * Sol R4-S6: 1 while the suspend fallback is on (pd-dpu stuck on, deep
 * vetoed by the sleep driver as display-domain-on), 0 otherwise. Any
 * context (the sleep driver's arbiter, before anything suspends).
 */
int dpu_power_fallback(struct dpu_dev *d)
{
	struct dpu_pwr *p = d->pwr;

	return p && READ_ONCE(p->fallback);
}

/* sysfs display_power_fallback */
ssize_t dpu_power_fallback_show(struct dpu_dev *d, char *buf)
{
	struct dpu_pwr *p = d->pwr;
	bool on;

	if (!p)
		return sysfs_emit(buf, "0 (no samsung,display-power-control)\n");
	on = READ_ONCE(p->fallback);
	return sysfs_emit(buf, "%d stuck_refusals %u of %u since_ms %llu entered %u fallback_sleeps %u domain %s\n",
			  on, READ_ONCE(p->stuck_refusals), E9810_DP_STUCK_REFUSALS,
			  on ? ktime_to_ms(ktime_get_boottime()) - READ_ONCE(p->fallback_since_ms) : 0ULL,
			  READ_ONCE(p->nr_fallback), READ_ONCE(p->nr_fallback_sleeps),
			  dpu_hw_powered(d) ? "on" : "off");
}

/* ---- trial (samsung,display-power-trial-ms) ---------------------------- */

static void dp_trial_line(struct dpu_pwr *p, const char *what, bool pass, int ret)
{
	if (pass)
		p->trial_pass++;
	else
		p->trial_fail++;
	dev_info(p->d->dev, DP_PFX "trial %s: %s (%d; state %s, domain %s, off %u us, on %u us, last error %s)\n",
		 what, pass ? "PASS" : "FAIL", ret, dp_state_name[p->state],
		 dpu_hw_powered(p->d) ? "on" : "off", p->last_off_us, p->last_on_us,
		 p->last_err ? p->last_err : "-");
}

/*
 * 1. one screen off / on cycle; 2. screen off, then this driver's system
 * PM suspend and resume callbacks as a system sleep runs them (the display
 * must stay off, the domain off at the domain level), then screen on.
 */
static void dp_trial_work(struct work_struct *work)
{
	struct dpu_pwr *p = container_of(to_delayed_work(work), struct dpu_pwr,
					 trial_work);
	struct dpu_dev *d = p->d;
	bool off_ok;
	int r1, r2;

	/*
	 * integration-12: one timed trial at a time (crownlte-trial.h): not
	 * during another trial's window (idle-stats, audio/GPU PM, hw2
	 * thermal); tried again every DP_TRIAL_WAIT_MS.
	 */
	if (!crownlte_trial_claim(dp_trial_who)) {
		if (!p->trial_waits++)
			dev_info(d->dev, DP_PFX "trial waits for the %s trial to end\n",
				 crownlte_trial_holder() ?: "other");
		schedule_delayed_work(&p->trial_work, msecs_to_jiffies(DP_TRIAL_WAIT_MS));
		return;
	}
	dev_info(d->dev, DP_PFX "trial start: the screen goes dark for 5 s, comes back, then dark again for ~10 s\n");
	r1 = dpu_power_set(d, false, "trial");
	off_ok = !r1 && (!p->domain || !dpu_hw_powered(d));
	msleep(5000);
	r2 = dpu_power_set(d, true, "trial");
	dp_trial_line(p, "1 screen off/on", off_ok && !r2 && p->state == DP_ON, r1 ? r1 : r2);

	msleep(5000);
	r1 = dpu_power_set(d, false, "trial");
	dp_suspend(p);		/* dpu_power_suspend() without cancelling this work */
	off_ok = !r1 && p->state == DP_OFF && (!p->domain || !dpu_hw_powered(d));
	msleep(5000);
	dpu_power_resume(d);
	off_ok = off_ok && p->state == DP_OFF;	/* was off before: stays off */
	r2 = dpu_power_set(d, true, "trial");
	dp_trial_line(p, "2 suspend/resume with the screen off", off_ok && !r2 &&
		      p->state == DP_ON, r1 ? r1 : r2);
	dev_info(d->dev, DP_PFX "trial done: %u PASS %u FAIL\n", p->trial_pass, p->trial_fail);
	crownlte_trial_release(dp_trial_who);
}

ssize_t dpu_power_show(struct dpu_dev *d, char *buf)
{
	struct dpu_pwr *p = d->pwr;

	if (!p)
		return sysfs_emit(buf, "off (no samsung,display-power-control)\n");
	return sysfs_emit(buf, "state %s want_on %d level %s domain %s off %u on %u failed %u retries %u domain_off %u domain_on %u last_off_us %u last_on_us %u last_error %s trial_pass %u trial_fail %u brightness %u request %u floor %u sent %u failed %u deferred %u same %u rate %u off_refused %u unwind %u unwind_failed %u fallback %d stuck_refusals %u fallback_entered %u fallback_sleeps %u\n",
			  dp_state_name[READ_ONCE(p->state)], p->want_on,
			  p->domain ? "domain" : "panel",
			  dpu_hw_powered(d) ? "on" : "off", p->nr_off, p->nr_on,
			  p->nr_fail, p->nr_retry, p->nr_domain_off, p->nr_domain_on,
			  p->last_off_us, p->last_on_us,
			  p->last_err ? p->last_err : "-", p->trial_pass, p->trial_fail,
			  d->pb_level, READ_ONCE(d->pb_req), d->pb_floor, d->pb_nset,
			  d->pb_nset_fail, d->pb_nset_deferred, d->pb_nset_same,
			  d->pb_nset_rate, p->nr_off_refused, p->nr_unwind, p->nr_unwind_fail,
			  READ_ONCE(p->fallback), READ_ONCE(p->stuck_refusals), p->nr_fallback,
			  p->nr_fallback_sleeps);
}

int dpu_power_init(struct dpu_dev *d)
{
	struct device_node *np = d->dev->of_node;
	struct platform_device *pdev = to_platform_device(d->dev);
	struct resource *r;
	struct dpu_pwr *p;
	int ret;

	if (!of_property_read_bool(np, "samsung,display-power-control"))
		return 0;
	if (!d->dsim || !d->pr_level)
		return dev_err_probe(d->dev, -EINVAL, DP_PFX "needs the DSIM command path and the panel tables (panel_bright, panel_recovery)\n");
	p = devm_kzalloc(d->dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->d = d;
	p->ready = E9810_RDY_ALL;	/* SBoot left the screen on */
	mutex_init(&p->lock);
	/* sleep-3: report the previous boot's steps, start this boot's ring */
	if (dpu_bc_init(d->dev))
		dev_warn(d->dev, DP_PFX "no breadcrumb ring (DT samsung,dpu-breadcrumb): steps go to the console only\n");
	INIT_DELAYED_WORK(&p->retry_work, dp_retry_work);
	INIT_DELAYED_WORK(&p->trial_work, dp_trial_work);
	p->state = DP_ON;
	p->want_on = true;
	p->domain = of_property_read_bool(np, "samsung,display-power-off-domain");
	if (p->domain) {
		if (of_property_read_u32(np, "samsung,dpu-pd-cal-id", &p->cal_id) ||
		    of_property_read_u32(np, "samsung,dpu-pd-need-smc", &p->need_smc) ||
		    of_property_read_u32(np, "samsung,dsim-phy-isolation", &p->phy_iso) ||
		    p->cal_id != 0xb1380004 || p->need_smc != 0x16010204 ||
		    p->phy_iso != 0x70c)
			return dev_err_probe(d->dev, -EINVAL, DP_PFX "domain level needs the 4.9 pd-dpu cal_id 0xb1380004, need_smc 0x16010204 and MIPI PHY isolation 0x70c\n");
		r = platform_get_resource_byname(pdev, IORESOURCE_MEM, "dsim-phy");
		p->phy = r ? devm_ioremap(d->dev, r->start, resource_size(r)) : NULL;
		r = platform_get_resource_byname(pdev, IORESOURCE_MEM, "sysreg");
		/*
		 * sleep-3: "sysreg" must be 4.9's disp_ss window (0x16011000:
		 * MIPI_PHY_CON +0x8, TE_QACTIVE_PLL_EN +0x10). The sleep-2 DT
		 * mapped 0x16010000 (wrong page: the DPHY reset select was never
		 * released). Without it, or without aclk, the screen off keeps
		 * the domain on (panel level): safe, never a DPHY in reset.
		 */
		if (!r || r->start != DP_DISP_SS || resource_size(r) < 0x14) {
			dev_err(d->dev, DP_PFX "\"sysreg\" window %#llx is not 4.9 disp_ss %#x: domain level refused (old DT), panel level\n",
				r ? (unsigned long long)r->start : 0ULL, DP_DISP_SS);
			p->domain = false;
		}
		p->aclk = devm_clk_get(d->dev, "aclk");
		if (p->domain && IS_ERR(p->aclk)) {
			dev_err(d->dev, DP_PFX "no aclk (GATE_DPU) in DT (%ld): domain level refused, panel level\n",
				PTR_ERR(p->aclk));
			p->domain = false;
		}
	}
	if (p->domain) {
		p->sysreg = devm_ioremap(d->dev, r->start, resource_size(r));
		p->aclk_mux = clk_get_parent(p->aclk);
		if (!p->phy || !p->sysreg || !p->aclk_mux)
			return dev_err_probe(d->dev, -EINVAL, DP_PFX "domain level needs the \"dsim-phy\" and \"sysreg\" register windows and the aclk parent\n");
		/*
		 * the domain is on (SBoot): 4.9 runtime resume took aclk at probe.
		 * sleep-3 R1: unlike dp_clk_on(), the reference stays when the user
		 * mux does not read back: releasing it would switch the CMU_DPU user
		 * mux to OSC under the display SBoot left scanning out, unless another
		 * consumer holds it (sleep-3 released it after the CAL readback, which
		 * read 0 for every mux: R1-S1).
		 */
		ret = clk_prepare_enable(p->aclk);
		p->aclk_held = !ret;
		if (!ret && !__clk_is_enabled(p->aclk_mux))
			ret = -EIO;
		if (ret)
			return dev_err_probe(d->dev, ret, DP_PFX "aclk (GATE_DPU / user mux) not confirmed at probe\n");
		ret = cal_pd_set_smc_id(p->cal_id, p->need_smc);
		if (ret)
			return dev_err_probe(d->dev, -ENODEV, DP_PFX "cal_pd_set_smc_id: %d\n", ret);
	}
	of_property_read_u32(np, "samsung,display-power-trial-ms", &p->trial_ms);
	/* R3-S5: holds suspend attempts off until a pending recovery retry */
	p->ws = wakeup_source_register(d->dev, "dpu-display-recovery");
	if (!p->ws)
		dev_warn(d->dev, DP_PFX "no wakeup source: suspend attempts are not held off during a recovery\n");
	d->pwr = p;
	WRITE_ONCE(dp_global, p);
	if (p->trial_ms) {
		u64 now = ktime_to_ms(ktime_get_boottime());

		schedule_delayed_work(&p->trial_work, msecs_to_jiffies(p->trial_ms > now ?
								       p->trial_ms - now : 0));
	}
	dev_info(d->dev, DP_PFX "%s level: blank and system suspend turn the screen off as 4.9 (panel display off + sleep in, DECON stop%s); no PMIC write%s\n",
		 p->domain ? "domain" : "panel",
		 p->domain ? ", DSIM stop, MIPI PHY isolated, pd-dpu off via cal_pd_control" : "",
		 p->trial_ms ? ", trial scheduled" : "");
	return 0;
}

void dpu_power_stop(struct dpu_dev *d)
{
	struct dpu_pwr *p = d->pwr;

	if (!p)
		return;
	cancel_delayed_work_sync(&p->trial_work);
	mutex_lock(&p->lock);
	/*
	 * Screen off at shutdown: it stays off (SBoot initialises the display
	 * at the next boot). The runtime-PM reference was never given back
	 * (S1), so the teardown has nothing to rebalance.
	 */
	p->stopped = true;
	mutex_unlock(&p->lock);
	cancel_delayed_work_sync(&p->retry_work);
	WRITE_ONCE(dp_global, NULL);
	if (p->ws) {
		wakeup_source_unregister(p->ws);
		p->ws = NULL;
	}
}
