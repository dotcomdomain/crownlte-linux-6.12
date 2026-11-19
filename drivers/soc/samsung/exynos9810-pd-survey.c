// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos 9810 read-only PMU power-domain survey (MM0a, trial diagnostic).
 *
 * Logs the PMU CONFIGURATION and STATUS registers of the 16 local power
 * domains at subsys_initcall, at late_initcall_sync and then periodically,
 * followed by a summary (Documentation/crownlte/mm0a-survey.md).
 *
 * Read-only by construction:
 * - the only hardware access is regmap_read() at the 32 offsets of
 *   mmpd_domains[] below;
 * - the map comes only from device_node_to_regmap() on the node that
 *   "samsung,pmu-syscon" names, after that node was checked to be the
 *   9810 PMU at 0x14060000+0x10000 with no clocks, resets or hwlocks
 *   property. device_node_to_regmap() creates a syscon entry without
 *   attaching a clock or a reset; an existing entry is returned as is;
 * - no power domain, clock, reset or secure-monitor call is used, and the
 *   node has no power-domain property.
 *
 * Every line starts with "mmpd-survey: " and is at most 900 bytes; the host
 * evaluator (tools/testing/crownlte/mm0a-eval.py) treats any other
 * "mmpd-survey:" text as a FAIL.
 */
#define pr_fmt(fmt) "mmpd-survey: " fmt

#include <linux/device.h>
#include <linux/init.h>
#include <linux/ioport.h>
#include <linux/kernel.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/printk.h>
#include <linux/reboot.h>
#include <linux/stdarg.h>
#include <linux/regmap.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>

#define MMPD_PMU_BASE		0x14060000
#define MMPD_PMU_SIZE		0x10000
#define MMPD_NR_DOMAINS		16
#define MMPD_MAX_PERIODIC	8
/* subsys + late_init + periodic */
#define MMPD_MAX_SAMPLES	(2 + MMPD_MAX_PERIODIC)
#define MMPD_CHANGES_PER_LINE	8
/*
 * Message body buffer: a line is "mmpd-survey: " (13 bytes) + body, at most
 * 900 bytes. scnprintf() truncates at the buffer end, so no line can be
 * longer; a truncated record no longer parses and the host reports it.
 */
#define MMPD_LINE_MAX		900
#define MMPD_BODY_MAX		(MMPD_LINE_MAX - (sizeof("mmpd-survey: ") - 1))

#define MMPD_FIRST_MS_MAX	600000
#define MMPD_PERIOD_MS_MIN	1000
#define MMPD_PERIOD_MS_MAX	600000

struct mmpd_domain {
	const char *name;
	u32 cfg;	/* <NAME>_CONFIGURATION */
	u32 sta;	/* <NAME>_STATUS */
};

/* flexpmu_cal_local_exynos9810.h, in this order (brief section 4) */
static const struct mmpd_domain mmpd_domains[MMPD_NR_DOMAINS] = {
	{ "AUD",	0x4000, 0x4004 },
	{ "DCF",	0x4008, 0x400c },
	{ "DCPOST",	0x4010, 0x4014 },
	{ "DCRD",	0x4018, 0x401c },
	{ "DPU",	0x4020, 0x4024 },
	{ "DSPM",	0x4028, 0x402c },
	{ "DSPS",	0x4030, 0x4034 },
	{ "G2D",	0x4038, 0x403c },
	{ "G3D",	0x4040, 0x4044 },
	{ "ISPPRE",	0x4048, 0x404c },
	{ "ISPHQ",	0x4050, 0x4054 },
	{ "ISPLP",	0x4058, 0x405c },
	{ "IVA",	0x4060, 0x4064 },
	{ "MFC",	0x4068, 0x406c },
	{ "VTS",	0x4078, 0x407c },
	{ "CHUB",	0x4080, 0x4084 },
};

#define MMPD_DPU	4
#define MMPD_G2D	7
#define MMPD_MFC	13

enum mmpd_verdict { MMPD_ON, MMPD_OFF, MMPD_IND, MMPD_NR_VERDICTS };
static const char * const mmpd_vname[MMPD_NR_VERDICTS] = { "on", "off", "ind" };

enum mmpd_phase { MMPD_SUBSYS, MMPD_LATE, MMPD_PERIODIC };
static const char * const mmpd_pname[] = { "subsys", "late_init", "periodic" };

enum mmpd_target { MMPD_T_OK, MMPD_T_STOP, MMPD_T_RETRY };

struct mmpd_sample {
	s64 t_ms;
	u8 verdict[MMPD_NR_DOMAINS];
	bool mismatch[MMPD_NR_DOMAINS];
};

/*
 * State. Written by the two initcalls (serialized) and, after
 * late_initcall_sync queued the first periodic sample, only by the work,
 * which re-queues itself; no two of them run at the same time. The reboot
 * notifier only sets stopping and cancels the work.
 */
static struct {
	struct regmap *map;
	enum mmpd_phase first_phase;
	bool retry_late;
	bool stopping;
	u32 first_ms, period_ms, count;
	unsigned int nr_samples, nr_periodic;
	unsigned int reads, errors;
	struct mmpd_sample samples[MMPD_MAX_SAMPLES];
	char body[MMPD_BODY_MAX + 1];
} mmpd;

static void mmpd_work_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(mmpd_work, mmpd_work_fn);

/* Unsynchronized snapshot, informational only (brief 3.2). */
static const char *mmpd_decon_state(void)
{
	struct device *dev;
	const char *st;

	dev = bus_find_device_by_name(&platform_bus_type, NULL, "16030000.decon_f");
	if (!dev)
		return "nodev";
	st = READ_ONCE(dev->driver) ? "present" : "absent";
	put_device(dev);
	return st;
}

static int mmpd_read_one(u32 off, u32 *val)
{
	int ret;

	mmpd.reads++;
	ret = regmap_read(mmpd.map, off, val);
	if (ret)
		mmpd.errors++;
	return ret;
}

static int mmpd_put(int len, const char *fmt, ...)
{
	va_list args;

	va_start(args, fmt);
	len += vscnprintf(mmpd.body + len, sizeof(mmpd.body) - len, fmt, args);
	va_end(args);
	return len;
}

static int mmpd_put_reg(int len, int err, u32 val)
{
	if (err)
		return mmpd_put(len, "ERR%d", -err);
	return mmpd_put(len, "%08x", val);
}

/* One sample: the 32 allowlisted reads and the two part records. */
static void mmpd_take_sample(enum mmpd_phase phase, int pidx)
{
	unsigned int s = mmpd.nr_samples, i;
	struct mmpd_sample *sm;
	u32 cfg[MMPD_NR_DOMAINS], sta[MMPD_NR_DOMAINS];
	int cerr[MMPD_NR_DOMAINS], serr[MMPD_NR_DOMAINS];
	const char *decon;
	char pidx_str[12];
	int len;

	if (s >= MMPD_MAX_SAMPLES)
		return;
	sm = &mmpd.samples[s];
	sm->t_ms = ktime_to_ms(ktime_get_boottime());

	for (i = 0; i < MMPD_NR_DOMAINS; i++) {
		u32 c4, s4;

		cfg[i] = 0;
		sta[i] = 0;
		cerr[i] = mmpd_read_one(mmpd_domains[i].cfg, &cfg[i]);
		serr[i] = mmpd_read_one(mmpd_domains[i].sta, &sta[i]);
		sm->mismatch[i] = false;
		if (cerr[i] || serr[i]) {
			/* any failed read of the domain: indeterminate */
			sm->verdict[i] = MMPD_IND;
			continue;
		}
		c4 = cfg[i] & 0xf;
		s4 = sta[i] & 0xf;
		if (s4 == 0xf) {
			sm->verdict[i] = MMPD_ON;
			sm->mismatch[i] = c4 != 0xf;
		} else if (s4 == 0) {
			sm->verdict[i] = MMPD_OFF;
			sm->mismatch[i] = c4 != 0;
		} else {
			sm->verdict[i] = MMPD_IND;
		}
	}
	decon = mmpd_decon_state();

	if (pidx < 0)
		strscpy(pidx_str, "-", sizeof(pidx_str));
	else
		snprintf(pidx_str, sizeof(pidx_str), "%d", pidx);

	len = mmpd_put(0, "s=%u part=1/2 t_ms=%lld phase=%s pidx=%s dpu=%s decon_drv=%s raw=",
		       s, sm->t_ms, mmpd_pname[phase], pidx_str,
		       mmpd_vname[sm->verdict[MMPD_DPU]], decon);
	for (i = 0; i < MMPD_NR_DOMAINS; i++) {
		len = mmpd_put(len, "%s%s:", i ? " " : "", mmpd_domains[i].name);
		len = mmpd_put_reg(len, cerr[i], cfg[i]);
		len = mmpd_put(len, "/");
		len = mmpd_put_reg(len, serr[i], sta[i]);
	}
	pr_info("%s\n", mmpd.body);

	len = mmpd_put(0, "s=%u part=2/2 verdict", s);
	for (i = 0; i < MMPD_NR_DOMAINS; i++)
		len = mmpd_put(len, " %s=%s%s", mmpd_domains[i].name,
			       mmpd_vname[sm->verdict[i]],
			       sm->mismatch[i] ? "!" : "");
	pr_info("%s\n", mmpd.body);

	mmpd.nr_samples = s + 1;
}

static void mmpd_candidate(unsigned int d)
{
	unsigned int n[MMPD_NR_VERDICTS] = { 0 }, mism = 0, s;
	bool stable = true;

	for (s = 0; s < mmpd.nr_samples; s++) {
		n[mmpd.samples[s].verdict[d]]++;
		mism += mmpd.samples[s].mismatch[d];
		if (mmpd.samples[s].verdict[d] != mmpd.samples[0].verdict[d])
			stable = false;
	}
	pr_info("candidate %s verdicts=on:%u,off:%u,ind:%u stable=%s cfgmismatch_samples=%u\n",
		mmpd_domains[d].name, n[MMPD_ON], n[MMPD_OFF], n[MMPD_IND],
		stable ? "yes" : "no", mism);
}

/* Changes between consecutive samples, in sample then table order. */
static void mmpd_changes(void)
{
	unsigned int total = 0, parts, part = 0, in_line = 0, s, d;
	int len = 0;

	for (s = 1; s < mmpd.nr_samples; s++)
		for (d = 0; d < MMPD_NR_DOMAINS; d++)
			total += mmpd.samples[s].verdict[d] !=
				 mmpd.samples[s - 1].verdict[d];

	parts = max(1U, DIV_ROUND_UP(total, MMPD_CHANGES_PER_LINE));
	if (!total) {
		pr_info("changes part=1/1 total=0 none\n");
		return;
	}

	for (s = 1; s < mmpd.nr_samples; s++) {
		for (d = 0; d < MMPD_NR_DOMAINS; d++) {
			const struct mmpd_sample *a = &mmpd.samples[s - 1];
			const struct mmpd_sample *b = &mmpd.samples[s];

			if (a->verdict[d] == b->verdict[d])
				continue;
			if (!in_line)
				len = mmpd_put(0, "changes part=%u/%u total=%u",
					       ++part, parts, total);
			len = mmpd_put(len, " %s:s%u=%s->s%u=%s@%lld",
				       mmpd_domains[d].name, s - 1,
				       mmpd_vname[a->verdict[d]], s,
				       mmpd_vname[b->verdict[d]], b->t_ms);
			if (++in_line == MMPD_CHANGES_PER_LINE) {
				pr_info("%s\n", mmpd.body);
				in_line = 0;
			}
		}
	}
	if (in_line)
		pr_info("%s\n", mmpd.body);
}

static void mmpd_summary(void)
{
	pr_info("summary samples_logged=%u first_phase=%s periodic=%u\n",
		mmpd.nr_samples, mmpd_pname[mmpd.first_phase], mmpd.nr_periodic);
	mmpd_candidate(MMPD_G2D);
	mmpd_candidate(MMPD_MFC);
	mmpd_changes();
	pr_info("done reads=%u errors=%u\n", mmpd.reads, mmpd.errors);
}

/* Periodic sample i is due at boottime first_ms + i * period_ms. */
static void mmpd_queue_next(void)
{
	s64 due = (s64)mmpd.first_ms + (s64)mmpd.nr_periodic * mmpd.period_ms;
	s64 now = ktime_to_ms(ktime_get_boottime());
	unsigned long delay = due > now ? msecs_to_jiffies(due - now) : 0;

	queue_delayed_work(system_unbound_wq, &mmpd_work, delay);
}

static void mmpd_work_fn(struct work_struct *work)
{
	if (READ_ONCE(mmpd.stopping))
		return;
	mmpd_take_sample(MMPD_PERIODIC, mmpd.nr_periodic);
	mmpd.nr_periodic++;
	if (mmpd.nr_periodic < mmpd.count) {
		if (!READ_ONCE(mmpd.stopping))
			mmpd_queue_next();
		return;
	}
	mmpd_summary();
}

/*
 * Terminal: disables the work (a later queue_delayed_work() is a no-op, so
 * the first enqueue in mmpd_late_init() cannot leave a timer pending if a
 * reboot already ran), cancels a pending sample and waits for a running one;
 * logs nothing. The notifier stays registered after the last sample
 * (unregistering from the work could deadlock with a running reboot
 * notifier chain); disabling idle work is harmless.
 */
static int mmpd_reboot(struct notifier_block *nb, unsigned long action, void *data)
{
	WRITE_ONCE(mmpd.stopping, true);
	disable_delayed_work_sync(&mmpd_work);
	return NOTIFY_DONE;
}

static struct notifier_block mmpd_reboot_nb = {
	.notifier_call = mmpd_reboot,
};

static int __init mmpd_read_props(struct device_node *np)
{
	if (of_property_read_u32(np, "crownlte,survey-first-ms", &mmpd.first_ms) ||
	    of_property_read_u32(np, "crownlte,survey-period-ms", &mmpd.period_ms) ||
	    of_property_read_u32(np, "crownlte,survey-count", &mmpd.count))
		return -EINVAL;
	if (mmpd.first_ms > MMPD_FIRST_MS_MAX ||
	    mmpd.period_ms < MMPD_PERIOD_MS_MIN || mmpd.period_ms > MMPD_PERIOD_MS_MAX ||
	    mmpd.count < 1 || mmpd.count > MMPD_MAX_PERIODIC)
		return -ERANGE;
	return 0;
}

/*
 * Brief 3.1 steps 1-6. of_node_put() of both nodes on every path (NULL is
 * accepted). The syscon entry is never freed, so the map stays valid.
 */
static enum mmpd_target __init mmpd_get_target(enum mmpd_phase phase)
{
	enum mmpd_target ret = MMPD_T_STOP;
	struct device_node *np, *pmu = NULL;
	const char *reason = NULL;
	struct resource res = {};
	struct regmap *map;

	np = of_find_compatible_node(NULL, NULL, "crownlte,exynos9810-pd-survey");
	if (!np || !of_device_is_available(np))
		goto out;

	if (mmpd_read_props(np)) {
		/* not in the record set: the host treats it as a FAIL */
		pr_err("survey-config rejected phase=%s\n", mmpd_pname[phase]);
		goto out;
	}

	pmu = of_parse_phandle(np, "samsung,pmu-syscon", 0);
	if (!pmu)
		reason = "phandle";
	else if (!of_device_is_compatible(pmu, "samsung,exynos9810-pmu"))
		reason = "compat";
	else if (of_address_to_resource(pmu, 0, &res) ||
		 res.start != MMPD_PMU_BASE || resource_size(&res) != MMPD_PMU_SIZE)
		reason = "res";
	else if (of_property_present(pmu, "clocks"))
		reason = "clocks";
	else if (of_property_present(pmu, "resets"))
		reason = "resets";
	else if (of_property_present(pmu, "hwlocks"))
		reason = "hwlocks";
	if (reason) {
		pr_warn("pmu-target rejected reason=%s phase=%s\n", reason,
			mmpd_pname[phase]);
		goto out;
	}

	map = device_node_to_regmap(pmu);
	if (IS_ERR_OR_NULL(map)) {
		int err = map ? (int)PTR_ERR(map) : -ENODEV;

		if (phase == MMPD_SUBSYS) {
			pr_warn("pmu-regmap error=%d phase=subsys retry=late_init\n", err);
			ret = MMPD_T_RETRY;
		} else {
			pr_warn("pmu-regmap error=%d phase=late_init final\n", err);
		}
		goto out;
	}

	pr_info("pmu-target ok node=%pOF res=0x%llx+0x%llx compat=exynos9810-pmu clocks=no resets=no hwlocks=no via=device_node_to_regmap phase=%s\n",
		pmu, (unsigned long long)res.start,
		(unsigned long long)resource_size(&res), mmpd_pname[phase]);
	mmpd.map = map;
	mmpd.first_phase = phase;
	ret = MMPD_T_OK;
out:
	of_node_put(pmu);
	of_node_put(np);
	return ret;
}

static int __init mmpd_subsys_init(void)
{
	switch (mmpd_get_target(MMPD_SUBSYS)) {
	case MMPD_T_OK:
		mmpd_take_sample(MMPD_SUBSYS, -1);
		break;
	case MMPD_T_RETRY:
		mmpd.retry_late = true;
		break;
	case MMPD_T_STOP:
		break;
	}
	return 0;
}
subsys_initcall(mmpd_subsys_init);

static int __init mmpd_late_init(void)
{
	if (mmpd.retry_late) {
		/* the procedure again from step 1; s=0 is the late_init sample */
		if (mmpd_get_target(MMPD_LATE) != MMPD_T_OK)
			return 0;
	} else if (!mmpd.map) {
		return 0;
	}
	mmpd_take_sample(MMPD_LATE, -1);

	if (register_reboot_notifier(&mmpd_reboot_nb))
		/* without it a reboot could not cancel the work: no periodic samples */
		return 0;
	mmpd_queue_next();
	return 0;
}
late_initcall_sync(mmpd_late_init);
