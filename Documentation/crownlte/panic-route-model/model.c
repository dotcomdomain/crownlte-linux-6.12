// SPDX-License-Identifier: GPL-2.0
/*
 * Exhaustive interleaving model of the crownlte trial panic route.
 *
 * Builds the unchanged "route-model" regions of
 * drivers/soc/samsung/exynos9810-diagnostic-restart.c (region.inc, cut out
 * by run.sh: the reset claim with the panic-in-progress check, the
 * ordinary/emergency reset diagnostic_restart_final() and the trial route)
 * against the shims below. Every shared access in the regions
 * (atomic_*, WRITE_ONCE, mutex_*) is a scheduling point unless no other
 * thread of the scenario can touch that object (then it commutes with
 * every other step: the usual independence reduction); the PMU checks read
 * constants, and the ordinary reset's PMU readbacks are scheduling points
 * too (the invariant below is stated relative to them). The panic reset
 * itself (diag_panic_reset(), outside the regions) is a stub that takes
 * the real claim. A stateless depth-first search over ucontext threads runs
 * every interleaving of each scenario once and checks the invariants at
 * every step and at the end. Sequentially consistent at operation granularity:
 * the kernel code's cmpxchg operations are fully ordered and the timeout
 * store precedes FIRING in program order on one CPU, so this is the model
 * the design relies on; weaker orderings are not explored.
 *
 * MODEL_SKIP_UNITS=1 runs the interleaving scenarios only.
 * Exit 0 and last line "MODEL-RESULT: PASS": all scenarios and unit checks
 * passed. Exit MODEL_CHECK_FAILED (3) and last line "MODEL-RESULT: CHECK
 * FAILED": an invariant, vacuity or sequential check failed (the failing
 * interleaving or unit is printed). Anything else (exit 2 for a model
 * error such as a nondeterministic replay, a crash, a signal) is an error
 * of the model, not a check result; run.sh reports it as ERROR.
 */
#define MODEL_CHECK_FAILED 3
#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <ucontext.h>

/* ---- kernel shims ------------------------------------------------------ */
typedef unsigned int u32;
typedef unsigned long long u64;
typedef struct { int counter; } atomic_t;
struct kobject;
struct kobj_attribute;
struct notifier_block;
struct mutex { int owner; };
#define __iomem
#define ATOMIC_INIT(i) { (i) }
#define NOTIFY_DONE 0x0000
#define NOTIFY_STOP 0x8001
#define PANIC_CPU_INVALID (-1)
#define CAP_SYS_ADMIN 21
#define TPR "trial panic reset: "

static void yp(void);
static bool shared_atomic(atomic_t *v);
static bool sh_timeout, sh_mutex;
static void on_route_op(atomic_t *v, int before, int after, bool wrote);
static void on_timeout_write(void);
static void log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int diag_panic_reset(void);
static int cur_cpu(void);
static bool cur_cap(void);

static atomic_t panic_cpu = ATOMIC_INIT(PANIC_CPU_INVALID);
static int panic_timeout = 30;
static u64 diag_panic_token = 0x0123456789abcdefULL;
static char pmu_dummy;
static void *diag_pmu = &pmu_dummy;
static struct mutex system_transition_mutex = { -1 };
static int cur;			/* running thread id */
static bool pmu_blocked, pmu_inform_bad;

#define pr_emerg(...) log_line(__VA_ARGS__)
#define raw_smp_processor_id() cur_cpu()
#define capable(c) cur_cap()
#define WRITE_ONCE(x, v) do { if (sh_timeout) yp(); (x) = (v); on_timeout_write(); } while (0)
#define YP(v) do { if (shared_atomic(v)) yp(); } while (0)

static void on_panic_cpu_read(atomic_t *v);
static int atomic_read(atomic_t *v) { YP(v); on_panic_cpu_read(v); return v->counter; }
static int atomic_read_acquire(atomic_t *v) { YP(v); on_panic_cpu_read(v); return v->counter; }
static void atomic_set_release(atomic_t *v, int i)
{
	int o;

	YP(v);
	o = v->counter;
	v->counter = i;
	on_route_op(v, o, i, true);
}
static int atomic_xchg(atomic_t *v, int i)
{
	int o;

	YP(v);
	o = v->counter;
	v->counter = i;
	on_route_op(v, o, i, true);
	return o;
}
static int atomic_cmpxchg(atomic_t *v, int o, int n)
{
	int c;

	YP(v);
	c = v->counter;
	if (c == o)
		v->counter = n;
	on_route_op(v, c, v->counter, c == o);
	return c;
}
static int mutex_trylock(struct mutex *m);
static void mutex_unlock(struct mutex *m);

/* the claim region */
#define BIT(n) (1UL << (n))
#define NR_CPUS 512
#define BUILD_BUG_ON(c) ((void)sizeof(char[1 - 2 * !!(c)]))
static void on_claim_op(atomic_t *v, int before, int after);
static bool atomic_try_cmpxchg_acquire(atomic_t *v, int *old, int n)
{
	int c;

	YP(v);
	c = v->counter;
	if (c == *old) {
		v->counter = n;
		on_claim_op(v, c, n);
		return true;
	}
	*old = c;
	return false;
}
static int atomic_cmpxchg_release(atomic_t *v, int o, int n)
{
	int c;

	YP(v);
	c = v->counter;
	if (c == o) {
		v->counter = n;
		on_claim_op(v, c, n);
	}
	return c;
}
static void atomic_or(int i, atomic_t *v)
{
	int c;

	YP(v);
	c = v->counter;
	v->counter = c | i;
	on_claim_op(v, c, v->counter);
}

/* the ordinary/emergency reset region */
#define SWRESET 0x400
#define READ_ONCE(x) (x)
#define smp_load_acquire(p) (*(p))
#define writel(v, a) model_writel(v, a)
struct diagnostic_restart {
	void *pmu;
	bool emergency_prepared, prepared, default_requested;
};
struct sys_off_data {
	int mode;
	void *cb_data;
	const char *cmd;
};
static void model_writel(u32 v, void *addr);
static void on_readback(void);
static bool diagnostic_default_cmd(const char *cmd)
{
	return !cmd || !cmd[0];
}
static bool cal_if_is_initialized(void) { return true; }
static bool diagnostic_reasons_valid(struct diagnostic_restart *ctx)
{
	on_readback();		/* INFORM2/INFORM3 */
	return true;
}
static int diagnostic_dfd_prepare(struct diagnostic_restart *ctx)
{
	on_readback();		/* DFD and the reset-disable registers */
	return 0;
}

static bool diag_reset_blocked(void __iomem *pmu, u32 *off, u32 *val, u32 *mask)
{
	(void)pmu;		/* constants: no scheduling point */
	*off = 0x41c; *val = 1; *mask = 3;
	return pmu_blocked;
}
static bool diag_boot_selection_normal(void __iomem *pmu, u32 *i2, u32 *i3)
{
	(void)pmu;
	*i2 = pmu_inform_bad ? 0 : 0x12345678;
	*i3 = 0x12345670;
	return !pmu_inform_bad;
}

#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-function"
#include "region.inc"
#pragma GCC diagnostic warning "-Wunused-parameter"

/* ---- threads and the search -------------------------------------------- */
#define MAXT 6
#define STACK (128 * 1024)
#define MAXD 512
#define MAXLOG 8

/*
 * K_ORDINARY: the guard's witness branch only. K_RESTART: the whole guard
 * on a non-panic CPU, diagnostic_restart_final() included, with IRQs
 * masked (machine_restart()): the panic CPU's stop IPI is never taken, so
 * the thread runs on to its end.
 */
enum kind { K_SETUP, K_STORE, K_PANIC, K_SUSPEND, K_ORDINARY, K_RESTART };
enum outcome { O_NONE, O_RESET, O_HALT, O_SELFSTOP };

struct thr {
	ucontext_t ctx;
	jmp_buf jb;
	char *stack, *stack2;
	enum kind kind;
	int cpu;
	bool cap, started, done;
	const char *buf;		/* store payload */
	ssize_t ret;
	int nlog;
	char log[MAXLOG][160];
	bool in_notifier, nested, can_nest;
	enum outcome outcome;
};

static struct thr T[MAXT];
static int nthr;
static jmp_buf sched_jb;
static int choice[MAXD], nopts[MAXD], depth, dpos;
static long runs, violations_total;
static bool violated;
static char why[512];
static char trace[MAXD * 4];
static int tpos;

/* run state the invariants use */
static bool cutoff_done;	/* a panic thread's notifier touched the route */
static bool notifier_left_unfired; /* a notifier returned with route != FIRING */
static bool armed_ok, in_suspend;
static int resets;
/*
 * Ordinary reset vs panic election, in a logical clock of the recorded
 * events: elect_clk when a CPU wins the panic election; for the K_RESTART
 * thread claim_clk (claim taken), check_clk (its last panic_cpu read) and
 * rb_clk (its last PMU readback). 0 = not yet.
 */
static long clk, elect_clk, claim_clk, check_clk, rb_clk;
static bool panic_claim_refused;	/* the panic reset found an ordinary claim */
static struct diagnostic_restart restart_ctx;

static void fail(const char *fmt, ...)
{
	va_list ap;

	if (violated)
		return;
	violated = true;
	va_start(ap, fmt);
	vsnprintf(why, sizeof(why), fmt, ap);
	va_end(ap);
}

static void yp(void)
{
	if (!_setjmp(T[cur].jb))
		_longjmp(sched_jb, 1);
}

static int cur_cpu(void) { return T[cur].cpu; }
static bool starts(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }
static bool cur_cap(void) { return T[cur].cap; }

static int mutex_trylock(struct mutex *m)
{
	if (sh_mutex)
		yp();
	if (m->owner >= 0)
		return 0;
	m->owner = cur;
	return 1;
}

static void mutex_unlock(struct mutex *m)
{
	if (sh_mutex)
		yp();
	if (m->owner != cur)
		fail("T%d unlocks a mutex owned by %d", cur, m->owner);
	m->owner = -1;
}

static void log_line(const char *fmt, ...)
{
	struct thr *t = &T[cur];
	va_list ap;

	if (t->nlog >= MAXLOG)
		return;
	va_start(ap, fmt);
	vsnprintf(t->log[t->nlog], sizeof(t->log[0]), fmt, ap);
	va_end(ap);
	t->nlog++;
}

static void on_timeout_write(void)
{
	if (T[cur].kind != K_PANIC)
		fail("panic_timeout written outside a panic");
}

static void on_route_op(atomic_t *v, int before, int after, bool wrote)
{
	struct thr *t = &T[cur];

	if (v != &diag_route)
		return;
	if (t->kind == K_PANIC && t->in_notifier)
		cutoff_done = true;
	if (!wrote || before == after)
		return;
	/* the only legal transitions, each by its owner */
	if (before == RT_NONE && after == RT_STANDBY && t->kind == K_SETUP)
		return;
	if (before == RT_STANDBY && after == RT_ARMED && t->kind == K_STORE) {
		if (cutoff_done)
			fail("STANDBY->ARMED after the notifier's cutoff");
		if (notifier_left_unfired)
			fail("ARMED after a notifier returned without FIRING");
		if (system_transition_mutex.owner != cur)
			fail("ARMED published without holding system_transition_mutex");
		if (in_suspend)
			fail("ARMED published inside a suspend critical section");
		if (pmu_blocked || pmu_inform_bad)
			fail("ARMED although the PMU checks refuse");
		armed_ok = true;
		return;
	}
	if (before == RT_STANDBY && after == RT_OFF && t->kind == K_PANIC && t->in_notifier)
		return;
	if (before == RT_ARMED && after == RT_FIRING && t->kind == K_PANIC && t->in_notifier) {
		if (panic_timeout != 1)
			fail("FIRING published with panic_timeout %d", panic_timeout);
		return;
	}
	fail("illegal route transition %d->%d by T%d (kind %d)", before, after, cur, t->kind);
}

static bool sh_route, sh_consumed, sh_panic_cpu, sh_claim, sh_rb;

static bool shared_atomic(atomic_t *v)
{
	if (v == &diag_route)
		return sh_route;
	if (v == &diag_arm_consumed)
		return sh_consumed;
	if (v == &panic_cpu)
		return sh_panic_cpu;
	if (v == &diag_claim)
		return sh_claim;
	return true;
}

static int claim_role(int c)
{
	return ((unsigned int)c >> 16) & 0x7fff;
}

/* A2: FREE -> HELD(me) -> FREE (put) or HELD(me) | ISSUED, nothing else */
static void on_claim_op(atomic_t *v, int before, int after)
{
	struct thr *t = &T[cur];

	if (v != &diag_claim || before == after)
		return;
	if (before == CLAIM_FREE && (after & 0xffff) == t->cpu + 1 && !(after & CLAIM_ISSUED)) {
		if (t->kind == K_RESTART)
			claim_clk = ++clk;
		return;
	}
	if ((before & 0xffff) == t->cpu + 1 && !(before & CLAIM_ISSUED) &&
	    (after == CLAIM_FREE || after == (int)(before | CLAIM_ISSUED)))
		return;
	fail("illegal claim transition %#x->%#x by T%d (CPU%d)", before, after, cur, t->cpu);
}

static void on_panic_cpu_read(atomic_t *v)
{
	if (v == &panic_cpu && T[cur].kind == K_RESTART)
		check_clk = ++clk;
}

static void on_readback(void)
{
	if (sh_rb)
		yp();
	if (T[cur].kind != K_RESTART)
		fail("ordinary reset readback outside the restart thread");
	rb_clk = ++clk;
}

/*
 * The ordinary SWRESET. Invariant (A2, a panic during an ordinary restart
 * halts): no SWRESET by a non-panic CPU if a panic was elected before the
 * later of its claim, its last PMU readback and its last panic_cpu check.
 * Only a panic elected after all of them (the reset already committed) may
 * meet a SWRESET written.
 */
static void model_writel(u32 val, void *addr)
{
	struct thr *t = &T[cur];
	long ref = claim_clk;

	if (t->kind != K_RESTART || (char *)addr - (char *)restart_ctx.pmu != SWRESET || val != 1) {
		fail("unexpected PMU write %#x at %p by T%d", val, addr, cur);
		return;
	}
	if (rb_clk > ref)
		ref = rb_clk;
	if (check_clk > ref)
		ref = check_clk;
	if (elect_clk && elect_clk < ref)
		fail("SWRESET by non-panic CPU%d although CPU%d's panic was elected before its "
		     "last check (elected at %ld, claim %ld, readback %ld, check %ld)", t->cpu,
		     panic_cpu.counter, elect_clk, claim_clk, rb_clk, check_clk);
	if (diag_claim.counter != (int)(CLAIM(t->cpu, ROLE_RESTART) | CLAIM_ISSUED))
		fail("SWRESET with claim %#x (not this CPU's issued RESTART)", diag_claim.counter);
	resets++;
	t->outcome = O_RESET;
}

/* Stub of the panic reset: the real claim; the PMU checks are not modelled. */
static int diag_panic_reset(void)
{
	int holder;

	if (T[cur].kind != K_PANIC || panic_cpu.counter != T[cur].cpu)
		fail("reset outside the panic CPU");
	if (diag_route.counter != RT_FIRING)
		fail("reset with route %d (not FIRING)", diag_route.counter);
	if (panic_timeout != 1)
		fail("reset with panic_timeout %d", panic_timeout);
	holder = diag_claim_get(ROLE_PANIC);
	if (holder) {
		if (claim_role(holder) != ROLE_RESTART)
			fail("panic reset refused by claim %#x (no ordinary restart's)", holder);
		panic_claim_refused = true;
		return NOTIFY_STOP;		/* refused: claim held; halt */
	}
	diag_claim_issue();
	resets++;
	T[cur].outcome = O_RESET;
	return NOTIFY_STOP;
}

/* -- thread bodies -- */
static void body_setup(void)
{
	atomic_set_release(&diag_route, RT_STANDBY);
}

static void body_store(void)
{
	struct thr *t = &T[cur];

	t->ret = diag_arm_store(NULL, NULL, t->buf, strlen(t->buf));
}

static void body_suspend(void)
{
	if (!mutex_trylock(&system_transition_mutex))
		return;			/* pm_suspend(): -EBUSY */
	in_suspend = true;
	yp();				/* inside the suspend */
	in_suspend = false;
	mutex_unlock(&system_transition_mutex);
}

/* panic() from the election to the guard (panic.c order) */
static void panic_tail(struct thr *t)
{
	int ret;

	t->in_notifier = true;
	diag_panic_notify(NULL, 0, NULL);
	t->in_notifier = false;
	if (diag_route.counter != RT_FIRING)
		notifier_left_unfired = true;
	ret = diag_guard_panic_branch();
	if (ret != NOTIFY_STOP)
		fail("guard took the ordinary branch on the panic CPU");
	if (t->outcome != O_RESET)
		t->outcome = O_HALT;
}

static void body_panic(void)
{
	struct thr *t = &T[cur];
	int old;

	old = atomic_cmpxchg(&panic_cpu, PANIC_CPU_INVALID, t->cpu);
	if (old != PANIC_CPU_INVALID && old != t->cpu) {
		t->outcome = O_SELFSTOP;	/* panic_smp_self_stop() */
		return;
	}
	if (old == PANIC_CPU_INVALID)
		elect_clk = ++clk;		/* same step as the cmpxchg */
	t->can_nest = true;
	panic_tail(t);
}

/* a nested panic() on the same CPU: the outer instance never resumes */
static void body_nested(void)
{
	struct thr *t = &T[cur];
	int old;

	t->can_nest = false;
	t->outcome = O_NONE;
	old = atomic_cmpxchg(&panic_cpu, PANIC_CPU_INVALID, t->cpu);
	if (old != t->cpu)
		fail("nested panic lost the election");
	panic_tail(t);
}

static void body_ordinary(void)
{
	struct thr *t = &T[cur];

	if (diag_guard_panic_branch() != NOTIFY_DONE)
		fail("ordinary restart on a non-panic CPU did not take the ordinary branch");
	if (t->nlog != 1 || !starts(t->log[0], TPR "ordinary restart token "))
		fail("no ordinary-restart witness line");
}

/* machine_restart() on a non-panic CPU: IRQs masked, the stop IPI not taken */
static void body_restart(void)
{
	struct thr *t = &T[cur];
	struct sys_off_data data = { .cb_data = &restart_ctx, .cmd = NULL };

	if (diag_guard_panic_branch() != NOTIFY_DONE)
		fail("ordinary restart on a non-panic CPU did not take the ordinary branch");
	if (diagnostic_restart_final(&data) != NOTIFY_STOP)
		fail("diagnostic_restart_final() did not return NOTIFY_STOP");
	if (t->outcome != O_RESET)
		t->outcome = O_HALT;
}

static void trampoline(int id)
{
	switch (T[id].kind) {
	case K_SETUP: body_setup(); break;
	case K_STORE: body_store(); break;
	case K_PANIC:
		if (T[id].nested)
			body_nested();
		else
			body_panic();
		break;
	case K_SUSPEND: body_suspend(); break;
	case K_ORDINARY: body_ordinary(); break;
	case K_RESTART: body_restart(); break;
	}
	T[id].done = true;
	_longjmp(sched_jb, 1);
}

/*
 * Run thread i until its next scheduling point or its end. A thread starts
 * once through setcontext() (one signal-mask syscall), every other switch
 * is a plain _setjmp/_longjmp.
 */
static void run_thread(int i)
{
	cur = i;
	if (!_setjmp(sched_jb)) {
		if (!T[i].started) {
			T[i].started = true;
			setcontext(&T[i].ctx);
		}
		_longjmp(T[i].jb, 1);
	}
}

/* -- scenario description -- */
struct spec {
	const char *name;
	int n;
	struct { enum kind kind; int cpu; bool cap; const char *buf; } t[MAXT];
	bool setup_done, pmu_blocked, inform_bad, allow_nest;
	/* reachability (non-vacuity): panic reset, panic halt, ordinary
	 * SWRESET, ordinary restart refused for a panic in progress */
	bool want_reset, want_halt, want_rreset, want_rrefuse;
	unsigned int seen;	/* bit 0 reset, 1 halt, 2 rreset, 3 rrefuse */
	long nruns;
};

static void reset_state(struct spec *s)
{
	int i;

	diag_route.counter = s->setup_done ? RT_STANDBY : RT_NONE;
	diag_arm_consumed.counter = 0;
	panic_cpu.counter = PANIC_CPU_INVALID;
	panic_timeout = 30;
	system_transition_mutex.owner = -1;
	pmu_blocked = s->pmu_blocked;
	pmu_inform_bad = s->inform_bad;
	cutoff_done = notifier_left_unfired = armed_ok = in_suspend = false;
	resets = 0;
	violated = false;
	diag_claim.counter = CLAIM_FREE;
	clk = elect_clk = claim_clk = check_clk = rb_clk = 0;
	panic_claim_refused = false;
	restart_ctx.pmu = &pmu_dummy;
	restart_ctx.prepared = restart_ctx.default_requested = true;
	restart_ctx.emergency_prepared = false;
	{
		int ns = 0, np = 0, nsu = 0, no = 0, nr = 0;

		for (i = 0; i < s->n; i++) {
			ns += s->t[i].kind == K_STORE;
			np += s->t[i].kind == K_PANIC;
			nsu += s->t[i].kind == K_SUSPEND;
			no += s->t[i].kind == K_ORDINARY;
			nr += s->t[i].kind == K_RESTART;
		}
		sh_route = true;
		sh_consumed = ns >= 2;
		sh_panic_cpu = np >= 2 || (np && ns + no + nr);
		sh_timeout = np >= 2 || s->allow_nest;	/* nest points */
		sh_mutex = ns + nsu >= 2;
		/* the claim and the ordinary readbacks matter only against a panic */
		sh_claim = sh_rb = np && nr;
		if (nr > 1 || (nr && s->allow_nest)) {
			fprintf(stderr, "%s: one restart thread, no nesting with it\n", s->name);
			exit(2);
		}
	}
	why[0] = 0;
	tpos = 0;
	nthr = s->n;
	for (i = 0; i < nthr; i++) {
		struct thr *t = &T[i];
		char *st = t->stack, *st2 = t->stack2;

		memset(t, 0, sizeof(*t));
		t->stack = st;
		t->stack2 = st2;
		t->kind = s->t[i].kind;
		t->cpu = s->t[i].cpu;
		t->cap = s->t[i].cap;
		t->buf = s->t[i].buf;
		getcontext(&t->ctx);
		t->ctx.uc_stack.ss_sp = t->stack;
		t->ctx.uc_stack.ss_size = STACK;
		t->ctx.uc_link = NULL;
		makecontext(&t->ctx, (void (*)(void))trampoline, 1, i);
	}
}

static int decide(int n)
{
	int c;

	if (dpos >= MAXD) {
		fprintf(stderr, "depth overflow\n");
		exit(2);
	}
	if (dpos < depth) {
		if (nopts[dpos] != n) {
			fprintf(stderr, "nondeterministic replay at %d\n", dpos);
			exit(2);
		}
		c = choice[dpos];
	} else {
		choice[dpos] = 0;
		nopts[dpos] = n;
		depth = dpos + 1;
		c = 0;
	}
	dpos++;
	return c;
}

static bool expect_store_line(struct thr *t, struct spec *s)
{
	char tail[32];
	size_t n, m;

	if (t->ret == -EPERM)
		return t->nlog == 0;
	if (t->nlog != 1)
		return false;
	if (t->ret == (ssize_t)strlen(t->buf))
		return starts(t->log[0], TPR "armed token ");
	snprintf(tail, sizeof(tail), " (%zd)\n", t->ret);
	n = strlen(t->log[0]);
	m = strlen(tail);
	(void)s;
	return starts(t->log[0], TPR "arm refused: ") && n > m &&
	       !strcmp(t->log[0] + n - m, tail);
}

static void final_checks(struct spec *s)
{
	bool panicked = false, halted = false;
	int i;

	for (i = 0; i < nthr; i++) {
		struct thr *t = &T[i];

		if (t->kind == K_STORE && t->done) {
			if (system_transition_mutex.owner == i)
				fail("store T%d returned holding system_transition_mutex", i);
			if (!expect_store_line(t, s))
				fail("store T%d returned %zd with log '%s'", i, t->ret,
				     t->nlog ? t->log[0] : "(none)");
			if (strstr(t->log[0], "panic in progress") &&
			    panic_cpu.counter == PANIC_CPU_INVALID &&
			    (diag_route.counter == RT_NONE || diag_route.counter == RT_STANDBY))
				fail("'panic in progress' with no panic and route %d",
				     diag_route.counter);
		}
		if (t->kind == K_PANIC && t->done) {
			if (t->outcome == O_RESET)
				panicked = true;
			if (t->outcome == O_HALT)
				halted = true;
		}
		if (t->kind == K_RESTART && t->done) {
			bool refused = false;
			int j;

			for (j = 0; j < t->nlog; j++)
				refused |= starts(t->log[j], "Diagnostic restart: panic in progress on CPU");
			if (t->outcome == O_RESET)
				s->seen |= 4;
			if (refused)
				s->seen |= 8;
			if (t->outcome != O_RESET && !elect_clk)
				fail("ordinary restart T%d refused without a panic", i);
			if (t->outcome != O_RESET && (diag_claim.counter & 0xffff) == t->cpu + 1)
				fail("ordinary restart T%d refused but kept the claim %#x", i,
				     diag_claim.counter);
			if (refused && t->outcome == O_RESET)
				fail("ordinary restart T%d logged the refusal and reset", i);
		}
	}
	if (resets > 1)
		fail("%d resets", resets);
	/* an ordinary restart holding the claim makes the panic reset halt (A2) */
	if (armed_ok && cutoff_done && !panicked && !panic_claim_refused)
		fail("route ARMED before the cutoff, but the panic halted");
	if (panicked && !armed_ok)
		fail("reset without a checked arm");
	if (panicked)
		s->seen |= 1;
	if (halted)
		s->seen |= 2;
}

static void one_run(struct spec *s)
{
	int opts[MAXT + 1], kinds[MAXT + 1];
	int i, n, c;

	reset_state(s);
	dpos = 0;
	for (;;) {
		n = 0;
		for (i = 0; i < nthr; i++) {
			if (T[i].done)
				continue;
			opts[n] = i; kinds[n] = 0; n++;
			if (s->allow_nest && T[i].kind == K_PANIC && T[i].can_nest &&
			    !T[i].nested) {
				opts[n] = i; kinds[n] = 1; n++;
			}
		}
		if (!n || violated)
			break;
		c = decide(n);
		cur = opts[c];
		if (kinds[c]) {
			struct thr *t = &T[cur];

			t->nested = true;
			t->in_notifier = false;
			getcontext(&t->ctx);
			t->ctx.uc_stack.ss_sp = t->stack2;
			t->ctx.uc_stack.ss_size = STACK;
			t->ctx.uc_link = NULL;
			t->started = false;
			makecontext(&t->ctx, (void (*)(void))trampoline, 1, cur);
		}
		if (tpos < (int)sizeof(trace) - 8)
			tpos += snprintf(trace + tpos, sizeof(trace) - tpos, "%s%d",
					 kinds[c] ? "N" : "", cur);
		run_thread(cur);
	}
	if (!violated)
		final_checks(s);
}

static int explore(struct spec *s)
{
	long before = runs;

	depth = 0;
	s->seen = 0;
	for (;;) {
		one_run(s);
		runs++;
		if (violated) {
			int i, j;

			printf("VIOLATION in %s: %s\n  schedule: %s\n", s->name, why, trace);
			for (i = 0; i < nthr; i++)
				for (j = 0; j < T[i].nlog; j++)
					printf("  T%d: %s", i, T[i].log[j]);
			violations_total++;
			return 1;
		}
		while (depth > 0 && choice[depth - 1] + 1 >= nopts[depth - 1])
			depth--;
		if (!depth)
			break;
		choice[depth - 1]++;
	}
	s->nruns = runs - before;
	if ((s->want_reset && !(s->seen & 1)) || (s->want_halt && !(s->seen & 2)) ||
	    (s->want_rreset && !(s->seen & 4)) || (s->want_rrefuse && !(s->seen & 8))) {
		printf("VACUOUS %s: outcomes seen %#x\n", s->name, s->seen);
		violations_total++;
		return 1;
	}
	printf("ok  %-48s %8ld interleavings, outcomes%s%s%s%s\n", s->name, s->nruns,
	       s->seen & 1 ? " reset" : "", s->seen & 2 ? " halt" : "",
	       s->seen & 4 ? " ordinary-SWRESET" : "",
	       s->seen & 8 ? " ordinary-refused" : "");
	return 0;
}

/* ---- sequential unit checks of the store (no concurrency) -------------- */
static int unit_fail;

static ssize_t store_once(const char *buf, size_t len, bool cap)
{
	struct thr *t = &T[0];
	ssize_t r = 0;

	/* run on thread 0 with a scheduler that always resumes it */
	memset(t->log, 0, sizeof(t->log));
	t->nlog = 0;
	t->cap = cap;
	t->kind = K_STORE;
	t->buf = buf;
	t->done = false;
	getcontext(&t->ctx);
	t->ctx.uc_stack.ss_sp = t->stack;
	t->ctx.uc_stack.ss_size = STACK;
	t->ctx.uc_link = NULL;
	t->started = false;
	cur = 0;
	nthr = 1;
	(void)len;
	makecontext(&t->ctx, (void (*)(void))trampoline, 1, 0);
	while (!t->done)
		run_thread(0);
	r = t->ret;
	return r;
}

static void unit(const char *name, const char *buf, bool cap, ssize_t want,
		 const char *line)
{
	ssize_t got = store_once(buf, strlen(buf), cap);
	struct thr *t = &T[0];
	bool ok = got == want &&
		  (line ? t->nlog == 1 && strstr(t->log[0], line) != NULL : t->nlog == 0);

	if (ok && want < 0 && line) {
		char tail[32];

		snprintf(tail, sizeof(tail), "(%zd)\n", want);
		ok = strlen(t->log[0]) >= strlen(tail) &&
		     !strcmp(t->log[0] + strlen(t->log[0]) - strlen(tail), tail);
	}
	if (!ok) {
		printf("UNIT FAIL %s: got %zd log '%s'\n", name, got,
		       t->nlog ? t->log[0] : "(none)");
		unit_fail++;
	}
}

static void unit_reset(int route)
{
	sh_route = sh_consumed = sh_panic_cpu = sh_timeout = sh_mutex = false;
	sh_claim = sh_rb = false;
	diag_route.counter = route;
	diag_arm_consumed.counter = 0;
	panic_cpu.counter = PANIC_CPU_INVALID;
	system_transition_mutex.owner = -1;
	pmu_blocked = pmu_inform_bad = false;
	cutoff_done = notifier_left_unfired = in_suspend = false;
	violated = false;
	T[0].cpu = 0;
}

static int run_units(void)
{
	const char *good = "0123456789abcdef";
	int n = 0;

#define U(...) do { unit(__VA_ARGS__); n++; } while (0)
	unit_reset(RT_STANDBY);
	U("eperm", good, false, -EPERM, NULL);
	U("eperm not consumed", good, true, 16, "armed token 0123456789abcdef");
	U("duplicate", good, true, -EALREADY, "arm refused: duplicate");
	unit_reset(RT_STANDBY);
	U("newline ok", "0123456789abcdef\n", true, 17, "armed token");
	unit_reset(RT_STANDBY);
	U("uppercase", "0123456789ABCDEF", true, -EINVAL, "arm refused: malformed");
	U("malformed consumes", good, true, -EALREADY, "arm refused: duplicate");
	unit_reset(RT_STANDBY);
	U("15 chars", "0123456789abcde", true, -EINVAL, "arm refused: malformed");
	unit_reset(RT_STANDBY);
	U("17 chars", "0123456789abcdef0", true, -EINVAL, "arm refused: malformed");
	unit_reset(RT_STANDBY);
	U("two newlines", "0123456789abcdef\n\n", true, -EINVAL, "arm refused: malformed");
	unit_reset(RT_STANDBY);
	U("space", "0123456789abcde ", true, -EINVAL, "arm refused: malformed");
	unit_reset(RT_STANDBY);
	U("cr", "0123456789abcdef\r", true, -EINVAL, "arm refused: malformed");
	unit_reset(RT_NONE);
	U("not set up", good, true, -ENODEV, "arm refused: not set up");
	unit_reset(RT_STANDBY);
	U("wrong token", "0123456789abcdee", true, -EACCES, "arm refused: wrong token");
	unit_reset(RT_STANDBY);
	system_transition_mutex.owner = 5;
	U("suspend in progress", good, true, -EBUSY, "arm refused: suspend in progress");
	if (system_transition_mutex.owner != 5) {
		printf("UNIT FAIL busy mutex changed\n");
		unit_fail++;
	}
	unit_reset(RT_STANDBY);
	pmu_blocked = true;
	U("reset-disable", good, true, -EIO,
	  "arm refused: reset-disable set (PMU 0x41c = 0x1 mask 0x3)");
	unit_reset(RT_STANDBY);
	pmu_inform_bad = true;
	U("boot selection", good, true, -EIO, "arm refused: boot selection 0/0x12345670");
	unit_reset(RT_STANDBY);
	panic_cpu.counter = 3;
	U("panic elected", good, true, -EBUSY, "arm refused: panic in progress");
	unit_reset(RT_OFF);
	U("route off", good, true, -EBUSY, "arm refused: panic in progress");
	unit_reset(RT_FIRING);
	U("route firing", good, true, -EBUSY, "arm refused: panic in progress");
	if (system_transition_mutex.owner != -1) {
		printf("UNIT FAIL mutex left held\n");
		unit_fail++;
	}
#undef U
	printf("%s unit checks: %d run, %d failed\n", unit_fail ? "FAIL" : "ok ", n, unit_fail);
	return unit_fail;
}

#define G "0123456789abcdef"
static struct spec specs[] = {
	{ "setup | arm | panic (nested)", 3,
	  { { K_SETUP, 0, true, NULL }, { K_STORE, 2, true, G }, { K_PANIC, 1, true, NULL } },
	  false, false, false, true, true, true },
	{ "arm | panic | suspend", 3,
	  { { K_STORE, 2, true, G }, { K_PANIC, 1, true, NULL }, { K_SUSPEND, 3, true, NULL } },
	  true, false, false, false, true, true },
	{ "arm | arm | panic", 3,
	  { { K_STORE, 2, true, G }, { K_STORE, 3, true, G }, { K_PANIC, 1, true, NULL } },
	  true, false, false, false, true, true },
	{ "arm | panic | panic (two CPUs)", 3,
	  { { K_STORE, 2, true, G }, { K_PANIC, 1, true, NULL }, { K_PANIC, 4, true, NULL } },
	  true, false, false, false, true, true },
	{ "arm (reset-disable set) | panic (nested)", 2,
	  { { K_STORE, 2, true, G }, { K_PANIC, 1, true, NULL } },
	  true, true, false, true, false, true },
	{ "arm (INFORM wrong) | panic", 2,
	  { { K_STORE, 2, true, G }, { K_PANIC, 1, true, NULL } },
	  true, false, true, false, false, true },
	{ "arm (wrong token) | panic (nested)", 2,
	  { { K_STORE, 2, true, "0123456789abcdee" }, { K_PANIC, 1, true, NULL } },
	  true, false, false, true, false, true },
	{ "arm | suspend | ordinary restart", 3,
	  { { K_STORE, 2, true, G }, { K_SUSPEND, 3, true, NULL }, { K_ORDINARY, 0, true, NULL } },
	  true, false, false, false, false, false },
	{ "panic before setup | setup | arm", 3,
	  { { K_PANIC, 1, true, NULL }, { K_SETUP, 0, true, NULL }, { K_STORE, 2, true, G } },
	  false, false, false, true, true, true },
	/* the reboot CPU masked IRQs before the unarmed panic's stop IPI */
	{ "ordinary restart (IRQs off) | unarmed panic", 2,
	  { { K_RESTART, 0, true, NULL }, { K_PANIC, 1, true, NULL } },
	  true, false, false, false, false, true, true, true },
	{ "arm | panic | ordinary restart (IRQs off)", 3,
	  { { K_STORE, 2, true, G }, { K_PANIC, 1, true, NULL }, { K_RESTART, 0, true, NULL } },
	  true, false, false, false, true, true, true, true },
};

int main(void)
{
	unsigned int i;
	int bad = 0;

	for (i = 0; i < MAXT; i++) {
		T[i].stack = malloc(STACK);
		T[i].stack2 = malloc(STACK);
	}
	/* MODEL_SKIP_UNITS=1: interleaving scenarios only (run.sh, mutants) */
	if (!getenv("MODEL_SKIP_UNITS"))
		bad |= run_units();
	for (i = 0; i < sizeof(specs) / sizeof(specs[0]); i++)
		bad |= explore(&specs[i]);
	printf("%s: %ld interleavings in %u scenarios, %ld violations\n",
	       bad ? "FAIL" : "PASS", runs, i, violations_total);
	printf("MODEL-RESULT: %s\n", bad ? "CHECK FAILED" : "PASS");
	fflush(stdout);
	return bad ? MODEL_CHECK_FAILED : 0;
}
