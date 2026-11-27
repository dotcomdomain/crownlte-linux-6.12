#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
Host test of the crownlte trial sleep watch's CL0 watchdog final stop,
s3c2410wdt_crownlte_stop_petting_rearm() in drivers/watchdog/s3c2410_wdt.c,
and of the suspend/resume paths it races with (Documentation/crownlte/
sleep-1.md section 19.4). The real functions are cut out of the driver and
run against a model of the watchdog block (WTCON/WTDAT/WTCNT, WTCNT counting
down at src_clk / (128 * (prescaler + 1)) while enabled and clocked, reset
when it reaches 0 with the reset enabled and the PMU routing on) and of the
PMU (0x408 AUTOMATIC_WDT_RESET_DISABLE / 0x40c MASK_WDT_RESET_REQUEST,
bit 24) behind a regmap whose writes can fail or not stick.

Checked:
 - the re-arm ends in a proven reset at the backstop timeout (60 s, after
   the trial's panic=30 restart) from every starting state: running at the
   run-time timeout, stopped by an s2idle suspend, kept armed by a deep
   suspend (block retained or lost), off for another reason, PMU routing
   masked by someone else; a resume that still runs afterwards keeps it;
 - item 1a: another CPU's re-arm injected at the suspend path's first PMU
   mask write runs after the suspend's lock section (it cannot interleave),
   and the reset still comes; a later suspend is refused and masks nothing;
 - fix2 item 3: the re-arm injected while a suspend holds the lock past the
   bound (it then writes without the lock), at the suspend's PMU mask write
   and at its counter stop: the suspend's re-check undoes both, the reset
   still comes; fix2 item 6: a deep resume after the re-arm, block kept or
   lost, and a delayed resume whose run-time tick write races the lockless
   re-arm keep the backstop (no CL0 reset before the panic restart); after
   the re-arm no timeout change writes WTCON;
 - fix2 item 2: the re-arm and its proof never touch the regmap (a wedged
   regmap lock is fatal in the model): PMU by direct MMIO only;
 - the proof: no PMU mapping, a mask write not sticking, a gated counter
   clock (WTCNT not counting), each -EIO with its fault; without the lock a
   failed proof gets a second pass;
 - fix3 (Sol R2 #3/#6): the recovery loads its own timing (backstop tick,
   WTDAT, WTCNT reload) whatever it finds, also under a deadline or after an
   earlier final stop with a 1 s run-time tick; an interrupted resume writer
   (1 s tick + reload) running while the recovery waits for the lock (after
   publication) or between its writes and its proof, then ending (its
   re-check repairs, with a reload) or wedging (the re-assert repairs); a
   suspend writer that stops and masks after a successful lockless proof and
   wedges: the re-assert switches CL0 back on; a re-assert of an intact
   rescued counter writes nothing (no pet);
 - a lock held by a stopped CPU is waited for at most 100 ms; no instance:
   -ENODEV;
 - crownlte_wdt_proof_faults() against a reference on 200 000 random proofs;
 - fix5 item 1: the watchdog core's own scheduling (watchdog_dev.c, cut out
   and run on the model's monotonic clock, frozen while asleep): a core ping
   refused in the window right before a healthy resume ends has the core
   schedule its next ping 40 s out; the window's end keeps CL0 on its 80 s
   count (reloaded) and the run-time timing comes back with that ping: no
   reset for 400 s, the core back to 15 s pings; user space likewise; a
   second window, a final stop, a passed deadline, a user timeout, a
   kept-armed suspend and the recovery after a window that ended on its
   count;
 - fix5 item 2: samsung,keep-armed-in-plan-s2idle keeps s2idle armed only
   while the trial plan runs; after it a 600 s s2idle without a wake alarm
   is not reset, deep stays kept armed.
Mutants (each must FAIL): see MUTANTS.
Usage: crownlte-wdt-rearm-test.py [--src TREE] [--mutants]
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

DRV = "drivers/watchdog/s3c2410_wdt.c"
CORE = "drivers/watchdog/watchdog_dev.c"
CORE_FUNCS = ("watchdog_past_open_deadline", "watchdog_need_worker", "watchdog_next_keepalive",
              "watchdog_update_worker", "__watchdog_ping", "watchdog_ping",
              "watchdog_worker_should_ping", "watchdog_ping_work")
HDR = "include/soc/samsung/crownlte-wdt.h"
FUNCS = ("s3c2410wdt_get_freq", "s3c2410wdt_disable_wdt_reset", "s3c2410wdt_mask_wdt_reset",
         "s3c2410wdt_enable_counter", "s3c2410wdt_enable", "s3c2410wdt_route_direct",
         "__s3c2410wdt_rescue_arm", "s3c2410wdt_rescue_recheck", "s3c2410wdt_may_pet",
         "__s3c2410wdt_hold_restore", "__s3c2410wdt_final_stop", "s3c2410wdt_deadline_report", "__s3c2410wdt_keepalive",
         "s3c2410wdt_keepalive", "__s3c2410wdt_stop", "s3c2410wdt_stop",
         "s3c2410wdt_calc_heartbeat", "__s3c2410wdt_apply_heartbeat",
         "__s3c2410wdt_set_heartbeat", "s3c2410wdt_set_heartbeat",
         "s3c2410wdt_set_heartbeat_pet", "s3c2410wdt_ops_ping", "s3c2410wdt_ops_stop",
         "s3c2410wdt_ops_set_timeout", "__s3c2410wdt_start", "s3c2410wdt_start",
         "s3c2410wdt_ops_start", "s3c2410wdt_lock_bounded",
         "s3c2410wdt_crownlte_hold_setup", "s3c2410wdt_crownlte_sleep_hold",
         "s3c2410wdt_crownlte_hold_pet", "s3c2410wdt_crownlte_plan_s2idle", "s3c2410wdt_plan_keeps_armed",
         "s3c2410wdt_crownlte_stop_petting", "s3c2410wdt_crownlte_set_deadline",
         "s3c2410wdt_crownlte_prove", "s3c2410wdt_crownlte_stop_petting_rearm",
         "s3c2410wdt_suspend_keep_armed", "s3c2410wdt_suspend", "s3c2410wdt_resume",
         "s3c2410wdt_crownlte_deep_return",
         "s3c2410wdt_crownlte_backstop_check")


def cut(text, pat, what):
    m = re.search(pat, text, re.M | re.S)
    if not m:
        sys.exit("wdt-rearm-test: %s not found" % what)
    return m.group(0)


def cut_func(text, name):
    for m in re.finditer(r"^[a-z_][^\n;]*\b%s\(" % re.escape(name), text, re.M):
        i, j = text.find("{", m.end()), text.find(";", m.end())
        if i < 0 or (0 <= j < i):
            continue			# a prototype
        depth = 0
        for k in range(i, len(text)):
            if text[k] == "{":
                depth += 1
            elif text[k] == "}":
                depth -= 1
                if depth == 0:
                    return text[m.start():k + 1] + "\n"
    sys.exit("wdt-rearm-test: function %s not found" % name)


def extract(drv, hdr, core):
    parts = [
        cut(hdr, r"/\* crownlte-wdt-pure-begin \*/.*?/\* crownlte-wdt-pure-end \*/\n", "pure block"),
        cut(drv, r"^#define S3C2410_WTCON\t\t0x00\n.*?^#define S3C2410_SELFTEST_MAX_MS[^\n]*\n", "defines"),
        cut(drv, r"^#define QUIRK_HAS_WTCLRINT_REG.*?QUIRK_SBOOT_RESET_GUARD\)\n", "quirks"),
        cut(drv, r"^struct s3c2410_wdt_variant \{.*?^\};\n", "variant"),
        cut(drv, r"^struct s3c2410wdt_hb \{.*?^\};\n", "hb"),
        cut(drv, r"^struct s3c2410_wdt \{.*?^\};\n", "struct"),
        cut(drv, r"^#define S3C2410_WDT_SUSPEND_TIMEOUT.*?^#define S3C2410_WDT_BACKSTOP_TIMEOUT[^\n]*\n", "timeouts"),
        "static struct s3c2410_wdt *s3c2410wdt_crownlte;\n",
        cut(drv, r"^static const struct s3c2410_wdt_variant drv_data_exynos9810 = \{.*?^\};\n", "variant data"),
        cut(drv, r"^#define S3C2410_WDT_REARM_LOCK_US.*?^#define S3C2410_WDT_PROOF_STEP_US[^\n]*\n", "re-arm bounds"),
        cut(drv, r"^#define S3C2410_WDT_ROUTING_QUIRKS.*?QUIRK_HAS_PMU_CNT_EN\)\n", "routing quirks"),
    ]
    protos = ("static int s3c2410wdt_resume(struct device *dev);\n"
              "static int __s3c2410wdt_apply_heartbeat(struct s3c2410_wdt *wdt,\n"
              "\tconst struct s3c2410wdt_hb *hb, bool pet);\n")
    body = "".join(cut_func(drv, f) for f in FUNCS)
    # fix5: the watchdog core's ping scheduling, as built (watchdog_dev.c)
    corefuncs = "".join(cut_func(core, f) for f in CORE_FUNCS)
    return "".join(parts) + protos + body + CORE_SHIM + corefuncs


HARNESS = r"""
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;
#define __iomem
#define BIT(n) (1u << (n))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define smp_load_acquire(p) (*(p))
#define smp_store_release(p, v) (*(p) = (v))
#define mb() ((void)0)
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define might_sleep() ((void)0)
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define div_u64(a, b) ((u64)(a) / (b))
#define BUILD_BUG_ON(c) do { char b_[(c) ? -1 : 1]; (void)b_; } while (0)
#define S3C2410_WDT_FREQ 26000000UL
#define PM_SUSPEND_TO_IDLE 1
#define PM_SUSPEND_MEM 3
#define NSEC_PER_MSEC 1000000ULL
struct device { int d; };
struct clk { int c; };
struct regmap { int r; };
struct notifier_block { void *f; int priority; };
struct delayed_work { int w; };
typedef struct { int held; } spinlock_t;	/* 1: this CPU, 2: a stopped CPU */
static spinlock_t *wdt_lock;
/*
 * Another CPU's re-arm injected into a suspend/resume section:
 * 1 at its PMU mask write, deferred to the unlock if the lock is held (the
 *   section ends within the re-arm's lock bound);
 * 2 at its PMU mask write, at once (the section holds the lock past the
 *   bound: the re-arm writes without it, then the mask write lands);
 * 3 at its WTCON write that stops the counter, at once, lock held;
 * 4 at its WTCON write that changes the prescaler, at once, lock held.
 */
static int inject, inject_pending, injected, injected_lock_held;
static unsigned long long inj_t0;
static void inject_now(void);
/*
 * fix3: an interrupted section's remaining writes (race_run()) land
 * RACE_LOCK_WAIT: while the recovery waits for the lock that section holds
 *   (after the recovery published its ownership, before its writes);
 * RACE_BEFORE_PROOF: right after the recovery's last write (its WTCON),
 *   before its proof reads.
 */
enum { RACE_NONE, RACE_LOCK_WAIT, RACE_BEFORE_PROOF };
static int race_at, race_done, in_race;
static void race_run(void);
static int regmap_wedged, pmu_mmio_writes, wtcon_writes;
/* fix5: the watchdog core's data, as far as its ping scheduling uses it */
typedef int64_t ktime_t;
struct watchdog_device;
struct watchdog_ops { int (*start)(struct watchdog_device *); int (*ping)(struct watchdog_device *); };
struct hrtimer { ktime_t expires; int queued; };
struct kthread_work { int k; };
struct mutex { int m; };
struct watchdog_core_data {
	struct watchdog_device *wdd;
	struct mutex lock;
	ktime_t last_keepalive, last_hw_keepalive, open_deadline;
	struct hrtimer timer;
	struct kthread_work work;
	unsigned long status;
};
struct watchdog_device {
	unsigned int timeout, min_timeout, max_timeout; unsigned long status;
	unsigned int max_hw_heartbeat_ms, min_hw_heartbeat_ms;
	const struct watchdog_ops *ops;
	struct watchdog_core_data *wd_data;
};
static int pm_suspend_target_state;
static int soft_noboot;

/* ---- log ---- */
static char logbuf[65536];
static void tlog(const char *fmt, ...)
{
	va_list ap;
	size_t n = strlen(logbuf);
	va_start(ap, fmt);
	if (n < sizeof(logbuf) - 1)
		vsnprintf(logbuf + n, sizeof(logbuf) - n, fmt, ap);
	va_end(ap);
}
#define pr_emerg(...) tlog(__VA_ARGS__)
#define dev_info(d, ...) tlog(__VA_ARGS__)
#define dev_warn(d, ...) tlog(__VA_ARGS__)
#define dev_err(d, ...) tlog(__VA_ARGS__)
#define dev_emerg(d, ...) tlog(__VA_ARGS__)
#define dev_dbg(d, ...) ((void)0)

/* ---- time and the watchdog block ---- */
/* mono_ns: CLOCK_MONOTONIC, frozen while @asleep (s2idle or deep sleep) */
static u64 now_ns, acc_ns, reset_at_ns, mono_ns;
static int asleep;
static int reset_fired, expired_silent, clk_on;
static u32 r_wtcon, r_wtdat, r_wtcnt;
static u8 wbase[0x100];
static u32 pmu[0x4000 / 4];
static u32 pmu_bit = BIT(24);
static int routed(void) { return !(pmu[0x408 / 4] & pmu_bit) && !(pmu[0x40c / 4] & pmu_bit); }
static u64 tick_ns(void)
{
	u64 pre = ((r_wtcon >> 8) & 0xff) + 1, div = 16u << ((r_wtcon >> 3) & 3);
	return pre * div * 1000000000ULL / S3C2410_WDT_FREQ;
}
static void advance(u64 ns)
{
	while (ns && !reset_fired) {
		u64 step = ns > 1000000 ? 1000000 : ns;	/* 1 ms */
		ns -= step;
		now_ns += step;
		if (!asleep)
			mono_ns += step;
		if (!(r_wtcon & BIT(5)) || !clk_on || !r_wtcnt)
			continue;
		acc_ns += step;
		while (acc_ns >= tick_ns() && r_wtcnt) {
			acc_ns -= tick_ns();
			r_wtcnt--;
		}
		if (!r_wtcnt) {
			if ((r_wtcon & BIT(0)) && routed()) {
				reset_fired = 1;
				reset_at_ns = now_ns;
			} else {
				expired_silent = 1;
			}
		}
	}
}
static void udelay(unsigned long us)
{
	if (race_at == RACE_LOCK_WAIT && !race_done)
		race_run();
	advance((u64)us * 1000);
}
static u32 pmu[0x4000 / 4];
static int mask_stuck;
static int in_pmu(const void *a)
{
	return (const u8 *)a >= (const u8 *)pmu && (const u8 *)a < (const u8 *)pmu + sizeof(pmu);
}
static u32 readl(const void *a)
{
	if (in_pmu(a))
		return pmu[((const u8 *)a - (const u8 *)pmu) / 4];
	switch ((const u8 *)a - wbase) {
	case 0x00: return r_wtcon;
	case 0x04: return r_wtdat;
	case 0x08: return r_wtcnt;
	}
	return 0;
}
static void writel(u32 v, void *a)
{
	if (in_pmu(a)) {
		unsigned int off = (u8 *)a - (u8 *)pmu;

		pmu_mmio_writes++;
		if (off == 0x40c && mask_stuck)
			return;
		pmu[off / 4] = v;
		return;
	}
	switch ((u8 *)a - wbase) {
	case 0x00:
		wtcon_writes++;
		if (!injected && wdt_lock && wdt_lock->held == 1 &&
		    ((inject == 3 && (r_wtcon & BIT(5)) && !(v & BIT(5))) ||
		     (inject == 4 && ((v ^ r_wtcon) & 0xff00))))
			inject_now();
		if ((v ^ r_wtcon) & (0xff00 | 0x18))
			acc_ns = 0;
		r_wtcon = v;
		if (race_at == RACE_BEFORE_PROOF && !race_done && !in_race)
			race_run();
		break;
	case 0x04: r_wtdat = v; break;
	case 0x08: r_wtcnt = v; acc_ns = 0; break;
	}
}
static u64 ktime_get_boot_fast_ns(void) { return now_ns; }
static unsigned long clk_get_rate(struct clk *c) { (void)c; return S3C2410_WDT_FREQ; }

/* ---- locks; another CPU's re-arm can be injected ---- */
static int lockdep_bad;
static void lock_take(spinlock_t *l)
{
	if (l->held) {
		printf("FATAL: lock taken twice (deadlock)\n");
		exit(2);
	}
	l->held = 1;
}
static void lock_drop(spinlock_t *l)
{
	l->held = 0;
	if (inject_pending && !injected) {
		inject_pending = 0;
		inject_now();
	}
}
#define spin_lock_irqsave(l, f) do { (void)(f); lock_take(l); } while (0)
#define spin_unlock_irqrestore(l, f) do { (void)(f); lock_drop(l); } while (0)
static int spin_trylock(spinlock_t *l) { if (l->held) return 0; l->held = 1; return 1; }
static void spin_unlock(spinlock_t *l) { lock_drop(l); }
#define local_irq_save(f) ((f) = 0)
#define local_irq_restore(f) ((void)(f))
#define lockdep_assert_held(l) do { if (!(l)->held) lockdep_bad++; } while (0)

/* ---- the PMU behind the regmap (the recovery must not use it) ---- */
static int pmu_write_fail, pmu_writes_masking;
static struct regmap pmu_map;
static void regmap_check(void)
{
	if (regmap_wedged) {
		printf("FATAL: regmap used while its lock is wedged (blocks forever)\n");
		exit(3);
	}
}
static int regmap_read(struct regmap *m, unsigned int reg, unsigned int *val)
{
	(void)m;
	regmap_check();
	*val = pmu[reg / 4];
	return 0;
}
static int regmap_update_bits(struct regmap *m, unsigned int reg, unsigned int mask, unsigned int val)
{
	(void)m;
	regmap_check();
	if ((val & mask) && (reg == 0x408 || reg == 0x40c)) {
		pmu_writes_masking++;
		if ((inject == 1 || inject == 2) && !injected) {
			if (wdt_lock->held && inject == 1)
				inject_pending = 1;	/* runs at the unlock */
			else
				inject_now();
		}
	}
	if (pmu_write_fail)
		return -EIO;
	if (reg == 0x40c && mask_stuck)
		return 0;
	pmu[reg / 4] = (pmu[reg / 4] & ~mask) | (val & mask);
	return 0;
}

@@BODY@@
"""

# dev_get_drvdata / watchdog_get_drvdata are used by the cut functions: define them before the body.
PRE_BODY = r"""
static struct s3c2410_wdt W;
static struct device D;
#define watchdog_get_drvdata(wdd) (&W)
#define dev_get_drvdata(d) ((void)(d), &W)
"""

CORE_SHIM = r"""
/* ---- fix5: shims for the watchdog core's functions (watchdog_dev.c) ---- */
#define WDOG_ACTIVE 0
#define WDOG_HW_RUNNING 3
#define _WDOG_KEEPALIVE 2
#define KTIME_MAX INT64_MAX
#define HRTIMER_MODE_REL_HARD 0
static int test_bit(int nr, const unsigned long *a) { return (*a >> nr) & 1; }
static void set_bit(int nr, unsigned long *a) { *a |= 1UL << nr; }
static bool watchdog_active(struct watchdog_device *w) { return test_bit(WDOG_ACTIVE, &w->status); }
static bool watchdog_hw_running(struct watchdog_device *w) { return test_bit(WDOG_HW_RUNNING, &w->status); }
static ktime_t ktime_get(void) { return (ktime_t)mono_ns; }
#define ktime_add(a, b) ((a) + (b))
#define ktime_sub(a, b) ((a) - (b))
#define ms_to_ktime(ms) ((ktime_t)(ms) * 1000000LL)
#define ktime_after(a, b) ((a) > (b))
#define ktime_before(a, b) ((a) < (b))
#define min_not_zero(x, y) ((x) == 0 ? (y) : ((y) == 0 ? (x) : min(x, y)))
#define container_of(p, t, m) ((t *)((char *)(p) - __builtin_offsetof(t, m)))
#define mutex_lock(m) ((void)(m))
#define mutex_unlock(m) ((void)(m))
#define trace_watchdog_ping(w, e) ((void)0)
#define trace_watchdog_start(w, e) ((void)0)
static void watchdog_hrtimer_pretimeout_start(struct watchdog_device *w) { (void)w; }
static void hrtimer_start(struct hrtimer *t, ktime_t rel, int mode)
{
	(void)mode;
	t->expires = (ktime_t)mono_ns + rel;
	t->queued = 1;
}
static int hrtimer_cancel(struct hrtimer *t) { int q = t->queued; t->queued = 0; return q; }
static struct watchdog_core_data WD;	/* the guarded instance's, in the tests */
"""

TESTS = r"""
static int fails, checks;
static const char *cname;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s: ", cname); printf(__VA_ARGS__); printf("\n"); } } while (0)

static struct crownlte_wdt_proof P, PI;
static int rearm_ret, inj_ret;
static void inject_now(void)
{
	injected = 1;
	inj_t0 = now_ns;
	injected_lock_held = wdt_lock->held;
	inj_ret = s3c2410wdt_crownlte_stop_petting_rearm("sleep watch", &PI);
}

/*
 * fix3: what the interrupted section (its CPU holds wdt->lock, past its
 * rescue check) still writes. A resume: the run-time 1 s tick, WTDAT and a
 * reload, as __s3c2410wdt_apply_heartbeat() writes them. A suspend: counter
 * off, then the PMU reset masked, as s3c2410wdt_suspend() writes them.
 */
enum { RK_RESUME, RK_SUSPEND };
static int race_kind;
static struct s3c2410wdt_hb rt1;		/* 1 s run-time timeout */
static void race_run(void)
{
	in_race = 1;
	race_done = 1;
	if (race_kind == RK_RESUME) {
		writel(rt1.count, wbase + S3C2410_WTDAT);
		writel((r_wtcon & ~0xff00u) | S3C2410_WTCON_PRESCALE(rt1.divisor - 1), wbase + S3C2410_WTCON);
		writel(rt1.count, wbase + S3C2410_WTCNT);
	} else {
		W.wtcon_save = r_wtcon;
		W.wtdat_save = r_wtdat;
		__s3c2410wdt_stop(&W);
		W.pm_stopped = true;
		s3c2410wdt_enable(&W, false);
	}
	in_race = 0;
}

static int on_backstop(void)
{
	return ((r_wtcon >> 8) & 0xff) == W.backstop.divisor - 1 && (r_wtcon & 0x18) == 0x18 &&
	       r_wtdat == W.backstop.count && (r_wtcon & 0x21) == 0x21;
}

/* a booted, guarded, armed instance at the run-time timeout (30 s) */
static void world(void)
{
	memset(&W, 0, sizeof(W));
	memset(pmu, 0, sizeof(pmu));
	logbuf[0] = 0;
	now_ns = acc_ns = reset_at_ns = mono_ns = 0;
	asleep = 0;
	memset(&WD, 0, sizeof(WD));
	reset_fired = expired_silent = 0;
	clk_on = 1;
	r_wtcon = 0x8021; r_wtdat = 0x8000; r_wtcnt = 0x8000;
	lockdep_bad = 0;
	inject = inject_pending = injected = 0; injected_lock_held = -1; inj_t0 = 0;
	race_at = RACE_NONE; race_done = in_race = 0; race_kind = RK_RESUME;
	pmu_write_fail = mask_stuck = pmu_writes_masking = 0;
	regmap_wedged = pmu_mmio_writes = wtcon_writes = 0;
	W.dev = &D;
	W.reg_base = wbase;
	W.pmureg = &pmu_map;
	W.pmu_base = (void *)pmu;
	W.drv_data = &drv_data_exynos9810;
	W.wdt_device.min_timeout = 1;
	W.wdt_device.max_timeout = 1000;
	wdt_lock = &W.lock;
	s3c2410wdt_set_heartbeat(&W.wdt_device, 30);
	s3c2410wdt_start(&W.wdt_device);
	s3c2410wdt_enable(&W, true);
	if (s3c2410wdt_calc_heartbeat(&W, S3C2410_WDT_BACKSTOP_TIMEOUT, &W.backstop))
		W.backstop.count = 0;
	s3c2410wdt_calc_heartbeat(&W, 1, &rt1);
	s3c2410wdt_crownlte = &W;
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	memset(&P, 0, sizeof(P));
	memset(&PI, 0, sizeof(PI));
}

static void do_rearm(void)
{
	rearm_ret = s3c2410wdt_crownlte_stop_petting_rearm("sleep watch", &P);
}

/* run on until the reset (or @cap_s); seconds after @from_ns, -1: none */
static double reset_after(u64 from_ns, int cap_s)
{
	advance((u64)cap_s * 1000000000ULL - (now_ns - from_ns));
	return reset_fired ? (double)(reset_at_ns - from_ns) / 1e9 : -1.0;
}

static void expect_proven(int want_timeout, const char *rearmed)
{
	CHECK(rearm_ret == want_timeout, "ret %d, want %d (faults %#x)", rearm_ret, want_timeout,
	      crownlte_wdt_proof_faults(&P));
	CHECK(crownlte_wdt_proof_faults(&P) == 0, "faults %#x", crownlte_wdt_proof_faults(&P));
	CHECK(P.wtcnt1 < P.wtcnt0 && P.waited_us > 0 && P.waited_us < 2000, "WTCNT %#x -> %#x in %u us",
	      P.wtcnt0, P.wtcnt1, P.waited_us);
	CHECK(P.pmu_bit == BIT(24) && !(P.pmu_disable & BIT(24)) && !(P.pmu_mask & BIT(24)),
	      "PMU 0x408 %#x 0x40c %#x bit %#x", P.pmu_disable, P.pmu_mask, P.pmu_bit);
	if (rearmed)
		CHECK(P.rearmed && !strcmp(P.rearmed, rearmed), "re-armed '%s', want '%s'",
		      P.rearmed ? P.rearmed : "(none)", rearmed);
	else
		CHECK(!P.rearmed, "re-armed '%s', want none", P.rearmed);
	CHECK(W.pet_stopped, "final stop not latched");
	CHECK(!lockdep_bad, "lock not held %d times", lockdep_bad);
}

static void expect_reset_window(u64 from, double lo, double hi)
{
	double t = reset_after(from, 200);
	CHECK(t >= lo && t <= hi, "reset after %.2f s, want %.1f..%.1f s", t, lo, hi);
}

/*
 * fix4: a CPU that still runs timers while a cycle is stuck (a missed
 * s2idle wake): the watchdog core's worker pings every 5 s; with @user,
 * user space every 10 s pings, starts, stops and sets a new timeout.
 * Until the reset or @cap_s after @from. refused: -EBUSY answers.
 */
static int refused;
static void pings_until(u64 from, int cap_s, int user)
{
	int k = 0;

	refused = 0;
	while (!reset_fired && now_ns - from < (u64)cap_s * 1000000000ULL) {
		advance(5000000000ULL);
		if (reset_fired)
			break;
		refused += s3c2410wdt_ops_ping(&W.wdt_device) == -EBUSY;
		if (user && (++k % 2) == 0) {
			refused += s3c2410wdt_ops_ping(&W.wdt_device) == -EBUSY;
			refused += s3c2410wdt_ops_start(&W.wdt_device) == -EBUSY;
			refused += s3c2410wdt_ops_stop(&W.wdt_device) == -EBUSY;
			refused += s3c2410wdt_ops_set_timeout(&W.wdt_device, 30) == -EBUSY;
		}
	}
}

/*
 * fix4: the window of a trial, held; fix5: the trial DT's
 * samsung,keep-armed-in-deep-suspend + keep-armed-in-plan-s2idle, the plan
 * running (s2idle kept armed).
 */
static void window_on(void)
{
	W.keep_armed_deep = true;
	W.keep_armed_plan = true;
	CHECK(s3c2410wdt_crownlte_plan_s2idle(true) == 0, "plan running");
	CHECK(s3c2410wdt_crownlte_hold_setup(80) == 80, "hold setup");
	CHECK(s3c2410wdt_crownlte_sleep_hold(true) == 80, "window on: timeout %u", W.wdt_device.timeout);
	CHECK(W.sw_hold && W.hold_retimed && W.hold_saved.timeout == 30, "window state");
}

/*
 * fix5: the watchdog core over the guarded instance, as registered with the
 * hardware running (watchdog_cdev_register(): handle_boot_enabled, the
 * worker started at once, CONFIG_WATCHDOG_OPEN_TIMEOUT=0, no
 * max_hw_heartbeat_ms: the driver sets none). core_run() runs the model in
 * 1 ms steps; the worker's hrtimer fires on the monotonic clock, never
 * while asleep, and runs the core's own watchdog_ping_work().
 */
static int core_pings, core_refused;
static int core_ops_ping(struct watchdog_device *w)
{
	int ret = s3c2410wdt_ops_ping(w);

	core_pings++;
	core_refused += ret == -EBUSY;
	return ret;
}
static const struct watchdog_ops core_ops = { .start = s3c2410wdt_ops_start, .ping = core_ops_ping };
static void core_init(void)
{
	memset(&WD, 0, sizeof(WD));
	core_pings = core_refused = 0;
	WD.wdd = &W.wdt_device;
	WD.open_deadline = KTIME_MAX;
	W.wdt_device.wd_data = &WD;
	W.wdt_device.ops = &core_ops;
	set_bit(WDOG_HW_RUNNING, &W.wdt_device.status);
	hrtimer_start(&WD.timer, 0, HRTIMER_MODE_REL_HARD);
}
static void core_run(unsigned int ms)
{
	while (ms-- && !reset_fired) {
		if (WD.wdd && WD.timer.queued && !asleep && (ktime_t)mono_ns >= WD.timer.expires) {
			WD.timer.queued = 0;
			watchdog_ping_work(&WD.work);
		}
		advance(1000000ULL);
	}
}

/* reference for crownlte_wdt_proof_faults() */
static unsigned int ref_faults(const struct crownlte_wdt_proof *p)
{
	unsigned int f = 0;
	int masked;

	if (p->pmu_err)
		f |= 1;
	else {
		if ((p->pmu_disable & p->pmu_bit) != 0)
			f |= 2;
		masked = p->mask_inv ? !(p->pmu_mask & p->pmu_bit) : !!(p->pmu_mask & p->pmu_bit);
		if (masked)
			f |= 4;
	}
	if (!(p->wtcon & 0x20)) f |= 8;
	if (!(p->wtcon & 0x01)) f |= 16;
	if (p->wtcnt1 >= p->wtcnt0) f |= 32;
	return f;
}

int main(void)
{
	u64 t0;
	int i, r;

	cname = "running at the run-time timeout"; world();
	CHECK(W.wdt_device.timeout == 30 && W.backstop.timeout == 60, "timeouts %u/%u", W.wdt_device.timeout, W.backstop.timeout);
	advance(10000000000ULL);			/* 10 s since the last pet */
	t0 = now_ns; do_rearm(); expect_proven(60, NULL);
	CHECK(strstr(logbuf, "CL0 owned by the recovery") && strstr(logbuf, "backstop 60 s loaded"), "log: %s", logbuf);
	CHECK(W.rescue && on_backstop(), "recovery ownership/timing (%d, WTCON %#x WTDAT %#x)", W.rescue, r_wtcon, r_wtdat);
	expect_reset_window(t0, 59.0, 60.5);

	cname = "s2idle-stopped counter"; world();
	CHECK(s3c2410wdt_suspend(&D) == 0, "suspend failed");
	CHECK(!(r_wtcon & BIT(5)) && (pmu[0x40c / 4] & BIT(24)) && (pmu[0x408 / 4] & BIT(24)) && W.pm_stopped,
	      "s2idle suspend did not stop and mask (WTCON %#x PMU %#x/%#x)", r_wtcon, pmu[0x408 / 4], pmu[0x40c / 4]);
	advance(5000000000ULL);
	t0 = now_ns; do_rearm(); expect_proven(60, "stopped for s2idle");
	CHECK(W.wtcon_save == r_wtcon && W.wtdat_save == W.backstop.count, "saved state not updated");
	advance(3000000000ULL);
	s3c2410wdt_resume(&D);			/* a resume that still runs */
	CHECK((r_wtcon & 0x21) == 0x21 && routed(), "resume after the re-arm: WTCON %#x", r_wtcon);
	expect_reset_window(t0, 59.0, 60.5);

	cname = "s2idle-stopped counter, 1 s run-time timeout (another count)"; world();
	s3c2410wdt_set_heartbeat_pet(&W, 1);
	CHECK(W.wdt_device.timeout == 1 && W.count != W.backstop.count, "1 s count %#x", W.count);
	s3c2410wdt_suspend(&D);
	t0 = now_ns; do_rearm(); expect_proven(60, "stopped for s2idle");
	CHECK(r_wtcnt <= W.backstop.count && r_wtdat == W.backstop.count, "WTDAT %#x", r_wtdat);
	expect_reset_window(t0, 59.0, 60.5);

	cname = "item 1a: re-arm injected at the suspend's PMU mask write"; world();
	inject = 1;
	r = s3c2410wdt_suspend(&D);
	CHECK(injected && injected_lock_held == 0, "re-arm ran inside the suspend's lock section (injected %d, lock %d)",
	      injected, injected_lock_held);
	CHECK(r == 0, "suspend %d", r);
	CHECK(inj_ret == 60 && PI.rearmed && !strcmp(PI.rearmed, "stopped for s2idle"),
	      "injected re-arm %d (%s)", inj_ret, PI.rearmed ? PI.rearmed : "none");
	CHECK(routed() && (r_wtcon & 0x21) == 0x21, "after suspend + re-arm: PMU %#x/%#x WTCON %#x (reset masked or stopped)",
	      pmu[0x408 / 4], pmu[0x40c / 4], r_wtcon);
	t0 = now_ns;
	expect_reset_window(t0, 59.0, 60.5);

	cname = "a suspend after the re-arm is refused and masks nothing"; world();
	do_rearm();
	pmu_writes_masking = 0;
	r = s3c2410wdt_suspend(&D);
	CHECK(pmu_writes_masking == 0, "suspend wrote a PMU mask %d times", pmu_writes_masking);
	CHECK(r == -EBUSY && routed() && (r_wtcon & 0x21) == 0x21, "suspend %d PMU %#x/%#x WTCON %#x", r,
	      pmu[0x408 / 4], pmu[0x40c / 4], r_wtcon);

	cname = "deep kept armed, block retained"; world();
	W.keep_armed_deep = true; pm_suspend_target_state = PM_SUSPEND_MEM;
	CHECK(s3c2410wdt_suspend(&D) == 0 && W.suspended_armed && W.wdt_device.timeout == 60, "kept-armed suspend");
	CHECK(W.wtcon_armed == r_wtcon, "WTCON of the kept-armed setup not recorded");
	advance(20000000000ULL);
	t0 = now_ns; do_rearm(); expect_proven(60, NULL);
	expect_reset_window(t0, 59.0, 60.5);

	cname = "deep kept armed, block lost in SYS_SLEEP"; world();
	W.keep_armed_deep = true; pm_suspend_target_state = PM_SUSPEND_MEM;
	s3c2410wdt_suspend(&D);
	r_wtcon = 0; r_wtcnt = 0; r_wtdat = 0;		/* block reset */
	t0 = now_ns; do_rearm(); expect_proven(60, "lost in a kept-armed (deep) sleep");
	CHECK(((r_wtcon >> 8) & 0xff) == W.backstop.divisor - 1 && (r_wtcon & 0x18) == 0x18, "prescaler/div %#x", r_wtcon);
	expect_reset_window(t0, 59.0, 60.5);

	cname = "deep kept armed, block lost, PMU routing lost too"; world();
	W.keep_armed_deep = true; pm_suspend_target_state = PM_SUSPEND_MEM;
	s3c2410wdt_suspend(&D);
	r_wtcon = 0; r_wtcnt = 0; pmu[0x408 / 4] = BIT(24); pmu[0x40c / 4] = BIT(24);
	t0 = now_ns; do_rearm(); expect_proven(60, "lost in a kept-armed (deep) sleep");
	expect_reset_window(t0, 59.0, 60.5);

	/*
	 * sleep-1.md 26: s3c2410wdt_crownlte_deep_return(), the sleep driver's
	 * call after the firmware returns (fix2, 26.9: after the CAL exit): a
	 * block that SYS_SLEEP reset gets the kept-armed setup back at once
	 * (4.9 syscore resume parity); a block proven to run as set up (fix2,
	 * Sol R1-4: WTCON, WTDAT, the PMU routing, WTCNT going down) is not
	 * touched (no reload); anything else is re-armed and proven again.
	 */
	cname = "deep return: block lost in SYS_SLEEP, the suspend's setup again"; world();
	W.keep_armed_deep = true; pm_suspend_target_state = PM_SUSPEND_MEM;
	CHECK(s3c2410wdt_suspend(&D) == 0 && W.suspended_armed, "kept-armed suspend");
	{
		u32 armed = r_wtcon, dat = r_wtdat, f = 1;
		struct crownlte_wdt_proof p;

		r_wtcon = 0x8021; r_wtdat = 0x8000; r_wtcnt = 0x8000;	/* reset values */
		pmu[0x408 / 4] = BIT(24);				/* auto-disable set */
		wtcon_writes = 0;
		r = s3c2410wdt_crownlte_deep_return(&f, &p);
		CHECK(r == 1 && f == 0x8021, "deep return %d, found %#x", r, f);
		CHECK(r_wtcon == armed && r_wtdat == dat && r_wtcnt <= dat && r_wtcnt + 2 >= dat && routed(),
		      "after: WTCON %#x (want %#x) WTDAT %#x WTCNT %#x (want %#x) PMU %#x/%#x",
		      r_wtcon, armed, r_wtdat, r_wtcnt, dat, pmu[0x408 / 4], pmu[0x40c / 4]);
		CHECK(!crownlte_wdt_proof_faults(&p) && p.wtcon == armed && p.wtcnt1 < p.wtcnt0 &&
		      p.wtcnt0 <= dat && p.waited_us > 0 && p.waited_us < 2000,
		      "proof after the re-arm: faults %#x WTCON %#x WTCNT %#x -> %#x in %u us",
		      crownlte_wdt_proof_faults(&p), p.wtcon, p.wtcnt0, p.wtcnt1, p.waited_us);
		CHECK(!lockdep_bad && !W.pet_stopped && W.suspended_armed, "state after the deep return");
	}
	t0 = now_ns;
	expect_reset_window(t0, 59.0, 60.5);

	cname = "deep return then the device resume: back to the run-time timeout"; world();
	W.keep_armed_deep = true; pm_suspend_target_state = PM_SUSPEND_MEM;
	s3c2410wdt_suspend(&D);
	r_wtcon = 0x8021; r_wtdat = 0x8000; r_wtcnt = 0x8000;
	CHECK(s3c2410wdt_crownlte_deep_return(NULL, NULL) == 1, "deep return");
	CHECK(s3c2410wdt_resume(&D) == 0 && !W.suspended_armed && W.wdt_device.timeout == 30,
	      "resume: timeout %u armed %d", W.wdt_device.timeout, W.suspended_armed);
	CHECK((r_wtcon & 0x21) == 0x21 && routed(), "resume left WTCON %#x", r_wtcon);
	t0 = now_ns;
	expect_reset_window(t0, 29.0, 30.5);

	cname = "deep return: block kept (early return), proven, nothing written"; world();
	W.keep_armed_deep = true; pm_suspend_target_state = PM_SUSPEND_MEM;
	s3c2410wdt_suspend(&D);
	t0 = now_ns;
	advance(10000000000ULL);
	{
		u32 cnt = r_wtcnt, con = r_wtcon, f = 0;
		struct crownlte_wdt_proof p;

		wtcon_writes = 0;
		pmu_mmio_writes = 0;
		r = s3c2410wdt_crownlte_deep_return(&f, &p);
		CHECK(r == 0 && f == con && r_wtcnt <= cnt && r_wtcnt + 2 >= cnt && r_wtcon == con &&
		      !wtcon_writes && !pmu_mmio_writes,
		      "deep return %d wrote: WTCNT %#x -> %#x WTCON %#x -> %#x (%d writes, %d PMU)",
		      r, cnt, r_wtcnt, con, r_wtcon, wtcon_writes, pmu_mmio_writes);
		CHECK(!crownlte_wdt_proof_faults(&p) && p.wtcon == con && p.wtcnt0 <= cnt &&
		      p.wtcnt1 < p.wtcnt0 && p.waited_us > 0 && p.waited_us < 2000,
		      "the kept counter's proof: faults %#x WTCNT %#x -> %#x in %u us",
		      crownlte_wdt_proof_faults(&p), p.wtcnt0, p.wtcnt1, p.waited_us);
	}
	expect_reset_window(t0, 59.0, 60.5);	/* not extended */

	/* fix2 (Sol R1-4): WTCON and WTDAT as set up are no proof by themselves */
	cname = "deep return: WTCON/WTDAT kept, PMU routing masked: re-armed"; world();
	W.keep_armed_deep = true; pm_suspend_target_state = PM_SUSPEND_MEM;
	s3c2410wdt_suspend(&D);
	advance(10000000000ULL);
	pmu[0x40c / 4] = BIT(24);				/* the reset request masked */
	{
		u32 cnt = r_wtcnt, dat = r_wtdat;
		struct crownlte_wdt_proof p;

		r = s3c2410wdt_crownlte_deep_return(NULL, &p);
		CHECK(r == 1 && routed() && r_wtcnt > cnt && r_wtcnt + 2 >= dat && !crownlte_wdt_proof_faults(&p),
		      "deep return %d PMU %#x/%#x WTCNT %#x (was %#x) faults %#x", r, pmu[0x408 / 4],
		      pmu[0x40c / 4], r_wtcnt, cnt, crownlte_wdt_proof_faults(&p));
	}
	t0 = now_ns;
	expect_reset_window(t0, 59.0, 60.5);

	cname = "deep return: WTCON/WTDAT kept, counter clock gated: re-armed, not proven"; world();
	W.keep_armed_deep = true; pm_suspend_target_state = PM_SUSPEND_MEM;
	s3c2410wdt_suspend(&D);
	clk_on = 0;
	{
		struct crownlte_wdt_proof p;
		u32 f = 0;

		r = s3c2410wdt_crownlte_deep_return(&f, &p);
		CHECK(r == -EIO && crownlte_wdt_proof_faults(&p) == CROWNLTE_WDT_NOT_COUNTING &&
		      p.wtcnt1 == p.wtcnt0 && p.waited_us >= 50000 && (f & 0x21) == 0x21,
		      "deep return %d faults %#x WTCNT %#x -> %#x in %u us found %#x", r,
		      crownlte_wdt_proof_faults(&p), p.wtcnt0, p.wtcnt1, p.waited_us, f);
		CHECK((r_wtcon & 0x21) == 0x21 && routed() && !W.pet_stopped && W.suspended_armed,
		      "after: WTCON %#x", r_wtcon);
	}
	clk_on = 1;
	t0 = now_ns;
	expect_reset_window(t0, 59.0, 60.5);

	cname = "deep return without a kept-armed suspend"; world();
	{
		u32 con = r_wtcon;
		struct crownlte_wdt_proof p;

		memset(&p, 0x5a, sizeof(p));
		r = s3c2410wdt_crownlte_deep_return(NULL, &p);
		CHECK(r == -EPERM && r_wtcon == con && !p.wtcon && !p.wtcnt0 && !p.waited_us,
		      "deep return %d WTCON %#x proof WTCON %#x", r, r_wtcon, p.wtcon);
	}

	cname = "deep return after the recovery took CL0: its re-arm stays"; world();
	W.keep_armed_deep = true; pm_suspend_target_state = PM_SUSPEND_MEM;
	s3c2410wdt_suspend(&D);
	t0 = now_ns; do_rearm(); expect_proven(60, NULL);
	{
		u32 con = r_wtcon, dat = r_wtdat;

		r = s3c2410wdt_crownlte_deep_return(NULL, NULL);
		CHECK(r == -EBUSY && r_wtcon == con && r_wtdat == dat, "deep return %d WTCON %#x WTDAT %#x",
		      r, r_wtcon, r_wtdat);
	}
	expect_reset_window(t0, 59.0, 60.5);

	/* the recovery has published wdt->rescue and not yet latched its stop */
	cname = "deep return while the recovery takes CL0: nothing written"; world();
	W.keep_armed_deep = true; pm_suspend_target_state = PM_SUSPEND_MEM;
	s3c2410wdt_suspend(&D);
	W.rescue = true;
	r_wtcon = 0x8021; r_wtdat = 0x8000; r_wtcnt = 0x8000;
	r = s3c2410wdt_crownlte_deep_return(NULL, NULL);
	CHECK(r == -EBUSY && r_wtcon == 0x8021 && r_wtcnt == 0x8000 && !W.pet_stopped,
	      "deep return %d WTCON %#x WTCNT %#x", r, r_wtcon, r_wtcnt);

	cname = "deep return after the final stop: no reload"; world();
	W.keep_armed_deep = true; pm_suspend_target_state = PM_SUSPEND_MEM;
	s3c2410wdt_suspend(&D);
	W.pet_stopped = true;
	r_wtcon = 0x8021; r_wtdat = 0x8000; r_wtcnt = 0x8000;
	r = s3c2410wdt_crownlte_deep_return(NULL, NULL);
	CHECK(r == -EBUSY && r_wtcon == 0x8021 && r_wtcnt == 0x8000, "deep return %d WTCON %#x WTCNT %#x",
	      r, r_wtcon, r_wtcnt);

	cname = "deep return without the instance"; world();
	s3c2410wdt_crownlte = NULL;
	{
		u32 f = 5;
		struct crownlte_wdt_proof p;

		memset(&p, 0x5a, sizeof(p));
		CHECK(s3c2410wdt_crownlte_deep_return(&f, &p) == -ENODEV && f == 0 && !p.wtcon,
		      "no instance: found %#x", f);
	}
	s3c2410wdt_crownlte = &W;

	cname = "counter off for another reason"; world();
	s3c2410wdt_stop(&W.wdt_device);
	t0 = now_ns; do_rearm(); expect_proven(60, "off");
	expect_reset_window(t0, 59.0, 60.5);

	cname = "running, reset routing masked by someone else"; world();
	pmu[0x40c / 4] = BIT(24) | BIT(3);
	t0 = now_ns; do_rearm(); expect_proven(60, NULL);
	CHECK(pmu[0x40c / 4] == BIT(3), "other PMU bits touched: %#x", pmu[0x40c / 4]);
	expect_reset_window(t0, 59.0, 60.5);

	cname = "running with the reset disabled"; world();
	r_wtcon &= ~1u;
	t0 = now_ns; do_rearm(); expect_proven(60, "off");
	expect_reset_window(t0, 59.0, 60.5);

	cname = "no private PMU mapping, routing masked"; world();
	pmu[0x40c / 4] = BIT(24); W.pmu_base = NULL;
	do_rearm();
	CHECK(rearm_ret == -EIO && crownlte_wdt_proof_faults(&P) == CROWNLTE_WDT_PMU_READ, "ret %d faults %#x",
	      rearm_ret, crownlte_wdt_proof_faults(&P));
	CHECK(strstr(logbuf, "PMU routing NOT MAPPED") != NULL, "no mapping failure in the log");

	cname = "mask write does not stick"; world();
	pmu[0x40c / 4] = BIT(24); mask_stuck = 1;
	do_rearm();
	CHECK(rearm_ret == -EIO && crownlte_wdt_proof_faults(&P) == CROWNLTE_WDT_PMU_MASKED, "ret %d faults %#x",
	      rearm_ret, crownlte_wdt_proof_faults(&P));

	cname = "fix2 item 2: regmap lock wedged, s2idle-stopped and masked"; world();
	s3c2410wdt_suspend(&D);
	regmap_wedged = 1;
	t0 = now_ns; do_rearm(); expect_proven(60, "stopped for s2idle");
	CHECK(pmu_mmio_writes >= 2, "routing not written by direct MMIO (%d writes)", pmu_mmio_writes);
	regmap_wedged = 0;
	expect_reset_window(t0, 59.0, 60.5);

	cname = "fix2 item 3: suspend past the lock bound at its mask write (re-arm without the lock)"; world();
	inject = 2;
	r = s3c2410wdt_suspend(&D);
	CHECK(injected && injected_lock_held == 1, "re-arm not injected inside the suspend section (%d %d)",
	      injected, injected_lock_held);
	CHECK(r == -EBUSY && strstr(logbuf, "suspend undone") && !W.pm_stopped, "suspend %d not undone", r);
	CHECK(inj_ret == 60, "injected re-arm %d (faults %#x)", inj_ret, crownlte_wdt_proof_faults(&PI));
	CHECK(routed() && (r_wtcon & 0x21) == 0x21, "after the suspend: PMU %#x/%#x WTCON %#x (masked or stopped after the re-arm)",
	      pmu[0x408 / 4], pmu[0x40c / 4], r_wtcon);
	expect_reset_window(inj_t0, 59.0, 61.0);

	cname = "fix2 item 3: suspend past the lock bound at its counter stop"; world();
	inject = 3;
	r = s3c2410wdt_suspend(&D);
	CHECK(injected && injected_lock_held == 1 && r == -EBUSY, "injected %d lock %d suspend %d", injected,
	      injected_lock_held, r);
	CHECK(routed() && (r_wtcon & 0x21) == 0x21, "after the suspend: PMU %#x/%#x WTCON %#x", pmu[0x408 / 4],
	      pmu[0x40c / 4], r_wtcon);
	expect_reset_window(inj_t0, 59.0, 61.5);

	cname = "fix2 item 6: deep resume after the re-arm keeps the backstop"; world();
	W.keep_armed_deep = true; pm_suspend_target_state = PM_SUSPEND_MEM;
	s3c2410wdt_suspend(&D);
	advance(5000000000ULL);
	t0 = now_ns; do_rearm(); expect_proven(60, NULL);
	advance(2000000000ULL);
	{ u32 tm = r_wtcon & 0xff18; s3c2410wdt_resume(&D);
	  CHECK((r_wtcon & 0xff18) == tm && W.wdt_device.timeout == 60, "resume retimed: WTCON %#x timeout %u", r_wtcon,
		W.wdt_device.timeout); }
	CHECK(strstr(logbuf, "recovery owns the watchdog") != NULL, "resume did not see the recovery");
	expect_reset_window(t0, 59.0, 60.5);

	cname = "fix2 item 6: deep resume after the re-arm, block lost in SYS_SLEEP"; world();
	W.keep_armed_deep = true; pm_suspend_target_state = PM_SUSPEND_MEM;
	s3c2410wdt_suspend(&D);
	r_wtcon = 0; r_wtcnt = 0; r_wtdat = 0;
	t0 = now_ns; do_rearm(); expect_proven(60, "lost in a kept-armed (deep) sleep");
	advance(1000000000ULL);
	s3c2410wdt_resume(&D);
	CHECK(((r_wtcon >> 8) & 0xff) == W.backstop.divisor - 1, "resume restarted at the run-time tick: %#x", r_wtcon);
	expect_reset_window(t0, 59.0, 60.5);

	cname = "fix2 item 6: delayed deep resume races the lockless re-arm at its tick write"; world();
	W.keep_armed_deep = true; pm_suspend_target_state = PM_SUSPEND_MEM;
	s3c2410wdt_suspend(&D);
	advance(3000000000ULL);
	inject = 4;
	s3c2410wdt_resume(&D);
	CHECK(injected && injected_lock_held == 1 && inj_ret == 60, "injected %d lock %d ret %d", injected,
	      injected_lock_held, inj_ret);
	CHECK(((r_wtcon >> 8) & 0xff) == W.backstop.divisor - 1 && r_wtdat == W.backstop.count,
	      "run-time tick survived the re-arm: WTCON %#x WTDAT %#x", r_wtcon, r_wtdat);
	expect_reset_window(inj_t0, 59.0, 61.0);

	cname = "fix2 item 6: after the re-arm no timeout change writes WTCON"; world();
	do_rearm();
	wtcon_writes = 0;
	r = s3c2410wdt_set_heartbeat(&W.wdt_device, 1);
	CHECK(r == -ETIME && wtcon_writes == 0, "set_heartbeat %d, %d WTCON writes", r, wtcon_writes);
	r = s3c2410wdt_start(&W.wdt_device);
	CHECK(wtcon_writes == 0 && (r_wtcon & 0x21) == 0x21, "start after the re-arm wrote WTCON %d times", wtcon_writes);
	r_wtcon = 0; r_wtcnt = 0; r_wtdat = 0;		/* block reset after the re-arm */
	t0 = now_ns;
	s3c2410wdt_start(&W.wdt_device);
	CHECK((r_wtcon & 0x21) == 0x21 && r_wtdat == W.backstop.count && r_wtcnt == W.backstop.count,
	      "start of a lost block after the re-arm: WTCON %#x WTDAT %#x WTCNT %#x", r_wtcon, r_wtdat, r_wtcnt);
	expect_reset_window(t0, 59.0, 60.5);

	cname = "fix2: proof fails without the lock: a second pass"; world();
	W.lock.held = 2; clk_on = 0;
	t0 = now_ns; do_rearm();
	CHECK(rearm_ret == -EIO && strstr(logbuf, "lock not taken in 100 ms, twice") != NULL &&
	      now_ns - t0 >= 300000000ULL, "ret %d, waited %llu ns, log %s", rearm_ret,
	      (unsigned long long)(now_ns - t0), logbuf);
	W.lock.held = 0;

	cname = "counter clock gated: WTCON alone is no proof"; world();
	clk_on = 0;
	do_rearm();
	CHECK(rearm_ret == -EIO && crownlte_wdt_proof_faults(&P) == CROWNLTE_WDT_NOT_COUNTING &&
	      P.waited_us == S3C2410_WDT_PROOF_POLL_US, "ret %d faults %#x waited %u", rearm_ret,
	      crownlte_wdt_proof_faults(&P), P.waited_us);

	/* fix3 item 6: the recovery's own timing, whatever was there */
	cname = "fix3: deadline installed: the backstop is still loaded"; world();
	W.pet_deadline_ns = 100000000000ULL;
	advance(5000000000ULL);
	t0 = now_ns; do_rearm(); expect_proven(60, NULL);
	CHECK(on_backstop(), "WTCON %#x WTDAT %#x", r_wtcon, r_wtdat);
	expect_reset_window(t0, 59.0, 60.5);

	cname = "fix3: earlier final stop, then a 1 s run-time tick and reload before publication"; world();
	advance(10000000000ULL);
	{ unsigned long f; spin_lock_irqsave(&W.lock, f); __s3c2410wdt_final_stop(&W, "audio A2"); spin_unlock_irqrestore(&W.lock, f); }
	advance(10000000000ULL);
	race_kind = RK_RESUME; race_run();		/* a delayed resume, before the recovery */
	t0 = now_ns; do_rearm(); expect_proven(60, NULL);
	CHECK(strstr(logbuf, "first stop: audio A2") != NULL, "log: %s", logbuf);
	CHECK(on_backstop(), "short tick adopted: WTCON %#x WTDAT %#x", r_wtcon, r_wtdat);
	expect_reset_window(t0, 59.0, 60.5);

	cname = "fix3 item 6: resume writer runs while the recovery waits for its lock"; world();
	W.keep_armed_deep = true; pm_suspend_target_state = PM_SUSPEND_MEM;
	s3c2410wdt_suspend(&D);
	advance(3000000000ULL);
	W.lock.held = 2; race_at = RACE_LOCK_WAIT; race_kind = RK_RESUME;
	t0 = now_ns; do_rearm(); expect_proven(60, NULL);
	CHECK(race_done && on_backstop(), "race %d: WTCON %#x WTDAT %#x", race_done, r_wtcon, r_wtdat);
	expect_reset_window(t0, 59.0, 60.7);
	W.lock.held = 0;

	cname = "fix3 item 6: resume writer between the recovery's writes and its proof, then its re-check"; world();
	W.lock.held = 2; race_at = RACE_BEFORE_PROOF; race_kind = RK_RESUME;
	do_rearm(); expect_proven(60, NULL);
	CHECK(race_done && ((r_wtcon >> 8) & 0xff) == rt1.divisor - 1, "race did not land before the proof: WTCON %#x",
	      r_wtcon);
	W.lock.held = 1;				/* the section ends on its CPU */
	t0 = now_ns;
	CHECK(s3c2410wdt_rescue_recheck(&W) && on_backstop() && r_wtcnt > rt1.count,
	      "re-check: WTCON %#x WTDAT %#x WTCNT %#x", r_wtcon, r_wtdat, r_wtcnt);
	W.lock.held = 0;
	expect_reset_window(t0, 59.0, 60.5);

	cname = "fix3 item 6: same, the resume writer wedges: the re-assert repairs with a reload"; world();
	W.lock.held = 2; race_at = RACE_BEFORE_PROOF; race_kind = RK_RESUME;
	do_rearm(); expect_proven(60, NULL);
	CHECK(race_done && !on_backstop(), "race did not land");
	t0 = now_ns; do_rearm();			/* the re-assert before the panic */
	expect_proven(60, "retimed by a racing section: backstop restored");
	CHECK(on_backstop() && strstr(logbuf, "re-assert"), "WTCON %#x WTDAT %#x", r_wtcon, r_wtdat);
	expect_reset_window(t0, 59.0, 60.7);
	W.lock.held = 0;

	cname = "fix3 item 3: suspend stops and masks after a lockless proof, then wedges"; world();
	W.lock.held = 2;				/* the suspend holds it, past its check */
	do_rearm(); expect_proven(60, NULL);
	race_kind = RK_SUSPEND; race_run();		/* its writes land, it never re-checks */
	CHECK(!(r_wtcon & BIT(5)) && !routed(), "the race did not stop/mask: WTCON %#x", r_wtcon);
	t0 = now_ns; do_rearm();			/* the re-assert before the panic */
	expect_proven(60, "stopped for s2idle");
	CHECK(routed() && on_backstop(), "after the re-assert: PMU %#x/%#x WTCON %#x", pmu[0x408 / 4],
	      pmu[0x40c / 4], r_wtcon);
	expect_reset_window(t0, 59.0, 60.7);
	W.lock.held = 0;

	cname = "fix3 item 3: suspend writer between the recovery's writes and its proof"; world();
	W.lock.held = 2; race_at = RACE_BEFORE_PROOF; race_kind = RK_SUSPEND;
	t0 = now_ns; do_rearm();			/* first proof fails, second pass repairs */
	expect_proven(60, "stopped for s2idle");
	CHECK(race_done && routed() && on_backstop() && strstr(logbuf, "twice"), "WTCON %#x log %s", r_wtcon, logbuf);
	expect_reset_window(t0, 59.0, 60.9);
	W.lock.held = 0;

	cname = "fix3: a re-assert of an intact rescued counter writes nothing"; world();
	t0 = now_ns; do_rearm(); expect_proven(60, NULL);
	advance(10000000000ULL);
	wtcon_writes = 0; pmu_mmio_writes = 0;
	{ u32 c0 = r_wtcnt; do_rearm(); expect_proven(60, NULL);
	  CHECK(wtcon_writes == 0 && pmu_mmio_writes == 0 && P.wtcnt0 <= c0, "re-assert wrote (%d WTCON, %d PMU, WTCNT %#x -> %#x)",
		wtcon_writes, pmu_mmio_writes, c0, P.wtcnt0); }
	expect_reset_window(t0, 59.0, 60.5);	/* not extended */

	cname = "earlier final stop: first stop logged"; world();
	advance(10000000000ULL);
	{ unsigned long f; spin_lock_irqsave(&W.lock, f); __s3c2410wdt_final_stop(&W, "audio A2"); spin_unlock_irqrestore(&W.lock, f); }
	advance(10000000000ULL);			/* 20 s since the last reload */
	t0 = now_ns; do_rearm(); expect_proven(60, NULL);
	CHECK(strstr(logbuf, "first stop: audio A2") != NULL, "log: %s", logbuf);
	expect_reset_window(t0, 59.0, 60.5);

	cname = "lock held by a stopped CPU"; world();
	W.lock.held = 2;
	t0 = now_ns; do_rearm();
	CHECK(rearm_ret == 60 && crownlte_wdt_proof_faults(&P) == 0, "ret %d", rearm_ret);
	CHECK(strstr(logbuf, "lock not taken") && now_ns - t0 >= 100000000ULL && now_ns - t0 < 110000000ULL,
	      "lock bound: waited %llu ns", (unsigned long long)(now_ns - t0));
	W.lock.held = 0;

	cname = "no guarded instance"; world();
	s3c2410wdt_crownlte = NULL;
	P.pmu_err = 7;
	do_rearm();
	CHECK(rearm_ret == -ENODEV && P.pmu_err == 0, "ret %d", rearm_ret);

	cname = "NULL proof"; world();
	CHECK(s3c2410wdt_crownlte_stop_petting_rearm("sleep watch", NULL) == 60, "NULL proof");

	/* ---- fix4 item 1: the sleep watch's window ---- */
	cname = "fix4: without the window core pings keep a missed s2idle wake alive"; world();
	W.keep_armed_suspend = true;
	CHECK(s3c2410wdt_suspend(&D) == 0, "suspend");
	t0 = now_ns; pings_until(t0, 400, 1);
	CHECK(!reset_fired && refused == 0, "reset %d refused %d (the fault the window closes)", reset_fired, refused);

	cname = "fix4: missed s2idle wake in the window: CL0 expires"; world();
	window_on();
	advance(300000000ULL);
	CHECK(s3c2410wdt_crownlte_hold_pet() == 0, "progress pet in the window");
	advance(200000000ULL);
	CHECK(s3c2410wdt_suspend(&D) == 0 && W.wdt_device.timeout == 80, "kept-armed suspend at %u s", W.wdt_device.timeout);
	t0 = now_ns; pings_until(t0, 400, 1);
	CHECK(reset_fired && refused > 20, "reset %d, refused %d", reset_fired, refused);
	CHECK(reset_fired && reset_at_ns - t0 >= 79000000000ULL && reset_at_ns - t0 <= 81000000000ULL,
	      "reset %.2f s after the suspend's reload, want 79..81", (double)(reset_at_ns - t0) / 1e9);
	CHECK(!lockdep_bad, "lock not held %d times", lockdep_bad);

	cname = "fix4: healthy s2idle cycle, then the core pets again"; world();
	{ struct s3c2410wdt_hb rt; s3c2410wdt_calc_heartbeat(&W, 30, &rt);
	  window_on();
	  CHECK(s3c2410wdt_crownlte_sleep_hold(true) == 80 && W.hold_saved.timeout == 30, "second on kept the saved timing");
	  CHECK(s3c2410wdt_ops_ping(&W.wdt_device) == -EBUSY, "core ping in the window");
	  advance(300000000ULL); s3c2410wdt_crownlte_hold_pet();
	  CHECK(s3c2410wdt_suspend(&D) == 0, "suspend");
	  advance(15000000000ULL);			/* the wake alarm */
	  CHECK(s3c2410wdt_resume(&D) == 0 && W.wdt_device.timeout == 80, "resume at %u s", W.wdt_device.timeout);
	  advance(200000000ULL); s3c2410wdt_crownlte_hold_pet();
	  CHECK(s3c2410wdt_crownlte_sleep_hold(false) == 80, "window off: timeout %u", W.wdt_device.timeout);
	  CHECK(!W.sw_hold && W.hold_restore && r_wtcnt == W.hold_hb.count && r_wtdat == W.hold_hb.count,
		"window end not on its count, reloaded (WTDAT %#x WTCNT %#x)", r_wtdat, r_wtcnt);
	  CHECK(s3c2410wdt_ops_ping(&W.wdt_device) == 0 && W.wdt_device.timeout == 30 && !W.hold_restore &&
		W.count == rt.count && r_wtdat == rt.count &&
		((r_wtcon >> 8) & 0xff) == rt.divisor - 1 && r_wtcnt == rt.count,
		"run-time timing not back with the first ping (WTCON %#x WTDAT %#x WTCNT %#x)", r_wtcon, r_wtdat, r_wtcnt);
	  CHECK(s3c2410wdt_crownlte_hold_pet() == -EBUSY, "progress pet outside the window");
	  t0 = now_ns; pings_until(t0, 300, 1);
	  CHECK(!reset_fired && refused == 0, "after the window: reset %d refused %d", reset_fired, refused); }

	cname = "fix4: stall right after a reload: CL0 only after the watch (budget 60 s + 300 ms)"; world();
	window_on();				/* stall in prepare */
	advance(60300000000ULL);
	CHECK(!reset_fired, "CL0 reset before the watch acted (prepare)");
	t0 = now_ns; do_rearm(); expect_proven(60, NULL);
	expect_reset_window(t0, 59.0, 60.5);
	world(); window_on();			/* stall in suspend_late, after the suspend's reload */
	CHECK(s3c2410wdt_suspend(&D) == 0, "suspend");
	advance(60300000000ULL);
	CHECK(!reset_fired, "CL0 reset before the watch acted (after suspend)");
	world(); window_on();			/* stall after the resume's reload, no watch: CL0 */
	CHECK(s3c2410wdt_suspend(&D) == 0, "suspend");
	advance(15000000000ULL);
	s3c2410wdt_resume(&D);
	t0 = now_ns; advance(60300000000ULL);
	CHECK(!reset_fired, "CL0 reset before the watch acted (after resume)");
	pings_until(now_ns, 100, 1);
	CHECK(reset_fired && reset_at_ns - t0 >= 79000000000ULL && reset_at_ns - t0 <= 81000000000ULL,
	      "reset %.2f s after the resume, want 79..81", reset_fired ? (double)(reset_at_ns - t0) / 1e9 : -1.0);
	world(); window_on();			/* progress keeps a slow cycle alive */
	for (i = 0; i < 20; i++) {
		advance(30000000000ULL);
		CHECK(s3c2410wdt_crownlte_hold_pet() == 0, "pet %d", i);
	}
	CHECK(!reset_fired, "a progressing 600 s cycle was reset");

	cname = "fix4: after the recovery the window's end keeps its backstop"; world();
	window_on();
	t0 = now_ns; do_rearm(); expect_proven(60, NULL);
	advance(10000000000ULL);
	s3c2410wdt_crownlte_sleep_hold(false);
	CHECK(on_backstop() && s3c2410wdt_crownlte_hold_pet() == -EBUSY, "window end retimed the rescued counter (WTCON %#x)", r_wtcon);
	expect_reset_window(t0, 59.0, 60.5);

	cname = "fix4: final stop in the window: its end only shortens"; world();
	window_on();
	advance(10000000000ULL);
	{ unsigned long f; spin_lock_irqsave(&W.lock, f); __s3c2410wdt_final_stop(&W, "audio A2"); spin_unlock_irqrestore(&W.lock, f); }
	advance(10000000000ULL);
	{ u32 c0 = r_wtcnt; s3c2410wdt_crownlte_sleep_hold(false);
	  CHECK(r_wtcnt <= c0 && W.wdt_device.timeout == 30, "window end after a final stop: WTCNT %#x -> %#x, %u s", c0, r_wtcnt,
		W.wdt_device.timeout); }
	t0 = now_ns; pings_until(t0, 200, 1);
	CHECK(reset_fired && reset_at_ns - t0 <= 31000000000ULL, "reset %.2f s after the window end, want <= 31", reset_fired ? (double)(reset_at_ns - t0) / 1e9 : -1.0);

	cname = "fix4: no instance"; world();
	s3c2410wdt_crownlte = NULL;
	CHECK(s3c2410wdt_crownlte_hold_setup(80) == -ENODEV && s3c2410wdt_crownlte_sleep_hold(true) == -ENODEV &&
	      s3c2410wdt_crownlte_hold_pet() == -ENODEV, "-ENODEV");


	/* ---- fix5 item 1: the window's end and the watchdog core's next ping ---- */
	cname = "fix5: core ping refused right before a healthy resume ends: no reset"; world();
	{ struct s3c2410wdt_hb rt; s3c2410wdt_calc_heartbeat(&W, 30, &rt);
	  core_init();
	  core_run(14500);				/* boot ping at 0, the next due at 15 s */
	  CHECK(core_pings == 1 && WD.timer.queued && WD.timer.expires == 15000000000LL, "boot ping %d, next %lld",
		core_pings, (long long)WD.timer.expires);
	  window_on();					/* dpm_prepare at 14.5 s */
	  core_run(100); s3c2410wdt_crownlte_hold_pet();
	  CHECK(s3c2410wdt_suspend(&D) == 0 && W.suspended_armed, "plan s2idle kept armed");
	  asleep = 1; advance(15000000000ULL); asleep = 0;	/* the step's wake alarm */
	  CHECK(s3c2410wdt_resume(&D) == 0, "resume");
	  core_run(600);				/* resume callbacks; the core's ping comes */
	  CHECK(core_refused == 1 && WD.timer.queued && WD.timer.expires - (ktime_t)mono_ns > 39000000000LL,
		"refused %d, the core's next ping in %lld ms (want ~40 s)", core_refused,
		(long long)((WD.timer.expires - (ktime_t)mono_ns) / 1000000));
	  s3c2410wdt_crownlte_hold_pet();
	  s3c2410wdt_crownlte_sleep_hold(false);	/* the end of dpm_complete */
	  t0 = now_ns;
	  core_run(400000);
	  CHECK(!reset_fired, "CL0 reset %.2f s after the window's end (the core's next ping was 40 s out)",
		reset_fired ? (double)(reset_at_ns - t0) / 1e9 : -1.0);
	  CHECK(W.wdt_device.timeout == 30 && !W.hold_restore && W.count == rt.count && r_wtdat == rt.count &&
		((r_wtcon >> 8) & 0xff) == rt.divisor - 1, "run-time timing not back (%u s, WTDAT %#x)",
		W.wdt_device.timeout, r_wtdat);
	  CHECK(WD.timer.queued && WD.timer.expires - (ktime_t)mono_ns <= 15000000000LL, "core not back to 15 s pings");
	  CHECK(core_pings > 25 && core_refused == 1, "core pings %d refused %d", core_pings, core_refused);
	  CHECK(!lockdep_bad, "lock not held %d times", lockdep_bad); }

	cname = "fix5: user space keeps CL0 (no worker), a ping refused in the window"; world();
	core_init();
	set_bit(WDOG_ACTIVE, &W.wdt_device.status);
	core_run(1000); WD.timer.queued = 0;		/* opened: the worker stops */
	window_on();
	CHECK(watchdog_ping(&W.wdt_device) == -EBUSY, "user ping in the window");
	CHECK(s3c2410wdt_suspend(&D) == 0, "suspend");
	asleep = 1; advance(15000000000ULL); asleep = 0;
	s3c2410wdt_resume(&D);
	s3c2410wdt_crownlte_sleep_hold(false);
	t0 = now_ns;
	for (i = 0; i < 40 && !reset_fired; i++) {
		advance(10000000000ULL);
		watchdog_ping(&W.wdt_device);
	}
	CHECK(!reset_fired && W.wdt_device.timeout == 30 && !W.hold_restore, "user space: reset %d, %u s",
	      reset_fired, W.wdt_device.timeout);

	cname = "fix5: a second window before any ping keeps the run-time timing"; world();
	core_init(); core_run(1000);
	window_on(); advance(5000000000ULL); s3c2410wdt_crownlte_sleep_hold(false);
	CHECK(W.hold_restore && W.hold_saved.timeout == 30 && r_wtcnt == W.hold_hb.count,
	      "restore due, the window's count reloaded (WTCNT %#x)", r_wtcnt);
	CHECK(s3c2410wdt_crownlte_sleep_hold(true) == 80 && W.hold_saved.timeout == 30 && !W.hold_restore,
	      "second window: saved %u s", W.hold_saved.timeout);
	s3c2410wdt_crownlte_sleep_hold(false);
	core_run(60000);
	CHECK(!reset_fired && W.wdt_device.timeout == 30 && !W.hold_restore, "after two windows: reset %d, %u s",
	      reset_fired, W.wdt_device.timeout);

	cname = "fix5: final stop after the window: run-time timeout, reset within 30 s"; world();
	window_on(); s3c2410wdt_crownlte_sleep_hold(false);
	advance(5000000000ULL);
	CHECK(s3c2410wdt_crownlte_stop_petting("audio A2") == 30 && !W.hold_restore, "final stop: %u s",
	      W.wdt_device.timeout);
	t0 = now_ns; pings_until(t0, 200, 1);
	CHECK(reset_fired && reset_at_ns - t0 <= 31000000000ULL, "reset %.2f s after the final stop, want <= 31",
	      reset_fired ? (double)(reset_at_ns - t0) / 1e9 : -1.0);

	cname = "fix5: deadline passed after the window: the run-time tick, no reload"; world();
	window_on(); s3c2410wdt_crownlte_sleep_hold(false);
	CHECK(s3c2410wdt_crownlte_set_deadline(now_ns + 1000000ULL) == 0, "deadline");
	advance(5000000000ULL);
	{ u32 c0 = r_wtcnt;
	  CHECK(s3c2410wdt_ops_ping(&W.wdt_device) == 0 && r_wtcnt <= c0 && W.wdt_device.timeout == 30 &&
		!W.hold_restore, "refused ping: WTCNT %#x -> %#x, %u s", c0, r_wtcnt, W.wdt_device.timeout); }
	t0 = now_ns; advance(40000000000ULL);
	CHECK(reset_fired && reset_at_ns - t0 <= 31000000000ULL, "reset %.2f s after the deadline, want <= 31",
	      reset_fired ? (double)(reset_at_ns - t0) / 1e9 : -1.0);

	cname = "fix5: a user timeout after the window replaces the restore"; world();
	window_on(); s3c2410wdt_crownlte_sleep_hold(false);
	CHECK(s3c2410wdt_ops_set_timeout(&W.wdt_device, 45) == 0 && !W.hold_restore, "set_timeout");
	CHECK(s3c2410wdt_ops_ping(&W.wdt_device) == 0 && W.wdt_device.timeout == 45, "ping kept the user's %u s",
	      W.wdt_device.timeout);

	cname = "fix5: kept-armed suspend outside a window after one: run-time timeout on resume"; world();
	window_on(); s3c2410wdt_crownlte_sleep_hold(false);
	pm_suspend_target_state = PM_SUSPEND_MEM;
	CHECK(s3c2410wdt_suspend(&D) == 0 && W.resume_timeout == 30, "resume timeout %u", W.resume_timeout);
	s3c2410wdt_resume(&D);
	CHECK(W.wdt_device.timeout == 30 && !W.hold_restore, "after resume %u s", W.wdt_device.timeout);

	cname = "fix5: the recovery after a window that ended on its count keeps its backstop"; world();
	window_on(); s3c2410wdt_crownlte_sleep_hold(false);
	t0 = now_ns; do_rearm(); expect_proven(60, NULL);
	CHECK(!W.hold_restore, "the recovery's final stop left the restore due");
	/*
	 * A window end that checked the recovery's flag before a lockless
	 * recovery published it, and set the restore after that recovery's
	 * final stop: the restore is due on a rescued counter.
	 */
	W.hold_restore = true;
	s3c2410wdt_ops_ping(&W.wdt_device);
	CHECK(on_backstop() && !W.hold_restore, "ping retimed the rescued counter (WTCON %#x)", r_wtcon);
	W.hold_restore = true;
	s3c2410wdt_crownlte_stop_petting("audio A2");
	CHECK(on_backstop() && !W.hold_restore, "final stop retimed the rescued counter (WTCON %#x)", r_wtcon);
	expect_reset_window(t0, 59.0, 60.5);

	/* ---- fix5 item 2: s2idle kept armed only while the trial plan runs ---- */
	cname = "fix5: plan done: a long healthy s2idle is not reset, deep stays armed"; world();
	core_init(); core_run(1000);
	window_on();
	CHECK(s3c2410wdt_crownlte_plan_s2idle(false) == 0, "plan done");
	CHECK(s3c2410wdt_suspend(&D) == 0 && !W.suspended_armed && W.pm_stopped && !(r_wtcon & BIT(5)),
	      "s2idle after the plan: WTCON %#x", r_wtcon);
	asleep = 1; advance(600000000000ULL); asleep = 0;	/* Power pressed 10 min later */
	CHECK(!reset_fired && !expired_silent, "s2idle after the plan reset");
	CHECK(s3c2410wdt_resume(&D) == 0 && (r_wtcon & 0x21) == 0x21, "resume WTCON %#x", r_wtcon);
	s3c2410wdt_crownlte_sleep_hold(false);
	core_run(120000);
	CHECK(!reset_fired && W.wdt_device.timeout == 30, "after the s2idle cycle: reset %d, %u s", reset_fired,
	      W.wdt_device.timeout);
	world(); window_on(); s3c2410wdt_crownlte_plan_s2idle(false);
	pm_suspend_target_state = PM_SUSPEND_MEM;
	CHECK(s3c2410wdt_suspend(&D) == 0 && W.suspended_armed && W.wdt_device.timeout == 80,
	      "deep after the plan not kept armed");
	world(); window_on();				/* plan running: kept armed, a missed wake resets */
	CHECK(s3c2410wdt_suspend(&D) == 0 && W.suspended_armed, "plan s2idle not kept armed");
	t0 = now_ns; asleep = 1; advance(100000000000ULL); asleep = 0;
	CHECK(reset_fired && reset_at_ns - t0 <= 81000000000ULL, "missed plan wake: reset %d", reset_fired);
	world();					/* samsung,keep-armed-in-suspend (S0 DT) unchanged */
	W.keep_armed_suspend = true;
	CHECK(s3c2410wdt_suspend(&D) == 0 && W.suspended_armed, "keep-armed-in-suspend s2idle");
	world();					/* no plan property: the daily rule */
	W.keep_armed_deep = true; s3c2410wdt_crownlte_plan_s2idle(true);
	CHECK(s3c2410wdt_suspend(&D) == 0 && !W.suspended_armed && W.pm_stopped, "daily s2idle kept armed");
	world(); s3c2410wdt_crownlte = NULL;
	CHECK(s3c2410wdt_crownlte_plan_s2idle(true) == -ENODEV, "-ENODEV");

	/*
	 * uart-a fix3 (Sol R2-2): s3c2410wdt_crownlte_backstop_check(), the
	 * sleep driver's .prepare: can the re-arm end in a plain CL0 reset?
	 * Read-only; every bit SBOOT's guard armed on, the mapping, the count.
	 */
	{
		static const struct { unsigned int reg; u32 val; const char *why; } bad[] = {
			{ 0x414, 1, "0x414 CPU reset disable from WDT reset pending" },
			{ 0x414, 2, "0x414 CPU reset disable from WDT reset pending" },
			{ 0x500, 1, "DFD dump-GPR set (a CL0 reset would enter Upload)" },
			{ 0x500, BIT(10), "DFD dump-GPR set (a CL0 reset would enter Upload)" },
			{ 0x3c8c, BIT(18), "big non-CPU reset disable set" },
			{ 0x3c0c, 0x100, "big CPU reset disable set" },
			{ 0x3c3c, 0x2000, "big CPU reset disable set" },
			{ 0x3c4c, 0x100, "LITTLE CPU reset disable set" },
			{ 0x3c7c, 0x1000, "LITTLE CPU reset disable set" },
		};
		unsigned int to = 99, k, w0;
		u32 snap[0x4000 / 4];
		const char *why;

		cname = "fix3: backstop check, normal"; world();
		memcpy(snap, pmu, sizeof(snap)); w0 = pmu_mmio_writes + wtcon_writes;
		why = s3c2410wdt_crownlte_backstop_check(&to);
		CHECK(!why && to == 60, "refused (%s) or timeout %u", why ? why : "", to);
		CHECK(!memcmp(snap, pmu, sizeof(snap)) && pmu_mmio_writes + wtcon_writes == w0, "check wrote");
		CHECK(!s3c2410wdt_crownlte_backstop_check(NULL), "NULL timeout");
		cname = "fix3: backstop check, other bits do not refuse"; world();
		pmu[0x414 / 4] = ~3u; pmu[0x500 / 4] = ~(1u | BIT(9) | BIT(10) | BIT(11) | (0xfu << 24));
		pmu[0x3c0c / 4] = ~0x3300u; pmu[0x3c4c / 4] = ~0x1100u; pmu[0x3c8c / 4] = ~0x84040000u;
		why = s3c2410wdt_crownlte_backstop_check(NULL);
		CHECK(!why, "refused: %s", why ? why : "");
		for (k = 0; k < ARRAY_SIZE(bad); k++) {
			cname = "fix3: backstop check, a reset-disable bit"; world();
			pmu[bad[k].reg / 4] = bad[k].val; to = 99;
			why = s3c2410wdt_crownlte_backstop_check(&to);
			CHECK(why && !strcmp(why, bad[k].why) && to == 0, "PMU %#x = %#x: %s (timeout %u)",
			      bad[k].reg, bad[k].val, why ? why : "(passed)", to);
		}
		cname = "fix3: backstop check, routing not mapped"; world(); W.pmu_base = NULL;
		why = s3c2410wdt_crownlte_backstop_check(NULL);
		CHECK(why && strstr(why, "not mapped"), "%s", why ? why : "(passed)");
		cname = "fix3: backstop check, no count"; world(); W.backstop.count = 0;
		why = s3c2410wdt_crownlte_backstop_check(NULL);
		CHECK(why && strstr(why, "backstop count"), "%s", why ? why : "(passed)");
		cname = "fix3: backstop check, no instance"; world(); s3c2410wdt_crownlte = NULL;
		why = s3c2410wdt_crownlte_backstop_check(NULL);
		CHECK(why && strstr(why, "no guarded"), "%s", why ? why : "(passed)");
	}

	cname = "proof faults vs reference"; srand(1);
	for (i = 0; i < 200000; i++) {
		struct crownlte_wdt_proof q = { 0 };
		q.pmu_err = rand() % 4 == 0 ? -5 : 0;
		q.pmu_bit = BIT(rand() % 32);
		q.mask_inv = rand() & 1;
		q.pmu_disable = rand() % 3 ? (u32)rand() : 0;
		q.pmu_mask = (u32)rand();
		q.wtcon = (u32)rand() & 0xffff;
		q.wtcnt0 = rand() % 5; q.wtcnt1 = rand() % 5;
		if (crownlte_wdt_proof_faults(&q) != ref_faults(&q)) {
			CHECK(0, "faults %#x vs reference %#x", crownlte_wdt_proof_faults(&q), ref_faults(&q));
			break;
		}
		checks++;
	}

	printf("crownlte-wdt-rearm-test: %d checks, %d failures\n", checks, fails);
	return fails != 0;
}
"""

MUTANTS = {
    "backstop-no-414": ("\t\t  EXYNOS9810_WDT_RESET_PEND,\n", "\t\t  0,\n"),
    "backstop-three-cpus": ("\tfor (i = 0; i < 4; i++) {\n\t\tif (regmap_read(wdt->pmureg, EXYNOS9810_BIG_CPU0_RESET +",
                            "\tfor (i = 0; i < 3; i++) {\n\t\tif (regmap_read(wdt->pmureg, EXYNOS9810_BIG_CPU0_RESET +"),
    "backstop-no-mapping": ("\tif ((wdt->drv_data->quirks & S3C2410_WDT_ROUTING_QUIRKS) &&\n\t    !wdt->pmu_base)\n\t\treturn",
                            "\tif (0)\n\t\treturn"),
    "backstop-no-count": ("\tif (!wdt->backstop.count)\n\t\treturn \"no CL0 backstop count\";", "\tif (0)\n\t\treturn \"no CL0 backstop count\";"),
    "suspend-mask-outside-lock": (
        "\tret = s3c2410wdt_enable(wdt, false);\n\tundone = s3c2410wdt_rescue_recheck(wdt);\n\tif (undone)\n"
        "\t\twdt->pm_stopped = false;\t/* re-armed: no resume follows */\n\tspin_unlock_irqrestore(&wdt->lock, flags);\n",
        "\tundone = s3c2410wdt_rescue_recheck(wdt);\n\tif (undone)\n"
        "\t\twdt->pm_stopped = false;\t/* re-armed: no resume follows */\n\tspin_unlock_irqrestore(&wdt->lock, flags);\n"
        "\tret = s3c2410wdt_enable(wdt, false);\n"),
    "no-pmu-unmask": ("\t\t\twritel(val ^ bit, pmu + v->mask_reset_reg);", "\t\t\t(void)val;"),
    "single-wtcnt-read": ("\twhile (p->wtcnt1 == p->wtcnt0 && us < S3C2410_WDT_PROOF_POLL_US) {",
                          "\twhile (0) {"),
    "faults-ignore-counting": ("\tif (!(p->wtcnt1 < p->wtcnt0))\n\t\tf |= CROWNLTE_WDT_NOT_COUNTING;\n", ""),
    "faults-ignore-mask": ("\t\tif (!!(p->pmu_mask & p->pmu_bit) != p->mask_inv)\n\t\t\tf |= CROWNLTE_WDT_PMU_MASKED;\n", ""),
    "no-lost-deep-branch": ("\t} else if (wdt->suspended_armed) {\n\t\trearmed = ", "\t} else if (0) {\n\t\trearmed = "),
    "no-saved-update": ("\tif (wdt->pm_stopped) {\n\t\twdt->wtcon_save = wtcon;", "\tif (0) {\n\t\twdt->wtcon_save = wtcon;"),
    "no-rearm-of-off": ("\tif ((wtcon & on) == on) {\n\t\tif ((wtcon & S3C2410_WTCON_TIMING) == tick &&",
                        "\tif (1) {\n\t\tif ((wtcon & S3C2410_WTCON_TIMING) == tick &&"),
    "lock-unbounded": ("\tfor (us = 0; us < S3C2410_WDT_REARM_LOCK_US; us += 10) {",
                       "\tfor (us = 0; us < 100 * S3C2410_WDT_REARM_LOCK_US; us += 10) {"),
    "keep-armed-not-recorded": ("\twdt->wtcon_armed = wtcon;\n", ""),
    # sleep-1.md 26: the deep return
    "deep-return-no-route": ("\t\t\ts3c2410wdt_route_direct(wdt);\n\t\t\twritel(wdt->count, wdt->reg_base + S3C2410_WTDAT);",
                             "\t\t\twritel(wdt->count, wdt->reg_base + S3C2410_WTDAT);"),
    "deep-return-ignores-rescue": ("\t} else if (READ_ONCE(wdt->rescue) || !s3c2410wdt_may_pet(wdt)) {\n\t\tret = -EBUSY;",
                                   "\t} else if (!s3c2410wdt_may_pet(wdt)) {\n\t\tret = -EBUSY;"),
    "deep-return-ignores-final-stop": ("\t} else if (READ_ONCE(wdt->rescue) || !s3c2410wdt_may_pet(wdt)) {\n\t\tret = -EBUSY;",
                                       "\t} else if (READ_ONCE(wdt->rescue)) {\n\t\tret = -EBUSY;"),
    "deep-return-always-writes": ("\t\tif ((wtcon & keep) == (wdt->wtcon_armed & keep) &&\n\t\t    wtdat == wdt->count && !crownlte_wdt_proof_faults(p)) {",
                                  "\t\tif (0) {"),
    "deep-return-no-count": ("\t\t\twritel(wdt->count, wdt->reg_base + S3C2410_WTCNT);\n\t\t\twritel(wdt->wtcon_armed,",
                             "\t\t\twritel(wdt->wtcon_armed,"),
    "deep-return-not-kept": ("\tif (!wdt->suspended_armed) {\n\t\tret = -EPERM;", "\tif (0) {\n\t\tret = -EPERM;"),
    # sleep-1.md 26.9 (fix2, Sol R1-4): "kept" needs the proof, a re-arm is proven
    "deep-return-kept-unproven": ("\t\t    wtdat == wdt->count && !crownlte_wdt_proof_faults(p)) {",
                                  "\t\t    wtdat == wdt->count) {"),
    "deep-return-no-first-proof": ("\t\ts3c2410wdt_crownlte_prove(wdt, p);\n\t\tif ((wtcon & keep)",
                                   "\t\tif ((wtcon & keep)"),
    "deep-return-no-reproof": ("\t\t\t\tif (crownlte_wdt_proof_faults(p))\n\t\t\t\t\tret = -EIO;\n", ""),
    "deep-return-proof-stale": ("\tmemset(p, 0, sizeof(*p));\n\tif (!wdt)\n\t\treturn -ENODEV;\n\tspin_lock_irqsave(&wdt->lock, flags);\n\twtcon = readl(wdt->reg_base + S3C2410_WTCON);\n\twtdat",
                                "\tif (!wdt)\n\t\treturn -ENODEV;\n\tspin_lock_irqsave(&wdt->lock, flags);\n\twtcon = readl(wdt->reg_base + S3C2410_WTCON);\n\twtdat"),
    # fix2
    "no-suspend-recheck": ("\tundone = s3c2410wdt_rescue_recheck(wdt);\n", "\tundone = false;\n"),
    "no-heartbeat-rescue": ("\tif (READ_ONCE(wdt->rescue))\n\t\tret = -ETIME;\n\telse\n"
                            "\t\tret = __s3c2410wdt_apply_heartbeat(wdt, &hb, pet);\n",
                            "\tret = __s3c2410wdt_apply_heartbeat(wdt, &hb, pet);\n"),
    "no-heartbeat-recheck": ("\tif (s3c2410wdt_rescue_recheck(wdt))\n\t\tret = -ETIME;\n\tspin_unlock_irqrestore(&wdt->lock, flags);\n"
                             "\tif (ret == -ETIME)\n",
                             "\tspin_unlock_irqrestore(&wdt->lock, flags);\n\tif (ret == -ETIME)\n"),
    "no-resume-rescue": ("\trescue = READ_ONCE(wdt->rescue);\n", "\trescue = false;\n"),
    "no-start-rescue": ("\tif (READ_ONCE(wdt->rescue)) {\n\t\t__s3c2410wdt_rescue_arm(wdt, NULL, false);\n",
                        "\tif (0) {\n\t\t__s3c2410wdt_rescue_arm(wdt, NULL, false);\n"),
    "recovery-uses-regmap": ("\tret = s3c2410wdt_route_direct(wdt);\n\tif (pmu)", "\tret = s3c2410wdt_enable(wdt, true);\n\tif (pmu)"),
    "no-second-pass": ("\t\tif (!faults || locked)\n\t\t\tbreak;", "\t\tbreak;"),
    "no-retime-restore": ("\t\tif ((wtcon & S3C2410_WTCON_TIMING) == tick &&\n",
                          "\t\tif (1 || (wtcon & S3C2410_WTCON_TIMING) == tick &&\n"),
    # fix3
    "no-force": ("\t\tr = __s3c2410wdt_rescue_arm(wdt, &pmu, !again);", "\t\tr = __s3c2410wdt_rescue_arm(wdt, &pmu, false);"),
    "reassert-forces": ("\t\tr = __s3c2410wdt_rescue_arm(wdt, &pmu, !again);", "\t\tr = __s3c2410wdt_rescue_arm(wdt, &pmu, true);"),
    "keeps-found-tick": ("\twtcon = (wtcon & ~(S3C2410_WTCON_TIMING | S3C2410_WTCON_INTEN)) |\n\t\ttick | on;",
                         "\twtcon = (wtcon & ~S3C2410_WTCON_INTEN) | on;"),
    "repair-keeps-count": ("\twritel(hb->count, wdt->reg_base + S3C2410_WTCNT);\n\twritel(wtcon, wdt->reg_base + S3C2410_WTCON);\n\twdt->count",
                           "\tif (!(readl(wdt->reg_base + S3C2410_WTCON) & S3C2410_WTCON_ENABLE))\n"
                           "\t\twritel(hb->count, wdt->reg_base + S3C2410_WTCNT);\n\twritel(wtcon, wdt->reg_base + S3C2410_WTCON);\n\twdt->count"),
    "rescue-never-published": ("\tagain = READ_ONCE(wdt->rescue);\n\tWRITE_ONCE(wdt->rescue, true);\n",
                            "\tagain = READ_ONCE(wdt->rescue);\n"),
    # fix4: the sleep watch's window
    "ping-ignores-window": ("\tif (core && wdt->sw_hold) {\n\t\tret = -EBUSY;\n", "\tif (0) {\n\t\tret = -EBUSY;\n"),
    "start-ignores-window": ("\tif (core && wdt->sw_hold) {\n\t\tspin_unlock_irqrestore", "\tif (0) {\n\t\tspin_unlock_irqrestore"),
    "stop-ignores-window": ("\tif (READ_ONCE(wdt->rescue) || wdt->pet_deadline_ns || wdt->sw_hold ||\n"
                            "\t    !s3c2410wdt_may_pet(wdt))\n\t\tret = -EBUSY;\n\telse\n\t\t__s3c2410wdt_stop(wdt);",
                            "\tif (READ_ONCE(wdt->rescue) || wdt->pet_deadline_ns ||\n"
                            "\t    !s3c2410wdt_may_pet(wdt))\n\t\tret = -EBUSY;\n\telse\n\t\t__s3c2410wdt_stop(wdt);"),
    "timeout-ignores-window": ("\tif (READ_ONCE(wdt->rescue) || wdt->pet_deadline_ns || wdt->sw_hold ||\n"
                               "\t    !s3c2410wdt_may_pet(wdt))\n\t\tret = -EBUSY;\n\telse\n\t\tret = __s3c2410wdt_apply_heartbeat(",
                               "\tif (READ_ONCE(wdt->rescue) || wdt->pet_deadline_ns ||\n"
                               "\t    !s3c2410wdt_may_pet(wdt))\n\t\tret = -EBUSY;\n\telse\n\t\tret = __s3c2410wdt_apply_heartbeat("),
    "window-no-retime": ("\t\t\twdt->hold_retimed = !__s3c2410wdt_apply_heartbeat(wdt,\n\t\t\t\t\t\t\t&wdt->hold_hb, true);",
                         "\t\t\twdt->hold_retimed = false;"),
    "suspend-ignores-window": ("\t\tt = wdt->hold_hb.timeout;\n", "\t\t;\n"),
    "window-end-no-restore": ("\t\t\twdt->hold_restore = true;\n\t\t\tif (s3c2410wdt_may_pet(wdt))",
                              "\t\t\tif (s3c2410wdt_may_pet(wdt))"),
    "second-on-overwrites": ("\tif (on && !wdt->sw_hold) {\n", "\tif (on) {\n"),
    "pet-outside-window": ("\tif (wdt->sw_hold && !READ_ONCE(wdt->rescue) &&\n\t    (readl(",
                           "\tif (!READ_ONCE(wdt->rescue) &&\n\t    (readl("),
    # fix5
    "window-end-restores-at-once": ("\t\t\tif (s3c2410wdt_may_pet(wdt))\n\t\t\t\twritel(wdt->count, wdt->reg_base + S3C2410_WTCNT);",
                                    "\t\t\tif (s3c2410wdt_may_pet(wdt))\n\t\t\t\t__s3c2410wdt_hold_restore(wdt, true);"),
    "window-end-no-reload": ("\t\t\tif (s3c2410wdt_may_pet(wdt))\n\t\t\t\twritel(wdt->count, wdt->reg_base + S3C2410_WTCNT);",
                             "\t\t\tif (s3c2410wdt_may_pet(wdt))\n\t\t\t\t;"),
    "ping-no-restore": ("\t} else if (!__s3c2410wdt_hold_restore(wdt, true)) {\n", "\t} else {\n"),
    "refused-ping-no-shorten": ("\t\t__s3c2410wdt_hold_restore(wdt, false);\n\t\tret = -ETIME;\n", "\t\tret = -ETIME;\n"),
    "final-stop-no-restore": ("\tif (!__s3c2410wdt_hold_restore(wdt, reload) && reload)\n", "\tif (reload)\n"),
    "restore-retimes-rescue": ("\twdt->hold_restore = false;\n\tif (READ_ONCE(wdt->rescue))\n\t\treturn false;\n",
                               "\twdt->hold_restore = false;\n"),
    "second-window-overwrites-saved": ("\t\t\tif (!wdt->hold_restore) {\n", "\t\t\tif (1) {\n"),
    "apply-keeps-restore": ("\t/* fix5: a timing set now replaces one still due after the window */\n\twdt->hold_restore = false;\n", ""),
    "keep-armed-resume-hold-timeout": ("\twdt->resume_timeout = wdt->hold_restore ? wdt->hold_saved.timeout :\n",
                                       "\twdt->resume_timeout = 0 ? wdt->hold_saved.timeout :\n"),
    "plan-ignored": ("\tkeep = wdt->keep_armed_plan && wdt->plan_s2idle &&\n", "\tkeep = wdt->keep_armed_plan &&\n"),
    "plan-hook-noop": ("\twdt->plan_s2idle = running;\n", "\t(void)running;\n"),
    "plan-not-in-suspend": ("\t     s3c2410wdt_plan_keeps_armed(wdt)) &&\n", "\t     0) &&\n"),
    "pet-no-reload": ("\t\twritel(wdt->count, wdt->reg_base + S3C2410_WTCNT);\n\t\tret = 0;\n", "\t\tret = 0;\n"),
}


def run(drv, hdr, tmp, tag, core):
    body = extract(drv, hdr, core)
    src = HARNESS.split("@@BODY@@")[0] + PRE_BODY + body + TESTS
    c = os.path.join(tmp, "wr-%s.c" % tag)
    open(c, "w").write(src)
    exe = os.path.join(tmp, "wr-%s" % tag)
    r = subprocess.run(["gcc", "-O1", "-g", "-std=gnu11", "-Wall", "-Wno-unused-function",
                        "-Wno-unused-variable", "-Wno-unused-but-set-variable", "-o", exe, c],
                       capture_output=True, text=True)
    if r.returncode:
        return False, "compile failed:\n" + r.stderr[-4000:]
    r = subprocess.run([exe], capture_output=True, text=True, timeout=300)
    return r.returncode == 0, r.stdout


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default=".")
    ap.add_argument("--mutants", action="store_true")
    a = ap.parse_args()
    drv = open(os.path.join(a.src, DRV)).read()
    hdr = open(os.path.join(a.src, HDR)).read()
    core = open(os.path.join(a.src, CORE)).read()
    # structure: probe computes the backstop before publishing the instance
    probe = cut_func(drv, "s3c2410wdt_probe")
    i = probe.find("S3C2410_WDT_BACKSTOP_TIMEOUT")
    j = probe.find("smp_store_release(&s3c2410wdt_crownlte, wdt);")
    if i < 0 or j < 0 or i > j or "&wdt->backstop))" not in probe:
        print("crownlte-wdt-rearm-test: probe does not compute the backstop before publishing")
        return 1
    pre = re.sub(r"/\*.*?\*/", "", drv.split("int s3c2410wdt_crownlte_stop_petting_rearm(")[0], flags=re.S)
    if "s3c2410wdt_crownlte_stop_petting_rearm" in pre:
        print("crownlte-wdt-rearm-test: re-arm used before its definition")
        return 1
    with tempfile.TemporaryDirectory() as tmp:
        ok, out = run(drv, hdr, tmp, "real", core)
        print(out, end="")
        if not ok:
            print("crownlte-wdt-rearm-test: FAIL")
            return 1
        if a.mutants:
            caught = 0
            for name, (old, new) in sorted(MUTANTS.items()):
                src = drv + "\n/*HDR*/\n" + hdr
                if src.count(old) != 1:
                    print("MUTANT %s: pattern found %d times (test out of date)" % (name, src.count(old)))
                    return 1
                d2, h2 = (drv.replace(old, new), hdr) if old in drv else (drv, hdr.replace(old, new))
                mok, mout = run(d2, h2, tmp, "m", core)
                if mok:
                    print("MUTANT %s: NOT caught" % name)
                else:
                    caught += 1
                    first = [l for l in mout.splitlines() if l.startswith(("FAIL", "FATAL"))][:1] or \
                        [mout.strip().splitlines()[-1] if mout.strip() else "?"]
                    print("MUTANT %s: caught (%s)" % (name, first[0][:110]))
            print("crownlte-wdt-rearm-test mutants: %d of %d caught" % (caught, len(MUTANTS)))
            if caught != len(MUTANTS):
                return 1
        print("crownlte-wdt-rearm-test: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
