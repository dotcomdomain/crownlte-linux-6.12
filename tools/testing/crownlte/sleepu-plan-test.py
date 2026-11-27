#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
int16 unattended sleep test: host test of the trial sleep plan
(samsung,trial-sleep-plan) on the real code: e9810_plan_verdict() from the
e9810-sleep-pure block of include/soc/samsung/exynos9810-sleep.h and the step
machine of drivers/soc/samsung/exynos9810-sleep.c (e9s_plan_force_s2idle,
e9s_plan_summary, e9s_plan_prepare, e9s_plan_post, e9s_plan_parse,
e9s_trial_start), against stubs for the platform counters, the clocks, the
alarm and the wake IRQ.

Verdict cases: a CPU not back after the cycle (FAIL whatever else, deep-b
fix2), every RETRY reason (no platform cycle, merged cycles, wrong
mode, each deep outcome, woken before the alarm), FAIL (the alarm did not
end the sleep), every INCONCLUSIVE reason (suspended time short, wake IRQ not
the PMIC, deep without an armed watchdog or with a sleep not longer than its
timeout), the thresholds at their edges, PASS for s2idle and deep.
Step machine: the planned run (s2idle forced only during its step, the
alarm armed at PREPARE for the step's time and cancelled at POST, one
evidence line per attempt, the summary once done and again at every later
PREPARE), cycles without a platform outcome not counted as attempts, three
attempts then INCONCLUSIVE with the last reason, a FAIL or INCONCLUSIVE ends
the step at once, the final verdict (any FAIL: FAIL; else any non-PASS:
INCONCLUSIVE), the DT parse (no plan, odd count, more than four steps, a
mode other than 0/1, seconds outside 10..600); fix5: the CL0 watchdog told
before every cycle whether the plan runs (s2idle kept armed only then) and
told "not running" when it is done; deepret-a: the AP RTC mapped once with
a running plan, never without a plan or a PM notifier.
Mutants (each must FAIL): see MUTANTS.
Usage: sleepu-plan-test.py [--src TREE] [--mutants]
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

HDR = "include/soc/samsung/exynos9810-sleep.h"
DRV = "drivers/soc/samsung/exynos9810-sleep.c"
FUNCS = ("e9s_gap_ns", "e9s_plan_fired", "e9s_plan_running", "e9s_plan_force_s2idle", "e9s_plan_summary", "e9s_plan_prepare",
         "e9s_plan_post", "e9s_plan_pm", "e9s_plan_parse", "e9s_trial_start")


def cut_func(text, name):
    m = re.search(r"^static [^\n;]*\b%s\([^;\n]*\)\n" % name, text, re.M)
    if not m:
        sys.exit("sleepu-plan-test: %s not found" % name)
    i = text.index("{", m.end())
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[m.start():j + 1] + "\n"
    sys.exit("sleepu-plan-test: unbalanced %s" % name)


def extract(hdr, drv):
    a = hdr.index("/* e9810-sleep-pure-begin */")
    b = hdr.index("/* e9810-sleep-pure-end */")
    pure = hdr[a:b]
    m = re.search(r"^static struct e9s_plan \{.*?^\} e9s_plan;\n", drv, re.M | re.S)
    names = re.search(r"^static const char \* const e9s_plan_res_name\[\] = \{.*?^\};\n", drv, re.M | re.S)
    nb = re.search(r"^static struct notifier_block e9s_plan_nb = \{.*?^\};\n", drv, re.M | re.S)
    defs = re.search(r"^#define E9S_PLAN_MAX[^\n]*\n#define E9S_PLAN_ATTEMPTS[^\n]*\n", drv, re.M)
    if not (m and names and nb and defs):
        sys.exit("sleepu-plan-test: plan definitions not found")
    body = "".join(cut_func(drv, f) for f in FUNCS)
    return pure, defs.group(0), m.group(0) + names.group(0), nb.group(0), body


HARNESS = r"""
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t u32;
typedef int64_t s64;
typedef int64_t ktime_t;
#define NSEC_PER_MSEC 1000000LL
#define WRITE_ONCE(x, v) ((x) = (v))
#define READ_ONCE(x) (x)
#define NOTIFY_DONE 0
#define PM_SUSPEND_PREPARE 3
#define PM_POST_SUSPEND 4
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
%(pure)s
%(defs)s
/* the driver state the plan uses */
struct e9s_cycle { bool deep, wdt_armed; unsigned int wdt_timeout; };
static struct {
	int arb_lock, deep_default, trial_usb_host_ok;
	unsigned int plan_n;
	u32 plan_mode[E9S_PLAN_MAX], plan_s[E9S_PLAN_MAX];
	u32 cnt_s2idle, cnt_slept, cnt_early, cnt_aborted, cnt_refused, cnt_thaw_fault;
	struct e9s_cycle last;
} e9s;
static int locked;
#define mutex_lock(l) (locked++)
#define mutex_unlock(l) (locked--)
/* log */
static char logbuf[65536];
static void tlog(const char *fmt, ...)
{
	va_list ap; size_t n = strlen(logbuf);
	va_start(ap, fmt);
	if (n < sizeof(logbuf) - 1) vsnprintf(logbuf + n, sizeof(logbuf) - n, fmt, ap);
	va_end(ap);
}
#define pr_info(...) tlog(__VA_ARGS__)
#define dev_warn(d, ...) tlog(__VA_ARGS__)
#define pr_warn(...) tlog(__VA_ARGS__)
#define dev_err(d, ...) tlog(__VA_ARGS__)
static int scnprintf(char *b, size_t n, const char *fmt, ...)
{
	va_list ap; int r;
	if (!n) return 0;
	va_start(ap, fmt); r = vsnprintf(b, n, fmt, ap); va_end(ap);
	return r < 0 ? 0 : ((size_t)r >= n ? (int)n - 1 : r);
}
static size_t strscpy(char *d, const char *s, size_t n) { snprintf(d, n, "%%s", s); return strlen(d); }
/* clocks: boottime and monotonic in ns; the gap grows while "suspended" */
static s64 t_boot, t_mono;
static s64 ktime_get_boottime_ns(void) { return t_boot; }
static s64 ktime_get_ns(void) { return t_mono; }
static ktime_t ns_to_ktime(s64 ns) { return ns; }
static s64 div_s64(s64 a, s64 b) { return a / b; }
/* the alarm */
struct alarm { int dummy; };
enum alarmtimer_restart { ALARMTIMER_NORESTART };
enum { ALARM_BOOTTIME };
static int alarm_armed, alarm_starts, alarm_cancels, alarm_inits;
static s64 alarm_at;
static void alarm_init(struct alarm *a, int t, void *fn) { (void)a; (void)t; (void)fn; alarm_inits++; }
static void alarm_start(struct alarm *a, ktime_t at) { (void)a; alarm_armed = 1; alarm_at = at; alarm_starts++; }
static int alarm_try_to_cancel(struct alarm *a) { (void)a; alarm_armed = 0; alarm_cancels++; return 0; }
static void *alarmtimer_get_rtcdev(void) { return (void *)1; }
/* fix5: the CL0 watchdog hook (s2idle kept armed while the plan runs) */
static int wdt_plan = -1, wdt_plan_calls;
static int s3c2410wdt_crownlte_plan_s2idle(bool running) { wdt_plan = running; wdt_plan_calls++; return 0; }
/* wake IRQ */
static unsigned int wake_irq;
static const char *wake_name = "s2mps18-irq";
static unsigned int pm_wakeup_irq(void) { return wake_irq; }
static void e9s_irq_name(unsigned int irq, char *buf, size_t len) { strscpy(buf, irq ? wake_name : "none", len); }
/* notifier */
struct notifier_block { int (*notifier_call)(struct notifier_block *, unsigned long, void *); };
static int pm_nb_fail, pm_nb_regs;
static int register_pm_notifier(struct notifier_block *nb) { (void)nb; pm_nb_regs++; return pm_nb_fail; }
/* DT */
struct device_node { int has_plan, n, usb; u32 v[16]; };
struct device { int d; };
/* deepret-a (sleep-1.md 26.8): the AP RTC mapping, only with a plan */
static int aprtc_maps;
static void e9s_trial_aprtc_map(struct device *dev) { (void)dev; aprtc_maps++; }
static int of_property_read_bool(struct device_node *np, const char *p) { (void)p; return np->usb; }
static int of_property_count_u32_elems(struct device_node *np, const char *p) { (void)p; return np->has_plan ? np->n : -EINVAL; }
static int of_property_read_u32_array(struct device_node *np, const char *p, u32 *v, int n)
{ (void)p; for (int i = 0; i < n; i++) v[i] = np->v[i]; return 0; }
%(state)s
static struct notifier_block e9s_plan_nb;
%(body)s
%(nb)s
static int fails, checks;
static const char *cname;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %%s: ", cname); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- the verdict ---- */
static struct e9810_plan_obs good(int mode)
{
	struct e9810_plan_obs o = { .mode = mode, .plan_ms = mode ? 120000 : 45000,
		.suspended_ms = mode ? 119500 : 44700, .wake_offset_ms = 800, .wake_irq_pmic = 1,
		.wdt_armed = 1, .wdt_timeout_s = 60 };
	if (mode) o.d_slept = 1; else o.d_s2idle = 1;
	return o;
}
static void vcase(const char *name, struct e9810_plan_obs o, enum e9810_plan_result want, const char *why)
{
	const char *w = "?";
	enum e9810_plan_result r = e9810_plan_verdict(&o, &w);
	cname = name;
	CHECK(r == want && !strcmp(w, why), "got %%d '%%s', want %%d '%%s'", r, w, want, why);
}
static void verdicts(void)
{
	struct e9810_plan_obs o;
	vcase("s2idle pass", good(0), E9810_PLAN_PASS, "");
	vcase("deep pass", good(1), E9810_PLAN_PASS, "");
	o = good(0); o.d_s2idle = 0; vcase("no cycle", o, E9810_PLAN_RETRY, "no-platform-cycle");
	o = good(0); o.d_slept = 1; vcase("merged", o, E9810_PLAN_RETRY, "merged-cycles");
	o = good(1); o.d_s2idle = 1; vcase("merged deep", o, E9810_PLAN_RETRY, "merged-cycles");
	o = good(0); o.d_s2idle = 0; o.d_slept = 1; vcase("s2idle step slept deep", o, E9810_PLAN_RETRY, "not-s2idle");
	o = good(1); o.d_slept = 0; o.d_s2idle = 1; vcase("demoted", o, E9810_PLAN_RETRY, "deep-demoted-to-s2idle");
	o = good(1); o.d_slept = 0; o.d_refused = 1; vcase("refused", o, E9810_PLAN_RETRY, "deep-refused");
	o = good(1); o.d_slept = 0; o.d_early = 1; vcase("early", o, E9810_PLAN_RETRY, "deep-early-return");
	o = good(1); o.d_slept = 0; o.d_aborted = 1; vcase("aborted", o, E9810_PLAN_RETRY, "deep-aborted");
	o = good(1); o.d_slept = 0; o.d_thaw_fault = 1; vcase("thaw fault deep", o, E9810_PLAN_FAIL, "cpu-not-back");
	o = good(0); o.d_s2idle = 0; o.d_thaw_fault = 1; vcase("thaw fault s2idle step", o, E9810_PLAN_FAIL, "cpu-not-back");
	o = good(1); o.d_thaw_fault = 1; vcase("thaw fault merged", o, E9810_PLAN_FAIL, "cpu-not-back");
	o = good(1); o.d_slept = 0; o.d_thaw_fault = 1; o.wake_offset_ms = -50000; vcase("thaw fault before the alarm", o, E9810_PLAN_FAIL, "cpu-not-back");
	o = good(1); o.wake_offset_ms = -2001; vcase("woken early", o, E9810_PLAN_RETRY, "woken-before-the-alarm");
	o = good(1); o.wake_offset_ms = -2000; vcase("early edge", o, E9810_PLAN_PASS, "");
	o = good(0); o.wake_offset_ms = 10001; vcase("late", o, E9810_PLAN_FAIL, "alarm-did-not-wake");
	o = good(0); o.wake_offset_ms = 10000; vcase("late edge", o, E9810_PLAN_PASS, "");
	o = good(1); o.wake_offset_ms = 200000; vcase("deep late", o, E9810_PLAN_FAIL, "alarm-did-not-wake");
	o = good(0); o.suspended_ms = 39999; vcase("short", o, E9810_PLAN_INCONCLUSIVE, "suspended-time-short");
	o = good(0); o.suspended_ms = 40000; vcase("short edge", o, E9810_PLAN_PASS, "");
	o = good(0); o.suspended_ms = 0; vcase("s2idle no timekeeping suspend", o, E9810_PLAN_INCONCLUSIVE, "suspended-time-short");
	o = good(0); o.wake_irq_pmic = 0; vcase("irq s2idle", o, E9810_PLAN_INCONCLUSIVE, "wake-irq-not-s2mps18");
	o = good(1); o.wake_irq_pmic = 0; vcase("irq deep", o, E9810_PLAN_INCONCLUSIVE, "wake-irq-not-s2mps18");
	o = good(1); o.wdt_armed = 0; vcase("wdt not armed", o, E9810_PLAN_INCONCLUSIVE, "watchdog-not-tested");
	o = good(1); o.wdt_timeout_s = 120; vcase("wdt longer than the sleep", o, E9810_PLAN_INCONCLUSIVE, "watchdog-not-tested");
	o = good(1); o.suspended_ms = 60000; o.plan_ms = 62000; vcase("wdt equal", o, E9810_PLAN_INCONCLUSIVE, "watchdog-not-tested");
	o = good(1); o.suspended_ms = 60001; o.plan_ms = 62000; vcase("wdt just beyond", o, E9810_PLAN_PASS, "");
	o = good(0); o.wdt_armed = 0; vcase("s2idle ignores wdt", o, E9810_PLAN_PASS, "");
}

/* ---- the step machine ---- */
static void reset(void)
{
	memset(&e9s, 0, sizeof(e9s));
	memset(&e9s_plan, 0, sizeof(e9s_plan));
	e9s.deep_default = 1;
	e9s.plan_n = 2;
	e9s.plan_mode[0] = 0; e9s.plan_s[0] = 45;
	e9s.plan_mode[1] = 1; e9s.plan_s[1] = 120;
	logbuf[0] = 0; t_boot = 200000LL * NSEC_PER_MSEC; t_mono = 200000LL * NSEC_PER_MSEC;
	alarm_armed = alarm_starts = alarm_cancels = alarm_inits = 0; locked = 0;
	wdt_plan = -1; wdt_plan_calls = 0;
	wake_irq = 77; wake_name = "s2mps18-irq"; pm_nb_fail = 0; pm_nb_regs = 0;
	struct device d; e9s_trial_start(&d);
}
enum { K_S2IDLE, K_SLEPT, K_EARLY, K_ABORTED, K_REFUSED, K_NONE, K_MERGED, K_THAW };
/* one suspend: PREPARE, the platform outcome, sleep for @sleep_ms (timekeeping suspended), back @extra_ms later */
static void cycle(int kind, s64 sleep_ms, s64 extra_ms, int wdt)
{
	int running = e9s_plan.active && !e9s_plan.done, calls = wdt_plan_calls;

	e9s_plan_pm(&e9s_plan_nb, PM_SUSPEND_PREPARE, NULL);
	CHECK(wdt_plan == running && wdt_plan_calls == calls + 1, "CL0 told %%d (%%d calls), want %%d before the cycle",
	      wdt_plan, wdt_plan_calls - calls, running);
	CHECK(!e9s_plan.done ? alarm_armed : 1, "alarm not armed at PREPARE");
	if (!e9s_plan.done && alarm_armed)
		CHECK(alarm_at == t_boot + (s64)e9s.plan_s[e9s_plan.step] * 1000 * NSEC_PER_MSEC,
		      "alarm at %%lld, want now + %%u s", (long long)alarm_at, e9s.plan_s[e9s_plan.step]);
	switch (kind) {
	case K_S2IDLE: e9s.cnt_s2idle++; e9s.last.deep = false; break;
	case K_SLEPT: e9s.cnt_slept++; e9s.last.deep = true; e9s.last.wdt_armed = wdt; e9s.last.wdt_timeout = 60; break;
	case K_EARLY: e9s.cnt_early++; e9s.last.deep = true; break;
	case K_ABORTED: e9s.cnt_aborted++; e9s.last.deep = true; break;
	case K_REFUSED: e9s.cnt_refused++; e9s.last.deep = true; break;
	case K_MERGED: e9s.cnt_s2idle++; e9s.cnt_slept++; break;
	case K_THAW: e9s.cnt_thaw_fault++; e9s.last.deep = true; break;
	default: break;
	}
	t_boot += (sleep_ms + extra_ms) * NSEC_PER_MSEC;
	t_mono += extra_ms * NSEC_PER_MSEC;
	e9s_plan_pm(&e9s_plan_nb, PM_POST_SUSPEND, NULL);
	CHECK(!alarm_armed, "alarm left armed after POST");
	CHECK(locked == 0, "lock left held");
}
static int count(const char *s)
{
	int n = 0; const char *p = logbuf;
	while ((p = strstr(p, s))) { n++; p++; }
	return n;
}
static void machine(void)
{
	cname = "planned run"; reset();
	CHECK(e9s_plan.active && pm_nb_regs == 1 && alarm_inits == 1, "plan not started");
	CHECK(e9s_plan_force_s2idle(), "step 1 not forced s2idle");
	cycle(K_S2IDLE, 45000, 600, 0);
	CHECK(e9s_plan.step == 1 && e9s_plan.res[0] == E9810_PLAN_PASS, "step 1: step %%u res %%d", e9s_plan.step, e9s_plan.res[0]);
	CHECK(!e9s_plan_force_s2idle(), "deep step forced s2idle");
	cycle(K_SLEPT, 120000, 900, 1);
	CHECK(e9s_plan.done && e9s_plan.res[1] == E9810_PLAN_PASS, "step 2 res %%d", e9s_plan.res[1]);
	CHECK(wdt_plan == 0, "CL0 not told the plan is done");
	CHECK(count("attempt") == 2, "%%d attempt lines", count("attempt"));
	CHECK(count("trial plan: done: verdict=PASS: step1 s2idle 45s PASS, step2 deep 120s PASS") == 1, "summary: %%s", logbuf);
	CHECK(!e9s_plan_force_s2idle(), "forced after done");
	wdt_plan = -1;
	e9s_plan_pm(&e9s_plan_nb, PM_SUSPEND_PREPARE, NULL);
	CHECK(!alarm_armed && count("verdict=PASS") == 2, "summary not repeated or alarm armed after done");
	CHECK(wdt_plan == 0, "CL0 told %%d after the plan", wdt_plan);
	e9s_plan_pm(&e9s_plan_nb, PM_POST_SUSPEND, NULL);
	CHECK(count("attempt") == 2, "post after done logged an attempt");

	cname = "no-cycle not an attempt"; reset();
	for (int i = 0; i < 5; i++) cycle(K_NONE, 0, 10, 0);
	CHECK(e9s_plan.step == 0 && e9s_plan.attempt == 0 && e9s_plan.nocycle == 5 && count("attempt") == 0,
	      "step %%u attempt %%u nocycle %%u", e9s_plan.step, e9s_plan.attempt, e9s_plan.nocycle);
	cycle(K_S2IDLE, 45000, 500, 0);
	CHECK(e9s_plan.step == 1, "step not advanced");

	cname = "deep retries then inconclusive"; reset();
	cycle(K_S2IDLE, 45000, 500, 0);
	cycle(K_S2IDLE, 120000, 500, 0);	/* demoted */
	CHECK(e9s_plan.step == 1 && e9s_plan.attempt == 1, "after 1 retry: step %%u attempt %%u", e9s_plan.step, e9s_plan.attempt);
	cycle(K_REFUSED, 0, 100, 0);
	CHECK(e9s_plan.step == 1 && e9s_plan.attempt == 2, "after 2 retries");
	cycle(K_EARLY, 0, 100, 0);
	CHECK(e9s_plan.done && e9s_plan.res[1] == E9810_PLAN_INCONCLUSIVE && !strcmp(e9s_plan.why[1], "deep-early-return"),
	      "res %%d why %%s", e9s_plan.res[1], e9s_plan.why[1]);
	CHECK(count("verdict=INCONCLUSIVE") == 1, "summary: %%s", logbuf);

	cname = "retry then pass"; reset();
	cycle(K_S2IDLE, 20000, 300, 0);	/* woken early by another source */
	CHECK(e9s_plan.step == 0 && e9s_plan.attempt == 1, "early wake not retried");
	cycle(K_S2IDLE, 45000, 300, 0);
	CHECK(e9s_plan.step == 1 && e9s_plan.res[0] == E9810_PLAN_PASS, "retry did not pass");

	cname = "fail ends the step"; reset();
	cycle(K_S2IDLE, 70000, 500, 0);	/* 25 s past the alarm */
	CHECK(e9s_plan.step == 1 && e9s_plan.res[0] == E9810_PLAN_FAIL, "res %%d", e9s_plan.res[0]);
	cycle(K_SLEPT, 120000, 500, 1);
	CHECK(e9s_plan.done && count("verdict=FAIL") == 1, "summary: %%s", logbuf);

	cname = "inconclusive ends the step"; reset();
	wake_name = "gpio-keys";
	cycle(K_S2IDLE, 45000, 500, 0);
	CHECK(e9s_plan.step == 1 && e9s_plan.res[0] == E9810_PLAN_INCONCLUSIVE, "res %%d", e9s_plan.res[0]);
	wake_name = "s2mps18-irq";
	cycle(K_SLEPT, 120000, 500, 0);	/* watchdog not armed */
	CHECK(e9s_plan.done && e9s_plan.res[1] == E9810_PLAN_INCONCLUSIVE && count("verdict=INCONCLUSIVE") == 1, "summary: %%s", logbuf);

	cname = "fail beats inconclusive"; reset();
	cycle(K_S2IDLE, 45000, 500, 0);
	wake_irq = 0;
	cycle(K_SLEPT, 120000, 500, 1);	/* inconclusive: no wake irq */
	CHECK(count("verdict=INCONCLUSIVE") == 1, "summary: %%s", logbuf);
	reset(); wake_irq = 77;
	cycle(K_S2IDLE, 45000, 500, 0); wake_irq = 0; cycle(K_SLEPT, 300000, 500, 1);
	CHECK(count("verdict=FAIL") == 1, "late deep not FAIL: %%s", logbuf);

	cname = "thaw fault fails the step"; reset();
	cycle(K_S2IDLE, 45000, 500, 0);
	cycle(K_THAW, 120000, 500, 1);
	CHECK(e9s_plan.done && e9s_plan.res[1] == E9810_PLAN_FAIL && !strcmp(e9s_plan.why[1], "cpu-not-back"), "res %%d why %%s", e9s_plan.res[1], e9s_plan.why[1]);
	CHECK(count("thaw-fault+1") == 1 && count("verdict=FAIL") == 1, "log: %%s", logbuf);

	cname = "merged cycle retried"; reset();
	cycle(K_MERGED, 45000, 500, 0);
	CHECK(e9s_plan.step == 0 && e9s_plan.attempt == 1, "merged not retried");

	cname = "plan maps the AP RTC once"; aprtc_maps = 0; reset();
	CHECK(aprtc_maps == 1 && e9s_plan.active, "AP RTC mapped %%d times", aprtc_maps);
	cname = "no plan"; memset(&e9s, 0, sizeof(e9s)); memset(&e9s_plan, 0, sizeof(e9s_plan)); logbuf[0] = 0; pm_nb_regs = 0; aprtc_maps = 0;
	{ struct device d; e9s_trial_start(&d); }
	CHECK(!e9s_plan.active && pm_nb_regs == 0 && !e9s_plan_force_s2idle(), "plan active without a DT plan");
	CHECK(aprtc_maps == 0, "AP RTC mapped without a DT plan");
	cname = "notifier fails"; reset(); /* registers */
	memset(&e9s_plan, 0, sizeof(e9s_plan)); pm_nb_fail = -12; aprtc_maps = 0;
	{ struct device d; e9s_trial_start(&d); }
	CHECK(!e9s_plan.active && !e9s_plan_force_s2idle(), "active without a notifier");
	CHECK(aprtc_maps == 0, "AP RTC mapped without a running plan");

	/* parse */
	{
		struct device d; struct device_node np;
		struct { const char *n; int has, cnt; u32 v[10]; int want, steps; } P[] = {
			{ "absent", 0, 0, { 0 }, 0, 0 },
			{ "ok", 1, 4, { 0, 45, 1, 120 }, 0, 2 },
			{ "four", 1, 8, { 0, 10, 1, 600, 0, 30, 1, 90 }, 0, 4 },
			{ "odd", 1, 3, { 0, 45, 1 }, -EINVAL, 0 },
			{ "five", 1, 10, { 0, 45, 1, 120, 0, 45, 1, 120, 0, 45 }, -EINVAL, 0 },
			{ "mode2", 1, 2, { 2, 45 }, -EINVAL, 0 },
			{ "short", 1, 2, { 0, 9 }, -EINVAL, 0 },
			{ "long", 1, 2, { 1, 601 }, -EINVAL, 0 },
			{ "zero", 1, 0, { 0 }, -EINVAL, 0 },
		};
		for (unsigned int i = 0; i < ARRAY_SIZE(P); i++) {
			memset(&e9s, 0, sizeof(e9s)); memset(&np, 0, sizeof(np));
			np.has_plan = P[i].has; np.n = P[i].cnt; memcpy(np.v, P[i].v, sizeof(P[i].v));
			int r = e9s_plan_parse(&d, &np);
			cname = P[i].n;
			CHECK(r == P[i].want && (r || e9s.plan_n == (unsigned int)P[i].steps), "parse %%d steps %%u", r, e9s.plan_n);
		}
		memset(&e9s, 0, sizeof(e9s)); memset(&np, 0, sizeof(np)); np.usb = 1;
		e9s_plan_parse(&d, &np);
		cname = "usb flag"; CHECK(e9s.trial_usb_host_ok, "usb flag not parsed");
	}
}

int main(void)
{
	verdicts();
	machine();
	printf("sleepu-plan-test: %%d checks, %%d failures\n", checks, fails);
	return fails != 0;
}
"""

MUTANTS = {
    # header (verdict)
    "h-early-ignored": ("H", "\tif (o->wake_offset_ms < -(long long)E9810_PLAN_EARLY_MS) {", "\tif (0) {"),
    "h-late-ignored": ("H", "\tif (o->wake_offset_ms > E9810_PLAN_LATE_MS) {", "\tif (0) {"),
    "h-late-retry": ("H", "\t\t*why = \"alarm-did-not-wake\";\n\t\treturn E9810_PLAN_FAIL;", "\t\t*why = \"alarm-did-not-wake\";\n\t\treturn E9810_PLAN_RETRY;"),
    "h-short-ignored": ("H", "\tif (o->suspended_ms + E9810_PLAN_SHORT_MS < (long long)o->plan_ms) {", "\tif (0) {"),
    "h-irq-ignored": ("H", "\tif (!o->wake_irq_pmic) {", "\tif (0) {"),
    "h-wdt-ignored": ("H", "\tif (o->mode == E9810_PLAN_DEEP &&\n\t    (!o->wdt_armed ||", "\tif (0 &&\n\t    (!o->wdt_armed ||"),
    "h-wdt-timeout-ignored": ("H", "\t     (long long)o->wdt_timeout_s * 1000 >= o->suspended_ms)) {", "\t     0)) {"),
    "h-merged-allowed": ("H", "\tif (o->d_s2idle + deep_out != 1) {", "\tif (0) {"),
    "h-deep-any-outcome": ("H", "\tif (o->mode == E9810_PLAN_DEEP && !o->d_slept) {", "\tif (o->mode == E9810_PLAN_DEEP && !deep_out) {"),
    "h-s2idle-any": ("H", "\tif (o->mode == E9810_PLAN_S2IDLE && !o->d_s2idle) {", "\tif (0) {"),
    "h-thaw-fault-ignored": ("H", "\tif (o->d_thaw_fault) {", "\tif (0) {"),
    "h-thaw-fault-retry": ("H", "\t\t*why = \"cpu-not-back\";\n\t\treturn E9810_PLAN_FAIL;", "\t\t*why = \"cpu-not-back\";\n\t\treturn E9810_PLAN_RETRY;"),
    # driver (step machine)
    "d-nocycle-counts": ("D", "\t\tp->nocycle++;\t\t/* the freeze or a device failed: not an attempt */\n\t\treturn;\n", "\t\tp->nocycle++;\n"),
    "d-no-retry-limit": ("D", "\t} else if (p->attempt >= E9S_PLAN_ATTEMPTS) {", "\t} else if (0) {"),
    "d-retry-advances": ("D", "\tif (r != E9810_PLAN_RETRY) {\n\t\tp->res[p->step] = r;", "\tif (1) {\n\t\tp->res[p->step] = r;"),
    "d-force-every-step": ("D", "\treturn e9s_plan.active && !e9s_plan.done &&\n\t       e9s.plan_mode[e9s_plan.step] == E9810_PLAN_S2IDLE;", "\treturn e9s_plan.active && !e9s_plan.done;"),
    "d-force-after-done": ("D", "\treturn e9s_plan.active && !e9s_plan.done &&", "\treturn e9s_plan.active &&"),
    "d-no-cancel": ("D", "\tp->armed = false;\n\talarm_try_to_cancel(&p->alarm);\n", "\tp->armed = false;\n"),
    "d-alarm-wrong-step": ("D", "\tms = e9s.plan_s[p->step] * 1000;", "\tms = e9s.plan_s[0] * 1000;"),
    "d-summary-pass-inconclusive": ("D", "\t\telse if (p->res[i] != E9810_PLAN_PASS && all != E9810_PLAN_FAIL)\n\t\t\tall = E9810_PLAN_INCONCLUSIVE;\n", ""),
    "d-summary-fail-lost": ("D", "\t\tif (p->res[i] == E9810_PLAN_FAIL)\n\t\t\tall = E9810_PLAN_FAIL;\n\t\telse if", "\t\tif"),
    "d-no-repeat": ("D", "\tif (p->done) {\n\t\te9s_plan_summary(\"done\");\n\t\treturn;\n\t}", "\tif (p->done)\n\t\treturn;"),
    "d-irq-any": ("D", "\to.wake_irq_pmic = irq && !strcmp(name, \"s2mps18-irq\");", "\to.wake_irq_pmic = 1;"),
    "d-wdt-from-s2idle": ("D", "\to.wdt_armed = e9s.last.deep && e9s.last.wdt_armed;", "\to.wdt_armed = 1;"),
    "d-parse-mode": ("D", "\t\tif (v[2 * i] > E9810_PLAN_DEEP || v[2 * i + 1] < 10 || v[2 * i + 1] > 600)", "\t\tif (v[2 * i + 1] < 10 || v[2 * i + 1] > 600)"),
    "d-parse-odd": ("D", "\tif (n <= 0 || n % 2 || n > 2 * E9S_PLAN_MAX ||", "\tif (n <= 0 || n > 2 * E9S_PLAN_MAX ||"),
    # fix5
    "d-wdt-not-told": ("D", "\ts3c2410wdt_crownlte_plan_s2idle(e9s_plan_running());\n", ""),
    "d-wdt-told-always-running": ("D", "\ts3c2410wdt_crownlte_plan_s2idle(e9s_plan_running());\n",
                                  "\ts3c2410wdt_crownlte_plan_s2idle(true);\n"),
    "d-wdt-not-told-done": ("D", "\t\ts3c2410wdt_crownlte_plan_s2idle(false);\n", ""),
    "d-thaw-fault-not-counted": ("D", "\to.d_thaw_fault = e9s.cnt_thaw_fault - p->c_thaw_fault;\n", ""),
    # deepret-a (sleep-1.md 26.8): the AP RTC is mapped only with a running plan
    "d-aprtc-not-mapped": ("D", "\te9s_trial_aprtc_map(dev);\t/* sleep-1.md 26.8 */\n", ""),
    "d-aprtc-mapped-without-plan": ("D", "\tif (!e9s.plan_n)\n\t\treturn;\n",
                                    "\tif (!e9s.plan_n) {\n\t\te9s_trial_aprtc_map(dev);\n\t\treturn;\n\t}\n"),
    "d-aprtc-mapped-without-notifier": ("D", "plan not run\\n\", ret);\n\t\treturn;",
                                        "plan not run\\n\", ret);\n\t\te9s_trial_aprtc_map(dev);\n\t\treturn;"),
}


def run(hdr, drv, tmp, tag):
    pure, defs, state, nb, body = extract(hdr, drv)
    src = HARNESS % dict(pure=pure, defs=defs, state=state, nb=nb, body=body)
    c = os.path.join(tmp, "sp-%s.c" % tag)
    exe = os.path.join(tmp, "sp-%s" % tag)
    open(c, "w").write(src)
    r = subprocess.run(["gcc", "-O1", "-std=gnu11", "-Wall", "-Wno-unused-function", "-Wno-unused-variable",
                        "-Wno-unused-parameter", "-o", exe, c], capture_output=True, text=True)
    if r.returncode:
        return False, "compile failed:\n" + r.stderr[-3000:]
    r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    return r.returncode == 0, r.stdout


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default=".")
    ap.add_argument("--mutants", action="store_true")
    a = ap.parse_args()
    hdr = open(os.path.join(a.src, HDR)).read()
    drv = open(os.path.join(a.src, DRV)).read()
    with tempfile.TemporaryDirectory() as tmp:
        ok, out = run(hdr, drv, tmp, "real")
        print(out, end="")
        if not ok:
            print("sleepu-plan-test: FAIL")
            return 1
        if a.mutants:
            caught = 0
            for name, (where, old, new) in sorted(MUTANTS.items()):
                text = hdr if where == "H" else drv
                if text.count(old) != 1:
                    print("MUTANT %s: pattern found %d times (test out of date)" % (name, text.count(old)))
                    return 1
                h2 = hdr.replace(old, new) if where == "H" else hdr
                d2 = drv.replace(old, new) if where == "D" else drv
                mok, mout = run(h2, d2, tmp, "m")
                if mok:
                    print("MUTANT %s: NOT caught" % name)
                else:
                    caught += 1
                    first = [l for l in mout.splitlines() if l.startswith("FAIL")][:1] or [mout.strip()[-120:]]
                    print("MUTANT %s: caught (%s)" % (name, first[0][:110]))
            print("sleepu-plan-test mutants: %d of %d caught" % (caught, len(MUTANTS)))
            if caught != len(MUTANTS):
                return 1
        print("sleepu-plan-test: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
