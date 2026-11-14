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
	E9810_DP_DSIM	= 1 << 2,	/* PHY isolation released, DSIM link (re)initialised */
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
		u |= E9810_UNDO_DSIM | E9810_UNDO_PHY;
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
 * off for want of a calibration, or when the teardown could not establish
 * DMA idle (translation kept: the SysMMU must not be suspended into bypass)
 */
static inline int e9810_dp_suspend_abort(int off_refused, int dma_busy)
{
	return off_refused || dma_busy;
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

#endif /* __SOC_SAMSUNG_EXYNOS9810_DISPLAY_MODEL_H */
