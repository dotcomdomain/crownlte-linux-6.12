// SPDX-License-Identifier: GPL-2.0
/*
 * Host harness for drivers/soc/samsung/exynos9810-pd-survey.c (MM0a), compiled
 * in here unchanged. mm0a-survey-test.sh gives it an include directory of empty
 * <linux/...> headers, so the driver sees only what this file defines: the OF
 * lookups, device_node_to_regmap(), regmap_read(), the platform-bus lookup,
 * boottime, delayed work and the reboot notifier. No write, clock, reset,
 * power-domain or SMC call is declared; with -Werror=implicit-function-declaration
 * a call to any of them would not compile.
 *
 * Usage: mm0a-survey-test <scenario>; prints the driver's lines on stdout and the
 * harness checks on stderr; exit 1 if a check fails. Checks, every scenario:
 * only the 32 allowlisted offsets are read, each sample reads each once; reads
 * are counted; every line is at most 900 bytes; every of_node_get has its put.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef int64_t s64;
typedef unsigned long long u64;
typedef s64 ktime_t;
typedef u64 resource_size_t;

#define __init
#define EINVAL		22
#define ENODEV		19
#define ERANGE		34
#define EPROBE_DEFER	517
#define NOTIFY_DONE	0
#define READ_ONCE(x)	(x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define max(a, b)	((a) > (b) ? (a) : (b))
#define IS_ERR_OR_NULL(p) (!(p) || (unsigned long)(p) >= (unsigned long)-4095)
#define PTR_ERR(p)	((long)(p))
#define ERR_PTR(e)	((void *)(long)(e))

static int checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; fprintf(stderr, "harness FAIL: " __VA_ARGS__); \
	fprintf(stderr, "\n"); } } while (0)

/* ---- printk ---------------------------------------------------------- */
static int nlines;
static void emit(const char *fmt, ...)
{
	char buf[2048], f[512];
	const char *p;
	va_list ap;
	int n, k = 0;

	/* %pOF -> %s: struct device_node starts with its path */
	for (p = fmt; *p && k < (int)sizeof(f) - 3; p++) {
		if (!strncmp(p, "%pOF", 4)) {
			f[k++] = '%';
			f[k++] = 's';
			p += 3;
		} else {
			f[k++] = *p;
		}
	}
	f[k] = 0;
	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), f, ap);
	va_end(ap);
	if (n > 0 && buf[n - 1] == '\n')
		buf[--n] = 0;
	CHECK(n <= 900, "line of %d bytes: %.60s", n, buf);
	CHECK(!strncmp(buf, "mmpd-survey: ", 13), "line without prefix: %.60s", buf);
	printf("%s\n", buf);
	nlines++;
}
#define pr_info(fmt, ...) emit(pr_fmt(fmt), ##__VA_ARGS__)
#define pr_warn(fmt, ...) emit(pr_fmt(fmt), ##__VA_ARGS__)
#define pr_err(fmt, ...)  emit(pr_fmt(fmt), ##__VA_ARGS__)

static int vscnprintf(char *buf, size_t size, const char *fmt, va_list args)
{
	int n;

	if (!size)
		return 0;
	n = vsnprintf(buf, size, fmt, args);
	return n < (int)size ? n : (int)size - 1;
}

static void strscpy(char *d, const char *s, size_t n)
{
	snprintf(d, n, "%s", s);
}

/* ---- OF ---------------------------------------------------------------- */
struct device_node {
	char path[64];		/* first: printed by "%s" in place of %pOF */
	int refs;
};
struct resource { resource_size_t start, end; };
static inline resource_size_t resource_size(const struct resource *r) { return r->end - r->start + 1; }

static struct device_node survey_np = { "/pd-survey" };
static struct device_node pmu_np = { "/soc@0/system-controller@14060000" };
static int node_gets, node_puts;

/* scenario knobs */
static bool sc_no_node, sc_disabled, sc_no_phandle, sc_bad_compat, sc_bad_res, sc_clocks, sc_resets, sc_hwlocks;
static bool sc_bad_count;
static int sc_regmap_fail;		/* number of device_node_to_regmap() calls that fail */
static int sc_reboot_after = -1;	/* reboot after this many periodic samples */
static int sc_err_sample = -1;		/* sample with a failed read */
static int sc_toggle;			/* all domains change every sample */
static int sc_cfgmismatch;		/* G2D STATUS on, CONFIG off */
static const char *sc_decon = "present";

static struct device_node *of_find_compatible_node(struct device_node *from, const char *type, const char *c)
{
	CHECK(!from && !type && !strcmp(c, "crownlte,exynos9810-pd-survey"), "find_compatible args");
	if (sc_no_node)
		return NULL;
	node_gets++;
	survey_np.refs++;
	return &survey_np;
}

static bool of_device_is_available(const struct device_node *np) { return !sc_disabled; }

static void of_node_put(struct device_node *np)
{
	if (!np)
		return;
	node_puts++;
	np->refs--;
}

static int of_property_read_u32(const struct device_node *np, const char *name, u32 *v)
{
	CHECK(np == &survey_np, "property %s read from %s", name, np->path);
	if (!strcmp(name, "crownlte,survey-first-ms") || !strcmp(name, "crownlte,survey-period-ms"))
		*v = 15000;
	else if (!strcmp(name, "crownlte,survey-count"))
		*v = sc_bad_count ? 9 : 8;
	else
		return -EINVAL;
	return 0;
}

static struct device_node *of_parse_phandle(const struct device_node *np, const char *name, int i)
{
	CHECK(np == &survey_np && !strcmp(name, "samsung,pmu-syscon") && !i, "parse_phandle args");
	if (sc_no_phandle)
		return NULL;
	node_gets++;
	pmu_np.refs++;
	return &pmu_np;
}

static bool of_device_is_compatible(const struct device_node *np, const char *c)
{
	return np == &pmu_np && !strcmp(c, "samsung,exynos9810-pmu") && !sc_bad_compat;
}

static int of_address_to_resource(struct device_node *np, int i, struct resource *r)
{
	r->start = sc_bad_res ? 0x14050000 : 0x14060000;
	r->end = r->start + 0x10000 - 1;
	return 0;
}

static bool of_property_present(const struct device_node *np, const char *name)
{
	CHECK(np == &pmu_np, "property_present on %s", np->path);
	return (!strcmp(name, "clocks") && sc_clocks) || (!strcmp(name, "resets") && sc_resets) ||
	       (!strcmp(name, "hwlocks") && sc_hwlocks);
}

/* ---- syscon / regmap: reads only ---------------------------------------- */
struct regmap { int dummy; };
static struct regmap fake_map;
static int map_calls, nreads, sample_no;
static unsigned int read_count[0x10000 / 4];

static struct regmap *device_node_to_regmap(struct device_node *np)
{
	CHECK(np == &pmu_np, "regmap of %s", np->path);
	return map_calls++ < sc_regmap_fail ? ERR_PTR(-EPROBE_DEFER) : &fake_map;
}

static const u32 allow[] = {
	0x4000, 0x4004, 0x4008, 0x400c, 0x4010, 0x4014, 0x4018, 0x401c, 0x4020, 0x4024, 0x4028, 0x402c,
	0x4030, 0x4034, 0x4038, 0x403c, 0x4040, 0x4044, 0x4048, 0x404c, 0x4050, 0x4054, 0x4058, 0x405c,
	0x4060, 0x4064, 0x4068, 0x406c, 0x4078, 0x407c, 0x4080, 0x4084,
};

static int regmap_read(struct regmap *map, unsigned int reg, unsigned int *val)
{
	unsigned int i, dom = 0;
	bool ok = false;

	CHECK(map == &fake_map, "read on a foreign map");
	for (i = 0; i < 32; i++)
		if (allow[i] == reg) {
			ok = true;
			dom = i / 2;
		}
	CHECK(ok, "read of offset 0x%x outside the allowlist", reg);
	nreads++;
	if (reg < 0x10000)
		read_count[reg / 4]++;
	if (sample_no == sc_err_sample && reg == 0x4064)
		return -EINVAL;
	{
		bool on = dom == 1 || dom == 4;		/* DCF, DPU */
		bool is_sta = reg & 4;

		if (sc_toggle)
			on = (sample_no + dom) & 1;
		if (sc_cfgmismatch && dom == 7)		/* G2D */
			*val = is_sta ? 0xf : 0x0;
		else
			*val = on ? 0xf : 0x0;
		if (sc_toggle == 2 && dom == 13)	/* MFC partial status */
			*val = is_sta ? 0x4 : 0xf;
	}
	return 0;
}

/* ---- device lookup ------------------------------------------------------- */
struct device_driver { int dummy; };
struct device { struct device_driver *driver; int refs; };
struct bus_type { int dummy; };
static struct bus_type platform_bus_type;
static struct device_driver decon_drv;
static struct device decon_dev;

static struct device *bus_find_device_by_name(struct bus_type *bus, struct device *start, const char *name)
{
	CHECK(bus == &platform_bus_type && !start && !strcmp(name, "16030000.decon_f"), "bus_find args");
	if (!strcmp(sc_decon, "nodev"))
		return NULL;
	decon_dev.driver = !strcmp(sc_decon, "present") ? &decon_drv : NULL;
	decon_dev.refs++;
	return &decon_dev;
}

static void put_device(struct device *d) { d->refs--; }

/* ---- time, work, reboot ------------------------------------------------- */
static s64 now_ms;
static ktime_t ktime_get_boottime(void) { return now_ms * 1000000LL; }
static s64 ktime_to_ms(ktime_t t) { return t / 1000000LL; }
static unsigned long msecs_to_jiffies(s64 ms) { return (unsigned long)ms; }

struct work_struct { int dummy; };
struct delayed_work {
	struct work_struct work;
	void (*fn)(struct work_struct *);
	bool pending;
	bool disabled;
	s64 due;
};
struct workqueue_struct { int dummy; };
static struct workqueue_struct unbound;
static struct workqueue_struct *system_unbound_wq = &unbound;
#define DECLARE_DELAYED_WORK(n, f) struct delayed_work n = { .fn = f }
static int queue_refused;

/* as kernel/workqueue.c: a disabled work item is not queued */
static bool queue_delayed_work(struct workqueue_struct *wq, struct delayed_work *dw, unsigned long delay)
{
	CHECK(wq == system_unbound_wq, "work queued elsewhere");
	if (dw->disabled) {
		queue_refused++;
		return false;
	}
	CHECK(!dw->pending, "work queued twice");
	dw->pending = true;
	dw->due = now_ms + (s64)delay;
	return true;
}

static bool disable_delayed_work_sync(struct delayed_work *dw)
{
	bool p = dw->pending;

	dw->disabled = true;
	dw->pending = false;
	return p;
}

struct notifier_block { int (*notifier_call)(struct notifier_block *, unsigned long, void *); };
static struct notifier_block *reboot_nb;
static bool sc_reboot_in_register;	/* reboot runs between registration and the first enqueue */
static int register_reboot_notifier(struct notifier_block *nb)
{
	reboot_nb = nb;
	if (sc_reboot_in_register)
		nb->notifier_call(nb, 0, NULL);
	return 0;
}

static int (*subsys_fn)(void), (*late_fn)(void);
#define subsys_initcall(fn) static void __attribute__((constructor)) reg_##fn(void) { subsys_fn = fn; }
#define late_initcall_sync(fn) static void __attribute__((constructor)) reg_##fn(void) { late_fn = fn; }

#include "exynos9810-pd-survey.c"

int main(int argc, char **argv)
{
	const char *sc = argc > 1 ? argv[1] : "normal";
	int periodic = 0, samples, exp_samples, i;

	if (!strcmp(sc, "retry"))
		sc_regmap_fail = 1;
	else if (!strcmp(sc, "final"))
		sc_regmap_fail = 2;
	else if (!strcmp(sc, "nonode"))
		sc_no_node = true;
	else if (!strcmp(sc, "disabled"))
		sc_disabled = true;
	else if (!strcmp(sc, "rej-phandle"))
		sc_no_phandle = true;
	else if (!strcmp(sc, "rej-compat"))
		sc_bad_compat = true;
	else if (!strcmp(sc, "rej-res"))
		sc_bad_res = true;
	else if (!strcmp(sc, "rej-clocks"))
		sc_clocks = true;
	else if (!strcmp(sc, "rej-resets"))
		sc_resets = true;
	else if (!strcmp(sc, "rej-hwlocks"))
		sc_hwlocks = true;
	else if (!strcmp(sc, "badcount"))
		sc_bad_count = true;
	else if (!strcmp(sc, "reboot"))
		sc_reboot_after = 3;
	else if (!strcmp(sc, "readerr"))
		sc_err_sample = 4;
	else if (!strcmp(sc, "toggle"))
		sc_toggle = 1;
	else if (!strcmp(sc, "partial"))
		sc_toggle = 2;
	else if (!strcmp(sc, "cfgmismatch"))
		sc_cfgmismatch = 1;
	else if (!strcmp(sc, "nodecon"))
		sc_decon = "nodev";
	else if (!strcmp(sc, "unbound"))
		sc_decon = "absent";
	else if (!strcmp(sc, "early-reboot"))
		sc_reboot_in_register = true;
	else if (strcmp(sc, "normal"))
		return fprintf(stderr, "unknown scenario %s\n", sc), 2;

	now_ms = 900;
	subsys_fn();
	sample_no = mmpd.nr_samples;
	now_ms = 2100;
	late_fn();
	while (mmpd_work.pending) {
		sample_no = mmpd.nr_samples;
		if (periodic == sc_reboot_after) {
			now_ms += 5000;
			reboot_nb->notifier_call(reboot_nb, 0, NULL);
			/* a late requeue attempt after the terminal notifier is refused */
			mmpd_queue_next();
			CHECK(!mmpd_work.pending && queue_refused == 1, "requeue after reboot not refused");
			break;
		}
		CHECK(mmpd_work.due == 15000 + 15000LL * periodic, "periodic %d due at %lld", periodic,
		      (long long)mmpd_work.due);
		now_ms = mmpd_work.due + 3;	/* a little late, as a real timer */
		mmpd_work.pending = false;
		mmpd_work.fn(&mmpd_work.work);
		periodic++;
	}

	samples = mmpd.nr_samples;
	exp_samples = 0;
	if (!strcmp(sc, "normal") || !strcmp(sc, "readerr") || !strcmp(sc, "toggle") ||
	    !strcmp(sc, "partial") || !strcmp(sc, "cfgmismatch") || !strcmp(sc, "nodecon") ||
	    !strcmp(sc, "unbound"))
		exp_samples = 10;
	else if (!strcmp(sc, "retry"))
		exp_samples = 9;
	else if (!strcmp(sc, "reboot"))
		exp_samples = 2 + 3;
	else if (!strcmp(sc, "early-reboot"))
		exp_samples = 2;
	if (!strcmp(sc, "early-reboot"))
		CHECK(queue_refused == 1 && !mmpd_work.pending && nlines == 1 + 2 * samples,
		      "early reboot: first enqueue refused %d, pending %d, %d lines",
		      queue_refused, mmpd_work.pending, nlines);
	CHECK(samples == exp_samples, "%s: %d samples, expected %d", sc, samples, exp_samples);
	CHECK(nreads == 32 * samples, "%d reads for %d samples", nreads, samples);
	for (i = 0; i < 32; i++)
		CHECK(read_count[allow[i] / 4] == (unsigned int)samples, "offset 0x%x read %u times",
		      allow[i], read_count[allow[i] / 4]);
	CHECK(node_gets == node_puts && survey_np.refs == 0 && pmu_np.refs == 0, "node refs: %d node_gets, %d node_puts", node_gets, node_puts);
	CHECK(decon_dev.refs == 0, "device refs %d", decon_dev.refs);
	CHECK(!mmpd_work.pending, "work still pending at the end");
	if (!strcmp(sc, "reboot"))
		CHECK(nlines == 1 + 2 * samples, "%d lines after reboot (no summary expected)", nlines);
	if (sc_no_node || sc_disabled)
		CHECK(nlines == 0 && map_calls == 0, "silent stop: %d lines, %d map calls", nlines, map_calls);
	if (sc_no_phandle || sc_bad_compat || sc_bad_res || sc_clocks || sc_resets || sc_hwlocks || sc_bad_count)
		CHECK(nlines == 1 && map_calls == 0, "rejected: %d lines, %d map calls", nlines, map_calls);
	if (!strcmp(sc, "final"))
		CHECK(nlines == 2 && map_calls == 2 && nreads == 0, "final: %d lines", nlines);
	fprintf(stderr, "harness %s: %d samples, %d reads, %d lines, %d checks, %d failed\n",
		sc, samples, nreads, nlines, checks, fails);
	return fails ? 1 : 0;
}
