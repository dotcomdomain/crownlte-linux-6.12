/* SPDX-License-Identifier: GPL-2.0 */
/* Host test of the crownlte S2 ttyBCM TX policy (bbd_rpc_lh.c, Sol R1 #3b). Run shub-tlf-test.sh. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <sys/types.h>

#define pr_debug(...) do { } while (0)
#define pr_info(...) do { } while (0)
#define pr_warn(...) do { } while (0)
#define pr_err(...) do { } while (0)
#define pr_err_ratelimited(fmt, ...) printf("    refuse: " fmt, ##__VA_ARGS__)
#define WARN_ON(x) (x)
#define EXPORT_SYMBOL(x)
#define __maybe_unused __attribute__((unused))
#define kzalloc(n, f) calloc(1, n)
#define kfree free
#define GFP_KERNEL 0
#define EPERM 1
#define EACCES 13
#define pr_info_ratelimited(...) do { } while (0)
#define ENOSPC 28
#define min(a, b) ((a) < (b) ? (a) : (b))
/* include/linux/circ_buf.h */
struct circ_buf { char *buf; int head; int tail; };
#define CIRC_CNT(head, tail, size) (((head) - (tail)) & ((size) - 1))
#define CIRC_SPACE(head, tail, size) CIRC_CNT((tail), ((head) + 1), (size))
#define CIRC_SPACE_TO_END(head, tail, size) \
	({int end = (size) - 1 - (head); \
	  int n = (end + (tail)) & ((size) - 1); \
	  n <= end ? n : end + 1; })

static int n_ssp, n_lhd;	/* Sol R8 S3: where the RX decoder routes packets */
ssize_t bbd_sensor_write(const char *buf, size_t size) { n_ssp++; return size; }
void bcm_on_packet_received(void *p, unsigned char *d, unsigned int s) { n_lhd++; }
static bool match_ret;
bool bbd_sensor_req_match(const unsigned char *p, size_t n) { return match_ret; }
static int dlw_ret;
void bbd_dlw_note_rpc(unsigned int id, const unsigned char *p, size_t n) { }
int bbd_dlw_account(const unsigned char *p, size_t n, const char **why)
{
	*why = "dlw stub refuses, len";
	return dlw_ret;
}
struct bbd_tl_filter;
#include "crownlte_shub_session.h"

/*
 * R16 (Sol R15-S1): teardown ordering. A producer (a reset that would
 * schedule the retry work, or the LHD-killer timer callback queueing its
 * work) reads dead and then schedules; the teardown sets dead and then
 * cancels synchronously (the cancel waits for a producer in between, as
 * del_timer_sync() / cancel_work_sync() / the reset mutex do). All
 * interleavings of two producer attempts: nothing may be left scheduled
 * after the teardown. dead_first = 0 is the wrong order (cancel, then dead).
 */
struct td { signed char p, pr, t, dead, sched, seen; };
struct td_cfg { int dead_first; long paths, left; };

static void td_dfs(struct td_cfg *c, struct td s)
{
	struct td n;
	int moved = 0;

	if (s.pr < 2 && s.p == 0) {		/* producer reads dead */
		n = s; n.seen = n.dead; n.p = 1; td_dfs(c, n); moved = 1;
	}
	if (s.p == 1) {				/* ... and schedules */
		n = s; if (!n.seen) n.sched = 1; n.p = 0; n.pr++; td_dfs(c, n); moved = 1;
	}
	if (s.t == 0) {
		n = s;
		if (c->dead_first) n.dead = 1; else if (s.p == 0) n.sched = 0; else goto skip0;
		n.t = 1; td_dfs(c, n); moved = 1;
	}
skip0:
	if (s.t == 1 && (c->dead_first ? s.p == 0 : 1)) {
		n = s;
		if (c->dead_first) n.sched = 0; else n.dead = 1;
		n.t = 9; td_dfs(c, n); moved = 1;
	}
	if (!moved) {
		c->paths++;
		if (s.sched)
			c->left++;
	}
}

/*
 * R17 (Sol R16): the teardown gate. Actors 0 and 1 are externally entered
 * producers (or the debug timer), actor 2 the removal (or the probe). Each
 * step is atomic; the DFS runs every interleaving and checks the terminal
 * states. fixed = 1 is R17 (gate: enter = shared + dead check, close =
 * exclusive + dead, held to the end; timer shutdown; wakelock release;
 * retryable unwind with ready gating), fixed = 0 is 9869289c8 (unlocked
 * flag checks only).
 *  G17_WRITE: ttyBCM write (actor 0) and read restart (actor 1) vs removal:
 *    check suspending, queue_work(serial_wq); removal: suspending, flush +
 *    destroy serial_wq. Bad: a queue_work onto the destroyed workqueue.
 *  G17_CTRL: two BBD:SSI_PATCH_BEGIN commands vs removal: check bbd.dead,
 *    take patch_wake_lock. Bad: the wakelock still held at the end.
 *  G17_EIRQ: the SSP enable_irq store (actor 0) and the debug timer
 *    (actor 1, fires up to 3 times: queue work, re-arm) vs removal:
 *    torn_down, stop the timer, cancel the work. Bad: armed or queued at
 *    the end.
 *  G17_PROBE: bbd_init() fails once (after its nodes were published) and is
 *    retried; an opener (actor 0, 2 attempts) races it. Bad: the retry
 *    refused (-EBUSY), a retry memset under an open file, a leaked wakeup
 *    source, or no working hub at the end.
 * Any terminal state with the removal not finished is a deadlock (bad).
 */
/*
 * R18 (Sol R17-S1): enable_irq=0 vs a running debug work, then the removal
 * (or shutdown) closing the teardown gate. The work takes ssp_enable_mutex
 * (M). 65f2f39ee: the store takes M, then cancel_work_sync()s the work.
 * R18: the store takes its own mutex, drains the timer and work with M not
 * held, then takes M for ssp_enable(0). Two stores (=0 and =1) race; work
 * w: 0 idle, 1 queued, 3 running before M, 2 holding M. A terminal state
 * with any actor unfinished is a deadlock (the removal hangs on the gate).
 */
struct ei18 { signed char pc[3], m, s, w, rd, gate; };

static int ei18_step(int r18, struct ei18 *s, int a)
{
	if (a == 2) {				/* the debug work */
		if (s->w == 1) { s->w = 3; return 1; }
		if (s->w == 3 && !s->m) { s->m = 3; s->w = 2; return 1; }
		if (s->w == 2) { s->m = 0; s->w = 0; return 1; }
		return 0;
	}
	if (a == 3) {				/* removal: gate close, drain */
		if (s->pc[2] == 0) {
			if (s->rd)
				return 0;
			s->gate = 1;
			s->pc[2] = 1;
			return 1;
		}
		if (s->pc[2] == 1 && (s->w == 0 || s->w == 1)) {
			s->w = 0;		/* shutdown_debug_timer() */
			s->pc[2] = 9;
			return 1;
		}
		return 0;
	}
	/* a = 0: enable_irq=0; a = 1: enable_irq=1 */
	switch (s->pc[a]) {
	case 0:
		if (s->gate) { s->pc[a] = 9; return 1; }	/* refused */
		s->rd++; s->pc[a] = 1; return 1;
	case 1:					/* R18: store mutex; 65f2f39ee: M */
		if (r18) { if (s->s) return 0; s->s = a + 1; }
		else { if (s->m) return 0; s->m = a + 1; }
		s->pc[a] = a == 0 ? 2 : 3;
		return 1;
	case 2:					/* =0: del_timer_sync + cancel_work_sync */
		if (s->w == 2 || s->w == 3)
			return 0;
		s->w = 0;
		s->pc[a] = 3;
		return 1;
	case 3:					/* R18: M for ssp_enable() / the reset */
		if (r18) { if (s->m) return 0; s->m = a + 1; }
		if (a == 1 && s->w == 0)
			s->w = 1;		/* enable_debug_timer(): fires later */
		s->pc[a] = 4;
		return 1;
	case 4:
		s->m = 0;
		if (r18)
			s->s = 0;
		s->rd--;
		s->pc[a] = 9;
		return 1;
	}
	return 0;
}

static void ei18_dfs(int r18, struct ei18 *s, long *paths, long *dead)
{
	int a, moved = 0;

	for (a = 0; a < 4; a++) {
		struct ei18 n = *s;

		if (a < 2 && n.pc[a] == 9)
			continue;
		if (ei18_step(r18, &n, a)) {
			moved = 1;
			ei18_dfs(r18, &n, paths, dead);
		}
	}
	if (moved)
		return;
	(*paths)++;
	if (s->pc[0] != 9 || s->pc[1] != 9 || s->pc[2] != 9 || s->w)
		(*dead)++;
}

enum { G17_WRITE, G17_CTRL, G17_EIRQ, G17_PROBE };
struct g17 {
	signed char pc[3], pr[3], lat[3];
	signed char rd, wr, gdead;		/* gate: readers, writer, dead */
	signed char flag;			/* suspending / bbd.dead / torn_down */
	signed char wq, queued, uaf;		/* serial_wq */
	signed char wake;			/* patch_wake_lock */
	signed char armed, work, shut, fires;	/* debug timer */
	signed char probed, pub, ready, gen, opened, ws, ebusy, clobber;
};
struct g17_cfg { int scen, fixed; long paths, bad; };

/* gate entry of actor a: 1 moved, 0 blocked; *in = admitted */
static int g17_enter(const struct g17_cfg *c, struct g17 *s, int *in)
{
	*in = 1;
	if (!c->fixed)
		return 1;
	if (s->wr)
		return 0;
	if (s->gdead)
		*in = 0;
	else
		s->rd++;
	return 1;
}

static int g17_step(const struct g17_cfg *c, struct g17 *s, int a)
{
	int in;

	if (a == 2) {				/* the removal or the probe */
		if (c->scen == G17_PROBE) {
			switch (s->pc[2]) {
			case 0:
				if (s->probed) {
					s->ebusy = 1;
					s->pc[2] = 9;
				} else {
					s->probed = 1;
					s->pc[2] = 1;
				}
				return 1;
			case 1:			/* memset + wake_lock_init */
				if (s->opened)
					s->clobber = 1;
				s->gen++;
				s->ws++;
				s->pc[2] = 2;
				return 1;
			case 2:			/* nodes and stores published */
				s->pub = 1;
				s->pc[2] = 3;
				return 1;
			case 3:
				if (s->pr[2] == 0) {	/* the first attempt fails */
					s->pub = 0;
					s->pc[2] = 4;
				} else {
					s->ready = 1;
					s->pc[2] = 9;
				}
				return 1;
			case 4:			/* unwind */
				if (c->fixed) {
					s->ws--;
					s->probed = 0;
				}
				s->pr[2] = 1;
				s->pc[2] = 0;	/* the retry */
				return 1;
			}
			return 0;
		}
		switch (s->pc[2]) {
		case 0:				/* gate close */
			if (c->fixed) {
				if (s->rd)
					return 0;
				s->wr = 1;
				s->gdead = 1;
			}
			s->pc[2] = 1;
			return 1;
		case 1:
			s->flag = 1;
			s->pc[2] = 2;
			return 1;
		case 2:
			if (c->scen == G17_WRITE) {
				s->queued = 0;
				s->wq = 0;
			} else if (c->scen == G17_CTRL) {
				if (c->fixed)
					s->wake = 0;
			} else {		/* del_timer_sync / timer_shutdown_sync */
				s->armed = 0;
				if (c->fixed)
					s->shut = 1;
			}
			s->pc[2] = 3;
			return 1;
		case 3:
			if (c->scen == G17_EIRQ)
				s->work = 0;	/* cancel_work_sync */
			s->wr = 0;
			s->pc[2] = 9;
			return 1;
		}
		return 0;
	}

	if (c->scen == G17_PROBE) {
		if (a != 0 || s->pc[0] == 9)
			return 0;
		if (s->pc[0] == 0) {		/* char device lookup */
			if (!s->pub) {
				if (++s->pr[0] >= 2)
					s->pc[0] = 9;
				return 1;
			}
			s->pc[0] = 1;
			return 1;
		}
		/* bbd_enter(): R17 checks bbd_ready, 9869289c8 does not */
		if (c->fixed && !s->ready) {
			s->pc[0] = ++s->pr[0] >= 2 ? 9 : 0;
			return 1;
		}
		s->opened = s->gen;
		s->pc[0] = 9;
		return 1;
	}

	if (c->scen == G17_EIRQ && a == 1) {	/* the debug timer callback */
		if (!s->armed || s->fires >= 3)
			return 0;
		s->armed = 0;
		s->fires++;
		if (!(c->fixed && s->flag)) {
			s->work = 1;
			s->armed = 1;
		}
		return 1;
	}

	switch (s->pc[a]) {
	case 0:
		if (!g17_enter(c, s, &in))
			return 0;
		s->pc[a] = in ? 1 : 9;
		return 1;
	case 1:
		/* G17_EIRQ: 9869289c8's enable_debug_timer() checks nothing */
		s->lat[a] = c->scen == G17_EIRQ && !c->fixed ? 0 : s->flag;
		s->pc[a] = 2;
		return 1;
	case 2:
		if (!s->lat[a]) {
			if (c->scen == G17_WRITE) {
				if (!s->wq)
					s->uaf = 1;
				else
					s->queued = 1;
			} else if (c->scen == G17_CTRL) {
				s->wake = 1;
			} else if (!s->shut) {	/* mod_timer() after shutdown: no-op */
				s->armed = 1;
			}
		}
		if (c->fixed)
			s->rd--;
		s->pc[a] = 9;
		return 1;
	}
	return 0;
}

static void g17_dfs(struct g17_cfg *c, const struct g17 *s)
{
	int a, moved = 0;

	for (a = 0; a < 3; a++) {
		struct g17 n = *s;

		if (g17_step(c, &n, a)) {
			moved = 1;
			g17_dfs(c, &n);
		}
	}
	if (moved)
		return;
	c->paths++;
	if (s->pc[2] != 9)
		c->bad++;		/* deadlock */
	else if (c->scen == G17_WRITE ? s->uaf || s->queued :
		 c->scen == G17_CTRL ? s->wake :
		 c->scen == G17_EIRQ ? s->armed || s->work :
		 s->ebusy || s->clobber || !s->ready || s->ws != 1)
		c->bad++;
}

/*
 * Sol R14-S1..S3: model of a deferred hub reset (pending, retry work) vs a
 * drop (session change / hub restart), a recovery (ESW:READY drop, then MCU
 * init clears SSP "resetting") and a new refused reset request, all
 * interleavings. r15 = one reset mutex around every drop and the whole retry
 * execution, no cancel; else the 9ff63b014 code (spinlock sections, a
 * non-sync cancel after the drop, two epoch checks around on_mcu_reset, no
 * check before RESET_REQ). lk = LHD killer on (SIGKILL) or off (RESET_REQ).
 * Violations: a pending reset whose work was cancelled (lost), SSP left
 * "resetting" by a suppressed kill (stuck), a RESET_REQ of an older epoch
 * (stale).
 */
struct rr {
	signed char w, n, d, r, wruns;
	signed char epoch, pending, pep, queued, resetting, ep;
};
struct rr_cfg { int r15, lk; long paths, lost, stuck, stale; };

static void rr_dfs(struct rr_cfg *c, struct rr s)
{
	struct rr n;
	int moved = 0;

	/* W: the retry work, up to two runs */
	if (s.w == 0 && s.queued && s.wruns < 2) {
		n = s; n.queued = 0; n.wruns++;
		if (c->r15) {			/* the whole execution under the mutex */
			if (n.pending) {
				n.pending = 0;
				if (n.pep == n.epoch)
					n.resetting = 1;	/* kill or RESET_REQ follows */
			}
		} else if (n.pending) {
			n.pending = 0; n.ep = n.pep; n.w = 1;
		}
		rr_dfs(c, n); moved = 1;
	}
	if (s.w == 1) {				/* first epoch check */
		n = s; n.w = n.ep == n.epoch ? 2 : 0; rr_dfs(c, n); moved = 1;
	}
	if (s.w == 2) {				/* on_mcu_reset */
		n = s; n.resetting = 1; n.w = 3; rr_dfs(c, n); moved = 1;
	}
	if (s.w == 3) {				/* kill (checked again) or RESET_REQ */
		n = s;
		if (c->lk) {
			if (n.ep != n.epoch)
				c->stuck++;	/* suppressed after resetting = 1 */
		} else if (n.ep != n.epoch) {
			c->stale++;
		}
		n.w = 0; rr_dfs(c, n); moved = 1;
	}
	/* N: a new reset request, refused by the backoff: pending + schedule */
	if (s.n == 0) {
		n = s; n.pending = 1; n.pep = n.epoch; n.queued = 1; n.n = 9; rr_dfs(c, n); moved = 1;
	}
	/* D: a drop; the old code then cancels the work non-synchronously */
	if (s.d == 0) {
		n = s; n.epoch++; n.pending = 0; n.d = c->r15 ? 9 : 1; rr_dfs(c, n); moved = 1;
	}
	if (s.d == 1) {
		n = s; n.queued = 0; n.d = 9; rr_dfs(c, n); moved = 1;
	}
	/* R: recovery: ESW:READY drop (+ cancel in the old code), then init completes */
	if (s.r == 0) {
		n = s; n.epoch++; n.pending = 0; n.r = c->r15 ? 2 : 1; rr_dfs(c, n); moved = 1;
	}
	if (s.r == 1) {
		n = s; n.queued = 0; n.r = 2; rr_dfs(c, n); moved = 1;
	}
	if (s.r == 2) {
		n = s; n.resetting = 0; n.r = 9; rr_dfs(c, n); moved = 1;
	}
	if (!moved) {
		c->paths++;
		if (s.pending && !s.queued)
			c->lost++;
	}
}

static void rr_run(struct rr_cfg *c)
{
	struct rr s;

	memset(&s, 0, sizeof(s));
	s.pending = 1; s.queued = 1;	/* a refused reset is waiting */
	rr_dfs(c, s);
}
#include "crownlte_backoff.h"

/*
 * Sol R11: model of power operations racing each other, a session change
 * and RX. Every RX link reset kills an answer RX is assembling. Events: a
 * power-on of the chip (A, B) or a session change (R) bump `ev`; a reset
 * carries the event it belongs to, an answer carries the event current
 * when RX started it. A reset killing an answer started after a newer
 * event than its own is the R11 bug (a stale reset wiping the new chip's or
 * the new session's traffic). split = 641dcbaba: the power op's locked part
 * (rail on, flag cleared) and its reset are separate steps, and the session
 * change does not take the power lock; else R11: one locked section.
 */
struct pr {
	signed char a, b, r, x, ev, aev, bev, rx, rxev;
};
struct pr_cfg { int split; long paths, viol; };

static void pr_reset(struct pr_cfg *c, struct pr *n, int my_ev)
{
	if (n->rx && n->rxev > my_ev)
		c->viol++;
	n->rx = 0;
}

static void pr_dfs(struct pr_cfg *c, struct pr s)
{
	struct pr n;
	int moved = 0, i;

	for (i = 0; i < 2; i++) {	/* A, B: one power-on each */
		signed char *pc = i ? &s.b : &s.a;

		if (*pc == 0) {
			n = s;
			n.ev++;
			if (i)
				n.bev = n.ev;
			else
				n.aev = n.ev;
			if (c->split) {
				(i ? &n.b : &n.a)[0] = 1;	/* lock dropped, reset deferred */
			} else {
				pr_reset(c, &n, n.ev);
				(i ? &n.b : &n.a)[0] = 9;
			}
			pr_dfs(c, n); moved = 1;
		}
		if (*pc == 1) {
			n = s;
			pr_reset(c, &n, i ? n.bev : n.aev);
			(i ? &n.b : &n.a)[0] = 9;
			pr_dfs(c, n); moved = 1;
		}
	}
	/* R: session change (its own reset), under the power lock in R11 */
	if (s.r == 0) {
		n = s; n.ev++; pr_reset(c, &n, n.ev); n.r = 9; pr_dfs(c, n); moved = 1;
	}
	/* X: RX starts an answer, then finishes it; twice */
	if (s.x < 4) {
		n = s;
		if (!n.rx) {
			n.rx = 1; n.rxev = n.ev;
		} else {
			n.rx = 0;
		}
		n.x++; pr_dfs(c, n); moved = 1;
	}
	if (!moved)
		c->paths++;
}

static void pr_run(struct pr_cfg *c)
{
	struct pr s;

	memset(&s, 0, sizeof(s));
	pr_dfs(c, s);
}

/*
 * Sol R8 S1: model of one SSP request's ownership, all interleavings. Every
 * step is one pending_mutex section (or the caller's return):
 *   W  the waiter (bbd_do_transfer): its wait ends (answered -> success, or
 *      timeout), then its tail section, then the caller returns and frees
 *      the buffer it passed
 *   A  the packet assembler: never answers, or takes the request off the
 *      list (bbd_find_ssp_msg) and later completes it (copies the answer
 *      into msg->buffer, wakes, frees)
 *   X  a drop, optional: retirement / MCU ready / malformed answer
 *      (clean_pending_list for a queued request, ssp_pkt_drop_locked for a
 *      detached one)
 * Checked at the end: freed exactly once; no answer written into the
 * caller's buffer after the caller returned; success only if the answer
 * reached the caller's buffer. r8 = the R8 rules, else the R7 code.
 */
struct om {
	signed char w, a, x;
	signed char ms;		/* 0 queued, 1 held by the assembler, 2 freed, 3 orphaned */
	signed char frees, buf;	/* buf: 0 the caller's, 1 none (discard), 2 the assembler's own */
	signed char cvalid, sig, done_set, mdead, abrt, dead, wst, delivered, uaf;
};
struct om_cfg { int r8; long paths, leak, dfree, uaf, fsucc; };

static void om_dfs(struct om_cfg *c, struct om s)
{
	struct om n;
	int moved = 0;

	/* W */
	if (s.w == 0) {
		n = s; n.wst = s.sig ? 1 : -2; n.w = 1; om_dfs(c, n); moved = 1;
	}
	if (s.w == 1) {
		n = s;
		if (!n.mdead) {
			int own = c->r8 && n.wst == -2 && n.ms == 0;

			if (!c->r8 && n.wst == -2 && n.ms == 0)
				n.ms = 3;		/* R7: list_del, never freed */
			if (own) {
				n.ms = 2; n.frees++;
			}
			n.done_set = 0;
			if (n.wst != 1)
				n.dead = 1;
			if (c->r8 && n.wst != 1 && !own && n.buf == 0)
				n.buf = 1;
		}
		if (c->r8 && n.abrt && n.wst == 1)
			n.wst = -1;
		n.w = 2; om_dfs(c, n); moved = 1;
	}
	if (s.w == 2) {
		n = s; n.cvalid = 0; n.w = 3; om_dfs(c, n); moved = 1;
	}
	/* A */
	if (s.a == 0) {
		n = s; n.a = 9; om_dfs(c, n);		/* never answers */
		n = s;
		if (n.ms == 0) {
			n.ms = 1;
			if (n.dead && n.buf == 0)
				n.buf = 2;
			n.a = 1;
		} else {
			n.a = 9;
		}
		om_dfs(c, n); moved = 1;
	}
	if (s.a == 1) {
		n = s;
		if (n.ms == 1) {
			if (n.buf == 0) {
				if (!n.cvalid)
					n.uaf = 1;
				else
					n.delivered = 1;
			}
			if (n.done_set)
				n.sig = 1;
			n.mdead = 1; n.frees++; n.ms = 2;
		}
		n.a = 9; om_dfs(c, n); moved = 1;
	}
	/* X */
	if (s.x == 0) {
		n = s; n.x = 9; om_dfs(c, n);		/* no drop */
		n = s;
		if (n.ms == 0 || (n.ms == 1 && c->r8)) {
			if (c->r8)
				n.abrt = 1;
			if (n.done_set)
				n.sig = 1;
			n.mdead = 1; n.frees++; n.ms = 2;
		} else if (n.ms == 1) {
			n.ms = 3;			/* R7: ssp_pkt.msg = NULL */
		}
		n.x = 9; om_dfs(c, n); moved = 1;
	}
	if (!moved) {
		c->paths++;
		if (s.frees == 0)
			c->leak++;
		if (s.frees > 1)
			c->dfree++;
		if (s.uaf)
			c->uaf++;
		if (s.wst == 1 && !s.delivered)
			c->fsucc++;
	}
}

static void om_run(struct om_cfg *c)
{
	struct om s;

	memset(&s, 0, sizeof(s));
	s.cvalid = 1;
	s.done_set = 1;
	om_dfs(c, s);
}

/*
 * Sol R7 #1: model of the MCU-ready completion vs a session change, all
 * interleavings (depth-first). Processes, each step atomic:
 *   M   the old session's MCU-ready work (generation 0): enable gate (R5),
 *       then init succeeds or gives up after 4 failures, then its completion
 *       (resetting := 0; success also refreshes the check_wait_event() stamps)
 *   R   retirement or final close: generation 0 -> 1 (resetting := 1,
 *       optionally fresh stamps), then the replacement lhd is authorised
 *   N   the new session's MCU-ready work (same work item, so it runs only
 *       after M returned, and only after the authorisation): success or
 *       give-up, completion as above
 *   D   the debug work, twice: reads the generation and its reset condition
 *       (!resetting && an old-session stamp looks stale), then the
 *       generation-gated reset (R6)
 * Violations: a completion of generation 0 that changes state after the
 * bump; a reset after the authorisation driven by an old-session stamp.
 * Switches: mgate = completion checked against the generation under
 * comm_mutex; fresh_ok = success refreshes the stamps; fresh_bump = the
 * bump refreshes them.
 */
struct mr {
	signed char m, r, n, d, dn;
	signed char gen, resetting, oldstamp, auth, dg, dcond;
};
struct mr_cfg { int mgate, fresh_ok, fresh_bump; long paths, viol, dead; };

static void mr_complete(struct mr_cfg *c, struct mr *n, int mgen, int ok)
{
	if (c->mgate && mgen != n->gen)
		return;				/* stale: no state change */
	if (mgen != n->gen)
		c->viol++;			/* stale completion changed state */
	n->resetting = 0;
	if (ok && c->fresh_ok)
		n->oldstamp = 0;
}

static void mr_dfs(struct mr_cfg *c, struct mr s)
{
	struct mr n;
	int moved = 0;

	/* M (generation 0) */
	if (s.m == 0) {
		n = s; n.m = n.gen == 0 ? 1 : 9; mr_dfs(c, n); moved = 1;
	}
	if (s.m == 1) {
		n = s; n.m = 2; mr_dfs(c, n);	/* init succeeds */
		n = s; n.m = 3; mr_dfs(c, n);	/* gives up after 4 failures */
		moved = 1;
	}
	if (s.m == 2 || s.m == 3) {
		n = s; mr_complete(c, &n, 0, s.m == 2); n.m = 9; mr_dfs(c, n); moved = 1;
	}
	/* R */
	if (s.r == 0) {
		n = s; n.gen = 1; n.resetting = 1;
		if (c->fresh_bump)
			n.oldstamp = 0;
		n.r = 1; mr_dfs(c, n); moved = 1;
	}
	if (s.r == 1) {
		n = s; n.auth = 1; n.r = 9; mr_dfs(c, n); moved = 1;
	}
	/* N (generation 1): after M returned and after the authorisation */
	if (s.n == 0 && s.m == 9 && s.auth) {
		n = s; n.n = 1; mr_dfs(c, n);
		n = s; n.n = 2; mr_dfs(c, n);
		moved = 1;
	}
	if (s.n == 1 || s.n == 2) {
		n = s; mr_complete(c, &n, 1, s.n == 1); n.n = 9; mr_dfs(c, n); moved = 1;
	}
	/* D, twice */
	if (s.dn < 2 && s.d == 0) {
		n = s; n.dg = n.gen; n.dcond = !n.resetting && n.oldstamp; n.d = 1; mr_dfs(c, n); moved = 1;
	}
	if (s.d == 1) {
		n = s;
		if (n.dcond && n.dg == n.gen && n.auth)
			c->viol++;		/* the replacement reset for old stamps */
		n.d = 0; n.dn++; mr_dfs(c, n); moved = 1;
	}
	if (!moved) {
		c->paths++;
		if (s.m != 9 || s.r != 9 || s.n != 9 || s.dn != 2)
			c->dead++;
	}
}

static long mr_run(int mgate, int fresh_ok, int fresh_bump, long *paths, long *dead)
{
	struct mr_cfg c = { mgate, fresh_ok, fresh_bump, 0, 0, 0 };
	struct mr s;

	memset(&s, 0, sizeof(s));
	s.resetting = 1;	/* the old hub is being (re)initialised */
	s.oldstamp = 1;		/* an enabled sensor's last event is the old hub's */
	mr_dfs(&c, s);
	*paths = c.paths;
	*dead = c.dead;
	return c.viol;
}

/*
 * Sol R6 #1: model of the hub reset / session change protocol, all
 * interleavings (depth-first). Processes, each step atomic:
 *   T  an SSP transfer of the old session that times out
 *      (comm_mutex; captures the generation; queues the reset work)
 *   W  the reset work (early generation check, then the reset)
 *   D  the debug work (reads the generation and the timeout counter, resets)
 *   R  retirement or final close (comm_mutex: generation++, SSP off,
 *      counters cleared; cancel the pending reset work; then the
 *      replacement lhd is authorised)
 * A reset side effect after the authorisation is a violation (it would
 * disable SSP of / kill the replacement lhd).
 * Switches: gate = check + side effects under comm_mutex (reset_mcu_gen());
 * inlock = reset work queued before comm_mutex is released;
 * clear = counters cleared with the generation bump.
 */
struct rm {
	signed char t, w, r, d;
	signed char lock, gen, down, pending, rgen, tg, wg, dg, dcond, tmo, auth;
};
struct rm_cfg { int gate, inlock, clear; long paths, viol, dead; };

static void rm_effect(struct rm_cfg *c, const struct rm *s)
{
	if (s->auth)
		c->viol++;
}

static void rm_dfs(struct rm_cfg *c, struct rm s)
{
	struct rm n;
	int moved = 0;

	/* T */
	if (s.t == 0 && !s.lock) {
		n = s;
		if (n.down) {
			n.t = 9;		/* bbd_do_transfer: ssp_down, returns */
		} else {
			n.lock = 1; n.tg = n.gen; n.t = 1;
		}
		rm_dfs(c, n); moved = 1;
	}
	if (s.t == 1) {
		n = s; n.tmo++;
		if (c->inlock) { n.rgen = n.tg; n.pending = 1; }
		n.t = 2; rm_dfs(c, n); moved = 1;
	}
	if (s.t == 2) {
		n = s; n.lock = 0; n.t = c->inlock ? 9 : 3; rm_dfs(c, n); moved = 1;
	}
	if (s.t == 3) {
		n = s; n.rgen = n.tg; n.pending = 1; n.t = 9; rm_dfs(c, n); moved = 1;
	}
	/* W */
	if (s.w == 0 && s.pending) {
		n = s; n.pending = 0; n.w = 1; rm_dfs(c, n); moved = 1;
	}
	if (s.w == 1) {
		n = s; n.wg = n.rgen; n.w = n.wg == n.gen ? 2 : 0; rm_dfs(c, n); moved = 1;
	}
	if (s.w == 2 && (!c->gate || !s.lock)) {
		n = s;
		if (!c->gate || n.wg == n.gen)
			rm_effect(c, &n);
		n.w = 0; rm_dfs(c, n); moved = 1;
	}
	/* D */
	if (s.d == 0) {
		n = s; n.dg = n.gen; n.dcond = n.tmo > 0; n.d = 1; rm_dfs(c, n); moved = 1;
	}
	if (s.d == 1 && (!c->gate || !s.lock)) {
		n = s;
		if (n.dcond && (!c->gate || n.dg == n.gen))
			rm_effect(c, &n);
		n.d = 9; rm_dfs(c, n); moved = 1;
	}
	/* R */
	if (s.r == 0 && !s.lock) {
		n = s; n.gen++; n.down = 1;
		if (c->clear)
			n.tmo = 0;
		n.r = 1; rm_dfs(c, n); moved = 1;
	}
	if (s.r == 1) {
		n = s; n.pending = 0; n.r = 2; rm_dfs(c, n); moved = 1;
	}
	if (s.r == 2) {
		n = s; n.auth = 1; n.r = 9; rm_dfs(c, n); moved = 1;
	}
	if (!moved) {
		c->paths++;
		if (s.t != 9 || s.r != 9 || s.d != 9 || s.w != 0 || s.pending)
			c->dead++;
	}
}

static long rm_run(int gate, int inlock, int clear, long *paths, long *dead)
{
	struct rm_cfg c = { gate, inlock, clear, 0, 0, 0 };
	struct rm s;

	memset(&s, 0, sizeof(s));
	rm_dfs(&c, s);
	*paths = c.paths;
	*dead = c.dead;
	return c.viol;
}

#include "bbd_rpc_lh_test.c"

#include "ssp_big_desc.h"

/*
 * Sol R8 S4: a dataframe walk as parse_dataframe() does it, reduced to two
 * instructions: 0x07 = big-data descriptor, 0x2a = an event. alloc_fail
 * simulates the allocation failure after the descriptor; old_order = the R7
 * order (allocate first, return before consuming the descriptor).
 * Returns the number of events seen, -1 truncated frame, -2 garbage parsed.
 */
static int s4_walk(const char *f, int len, int alloc_fail, int old_order)
{
	struct ssp_big_desc d;
	int idx = 0, events = 0;

	while (idx < len) {
		char inst = f[idx++];

		if (inst == 0x07) {
			if (old_order && alloc_fail)
				continue;
			if (ssp_big_desc_take(f, len, &idx, &d))
				return -1;
		} else if (inst == 0x2a) {
			events++;
		} else {
			return -2;
		}
	}
	return events;
}

static int fails;

static void check(const char *name, int got_ref, size_t got_out, int want_ref, size_t want_out)
{
	int ok = got_ref == want_ref && got_out == want_out;

	printf("%s %s (refused %d, out %zu)\n", ok ? "PASS" : "FAIL", name, got_ref, got_out);
	fails += !ok;
}

/* build an escaped frame: seq, payload, flags (+details) */
static size_t frame(unsigned char *o, unsigned char seq, unsigned short flags,
		    const unsigned char *det, int ndet, const unsigned char *pl, int n, int bad_crc)
{
	unsigned char m[4096], crc = 0;
	size_t k = 0, i, w = 0;

	m[k++] = seq;
	m[k++] = n & 0xff;
	m[k++] = flags & 0xff;
	for (i = 0; i < (size_t)ndet; i++)
		m[k++] = det[i];
	if (n)
		memcpy(m + k, pl, n);
	k += n;
	crc = crc_calc_many(&crc, &m[1], k - 1);
	crc = ((crc & 0x0F) << 4) | ((crc & 0xF0) >> 4);
	m[k++] = crc ^ (bad_crc ? 0x5a : 0);
	o[w++] = 0xB0; o[w++] = 0x00;
	for (i = 0; i < k; i++) {
		if (m[i] == 0xB0) { o[w++] = 0xB0; o[w++] = 0x03; }
		else if (m[i] == 0x11) { o[w++] = 0xB0; o[w++] = 0x04; }
		else if (m[i] == 0x13) { o[w++] = 0xB0; o[w++] = 0x05; }
		else o[w++] = m[i];
	}
	o[w++] = 0xB0; o[w++] = 0x01;
	return w;
}

int main(void)
{
	struct bbd_tl_filter *f = bbd_tl_filter_alloc();
	unsigned char out[16384], in[8192];
	size_t n, o;

	bbd_tl_filter_enforce = true;	/* the content-rule cases below: enforce mode */
	int r;
	/* 4.9 bcm477x_rpc_get_version(): ROM GetVersion, stream payload after the SSI control byte */
	static const unsigned char getver[] = { 0xB0, 0x00, 0x00, 0x02, 0x80, 0x03, 0x00, 0x00, 0x00, 0x01, 0xB1, 0xB0, 0x01 };
	unsigned char autob[32];

	bbd_tl_filter_reset(f);
	r = bbd_tl_filter_tx(f, getver, sizeof(getver), out, sizeof(out), &o);
	check("4.9 GetVersion internal frame forwarded verbatim", r, o, 0, sizeof(getver));
	if (memcmp(out, getver, sizeof(getver)))
		printf("FAIL bytes differ\n"), fails++;

	memcpy(in, getver, sizeof(getver)); in[9] ^= 0x02;	/* payload byte: crc no longer matches */
	r = bbd_tl_filter_tx(f, in, sizeof(getver), out, sizeof(out), &o);
	check("bad crc refused", r, o, 1, 0);

	memset(autob, 0x80, sizeof(autob));
	r = bbd_tl_filter_tx(f, autob, sizeof(autob), out, sizeof(out), &o);
	check("autobaud bytes pass", r, o, 0, 32);

	in[0] = 0x55;
	r = bbd_tl_filter_tx(f, in, 1, out, sizeof(out), &o);
	check("garbage byte refused", r, o, 1, 0);

	{
		unsigned char pl[] = { 0x05, 0x04, 0xAA, 0xB0, 0x11, 0x13 };
		n = frame(in, 1, 0, NULL, 0, pl, sizeof(pl), 0);
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("rpc id 5 with escaped bytes forwarded", r, o, 0, n);
		/* split across two writes */
		r = bbd_tl_filter_tx(f, in, 5, out, sizeof(out), &o);
		check("split frame part 1 held", r, o, 0, 0);
		if (bbd_tl_filter_pending(f) != 5) printf("FAIL pending %zu\n", bbd_tl_filter_pending(f)), fails++;
		r = bbd_tl_filter_tx(f, in + 5, n - 5, out, sizeof(out), &o);
		check("split frame part 2 forwarded", r, o, 0, n);
	}
	{
		unsigned char pl[] = { 0x21, 0x01, 0x00 };	/* id 33 SensorResponse */
		n = frame(in, 2, 0, NULL, 0, pl, sizeof(pl), 0);
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("rpc id 33 (chip->host) refused", r, o, 1, 0);
	}
	{
		unsigned char pl[] = { 0x80, 0x40, 0x01, 0x00 };	/* id 64 */
		n = frame(in, 3, 0, NULL, 0, pl, sizeof(pl), 0);
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("rpc id 64 refused", r, o, 1, 0);
	}
	{
		unsigned char pl[] = { 0x20, 0x03, 0x01, 0x00, 0x42 };	/* id 32 SensorRequest */
		n = frame(in, 4, 0, NULL, 0, pl, sizeof(pl), 0);
		match_ret = false;
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("sensor request not queued by the kernel refused", r, o, 1, 0);
		match_ret = true;
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("sensor request queued by the kernel forwarded", r, o, 0, n);
	}
	{
		unsigned char pl[20], det[] = { 0x01, 0x00 };	/* FLAG_EXTENDED -> INTERNAL */
		memset(pl, 0x7e, sizeof(pl));
		n = frame(in, 5, 0x80, det, 2, pl, sizeof(pl), 0);
		dlw_ret = -EACCES;
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("20-byte internal packet outside the window refused", r, o, 1, 0);
		dlw_ret = 0;
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("20-byte internal packet inside the window forwarded", r, o, 0, n);
	}
	{
		unsigned char pl[] = { 0x01, 0x00 }, det[] = { 0x04, 0x00 };	/* extended bit 10: unknown */
		n = frame(in, 6, 0x80, det, 2, pl, sizeof(pl), 0);
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("unknown transport flag refused", r, o, 1, 0);
	}
	{
		unsigned char pl[] = { 0x05, 0x09, 0x01 };	/* rpc longer than packet */
		n = frame(in, 7, 0, NULL, 0, pl, sizeof(pl), 0);
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("truncated rpc refused", r, o, 1, 0);
	}
	{
		unsigned char ack[1] = { 0 };	/* pure ack: flag PACKET_ACK, no payload */
		n = frame(in, 8, 0x01, ack, 1, NULL, 0, 0);
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("pure ack frame forwarded", r, o, 0, n);
	}
	{
		unsigned char big[2200];
		memset(big, 0x05, sizeof(big));
		in[0] = 0xB0; in[1] = 0x00;
		memcpy(in + 2, big, sizeof(big));
		in[2 + sizeof(big)] = 0xB0; in[3 + sizeof(big)] = 0x01;
		r = bbd_tl_filter_tx(f, in, 4 + sizeof(big), out, sizeof(out), &o);
		check("oversized frame refused", r, o, 1, 0);
	}
	{
		/*
		 * Sol R2 #3: a lone opening ESC, then the rest of the 13-byte
		 * GetVersion frame, into a 16-byte TX ring with exactly 12 bytes
		 * free that wraps after 3 bytes. Before R2 the ESC was not counted
		 * as pending and the 13-byte output spun the copy loop forever.
		 */
		char ring[16];
		struct circ_buf c = { ring, 13, 10 };	/* CIRC_SPACE = 12 */
		unsigned char scratch[64];
		size_t q = 0, i;
		int ok = 1;

		bbd_tl_filter_reset(f);
		memset(ring, 0, sizeof(ring));
		r = bbd_tl_filter_tx_ring(f, getver, 1, &c, 16, scratch, sizeof(scratch), &q);
		check("R2#3 lone ESC accepted, nothing queued", r, q, 0, 0);
		if (bbd_tl_filter_pending(f) != 1)
			printf("FAIL pending after lone ESC %zu != 1\n", bbd_tl_filter_pending(f)), fails++;
		else
			printf("PASS pending after lone ESC = 1\n");
		if (bbd_tl_filter_room(f, CIRC_SPACE(c.head, c.tail, 16)) != 11)
			printf("FAIL room != 11\n"), fails++;
		else
			printf("PASS room with 12 free and the ESC held = 11\n");
		r = bbd_tl_filter_tx_ring(f, getver + 1, 12, &c, 16, scratch, sizeof(scratch), &q);
		check("R2#3 the old 12-byte write is refused up front (-ENOSPC), state unchanged",
		      r, q, -ENOSPC, 0);
		if (c.head != 13 || bbd_tl_filter_pending(f) != 1)
			printf("FAIL state changed by the refused write\n"), fails++;
		r = bbd_tl_filter_tx_ring(f, getver + 1, 11, &c, 16, scratch, sizeof(scratch), &q);
		check("R2#3 11 bytes fit the room, frame held", r, q, 0, 0);
		if (bbd_tl_filter_room(f, CIRC_SPACE(c.head, c.tail, 16)) != 0)
			printf("FAIL room after 11 bytes not 0\n"), fails++;
		else
			printf("PASS room 0: the writer stops and poll reports no POLLOUT\n");
		c.tail = c.head;			/* the worker drained the ring */
		r = bbd_tl_filter_tx_ring(f, getver + 12, 1, &c, 16, scratch, sizeof(scratch), &q);
		check("R2#3 last byte after the drain: 13-byte frame queued across the wrap", r, q, 0, 13);
		for (i = 0; i < 13; i++)
			ok &= (unsigned char)ring[(13 + i) & 15] == getver[i];
		printf("%s the ring holds the frame byte for byte\n", ok ? "PASS" : "FAIL");
		fails += !ok;
		bbd_tl_filter_reset(f);
		r = bbd_tl_filter_tx(f, getver, sizeof(getver), out, 12, &o);
		check("R2#3 frame larger than outcap is refused, never overrun", r, o, 1, 0);
	}
	{
		/*
		 * Sol R2 #3, exhaustive: two frames (GetVersion + an RPC frame with
		 * escapes) written in two write() calls split at every byte, into a
		 * 32-byte ring at every head position and every fill level, with the
		 * bcm_spi_write() loop (feed min(room, left); when room is 0 the
		 * "worker" drains). Every case must deliver exactly the input bytes,
		 * never return -ENOSPC and never stall.
		 */
		unsigned char stream[64], got[256], scratch[128];
		unsigned char pl[] = { 0x05, 0x04, 0xAA, 0xB0, 0x11, 0x13 };
		size_t sl, split, head, fill, cases = 0, bad = 0;

		memcpy(stream, getver, sizeof(getver));
		sl = sizeof(getver) + frame(stream + sizeof(getver), 9, 0, NULL, 0, pl, sizeof(pl), 0);
		for (split = 0; split <= sl; split++)
			for (head = 0; head < 32; head++)
				for (fill = 0; fill < 31; fill++) {
					char ring[32];
					struct circ_buf c = { ring, (int)head, (int)((head + 32 - fill) & 31) };
					size_t gl = 0, part, done, guard = 0;

					bbd_tl_filter_reset(f);
					for (part = 0; part < 2; part++) {
						const unsigned char *in = part ? stream + split : stream;
						size_t n = part ? sl - split : split;

						done = 0;
						while (done < n && guard++ < 1000) {
							size_t room = bbd_tl_filter_room(f, CIRC_SPACE(c.head, c.tail, 32));
							size_t chunk = min(n - done, room), q;

							if (!chunk) {	/* drain everything */
								while (c.tail != c.head) {
									got[gl++] = ring[c.tail];
									c.tail = (c.tail + 1) & 31;
								}
								continue;
							}
							r = bbd_tl_filter_tx_ring(f, in + done, chunk, &c, 32,
										  scratch, sizeof(scratch), &q);
							if (r)
								bad++;
							done += chunk;
						}
					}
					while (c.tail != c.head) {
						got[gl++] = ring[c.tail];
						c.tail = (c.tail + 1) & 31;
					}
					/* fill bytes were "old" data: compare the tail only */
					if (guard >= 1000 || gl < sl || memcmp(got + gl - sl, stream, sl))
						bad++;
					cases++;
				}
		printf("%s R2#3 exhaustive split x head x fill: %zu cases, %zu bad\n",
		       bad ? "FAIL" : "PASS", cases, bad);
		fails += bad != 0;
	}
	{
		/*
		 * Sol R3 #3: patch-content compare (bbd_blob_follow()). A 136-byte
		 * "blob", packets with a 16-byte header: discovery needs >= 16 data
		 * bytes, then any positive tail inside the blob must match. Before R3
		 * the 24-byte tail packet (16 header + 8 data) could not match.
		 */
		unsigned char blob[136], pkt[128];
		size_t cur = 0;
		int hdr = -1, k, i;

		for (i = 0; i < (int)sizeof(blob); i++)
			blob[i] = (unsigned char)(i * 37 + 11);
#define PKT(h, off, len) (memset(pkt, 0xEE, (h)), memcpy(pkt + (h), blob + (off), (len)), (size_t)((h) + (len)))
		k = bbd_blob_follow(NULL, 0, &cur, &hdr, pkt, 40);
		check("R3#3 no blob: no match", k, cur, -1, 0);
		k = bbd_blob_follow(blob, sizeof(blob), &cur, &hdr, pkt, PKT(16, 0, 12));
		check("R3#3 discovery refuses 12 data bytes (< 16 sample)", k, cur, -1, 0);
		k = bbd_blob_follow(blob, sizeof(blob), &cur, &hdr, pkt, PKT(16, 0, 64));
		check("R3#3 discovery learns header 16 (64 data bytes)", k, cur, 16, 64);
		k = bbd_blob_follow(blob, sizeof(blob), &cur, &hdr, pkt, PKT(8, 64, 64));
		check("R3#3 a different header length after learning is refused", k, cur, -1, 64);
		k = bbd_blob_follow(blob, sizeof(blob), &cur, &hdr, pkt, PKT(16, 64, 64));
		check("R3#3 next packet continues at 64", k, cur, 16, 128);
		k = bbd_blob_follow(blob, sizeof(blob), &cur, &hdr, pkt, PKT(16, 0, 8));
		check("R3#3 out-of-order data refused", k, cur, -1, 128);
		pkt[16 + 3] ^= 0xFF;
		k = bbd_blob_follow(blob, sizeof(blob), &cur, &hdr, pkt, 24);
		check("R3#3 one wrong byte refused", k, cur, -1, 128);
		k = bbd_blob_follow(blob, sizeof(blob), &cur, &hdr, pkt, 16);
		check("R3#3 header only (no data) refused", k, cur, -1, 128);
		k = bbd_blob_follow(blob, sizeof(blob), &cur, &hdr, pkt, PKT(16, 128, 8));
		check("R3#3 24-byte tail (16 + 8) at the blob end matches", k, cur, 16, 136);
		k = bbd_blob_follow(blob, sizeof(blob), &cur, &hdr, pkt, PKT(16, 128, 8));
		check("R3#3 nothing past the blob end", k, cur, -1, 136);
		cur = 0;
		hdr = -1;
		k = bbd_blob_follow(blob, sizeof(blob), &cur, &hdr, pkt, PKT(0, 0, 100));
		check("R3#3 header 0 discovered", k, cur, 0, 100);
		k = bbd_blob_follow(blob, sizeof(blob), &cur, &hdr, pkt, PKT(0, 100, 36));
		check("R3#3 header 0 tail to the end", k, cur, 0, 136);
#undef PKT
	}
	{
		/*
		 * Sol R4: hub sessions (crownlte_shub_session.h). lhd A opens three
		 * hub files; its vfork/exec child C inherits them; A dies; init's
		 * replacement lhd B must get a fresh session, the stale files must
		 * stay refused and their release must not touch B's session.
		 */
		static char a, ma, c, mc, b, mb;	/* thread groups and mms */
		struct shub_sess sa = { .id = 1, .owner = &a, .mm = &ma };
		struct shub_sess sb = { .id = 2, .owner = &b, .mm = &mb };
		struct shub_sess *cur = NULL, *old;
		bool ended = false, live;
		int bad = 0, step = 0;

#define T(cond) do { step++; if (!(cond)) { printf("FAIL R4 session step %d: %s\n", step, #cond); bad++; } } while (0)
		T(shub_sess_decide(cur, &a, &ma, false) == SHUB_SESS_NEW);
		cur = &sa;
		sa.files = 1;
		T(shub_sess_decide(cur, &a, &ma, false) == SHUB_SESS_JOIN);
		sa.files++;
		T(shub_sess_decide(cur, &a, &ma, false) == SHUB_SESS_JOIN);
		sa.files++;					/* bbd_control, ttyBCM, bbd_sensor */
		T(shub_sess_io_ok(cur, &sa, &a, &ma));		/* A's own I/O */
		T(!shub_sess_io_ok(cur, &sa, &c, &mc));		/* child C with A's fd */
		T(!shub_sess_io_ok(cur, &sa, &a, &mc));		/* A after exec */
		/* B while A lives: refused, nothing changes */
		T(shub_sess_decide(cur, &b, &mb, false) == SHUB_SESS_BUSY_OTHER);
		T(shub_sess_decide(cur, &a, &mb, false) == SHUB_SESS_BUSY_EARLIER);
		T(cur == &sa && sa.files == 3 && !sa.retired);
		/* A dies (C still holds the three files): B retires A's session */
		T(shub_sess_decide(cur, &b, &mb, true) == SHUB_SESS_RETIRE_NEW);
		old = shub_sess_retire(&cur);
		T(old == &sa && sa.retired && !cur);
		cur = &sb;
		sb.files = 1;
		T(shub_sess_decide(cur, &b, &mb, false) == SHUB_SESS_JOIN);
		sb.files++;
		/* stale files: refused for anyone, also B */
		T(!shub_sess_io_ok(cur, &sa, &c, &mc));
		T(!shub_sess_io_ok(cur, &sa, &b, &mb));
		T(!shub_sess_live(cur, &sa));
		T(shub_sess_io_ok(cur, &sb, &b, &mb));
		T(shub_sess_io_ok(cur, NULL, &b, &mb));		/* /sys/bbd store by B */
		T(!shub_sess_io_ok(cur, NULL, &c, &mc));	/* ... by C */
		/* C closes the stale files: no tear-down, B untouched */
		live = shub_sess_close(&cur, &sa, &ended);
		T(!live && !ended && cur == &sb && sb.files == 2);
		live = shub_sess_close(&cur, &sa, &ended);
		live |= shub_sess_close(&cur, &sa, &ended);
		T(!live && !ended && cur == &sb && sb.files == 2 && sa.files == 0);
		/* B closes its files: tear-down each time, session ends on the last */
		live = shub_sess_close(&cur, &sb, &ended);
		T(live && !ended && cur == &sb);
		live = shub_sess_close(&cur, &sb, &ended);
		T(live && ended && !cur);
		/* a late release of an ended session's file is stale */
		sb.files = 1;
		live = shub_sess_close(&cur, &sb, &ended);
		T(!live && !ended && !cur);
		T(shub_sess_decide(cur, &b, &mb, false) == SHUB_SESS_NEW);
#undef T
		printf("%s R4 session lifecycle: %d steps, %d failed\n", bad ? "FAIL" : "PASS", step, bad);
		fails += bad != 0;
	}
	{
		/*
		 * Sol R5 #2: session liveness (shub_sess_alive()). Inputs are the
		 * threads of the owning thread group as the kernel sees them
		 * (for_each_thread(): current mm, PF_EXITING). Old rule (R4):
		 * dead = no task in the thread group || mm has no users.
		 */
		static char old_mm, new_mm, other_mm;
		struct shub_thread_view one[1], two[2], three[3];
		static char a, b;
		struct shub_sess sa = { .id = 1, .owner = &a, .mm = &old_mm };
		struct shub_sess *cur = &sa;
		int bad = 0, step = 0;
		bool dead;

#define T(cond) do { step++; if (!(cond)) { printf("FAIL R5 liveness step %d: %s\n", step, #cond); bad++; } } while (0)
#define R4_DEAD(n, mm_users) (!(n) || !(mm_users))
		/* 1. lhd running: one thread on the recorded mm */
		one[0] = (struct shub_thread_view){ &old_mm, false };
		T(shub_sess_alive(&old_mm, one, 1));
		/* 2. multi-threaded lhd, main thread exiting, a worker still runs */
		three[0] = (struct shub_thread_view){ &old_mm, true };
		three[1] = (struct shub_thread_view){ &old_mm, false };
		three[2] = (struct shub_thread_view){ &old_mm, true };
		T(shub_sess_alive(&old_mm, three, 3));
		/* 3. every thread exiting */
		three[1].exiting = true;
		T(!shub_sess_alive(&old_mm, three, 3));
		/* 4. thread group gone */
		T(!shub_sess_alive(&old_mm, NULL, 0));
		/*
		 * 5. Sol R5 case: lhd made a CLONE_VM child (other thread group,
		 * so not in the list), then exec'd: its one thread now runs a new
		 * mm. The child keeps old_mm alive (mm_users 1) and the group is
		 * still there, so the R4 rule kept the session alive.
		 */
		one[0] = (struct shub_thread_view){ &new_mm, false };
		dead = !shub_sess_alive(&old_mm, one, 1);
		T(dead);
		T(!R4_DEAD(1, 1));	/* documents the R4 miss */
		/* 6. exec from a non-leader thread: de_thread leaves one thread on the new mm */
		T(!shub_sess_alive(&old_mm, one, 1));
		/* 7. zombie leader (mm NULL) with a live worker thread on old_mm */
		two[0] = (struct shub_thread_view){ NULL, true };
		two[1] = (struct shub_thread_view){ &old_mm, false };
		T(shub_sess_alive(&old_mm, two, 2));
		/* 8. zombie leader only */
		T(!shub_sess_alive(&old_mm, two, 1));
		/* 9. a thread with no mm that is not exiting does not count either */
		two[0] = (struct shub_thread_view){ NULL, false };
		T(!shub_sess_alive(&old_mm, two, 1));
		/* 10. lhd in vfork() waiting for its child: still on old_mm, alive */
		one[0] = (struct shub_thread_view){ &old_mm, false };
		T(shub_sess_alive(&old_mm, one, 1));
		/* 11. an unrelated mm user (other group, other mm) never counts */
		one[0] = (struct shub_thread_view){ &other_mm, false };
		T(!shub_sess_alive(&old_mm, one, 1));
		/* 12. exec'd lhd (case 5) is retired by the next legitimate lhd */
		one[0] = (struct shub_thread_view){ &new_mm, false };
		T(shub_sess_decide(cur, &b, &new_mm, !shub_sess_alive(cur->mm, one, 1)) == SHUB_SESS_RETIRE_NEW);
		/* 13. ... and also by init's replacement in the SAME thread group (exec'd lhd re-exec of lhd) */
		T(shub_sess_decide(cur, &a, &new_mm, !shub_sess_alive(cur->mm, one, 1)) == SHUB_SESS_RETIRE_NEW);
		/* 14. while lhd lives, a second lhd is refused */
		one[0] = (struct shub_thread_view){ &old_mm, false };
		T(shub_sess_decide(cur, &b, &new_mm, !shub_sess_alive(cur->mm, one, 1)) == SHUB_SESS_BUSY_OTHER);
#undef R4_DEAD
#undef T
		printf("%s R5 session liveness: %d steps, %d failed\n", bad ? "FAIL" : "PASS", step, bad);
		fails += bad != 0;
	}
	{
		/*
		 * Sol R5 #4: a /sys/bbd store holds the session like a file
		 * (crownlte_shub_s2_io_hold()), so the final close of lhd's last
		 * node cannot end the session (and run the cleanup) under it.
		 */
		static char b, mb, c, mc;
		struct shub_sess sb = { .id = 7, .owner = &b, .mm = &mb };
		struct shub_sess *cur = &sb;
		bool ended = false, live;
		int bad = 0, step = 0;

#define T(cond) do { step++; if (!(cond)) { printf("FAIL R5 store hold step %d: %s\n", step, #cond); bad++; } } while (0)
		sb.files = 1;					/* lhd's last open node */
		T(shub_sess_io_ok(cur, NULL, &b, &mb));		/* store by lhd: held */
		sb.files++;
		T(!shub_sess_io_ok(cur, NULL, &c, &mc));	/* store by another process */
		live = shub_sess_close(&cur, &sb, &ended);	/* lhd closes its last node */
		T(live && !ended && cur == &sb);		/* not ended under the store */
		live = shub_sess_close(&cur, &sb, &ended);	/* the store releases */
		T(live && ended && !cur);			/* ends now, cleanup after the store */
		T(!shub_sess_io_ok(cur, NULL, &b, &mb));	/* no session: next store refused */
#undef T
		printf("%s R5 store hold: %d steps, %d failed\n", bad ? "FAIL" : "PASS", step, bad);
		fails += bad != 0;
	}
	{
		/* Sol R6 #1: reset vs session change, every interleaving */
		static const struct { int gate, inlock, clear; const char *what; int must_fail; } v[] = {
			{ 1, 1, 1, "R6 (gate under comm_mutex, queued in lock, counters cleared)", 0 },
			{ 0, 0, 0, "R5 (generation checked outside the lock)", 1 },
			{ 0, 1, 1, "R6 without the locked gate", 1 },
			{ 1, 1, 0, "R6 without clearing the counters", 1 },
			{ 1, 0, 1, "R6 with the work queued after the unlock", 0 },
		};
		int i, bad = 0;

		for (i = 0; i < (int)(sizeof(v) / sizeof(v[0])); i++) {
			long paths, dead, viol = rm_run(v[i].gate, v[i].inlock, v[i].clear, &paths, &dead);
			int ok = dead == 0 && (v[i].must_fail ? viol > 0 : viol == 0);

			printf("%s R6 reset model %s: %ld interleavings, %ld resets after the authorisation, %ld stuck\n",
			       ok ? "PASS" : "FAIL", v[i].what, paths, viol, dead);
			bad += !ok;
		}
		fails += bad != 0;
	}
	{
		/* Sol R7 #1: MCU-ready completion vs session change, every interleaving */
		static const struct { int mgate, fresh_ok, fresh_bump; const char *what; int must_fail; } v[] = {
			{ 1, 1, 1, "R7 (gated completion, fresh stamps at the bump and on success)", 0 },
			{ 0, 0, 0, "R6 (completion not gated, no fresh stamps)", 1 },
			{ 0, 1, 1, "R7 without the completion gate", 1 },
			{ 1, 1, 0, "R7 without fresh stamps at the bump", 1 },
			{ 1, 0, 1, "R7 without fresh stamps on success", 0 },
		};
		int i, bad = 0;

		for (i = 0; i < (int)(sizeof(v) / sizeof(v[0])); i++) {
			long paths, dead, viol = mr_run(v[i].mgate, v[i].fresh_ok, v[i].fresh_bump, &paths, &dead);
			int ok = dead == 0 && (v[i].must_fail ? viol > 0 : viol == 0);

			printf("%s R7 MCU-ready model %s: %ld interleavings, %ld violations, %ld stuck\n",
			       ok ? "PASS" : "FAIL", v[i].what, paths, viol, dead);
			bad += !ok;
		}
		fails += bad != 0;
	}
	{
		/*
		 * Sol R8 S3: reliable IRpcSensorResponse packets (RPC id 33) through
		 * the RX decoder: to SSP (bbd_sensor_write) or to lhd
		 * (bcm_on_packet_received), across a ttyBCM reopen (framing reset)
		 * and a hub restart (link reset).
		 */
		unsigned char fr[512];
		unsigned char tl = 0;
		size_t fn;
		int s0 = 0, l0 = 0, bad = 0, step = 0;

#define REL(rs, half) do { \
		unsigned char pl[6] = { 33, 4, 2, 0, 0x5a, (unsigned char)(rs) }; \
		unsigned char det = (unsigned char)(rs); \
		fn = frame(fr, tl++, 2 /* FLAG_RELIABLE_PACKET */, &det, 1, pl, 6, 0); \
		bbd_parse_asic_data(fr, (half) ? fn / 2 : fn, NULL, NULL); \
	} while (0)
#define MARK() (s0 = n_ssp, l0 = n_lhd)
#define GOT(ds, dl) (n_ssp - s0 == (ds) && n_lhd - l0 == (dl))
#define T(cond) do { step++; if (!(cond)) { printf("FAIL R8 S3 step %d: %s\n", step, #cond); bad++; } } while (0)
		bbd_parse_asic_reset_framing();
		bbd_parse_asic_reset_link();
		MARK(); REL(1, 0); T(GOT(1, 0));		/* first after boot */
		MARK(); REL(2, 0); T(GOT(1, 0));
		MARK(); REL(2, 0); T(GOT(0, 1));		/* retransmission: not processed twice */
		bbd_parse_asic_reset_framing();			/* ttyBCM reopen, hub keeps running */
		MARK(); REL(2, 0); T(GOT(0, 1));		/* still a retransmission after the reopen */
		MARK(); REL(3, 0); T(GOT(1, 0));		/* Sol's case: the next one reaches SSP */
		MARK(); REL(4, 1); bbd_parse_asic_reset_framing(); REL(4, 0);
		T(GOT(1, 0));					/* half frame dropped by a reopen */
		MARK(); REL(9, 0); T(GOT(0, 1));		/* gap: wrong reliable seq, to lhd */
		bbd_parse_asic_reset_framing();
		bbd_parse_asic_reset_link();			/* hub restarted (power on / new patch) */
		MARK(); REL(200, 0); T(GOT(1, 0));		/* the first one sets the base */
		MARK(); REL(201, 0); T(GOT(1, 0));
		MARK(); REL(201, 0); T(GOT(0, 1));
		MARK(); REL(203, 0); T(GOT(0, 1));
		bbd_parse_asic_reset_framing();
		bbd_parse_asic_reset_link();
		MARK(); REL(1, 0); T(GOT(1, 0));		/* boot-like start */
#undef T
#undef GOT
#undef MARK
#undef REL
		printf("%s R8 S3 reliable sequence across reopen and hub restart: %d steps, %d failed\n",
		       bad ? "FAIL" : "PASS", step, bad);
		fails += bad != 0;
	}
	{
		/* Sol R8 S4: big-data descriptor consumed whole or not at all */
		char f[16] = { 0x07, 0x01, 0x10, 0, 0, 0, 0x78, 0x56, 0x34, 0x12, 0x2a, 0x2a };
		struct ssp_big_desc d;
		int idx, bad = 0, step = 0;

#define T(cond) do { step++; if (!(cond)) { printf("FAIL R8 S4 step %d: %s\n", step, #cond); bad++; } } while (0)
		idx = 1;
		T(!ssp_big_desc_take(f, 12, &idx, &d) && idx == 10 && d.type == 1 &&
		  d.length == 16 && d.addr == 0x12345678 && f[idx] == 0x2a);
		idx = 1;
		T(ssp_big_desc_take(f, 9, &idx, &d) == -1 && idx == 1);	/* truncated: cursor kept */
		idx = 1;
		T(!ssp_big_desc_take(f, 10, &idx, &d) && idx == 10);		/* exactly at the end */
		idx = 11;
		T(ssp_big_desc_take(f, 10, &idx, &d) == -1 && idx == 11);	/* cursor past the end */
		T(s4_walk(f, 12, 0, 0) == 2);					/* both events after it */
		T(s4_walk(f, 12, 1, 0) == 2);					/* allocation failure: same */
		T(s4_walk(f, 12, 1, 1) != 2);					/* the R7 order misparses */
		T(s4_walk(f, 9, 0, 0) == -1);					/* truncated frame ends */
#undef T
		printf("%s R8 S4 big-data descriptor cursor: %d steps, %d failed\n",
		       bad ? "FAIL" : "PASS", step, bad);
		fails += bad != 0;
	}
	{
		/* Sol R8 S1: request ownership, every interleaving */
		struct om_cfg r8 = { 1 }, r7 = { 0 };
		int ok;

		om_run(&r8);
		om_run(&r7);
		ok = !r8.leak && !r8.dfree && !r8.uaf && !r8.fsucc;
		printf("%s R8 S1 request ownership R8: %ld interleavings, %ld leaks, %ld double frees, %ld writes after return, %ld false successes\n",
		       ok ? "PASS" : "FAIL", r8.paths, r8.leak, r8.dfree, r8.uaf, r8.fsucc);
		fails += !ok;
		ok = r7.leak && r7.uaf && r7.fsucc;
		printf("%s R8 S1 request ownership R7 (must fail): %ld interleavings, %ld leaks, %ld double frees, %ld writes after return, %ld false successes\n",
		       ok ? "PASS" : "FAIL", r7.paths, r7.leak, r7.dfree, r7.uaf, r7.fsucc);
		fails += !ok;
	}
	{
		/*
		 * Sol R10-S2: shub_power_link_step() over every sequence of up to 3
		 * mcu_power writes (on/off x pre-read ok/fails x pre on/off x
		 * post-read ok/fails x post on/off). "need": a chip restart may have
		 * happened since the last link reset (an off attempt, or an on not
		 * starting from a verified on, or an unknown state). Checked: a
		 * reset only after a read-back on; never missed when needed and
		 * the rail reads back on; never on an idempotent verified on when
		 * nothing is needed. The R9 rule (cached state when the read
		 * fails, reset only if the write succeeded) must miss some.
		 */
		long seqs = 0, bad = 0, r9_miss = 0;
		int n, k, code[3];

		for (n = 1; n <= 3; n++) {
			int total = 1;

			for (k = 0; k < n; k++)
				total *= 32;
			for (k = 0; k < total; k++) {
				bool owed = true, need = true, cached_on = false, r9_owe = true;
				int i, c = k;

				for (i = 0; i < n; i++) {
					code[i] = c % 32;
					c /= 32;
				}
				seqs++;
				for (i = 0; i < n; i++) {
					bool on = code[i] & 1, pre_ok = code[i] & 2, pre_on = code[i] & 4;
					bool post_ok = code[i] & 8, post_on = code[i] & 16;
					bool was_on9, rs, rs9;

					if (!pre_ok || !on || !pre_on)
						need = true;		/* restart possible */
					rs = shub_power_link_step(&owed, on, pre_ok, pre_on, post_ok, post_on);
					if (rs && !(on && post_ok && post_on))
						bad++;			/* reset without a read-back on */
					if (need && on && post_ok && post_on && !rs)
						bad++;			/* missed */
					if (!need && on && pre_ok && pre_on && rs)
						bad++;			/* spurious on idempotent on */
					if (rs)
						need = false;
					/* R9: write "succeeded" = post read ok and matches */
					was_on9 = pre_ok ? pre_on : cached_on;
					rs9 = on && post_ok && post_on && !was_on9;
					if (post_ok)
						cached_on = post_on;
					if (!on || !pre_ok || !pre_on)
						r9_owe = true;
					if (r9_owe && on && post_ok && post_on && !rs9)
						r9_miss++;
					if (rs9 || (on && post_ok && post_on))
						r9_owe = false;
				}
			}
		}
		printf("%s R10 S2 link-reset-owed: %ld power-write sequences, %ld failed; R9 rule misses %ld (must be > 0)\n",
		       !bad && r9_miss ? "PASS" : "FAIL", seqs, bad, r9_miss);
		fails += bad || !r9_miss;
	}
	{
		/* Sol R11: deferred link reset vs power ops, session change, RX */
		struct pr_cfg old = { 1 }, r11 = { 0 };

		pr_run(&old);
		pr_run(&r11);
		printf("%s R11 power-op serialisation: R11 %ld interleavings, %ld stale resets; 641dcbaba %ld interleavings, %ld stale resets (must be > 0)\n",
		       !r11.viol && old.viol ? "PASS" : "FAIL", r11.paths, r11.viol, old.paths, old.viol);
		fails += r11.viol || !old.viol;
	}
	{
		/*
		 * R13 F2: audit mode (default). Content rules forward and count;
		 * framing integrity and bounds stay enforced.
		 */
		unsigned char pl33[] = { 0x21, 0x01, 0x00 };			/* id 33 */
		unsigned char pl46[] = { 0x2e, 0x02, 0x01, 0x02 };		/* id 46 (r12 trial) */
		unsigned char pl64[] = { 0x80, 0x40, 0x01, 0x00 };		/* id 64 */
		unsigned char pl32[] = { 0x20, 0x03, 0x01, 0x00, 0x42 };	/* id 32, not queued */
		unsigned char trunc[] = { 0x05, 0x09, 0x01 };			/* rpc longer than packet */
		unsigned char pl20[20], det[] = { 0x01, 0x00 }, udet[] = { 0x04, 0x00 }, upl[] = { 0x01, 0x00 };

		bbd_tl_filter_enforce = false;
		bbd_tl_filter_reset(f);
		n = frame(in, 20, 0, NULL, 0, pl33, sizeof(pl33), 0);
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("R13 audit: rpc id 33 forwarded", r, o, 0, n);
		n = frame(in, 21, 0, NULL, 0, pl46, sizeof(pl46), 0);
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("R13 audit: rpc id 46 forwarded", r, o, 0, n);
		n = frame(in, 22, 0, NULL, 0, pl64, sizeof(pl64), 0);
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("R13 audit: rpc id 64 forwarded", r, o, 0, n);
		match_ret = false;
		n = frame(in, 23, 0, NULL, 0, pl32, sizeof(pl32), 0);
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("R13 audit: unmatched sensor request forwarded", r, o, 0, n);
		match_ret = true;
		n = frame(in, 24, 0, NULL, 0, trunc, sizeof(trunc), 0);
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("R13 audit: malformed rpc list forwarded", r, o, 0, n);
		memset(pl20, 0x7e, sizeof(pl20));
		n = frame(in, 25, 0x80, det, 2, pl20, sizeof(pl20), 0);
		dlw_ret = -EACCES;
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("R13 audit: internal packet outside the window forwarded", r, o, 0, n);
		dlw_ret = -EPERM;	/* opt-in patch content enforcement stays */
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("R13 audit: patch-content enforce (DT) still refuses", r, o, 1, 0);
		dlw_ret = 0;
		n = frame(in, 26, 0, NULL, 0, pl46, sizeof(pl46), 1);
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("R13 audit: bad crc still refused", r, o, 1, 0);
		n = frame(in, 27, 0x80, udet, 2, upl, sizeof(upl), 0);
		r = bbd_tl_filter_tx(f, in, n, out, sizeof(out), &o);
		check("R13 audit: unknown transport flag still refused", r, o, 1, 0);
		in[0] = 0x55;
		r = bbd_tl_filter_tx(f, in, 1, out, sizeof(out), &o);
		check("R13 audit: byte outside a frame still refused", r, o, 1, 0);
		bbd_tl_filter_enforce = true;
	}
	{
		/* R13 F4: crownlte_backoff with the LDO37 parameters */
		struct crownlte_backoff b0 = CROWNLTE_BACKOFF_INIT(4, 60000, 30000, 300000), b;
		unsigned long long t, w, last = 0, gap = 0, maxw = 0;
		long allowed = 0, refused = 0;
		int bad = 0, step = 0;
		bool eng;

#define T(cond) do { step++; if (!(cond)) { printf("FAIL R13 backoff step %d: %s\n", step, #cond); bad++; } } while (0)
		b = b0;		/* normal use: lhd starts every 10 min for a day */
		for (t = 9000; t < 86400000ULL; t += 600000)
			if (crownlte_backoff_take(&b, t, &eng))
				refused++;
		T(refused == 0);
		b = b0;		/* lhd crash loop every 5 s for 2 hours */
		refused = 0;
		last = 9000;
		for (t = 9000; t < 9000 + 7200000ULL; t += 5000) {
			w = crownlte_backoff_take(&b, t, &eng);
			if (!w) {
				if (t - last > gap)
					gap = t - last;
				last = t;
				allowed++;
			} else {
				refused++;
				if (w > maxw)
					maxw = w;
			}
		}
		T(refused > 0);			/* it does back off */
		T(maxw <= 300000);		/* never longer than 5 min */
		T(gap <= 300000 + 5000);	/* an "on" gets through at least every 5 min */
		T(allowed >= 7200000 / 305000);
		t += 1800000;			/* 30 min quiet: back to the base backoff */
		for (w = 0; w < 4; w++)
			T(!crownlte_backoff_take(&b, t + w * 1000, &eng));
		w = crownlte_backoff_take(&b, t + 4000, &eng);
		T(eng && w == 30000);
#undef T
		printf("%s R13 backoff: %d steps, %d failed (crash loop: %ld allowed, %ld refused, longest wait %llu ms)\n",
		       bad ? "FAIL" : "PASS", step, bad, allowed, refused, maxw);
		fails += bad != 0;
	}
	{
		/*
		 * integration-8: the LDO34 codec rail "on" limit (acpm_mfd.h
		 * ACPM_MFD_CODEC_ON_*: 60 per 60 s, 10 s doubling to 5 min)
		 * replaces the A3 limit of 4 per boot.
		 */
		struct crownlte_backoff b0 = CROWNLTE_BACKOFF_INIT(60, 60000, 10000, 300000), b, c;
		unsigned long long t, w, last, gap = 0, maxw = 0;
		long allowed = 0, refused = 0, i;
		int bad = 0, step = 0;
		bool eng;

#define T(cond) do { step++; if (!(cond)) { printf("FAIL int8 LDO34 backoff step %d: %s\n", step, #cond); bad++; } } while (0)
		b = b0;		/* daily use: a codec resume every 1.5 s for a day */
		for (t = 5000; t < 86400000ULL; t += 1500)
			if (crownlte_backoff_take(&b, t, &eng))
				refused++;
		T(refused == 0);
		b = b0;		/* typing: 5 resumes/s for 10 s, then 50 s quiet, for 2 h */
		refused = 0;
		for (t = 5000; t < 5000 + 7200000ULL; t += 60000)
			for (i = 0; i < 50; i++)
				if (crownlte_backoff_take(&b, t + i * 200, &eng))
					refused++;
		T(refused == 0);
		b = b0;		/* runaway resume/suspend loop every 130 ms for 2 h */
		refused = 0;
		last = 5000;
		for (t = 5000; t < 5000 + 7200000ULL; t += 130) {
			w = crownlte_backoff_take(&b, t, &eng);
			if (!w) {
				if (t - last > gap)
					gap = t - last;
				last = t;
				allowed++;
			} else {
				refused++;
				if (w > maxw)
					maxw = w;
			}
		}
		T(refused > 0);				/* it does back off */
		T(maxw <= 300000);			/* never longer than 5 min */
		T(gap <= 300000 + 2 * 130);		/* an "on" gets through at least every 5 min */
		T(allowed <= 60 * (7200000 / 60000 + 1));	/* <= 1 per second on average */
		/* 40 min quiet (the level, <= 32, drops by one per quiet window): base backoff */
		t += 2400000;
		for (w = 0; w < 60; w++)
			T(!crownlte_backoff_take(&b, t + w * 10, &eng));
		w = crownlte_backoff_take(&b, t + 600, &eng);
		T(eng && w == 10000);
		/* crownlte_backoff_left(): reports the time left and changes nothing */
		c = b;
		T(crownlte_backoff_left(&b, t + 600) == 10000);
		T(crownlte_backoff_left(&b, t + 5600) == 5000);
		T(crownlte_backoff_left(&b, t + 10600) == 0);
		T(!memcmp(&b, &c, sizeof(b)));
		T(crownlte_backoff_left(&b0, 0) == 0 && crownlte_backoff_left(&b0, ~0ULL) == 0);
#undef T
		printf("%s int8 LDO34 backoff: %d steps, %d failed (runaway loop: %ld allowed, %ld refused, longest wait %llu ms)\n",
		       bad ? "FAIL" : "PASS", step, bad, allowed, refused, maxw);
		fails += bad != 0;
	}
	{
		/*
		 * integration-8: BT expander write transfer errors
		 * (samsung-bcm43xx-bt.c BT_XFER_ERR_*: 1 per 10 min, 30 s
		 * doubling to 5 min) replace "a second one per boot latches
		 * unsafe". bt_reg_on_set() refuses while crownlte_backoff_left()
		 * > 0 and counts each transfer error with crownlte_backoff_take().
		 */
		struct crownlte_backoff b0 = CROWNLTE_BACKOFF_INIT(1, 600000, 30000, 300000), b;
		unsigned long long t, w, maxw = 0, last_ok = 0, gap = 0;
		long held = 0;
		int bad = 0, step = 0;
		bool eng;

#define T(cond) do { step++; if (!(cond)) { printf("FAIL int8 BT xfer backoff step %d: %s\n", step, #cond); bad++; } } while (0)
		b = b0;		/* one transient error per hour for a day: never held back */
		for (t = 60000; t < 86400000ULL; t += 3600000) {
			T(!crownlte_backoff_left(&b, t));
			T(!crownlte_backoff_take(&b, t, &eng));
		}
		b = b0;		/* two errors 1 min apart: 30 s hold, then writes again */
		T(!crownlte_backoff_take(&b, 100000, &eng));
		w = crownlte_backoff_take(&b, 160000, &eng);
		T(eng && w == 30000);
		T(crownlte_backoff_left(&b, 170000) == 20000);
		T(crownlte_backoff_left(&b, 190000) == 0);
		T(!crownlte_backoff_take(&b, 200000, &eng));	/* next error after the hold */
		b = b0;		/* dead bus: an rfkill toggle (and error) every 2 s for 1 h */
		last_ok = 0;
		for (t = 0; t < 3600000ULL; t += 2000) {
			if (crownlte_backoff_left(&b, t)) {
				held++;
				continue;
			}
			if (t - last_ok > gap && last_ok)
				gap = t - last_ok;
			last_ok = t;
			w = crownlte_backoff_take(&b, t, &eng);
			if (w > maxw)
				maxw = w;
		}
		T(held > 0);
		T(maxw == 300000);			/* capped at 5 min */
		T(gap <= 300000 + 2000);		/* a write attempt at least every 5 min */
		T(!crownlte_backoff_left(&b, t + 300000));	/* never for the rest of the boot */
#undef T
		printf("%s int8 BT xfer backoff: %d steps, %d failed (dead bus: %ld attempts held back, longest hold %llu ms)\n",
		       bad ? "FAIL" : "PASS", step, bad, held, maxw);
		fails += bad != 0;
	}
	{
		/*
		 * R14 (Sol R13-S1): a reset the limit refused is kept pending and
		 * retried when the backoff ends (bbd.c: 3 per 5 min, 1 min doubling
		 * to 5 min). Patch-timeout resets every 10 s for 1 h, then silence:
		 * every refused request is followed by an executed reset within the
		 * backoff, and the last pending one runs after the stream stops.
		 */
		struct crownlte_backoff b = CROWNLTE_BACKOFF_INIT(3, 300000, 60000, 300000);
		unsigned long long t, w, retry_at = 0, refused_at = 0, worst = 0;
		long executed = 0, deferred = 0;
		bool pending = false, eng;
		int bad = 0;

		for (t = 10000; t < 10000 + 3600000ULL + 900000ULL; t += 1000) {
			if (pending && t >= retry_at) {		/* the retry work */
				w = crownlte_backoff_take(&b, t, &eng);
				if (!w) {
					pending = false;
					executed++;
					if (t - refused_at > worst)
						worst = t - refused_at;
				} else {
					retry_at = t + w;
				}
			}
			if (t < 10000 + 3600000ULL && (t - 10000) % 10000 == 0) {	/* a reset request */
				w = crownlte_backoff_take(&b, t, &eng);
				if (!w) {
					executed++;
				} else {
					if (!pending)
						refused_at = t;
					pending = true;
					retry_at = t + w;
					deferred++;
				}
			}
		}
		if (pending || !deferred || worst > 300000 + 1000)
			bad++;
		printf("%s R14 refused reset is eventually executed: %ld executed, %ld refused (deferred), longest wait %llu ms, nothing left pending\n",
		       bad ? "FAIL" : "PASS", executed, deferred, worst);
		fails += bad;
	}
	{
		/*
		 * R14 (r13 hardware log): the pinned blob is records of [0xF1][len16
		 * LE][data] and lhd sends each record without its type byte as
		 * rpc id 5. Three records (916, 139, 16 data bytes, as the real
		 * blob's last ones): bbd_blob_follow_rec() follows all three to the
		 * blob end (header 0, skip 1); the 4.9-format bbd_blob_follow()
		 * matches none (the r13 symptom "0 followed the pinned blob").
		 */
		static unsigned char blob[3 + 916 + 3 + 139 + 3 + 16];
		static const int dl[3] = { 916, 139, 16 };
		size_t off[3], o2 = 0, cur = 0, cur2 = 0;
		int i, hdr = -1, skip = 0, hdr2 = -1, m = 0, m2 = 0;

		for (i = 0; i < 3; i++) {
			int j;

			off[i] = o2;
			blob[o2++] = 0xF1;
			blob[o2++] = dl[i] & 0xff;
			blob[o2++] = dl[i] >> 8;
			for (j = 0; j < dl[i]; j++)
				blob[o2++] = (unsigned char)(j * 7 + i * 31 + 1);
		}
		for (i = 0; i < 3; i++) {
			const unsigned char *fr = blob + off[i] + 1;	/* record minus 0xF1 */
			size_t n = 2 + dl[i];

			m += bbd_blob_follow_rec(blob, sizeof(blob), &cur, &hdr, &skip, fr, n) >= 0;
			m2 += bbd_blob_follow(blob, sizeof(blob), &cur2, &hdr2, fr, n) >= 0;
		}
		i = m == 3 && cur == sizeof(blob) && hdr == 0 && skip == 1 && m2 == 0;
		printf("%s R14 patch measure on the real record format: rec %d/3 (header %d, skip %d, offset %zu of %zu); 4.9-format compare %d/3\n",
		       i ? "PASS" : "FAIL", m, hdr, skip, cur, sizeof(blob), m2);
		fails += !i;
	}
	{
		/* Sol R14-S1..S3: deferred reset vs drop, recovery, new request */
		struct rr_cfg v[4] = { { 0, 1 }, { 0, 0 }, { 1, 1 }, { 1, 0 } };
		int i, ok;

		for (i = 0; i < 4; i++) {
			rr_run(&v[i]);
			ok = v[i].r15 ? !v[i].lost && !v[i].stuck && !v[i].stale :
				v[i].lost && (v[i].lk ? v[i].stuck : v[i].stale);
			printf("%s R15 reset retry model %s, LHD killer %s: %ld interleavings, %ld lost, %ld stuck, %ld stale RESET_REQ%s\n",
			       ok ? "PASS" : "FAIL", v[i].r15 ? "R15" : "9ff63b014 (must fail)",
			       v[i].lk ? "on" : "off", v[i].paths, v[i].lost, v[i].stuck,
			       v[i].stale, "");
			fails += !ok;
		}
	}
	{
		struct td_cfg good = { 1 }, bad = { 0 };
		struct td z;
		int ok;

		memset(&z, 0, sizeof(z));
		td_dfs(&good, z);
		td_dfs(&bad, z);
		ok = !good.left && bad.left;
		printf("%s R16 teardown order (dead, then synchronous cancel): %ld interleavings, %ld left scheduled; cancel-then-dead %ld of %ld left scheduled (must be > 0)\n",
		       ok ? "PASS" : "FAIL", good.paths, good.left, bad.left, bad.paths);
		fails += !ok;
	}
	{
		static const char * const nm[] = {
			"ttyBCM write + read restart vs remove (queue_work on a destroyed serial_wq)",
			"BBD:SSI_PATCH_BEGIN x2 vs remove (patch_wake_lock held at the end)",
			"SSP enable_irq store + debug timer vs remove (timer armed or work queued at the end)",
			"failed first bbd_init() then retry, opener racing (EBUSY, memset under an open file, wakeup-source leak, no hub)",
		};
		int sc, ok;

		for (sc = G17_WRITE; sc <= G17_PROBE; sc++) {
			struct g17_cfg r17 = { sc, 1 }, old = { sc, 0 };
			struct g17 z;

			memset(&z, 0, sizeof(z));
			z.wq = 1;
			z.armed = sc == G17_EIRQ;	/* the debug timer runs */
			g17_dfs(&r17, &z);
			g17_dfs(&old, &z);
			ok = !r17.bad && old.bad;
			printf("%s R17 teardown gate, %s: R17 %ld interleavings, %ld bad; 9869289c8 %ld of %ld bad (must be > 0)\n",
			       ok ? "PASS" : "FAIL", nm[sc], r17.paths, r17.bad, old.bad, old.paths);
			fails += !ok;
		}
	}
	{
		struct ei18 z;
		long p18 = 0, d18 = 0, p17 = 0, d17 = 0;
		int ok;

		memset(&z, 0, sizeof(z));
		z.w = 1;			/* the debug work is queued */
		ei18_dfs(1, &z, &p18, &d18);
		ei18_dfs(0, &z, &p17, &d17);
		ok = !d18 && d17;
		printf("%s R18 enable_irq=0 + enable_irq=1 vs running debug work, then remove: R18 %ld interleavings, %ld deadlocked; 65f2f39ee %ld of %ld deadlocked (must be > 0)\n",
		       ok ? "PASS" : "FAIL", p18, d18, d17, p17);
		fails += !ok;
	}
	printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
	return fails != 0;
}
