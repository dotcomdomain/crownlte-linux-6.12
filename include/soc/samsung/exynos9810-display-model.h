/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte sleep-2: the pure decisions of the screen off/on path
 * (dpu_power.c), the brightness worker (panel_bright.c) and touch sensing
 * (sec_ts_y771.c), shared with the host state-machine model
 * tools/testing/crownlte/display-model-test.c. No kernel dependency: only
 * static inline functions on plain integers.
 * Documentation/crownlte/sleep-2.md section 12 (Sol R1).
 */
#ifndef __SOC_SAMSUNG_EXYNOS9810_DISPLAY_MODEL_H
#define __SOC_SAMSUNG_EXYNOS9810_DISPLAY_MODEL_H

/* ---- screen on: completed steps and their unwind (Sol R1-S6) ---------- */

/* steps of dp_on(), set before each is attempted (it may be half done) */
enum {
	E9810_DP_DOMAIN	= 1 << 0,	/* pd-dpu on (or found on), SysMMUs restored */
	E9810_DP_TE	= 1 << 1,	/* TE IRQ enabled */
	/*
	 * DSIM link registers touched: set at the DSIM reset step, i.e. only
	 * after the DPHY reset select and the PHY isolation release were read
	 * back (sleep-3 R2, Sol R2-S4)
	 */
	E9810_DP_DSIM	= 1 << 2,
	E9810_DP_PANEL	= 1 << 3,	/* panel init table (sleep out) sent */
	E9810_DP_DECON	= 1 << 4,	/* DECON enabled */
	E9810_DP_LIT	= 1 << 5,	/* display on sent: an image may be visible */
};

/* cleanup actions, executed in increasing bit order */
enum {
	E9810_UNDO_TRIG		= 1 << 0,	/* TE trigger masked */
	E9810_UNDO_DECON	= 1 << 1,	/* decon_reg_stop() */
	E9810_UNDO_PANEL	= 1 << 2,	/* display off + sleep in */
	E9810_UNDO_DSIM		= 1 << 3,	/* dsim_reg_stop() */
	E9810_UNDO_PHY		= 1 << 4,	/* MIPI PHY isolated */
	E9810_UNDO_TE		= 1 << 5,	/* TE IRQ disabled */
	E9810_UNDO_DOMAIN	= 1 << 6,	/* SysMMUs off, clocks fenced, pd-dpu off */
};

/*
 * What to undo after a failed screen on with @done steps, so that the
 * display ends stopped, the panel asleep and (domain level) the PHY
 * isolated with the domain off. Nothing is touchable without power.
 */
static inline unsigned int e9810_dp_unwind(unsigned int done, int domain_level, int powered)
{
	unsigned int u;

	if (!powered)
		return 0;
	/*
	 * DECON stop always (a no-op on a stopped DECON): a screen on from
	 * FAILED may find DECON still running after a timed-out stop (Sol R2,
	 * found by the model)
	 */
	u = E9810_UNDO_TRIG | E9810_UNDO_DECON;
	if (done & (E9810_DP_PANEL | E9810_DP_LIT))
		u |= E9810_UNDO_PANEL;
	if (!domain_level)
		return u;
	if (done & E9810_DP_DSIM)
		u |= E9810_UNDO_DSIM;
	/*
	 * sleep-3 R2 (Sol R2-S4): the PHY is isolated whenever the domain is
	 * on, through the always-on PMU (MIPI_PHY_CON 0x70c, no BLK_DPU
	 * access): also after an isolation release that was attempted but not
	 * read back, before the DSIM bit is set
	 */
	u |= E9810_UNDO_PHY;
	if (done & E9810_DP_TE)
		u |= E9810_UNDO_TE;
	/* the domain goes off whenever it is on, also if it was found on */
	return u | E9810_UNDO_DOMAIN | E9810_UNDO_TE;
}

/* ---- screen off: calibration first (Sol R1-S5) ------------------------ */

/*
 * The first screen off needs a panel calibration (it is read while the
 * panel is still awake and used by every later screen on): without one
 * known good, the screen stays on (-EAGAIN, retried); with one, a failed
 * read keeps the old one.
 */
static inline int e9810_dp_off_gate(int calib_known_good, int calib_read_ok)
{
	return calib_known_good || calib_read_ok ? 0 : -11;	/* -EAGAIN */
}

/* ---- bypass only with the DMA idle (Sol R2-S1) ------------------------ */

/*
 * The SysMMU disable before the domain off switches translation to bypass:
 * only with DECON stopped and every DPP/IDMA channel idle (4.9
 * dpp_reg_wait_idle_status()), else an outstanding fetch would use its
 * IOVA as a physical address. Not idle: the domain off is refused with
 * translation kept (screen off FAILED, retried).
 */
static inline int e9810_dp_dma_idle(int decon_running, unsigned int busy_channels)
{
	return !decon_running && !busy_channels;
}

/* ---- commits (Sol R1-S2) ---------------------------------------------- */

/* a commit may touch DECON only with the screen on and the domain up */
static inline int e9810_dp_commit_ok(int screen_on, int powered)
{
	return screen_on && powered;
}

/* ---- retries ---------------------------------------------------------- */

/*
 * Sol R3-S5: a retry is wanted for a FAILED display (either way), a
 * refused/failed screen off, and a pending calibration recovery while the
 * screen stays on (independent of want_on)
 */
static inline int e9810_dp_retry_needed(int on, int failed, int want_on, int calib_pending)
{
	return failed || (on && (!want_on || calib_pending));
}

/*
 * Sol R3-S1/S5: the system suspend is aborted when the screen could not go
 * off for want of a calibration, or (domain level) when the screen off left
 * the DPU domain powered: DMA not idle (translation kept: the SysMMU must
 * not be suspended into bypass) or, sleep-3 R3, any other failed teardown.
 * The sleep driver allows SYS_SLEEP because this driver powers the domain
 * off in its suspend (exynos9810_dpu_deep_capable() == 2); a domain left
 * on would be power-cycled by the sleep behind readiness that claims it.
 * R4 bounds the domain case (below).
 */
/*
 * sleep-3 R4 (Sol R4-S6, owner policy as hw6 touch: sleep wins over one
 * failing subsystem): a domain stuck on refuses at most
 * E9810_DP_STUCK_REFUSALS system suspends in a row. Then the fallback: the
 * sleep driver vetoes deep (display-domain-on), and an s2idle goes ahead
 * with the domain on (screen off as far as confirmed, nothing lost: s2idle
 * keeps every domain powered). A deep request with the domain on is still
 * refused. The count and the fallback end only when a screen off leaves
 * the domain off (R6: no screen on, blank or resume ends them, so the
 * count never restarts while the domain stays stuck).
 */
#define E9810_DP_STUCK_REFUSALS	2

static inline int e9810_dp_fallback(unsigned int stuck_refusals)
{
	return stuck_refusals >= E9810_DP_STUCK_REFUSALS;
}

/* 1: this system suspend is refused (aborted) by the display */
static inline int e9810_dp_suspend_abort(int off_refused, int domain_left_on,
					 unsigned int stuck_refusals, int s2idle)
{
	if (off_refused)		/* the screen is still lit */
		return 1;
	if (!domain_left_on)
		return 0;
	return !e9810_dp_fallback(stuck_refusals) || !s2idle;
}

/*
 * The wakeup source holds further suspend attempts off until the retry
 * while a reason to abort them persists: a pending calibration, or (R4) a
 * stuck domain (DMA not idle, or a domain-level display not on with the
 * domain still powered) whose last suspend refusal has not been answered
 * by a retry yet (@stuck_refused). A failed retry does not renew it, so the
 * next attempt comes, is refused and counted: at most one refusal per
 * retry interval (no spinning), E9810_DP_STUCK_REFUSALS in all, then the
 * fallback releases it. (R3 held it from every failure, retries included:
 * the attempts never reached the display and the phone never slept.)
 */
static inline int e9810_dp_hold_suspend(int calib_pending, int stuck_refused, int fallback)
{
	return calib_pending || (!fallback && stuck_refused);
}

static inline unsigned int e9810_dp_retry_ms(unsigned int retries)
{
	static const unsigned int ms[] = { 1000, 4000, 16000, 64000 };

	return retries < sizeof(ms) / sizeof(ms[0]) ? ms[retries] : 300000;
}

/* ---- brightness (Sol R1-S7, S8) --------------------------------------- */

/*
 * The level sent to the panel: the request with the floor, capped, only
 * with the 4.9 table-mode sequence available; else (or before any request)
 * the boot fault-display level, the only one the fixed sequence has.
 */
static inline unsigned int e9810_pb_hw_level(int table_ready, int req_set, unsigned int req,
					     unsigned int floor, unsigned int boot, unsigned int max)
{
	unsigned int v;

	if (!table_ready || !req_set)
		return boot;
	v = req < floor ? floor : req;
	return v > max ? max : v;
}

/* ticks still to wait before the next sequence (jiffies-wrap safe) */
static inline unsigned long e9810_pb_wait(unsigned long now, unsigned long last,
					  unsigned long min)
{
	long left = (long)(last + min - now);

	return left > 0 ? (unsigned long)left : 0;
}

/* ---- touch sensing (Sol R1-S9, S11) ----------------------------------- */

struct e9810_ts_state {
	int want_off;		/* screen off (display notifier) */
	int pm_suspended;	/* system suspend */
	int ic_off;		/* SENSE_OFF acknowledged (I2C ok) */
	int irq_off;		/* IRQ disabled for the screen */
};

enum {
	E9810_TS_IRQ_OFF	= 1 << 0,
	E9810_TS_SENSE_OFF	= 1 << 1,
	E9810_TS_SENSE_ON	= 1 << 2,	/* if it fails: stop, IRQ stays off */
	E9810_TS_IRQ_ON		= 1 << 3,	/* after SENSE_ON, with a drain */
};

/* actions in increasing bit order; a failed SENSE_* stops and is retried */
static inline unsigned int e9810_ts_plan(const struct e9810_ts_state *s)
{
	unsigned int a = 0;

	if (s->want_off || s->pm_suspended) {
		if (!s->irq_off)
			a |= E9810_TS_IRQ_OFF;
		if (!s->ic_off)
			a |= E9810_TS_SENSE_OFF;
	} else {
		if (s->ic_off)
			a |= E9810_TS_SENSE_ON;
		if (s->irq_off)
			a |= E9810_TS_IRQ_ON;
	}
	return a;
}

/* nothing left to do */
static inline int e9810_ts_settled(const struct e9810_ts_state *s)
{
	return !e9810_ts_plan(s);
}

/* ---- screen on/off steps and their prerequisites (sleep-3) -------------- */

/*
 * crownlte sleep-3 (Documentation/crownlte/sleep-3.md): every register step
 * of the screen on/off, in 4.9's power-on order (pd on, CMU_DPU clocks,
 * SysMMU, DPHY reset select + PHY isolation, DSIM link/DPHY/PLL, DECON, the
 * panel). Each step is written as a breadcrumb before it runs and is only
 * attempted when every block it touches is confirmed ready (readback), so
 * no step can reach a block before its domain, clocks and resets.
 */
enum {
	E9810_ST_NONE = 0,
	E9810_ST_ON_START,	/* screen on begins */
	E9810_ST_PD_ON,		/* cal_pd_control(on) + PMU DPU_STATUS */
	E9810_ST_CLK,		/* aclk (GATE_DPU -> CMU_DPU user mux) on + readback */
	E9810_ST_SYSMMU,	/* SysMMU restore (registers in BLK_DPU) */
	E9810_ST_TE,		/* TE IRQ enabled (no register) */
	E9810_ST_DPHY_RST,	/* SYSREG_DPU MIPI_PHY_CON: DPHY reset select */
	E9810_ST_PHY_ISO,	/* PMU MIPI PHY isolation released */
	E9810_ST_DSIM_RST,	/* DSIM link: OSC, DPHY reset, software reset */
	E9810_ST_DPHY_CFG,	/* DPHY window: timing, analog, PLL PMS */
	E9810_ST_PLL,		/* DPHY PLL enable + lock */
	E9810_ST_DSIM_CFG,	/* lanes, clocks, configuration words */
	E9810_ST_LP11,		/* lanes in LP-11 */
	E9810_ST_DECON_INIT,	/* SYSREG TE_QACTIVE + DECON/DSC/DMA common */
	E9810_ST_WINDOWS,	/* DPP/IDMA/windows (translated DMA) */
	E9810_ST_PANEL_RESET,	/* panel reset pulse (GPIO, lanes in LP-11) */
	E9810_ST_HS,		/* DSIM HS clock */
	E9810_ST_PANEL_INIT,	/* panel init table (DSI commands) */
	E9810_ST_DECON_START,	/* DECON enable + RUN_STATUS */
	E9810_ST_FRAME,		/* first frame */
	E9810_ST_DISPLAY_ON,	/* display on + RDDPM */
	E9810_ST_ON_DONE,
	E9810_ST_ON_FAIL,	/* arg: errno */
	E9810_ST_UNWIND,	/* arg: undo mask */
	E9810_ST_OFF_START,
	E9810_ST_OFF_DECON,	/* DECON stop */
	E9810_ST_OFF_PANEL,	/* display off + sleep in */
	E9810_ST_OFF_DSIM,	/* dsim_reg_stop (link only) */
	E9810_ST_OFF_ISO,	/* PMU MIPI PHY isolation set (no BLK_DPU register) */
	E9810_ST_OFF_DMA,	/* DMA idle check (DPP/IDMA reads) */
	E9810_ST_OFF_SYSMMU,	/* SysMMU disable */
	E9810_ST_OFF_CLK,	/* aclk off (user mux -> OSC) */
	E9810_ST_PD_OFF,	/* cal_pd_control(off) */
	E9810_ST_OFF_DONE,
	E9810_ST_OFF_FAIL,	/* arg: errno */
	/*
	 * sleep-3 R1 (Sol R1-S2), appended so a sleep-3 boot's breadcrumbs
	 * still decode: a domain found powered without a confirmed clock (a
	 * failed domain off/on) gets its clock confirmed (CMU_DPU) before any
	 * BLK_DPU access; arg: the readiness at that point
	 */
	E9810_ST_RECOVER_CLK,
	E9810_ST_MAX
};

/* readiness, each set only after a readback confirmed it */
enum {
	E9810_RDY_PD	= 1 << 0,	/* PMU DPU_STATUS 0xf */
	E9810_RDY_CLK	= 1 << 1,	/* CMU_DPU user mux on (CAL readback) */
	E9810_RDY_MMU	= 1 << 2,	/* SysMMUs translating (readback) */
	E9810_RDY_DPHY	= 1 << 3,	/* SYSREG MIPI_PHY_CON reset select set */
	E9810_RDY_ISO	= 1 << 4,	/* PMU MIPI PHY isolation released */
	E9810_RDY_LINK	= 1 << 5,	/* DSIM lanes in LP-11 */
	E9810_RDY_HS	= 1 << 6,	/* DSIM HS clock running */
	E9810_RDY_ALL	= 0x7f,
};

#define E9810_RDY_BLK	(E9810_RDY_PD | E9810_RDY_CLK)
#define E9810_RDY_PHY	(E9810_RDY_BLK | E9810_RDY_DPHY | E9810_RDY_ISO)

/* what each step touches must be ready first */
static inline unsigned int e9810_dp_step_needs(unsigned int st)
{
	switch (st) {
	case E9810_ST_CLK:		/* CMU_DPU registers */
	case E9810_ST_RECOVER_CLK:
	case E9810_ST_PD_OFF:
	case E9810_ST_OFF_CLK:
		return E9810_RDY_PD;
	case E9810_ST_SYSMMU:
	case E9810_ST_DPHY_RST:		/* SYSREG_DPU */
	case E9810_ST_DECON_INIT:
	case E9810_ST_OFF_DECON:
	case E9810_ST_OFF_DMA:		/* DPP/IDMA status reads */
	case E9810_ST_OFF_SYSMMU:
		return E9810_RDY_BLK;
	case E9810_ST_PHY_ISO:		/* 4.9: reset select before isolation */
		return E9810_RDY_BLK | E9810_RDY_DPHY;
	case E9810_ST_DSIM_RST:
	case E9810_ST_DPHY_CFG:
	case E9810_ST_PLL:
	case E9810_ST_DSIM_CFG:
	case E9810_ST_LP11:
	/*
	 * sleep-3 R2 (Sol R2-S4): dsim_reg_stop() writes the link and polls
	 * DPHY_STATUS, so only after the reset select and the isolation
	 * release were confirmed; without them the DSIM was not touched since
	 * the domain came on and the PHY is isolated through the PMU instead
	 */
	case E9810_ST_OFF_DSIM:
		return E9810_RDY_PHY;
	case E9810_ST_WINDOWS:		/* translated DMA addresses */
		return E9810_RDY_BLK | E9810_RDY_MMU;
	case E9810_ST_PANEL_RESET:
	case E9810_ST_HS:
		return E9810_RDY_PHY | E9810_RDY_LINK;
	case E9810_ST_PANEL_INIT:
	case E9810_ST_OFF_PANEL:
		return E9810_RDY_PHY | E9810_RDY_LINK | E9810_RDY_HS;
	case E9810_ST_DECON_START:
	case E9810_ST_FRAME:
	case E9810_ST_DISPLAY_ON:
		return E9810_RDY_ALL;
	default:			/* markers, PD_ON, TE, OFF_ISO */
		return 0;
	}
}

static inline int e9810_dp_step_ok(unsigned int st, unsigned int ready)
{
	unsigned int n = e9810_dp_step_needs(st);

	return (ready & n) == n;
}

static inline const char *e9810_dp_step_name(unsigned int st)
{
	static const char * const n[E9810_ST_MAX] = {
		"none", "on-start", "pd-on", "clk", "sysmmu", "te", "dphy-reset-select",
		"phy-isolation", "dsim-reset", "dphy-config", "dphy-pll", "dsim-config",
		"lp11", "decon-init", "windows", "panel-reset", "hs-clock", "panel-init",
		"decon-start", "first-frame", "display-on", "on-done", "on-FAIL", "unwind",
		"off-start", "off-decon", "off-panel", "off-dsim", "off-isolation",
		"off-dma-idle", "off-sysmmu", "off-clk", "pd-off", "off-done", "off-FAIL",
		"recover-clk",
	};

	return st < E9810_ST_MAX && n[st] ? n[st] : "?";
}

/*
 * sleep-3 R1 (Sol R1-S2): what dp_off() may take as ready on entry, with
 * the domain powered (PMU DPU_STATUS just read back). A screen that is on
 * has every block up, and the panel level never cycles the domain (as
 * dp_on()). Otherwise (a failed screen on/off) only what earlier readbacks
 * confirmed, plus the domain itself; without E9810_RDY_CLK the clock must
 * be recovered (E9810_ST_RECOVER_CLK) before any BLK_DPU access, or the
 * domain goes down raw.
 */
static inline unsigned int e9810_dp_off_ready(int screen_on, int domain_level,
					      unsigned int ready)
{
	if (screen_on || !domain_level)
		return E9810_RDY_ALL;
	return ready | E9810_RDY_PD;
}

/* a sequence ends cleanly at these markers; anything else is "inside" */
static inline int e9810_dp_step_final(unsigned int st)
{
	return st == E9810_ST_ON_DONE || st == E9810_ST_OFF_DONE ||
	       st == E9810_ST_ON_FAIL || st == E9810_ST_OFF_FAIL;
}

#endif /* __SOC_SAMSUNG_EXYNOS9810_DISPLAY_MODEL_H */
