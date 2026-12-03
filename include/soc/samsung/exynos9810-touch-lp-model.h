/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte hw6: touch low-power mode and wake gestures (4.9 sec_ts y771
 * LPM, sponge library), the decisions of drivers/input/touchscreen/
 * sec_ts_y771.c as pure C (no kernel API), host-tested by
 * tools/testing/crownlte/touch-lp-model-test.sh.
 * Documentation/crownlte/hardware-6.md section 1.
 *
 * Four parts:
 *  1. The screen state plan (sleep-2's e9810_ts_plan() extended): at the
 *     screen off the IC goes to its low-power mode instead of SENSE_OFF
 *     while a gesture is enabled, with the IC's gesture settings kept equal
 *     to the wanted ones (r1 S1, S4), the wake source following its policy
 *     (S3) and the storm mute (S6); with no gesture enabled the plan is
 *     exactly e9810_ts_plan() (proven by the host test).
 *  2. The system-suspend decision (r1 S2).
 *  3. The 4.9 gesture event decode (sec_ts.c:1380-1490) and the keys a
 *     gesture holds (r1 S5).
 *  4. The 4.9 LPM single-tap double-tap-to-wake match (sec_ts.c:926-956).
 */
#ifndef __SOC_SAMSUNG_EXYNOS9810_TOUCH_LP_MODEL_H
#define __SOC_SAMSUNG_EXYNOS9810_TOUCH_LP_MODEL_H

/* e9810-touch-lp-pure-begin */

/* 4.9 y771 sec_ts.h:533-539: lowpower_mode bits = sponge library flags */
#define E9810_LP_SPAY		(1u << 1)
#define E9810_LP_AOD		(1u << 2)
#define E9810_LP_SINGLE_TAP	(1u << 3)
#define E9810_LP_FORCE_KEY	(1u << 6)
#define E9810_LP_FLAGS		(E9810_LP_SPAY | E9810_LP_AOD | \
				 E9810_LP_SINGLE_TAP | E9810_LP_FORCE_KEY)

/* SEC_TS_CMD_WAKEUP_GESTURE_MODE (0x39) byte, 4.9 sec_ts_set_lowpowermode() */
static inline unsigned int e9810_lp_gesture_byte(unsigned int mode)
{
	return (mode & E9810_LP_FLAGS) >> 1;
}

/* SEC_TS_CMD_LPM_AOD_OFF_ON (0x9B) values, 4.9 sec_ts.h:255-257 */
#define E9810_LP_AOD_OFF	0x00	/* no AOD */
#define E9810_LP_AOD_ON_OFF	0x01	/* AOD with an empty (all-zero) rect */
#define E9810_LP_AOD_ON		0x02	/* AOD with a rect */

static inline int e9810_lp_rect_zero(const int rect[4])
{
	return !rect[0] && !rect[1] && !rect[2] && !rect[3];
}

/*
 * The 0x9B value wanted in low power: 4.9 wrote AOD ? 2 : 0 at the entry
 * and 1 / 2 for set_aod_rect while in LPM (empty rect / a rect). r1: one
 * rule for both, so the last request wins whatever the order.
 */
static inline unsigned int e9810_lp_aod_want(unsigned int mode, const int rect[4])
{
	if (!(mode & E9810_LP_AOD))
		return E9810_LP_AOD_OFF;
	return e9810_lp_rect_zero(rect) ? E9810_LP_AOD_ON_OFF : E9810_LP_AOD_ON;
}

/* ---- 1. the screen state plan ---------------------------------------- */

struct e9810_tlp_state {
	int want_off;		/* screen off (display notifier) */
	int pm_suspended;	/* system suspend */
	unsigned int want_flags;	/* wanted sponge flags, 0 = no gesture (or no library) */
	int fallback;		/* r1 S2: low power given up until the screen on */
	int ic_off;		/* SENSE_OFF acknowledged */
	int irq_off;		/* IRQ disabled for the screen (its own depth) */
	int storm;		/* r1 S6: the storm guard masked the IRQ (its own depth) */
	int ic_lp;		/* the IC may be in its low-power mode (entry tried, no verified exit) */
	int lp_ok;		/* low-power entry verified (power mode read back 1) */
	unsigned int ic_flags;	/* r1 S1: the flags of that entry (0x91 flags and 0x39) */
	int aod_want, aod_ic;	/* r1 S1: 0x9B wanted / last written (-1 unknown) */
	int rect_dirty;		/* r1 S4: the AOD rect is not confirmed in the IC */
	int may_wake;		/* r1 S3: device_may_wakeup() */
	int wake_on;		/* IRQ wake and the required EINT wake bit armed */
};

/* the first four are sleep-2's E9810_TS_* (same values, same meaning) */
enum {
	E9810_TLP_IRQ_OFF	= 1 << 0,
	E9810_TLP_SENSE_OFF	= 1 << 1,
	E9810_TLP_SENSE_ON	= 1 << 2,
	E9810_TLP_IRQ_ON	= 1 << 3,	/* screen on: after a drain; LPM: no drain */
	E9810_TLP_WAKE_OFF	= 1 << 4,	/* disable_irq_wake, required bit dropped */
	E9810_TLP_LP_EXIT	= 1 << 5,	/* SET_POWER_MODE 0, read back 0 */
	E9810_TLP_LP_ENTER	= 1 << 6,	/* the 4.9 entry with the wanted settings */
	E9810_TLP_WAKE_ON	= 1 << 7,	/* enable_irq_wake, required bit added */
	E9810_TLP_LP_SYNC	= 1 << 8,	/* r1: the AOD rect / 0x9B in low power */
};

/*
 * Execution order of a plan. A failed IC step (SENSE_*, LP_*) or a failed
 * WAKE_ON stops the sequence; the rest is retried later.
 */
#define E9810_TLP_NSTEPS	9
static const unsigned int e9810_tlp_order[E9810_TLP_NSTEPS] = {
	E9810_TLP_WAKE_OFF, E9810_TLP_IRQ_OFF, E9810_TLP_LP_EXIT,
	E9810_TLP_SENSE_OFF, E9810_TLP_SENSE_ON, E9810_TLP_LP_ENTER,
	E9810_TLP_LP_SYNC, E9810_TLP_IRQ_ON, E9810_TLP_WAKE_ON,
};

/* the low-power mode is wanted: screen off, a gesture enabled, not given up */
static inline int e9810_tlp_lp_target(const struct e9810_tlp_state *s)
{
	return s->want_off && s->want_flags && !s->fallback;
}

/* r1 S1: the IC runs the wanted gesture settings (entry done with these flags) */
static inline int e9810_tlp_lp_current(const struct e9810_tlp_state *s)
{
	return s->lp_ok && s->ic_flags == s->want_flags;
}

/* r1 S4: the AOD rect matters only with AOD wanted */
static inline int e9810_tlp_sync_needed(const struct e9810_tlp_state *s)
{
	return (s->rect_dirty && (s->want_flags & E9810_LP_AOD)) || s->aod_ic != s->aod_want;
}

/* r1 S3/S6: the wake source wanted once the low power is current */
static inline int e9810_tlp_wake_policy(const struct e9810_tlp_state *s)
{
	return s->may_wake && !s->storm;
}

static inline unsigned int e9810_tlp_plan(const struct e9810_tlp_state *s)
{
	unsigned int a = 0;

	if (e9810_tlp_lp_target(s)) {
		if (!e9810_tlp_lp_current(s)) {
			/*
			 * (Re-)entry, always from verified sensing (4.9 enters LPM from
			 * the normal mode): wake off, IRQ off, a low power left first
			 * (also a failed entry or older flags), sensing on, the entry.
			 */
			if (s->wake_on)
				a |= E9810_TLP_WAKE_OFF;
			if (!s->irq_off)
				a |= E9810_TLP_IRQ_OFF;
			if (s->ic_lp)
				a |= E9810_TLP_LP_EXIT;
			if (s->ic_off)
				a |= E9810_TLP_SENSE_ON;
			a |= E9810_TLP_LP_ENTER | E9810_TLP_IRQ_ON;
			if (e9810_tlp_wake_policy(s))
				a |= E9810_TLP_WAKE_ON;
		} else {
			if (e9810_tlp_sync_needed(s))
				a |= E9810_TLP_LP_SYNC;
			if (s->irq_off)
				a |= E9810_TLP_IRQ_ON;
			if (s->wake_on && !e9810_tlp_wake_policy(s))
				a |= E9810_TLP_WAKE_OFF;
			if (!s->wake_on && e9810_tlp_wake_policy(s))
				a |= E9810_TLP_WAKE_ON;
		}
	} else if (s->want_off || s->pm_suspended) {
		/* no gesture (or a system sleep with the screen on, or given up): sensing off */
		if (s->wake_on)
			a |= E9810_TLP_WAKE_OFF;
		if (!s->irq_off)
			a |= E9810_TLP_IRQ_OFF;
		if (s->ic_lp)
			a |= E9810_TLP_LP_EXIT;
		if (!s->ic_off || s->ic_lp)
			a |= E9810_TLP_SENSE_OFF;
	} else {
		/* screen on: 4.9 input_open, sec_ts_set_lowpowermode(TO_TOUCH_MODE) */
		if (s->wake_on)
			a |= E9810_TLP_WAKE_OFF;
		if (s->ic_lp) {
			if (!s->irq_off)
				a |= E9810_TLP_IRQ_OFF;
			a |= E9810_TLP_LP_EXIT;
		}
		if (s->ic_off)
			a |= E9810_TLP_SENSE_ON;
		if (s->irq_off || s->ic_lp)
			a |= E9810_TLP_IRQ_ON;
	}
	return a;
}

/* nothing left to do */
static inline int e9810_tlp_settled(const struct e9810_tlp_state *s)
{
	return !e9810_tlp_plan(s);
}

/*
 * The IC reported a reset (BOOT_COMPLETE): normal mode, sensing, no LPM,
 * every sponge parameter lost (r1 S4: the rect must be written again).
 */
static inline void e9810_tlp_ic_reset(struct e9810_tlp_state *s)
{
	s->ic_off = 0;
	s->ic_lp = 0;
	s->lp_ok = 0;
	s->aod_ic = -1;
	s->rect_dirty = 1;
}

/* r2 (Sol R2-S1): no flag set a verified entry can record has this value (flags <= 0x4e) */
#define E9810_LP_FLAGS_STALE	0x100u

/*
 * r2 (Sol R2-S1): a command writes the sponge flags at once (4.9
 * sec_ts_set_custom_library()); from then on the IC may hold flags that no
 * verified entry recorded, whatever that write's result and however many
 * commands come before the screen work. Called before every such write:
 * the low power is no longer current, so the plan re-enters it through a
 * verified exit with the wanted settings.
 */
static inline void e9810_tlp_flags_written(unsigned int *ic_flags)
{
	*ic_flags = E9810_LP_FLAGS_STALE;
}

/* ---- 2. system suspend (r1 S2) ---------------------------------------- */

/*
 * A suspend while low power is wanted must not go on without it: the
 * screen work is frozen, so a failed entry or wake arming would stay so
 * for the whole sleep. At most E9810_TLP_SUSPEND_TRIES - 1 refused
 * suspends per screen-off interval, then low power is given up (fallback:
 * SENSE_OFF, wake off) until the next screen on: a broken IC never blocks
 * sleep for long.
 *
 * int14 r1 (Sol R1-S1): an accepted attempt no longer refills the budget.
 * Another device (the display) may still abort that same attempt, and
 * neither .resume nor PM_POST_SUSPEND tells a sleep from an aborted
 * suspend; with the refill, a flapping IC and a stuck display domain gave
 * 2 + 1 + 2 + 1 + 2 = 8 refused suspends in a row. Only the screen on
 * (sec_ts_display_event()) resets the count.
 */
#define E9810_TLP_SUSPEND_TRIES	3

enum { E9810_TLP_SUSP_OK, E9810_TLP_SUSP_ABORT, E9810_TLP_SUSP_FALLBACK };

/* the wanted low-power state, with the wake source of its policy, is established */
static inline int e9810_tlp_lp_established(const struct e9810_tlp_state *s)
{
	return e9810_tlp_lp_current(s) && !e9810_tlp_sync_needed(s) &&
	       !s->irq_off && !s->storm && s->wake_on == s->may_wake;
}

/*
 * after the suspend's apply; @fails = refused suspends in this screen-off
 * interval (reset only by the screen on), updated
 */
static inline int e9810_tlp_suspend_decide(const struct e9810_tlp_state *s,
					   unsigned int *fails)
{
	if (!e9810_tlp_lp_target(s) || e9810_tlp_lp_established(s))
		return E9810_TLP_SUSP_OK;	/* int14 r1: no refill */
	if (++*fails >= E9810_TLP_SUSPEND_TRIES) {
		*fails = 0;
		return E9810_TLP_SUSP_FALLBACK;
	}
	return E9810_TLP_SUSP_ABORT;
}

/* ---- 3. gesture events (4.9 sec_ts.c:1380-1490) ----------------------- */

/* SEC_TS_GESTURE_TYPE, 4.9 sec_ts.h:354-357 */
#define E9810_GST_SPAY		0x00
#define E9810_GST_DOUBLE_TAP	0x01
#define E9810_GST_FORCE		0x02
#define E9810_GST_SINGLE_TAP	0x04
/* SEC_TS_GESTURE_ID for FORCE */
#define E9810_GST_PRESSURE_TOUCHED	0x00
#define E9810_GST_PRESSURE_RELEASED	0x01

/* SPONGE_EVENT_TYPE (scrub_id), 4.9 sec_ts.h:507-518 */
#define E9810_SCRUB_SPAY			0x04
#define E9810_SCRUB_PRESSURE_TOUCHED		0x05
#define E9810_SCRUB_PRESSURE_RELEASED		0x06
#define E9810_SCRUB_SINGLE_TAP			0x08
#define E9810_SCRUB_AOD_DOUBLETAB		0x0B
#define E9810_SCRUB_AOD_HOMEKEY_PRESS		0x0C
#define E9810_SCRUB_AOD_HOMEKEY_RELEASE		0x0D
#define E9810_SCRUB_AOD_HOMEKEY_RELEASE_NO_HAPTIC	0x0E

/* what the driver reports, in this order */
enum {
	E9810_GK_POWER		= 1 << 0,	/* KEY_POWER 1, sync, 0, sync */
	E9810_GK_HOME_UP	= 1 << 1,	/* KEY_HOMEPAGE 0 */
	E9810_GK_HOME_DOWN	= 1 << 2,	/* KEY_HOMEPAGE 1 */
	E9810_GK_BLACK_UI	= 1 << 3,	/* KEY_BLACK_UI_GESTURE 1 */
	E9810_GK_SYNC_MID	= 1 << 4,	/* an input_sync() right after the HOME key */
	E9810_GK_XY		= 1 << 5,	/* scrub_x/scrub_y updated */
	E9810_GK_SCRUB		= 1 << 6,	/* scrub_id updated */
};

struct e9810_gesture {
	unsigned int stype, id, d1, d2, d3;	/* event bytes 0 (bits 2-5), 1, 2, 3, 4 */
	int lp;				/* 4.9 power_status == SEC_TS_STATE_LPM */
	int dt2w;			/* LPM single tap: the second tap of a pair (part 4) */
	unsigned int scrub_id;		/* in: the last, out: the new */
	unsigned int x, y;
	int home_down;			/* r1 S5: KEY_HOMEPAGE held (in and out) */
};

/*
 * 4.9 sec_ts_read_event(), SEC_TS_GESTURE_EVENT. After the keys below 4.9
 * always does input_sync() and reports KEY_BLACK_UI_GESTURE 0 (the
 * driver does too). Haptics (4.9 haptic_homekey_press/release) are not
 * part of this decode: the driver calls the MAX77705 owner after the mid
 * sync (int15; nothing while G-HAPTIC is closed). Returns the E9810_GK_* set.
 */
static inline unsigned int e9810_gesture_decode(struct e9810_gesture *g)
{
	unsigned int k = 0;

	switch (g->stype) {
	case E9810_GST_SPAY:
		g->scrub_id = E9810_SCRUB_SPAY;
		k |= E9810_GK_SCRUB | E9810_GK_BLACK_UI;
		break;
	case E9810_GST_DOUBLE_TAP:
		g->scrub_id = E9810_SCRUB_AOD_DOUBLETAB;
		k |= E9810_GK_SCRUB | E9810_GK_XY;
		k |= g->lp ? E9810_GK_POWER : E9810_GK_BLACK_UI;
		break;
	case E9810_GST_SINGLE_TAP:
		g->scrub_id = E9810_SCRUB_SINGLE_TAP;
		k |= E9810_GK_SCRUB | E9810_GK_XY;
		if (!g->lp)
			k |= E9810_GK_BLACK_UI;
		else if (g->dt2w)
			k |= E9810_GK_POWER;
		break;
	case E9810_GST_FORCE:
		k |= E9810_GK_SCRUB | E9810_GK_XY;
		if (!g->lp) {
			if (g->id == E9810_GST_PRESSURE_TOUCHED) {
				g->scrub_id = E9810_SCRUB_PRESSURE_TOUCHED;
			} else if (g->scrub_id == E9810_SCRUB_AOD_HOMEKEY_PRESS) {
				k |= E9810_GK_HOME_UP;
				g->scrub_id = E9810_SCRUB_AOD_HOMEKEY_RELEASE;
			} else {
				g->scrub_id = E9810_SCRUB_PRESSURE_RELEASED;
			}
			k |= E9810_GK_BLACK_UI;
		} else if (g->id == E9810_GST_PRESSURE_RELEASED) {
			k |= E9810_GK_HOME_UP | E9810_GK_BLACK_UI | E9810_GK_SYNC_MID;
			g->scrub_id = E9810_SCRUB_AOD_HOMEKEY_RELEASE_NO_HAPTIC;
		} else {
			k |= E9810_GK_HOME_DOWN | E9810_GK_SYNC_MID;
			g->scrub_id = E9810_SCRUB_AOD_HOMEKEY_PRESS;
		}
		break;
	default:
		return 0;	/* 4.9: no key, only the trailing sync */
	}
	if (k & E9810_GK_XY) {
		g->x = (g->d1 << 4) | (g->d3 >> 4);
		g->y = (g->d2 << 4) | (g->d3 & 0x0f);
	}
	if (k & E9810_GK_HOME_UP)
		g->home_down = 0;
	if (k & E9810_GK_HOME_DOWN)
		g->home_down = 1;
	return k;
}

/*
 * r1 S5: every finger released (IC reset, queue overflow, IRQ off, low
 * power entry/exit): a held KEY_HOMEPAGE is released too (4.9
 * sec_ts_locked_release_all_finger()). Returns E9810_GK_HOME_UP if a key
 * must be reported up.
 */
static inline unsigned int e9810_gesture_release(int *home_down)
{
	if (!*home_down)
		return 0;
	*home_down = 0;
	return E9810_GK_HOME_UP;
}

/* ---- 4. 4.9 LPM single tap -> double tap to wake (sec_ts.c:926-956) ---- */

struct e9810_dt2w {
	unsigned long last_ms;		/* 0: no tap pending */
	int last_x, last_y;
};

/*
 * A single tap in LPM at @now_ms: true if it completes a pair (40-450 ms
 * after the previous one, within 250 in x and y), as 4.9. 4.9 compares
 * jiffies from 0 after a match, so a tap right after a match never pairs
 * with time 0 (wrap-safe signed differences here).
 */
static inline int e9810_dt2w_tap(struct e9810_dt2w *d, unsigned long now_ms,
				 int x, int y)
{
	long dt = (long)(now_ms - d->last_ms);
	int dx = x - d->last_x, dy = y - d->last_y;

	if (dx < 0)
		dx = -dx;
	if (dy < 0)
		dy = -dy;
	if (d->last_ms && dt > 40 && dt < 450 && dx < 250 && dy < 250) {
		d->last_ms = 0;
		d->last_x = 0;
		d->last_y = 0;
		return 1;
	}
	d->last_ms = now_ms ? now_ms : 1;
	d->last_x = x;
	d->last_y = y;
	return 0;
}

/* e9810-touch-lp-pure-end */

#endif /* __SOC_SAMSUNG_EXYNOS9810_TOUCH_LP_MODEL_H */
