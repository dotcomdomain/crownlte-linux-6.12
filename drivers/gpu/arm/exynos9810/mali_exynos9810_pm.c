// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos9810 (crownlte) Mali system suspend/resume (gpu-pm-1).
 *
 * 4.9 (drivers/gpu/arm/exynos, bv_r38p1): kbase's .suspend
 * (kbase_device_suspend -> kbase_pm_suspend: job scheduling stopped, wait
 * for the active count to reach 0, GPU powered off through
 * power_off_callback) then power_suspend_callback = gpu_power_suspend ->
 * gpex_pm_suspend(): the GPU's MIF QoS dropped, pm_runtime_suspend() ->
 * gpex_pm_runtime_off_prepare() (DVFS timer stopped, QoS 0) -> genpd
 * switched pd-embedded_g3d off (cal_pd_control(0xb1380008, 0) with the DTZPC
 * save SMC). There was no power_resume_callback: kbase's .resume powered the
 * GPU on through power_on_callback (pm_runtime_get_sync -> domain on, DTZPC
 * restore) and reset it, its state being lost.
 *
 * Here, the same order:
 *  - kbase's own .suspend/.resume (unchanged kbase code, kbase_pm_ops);
 *  - xg_power_suspend() = power_suspend_callback: DVFS parked and the lowest
 *    level with MIF floor 0 (xg_dvfs_suspend()), then the G3D domain off
 *    through the runtime path's own cal_pd_control sequence
 *    (xg_pd_suspend(): only with samsung,g3d-power-control = "runtime" and
 *    no failure latch);
 *  - resume: kbase powers on through power_on_callback (xg_power_on() ->
 *    xg_pd_power_on(): domain on, DTZPC restore), then
 *    xg_pm_power_on_done(): DVFS back (MIF floor of the level, governor
 *    kick), and the first power-on after a suspend always reports the GPU
 *    state lost so kbase resets it (the domain was cycled, or a deep sleep
 *    may have cut it).
 *
 * No GPU SysMMU: the Mali MMU is kbase's own and is reprogrammed by kbase on
 * power-on (kbase_ctx_sched_restore_all_as()). CMU_G3D (PLL_G3D, the user
 * mux) is written only by PMUCAL inside cal_pd_control, as on 4.9; sleep-1
 * found CMU_G3D in BLK_G3D's always-on part, so deep sleep needs no G3D gate.
 *
 * Failure: if the domain is not on (PMU) with the G3D clock selected after a
 * power-on, GPU register access is fenced (kbdev->reg_fenced): kbase reads
 * GPU_ID 0, treats the GPU as removed and bails out of its waits; writes
 * are dropped. That is a GPU-only failure, never a bus access to an
 * unpowered block. A later power-on that finds the domain on (retries every
 * 5 s, mali_exynos9810_pd.c) lifts the fence and has kbase reset the GPU.
 */
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/of.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include <soc/samsung/crownlte-trial.h>

#include <mali_kbase.h>
#include <mali_kbase_pm.h>
#include <backend/gpu/mali_kbase_pm_internal.h>
#include <device/mali_kbase_device.h>

#include "mali_exynos9810.h"

#define XG_PMT_PFX		"mali PM trial: "
#define XG_PMT_OFF_MS		50	/* domain held off in the trial */
#define XG_PMT_POWERED_MS	200	/* wait for kbase power-on */
#define XG_PMT_MIN_MS		20000
#define XG_PMT_MAX_MS		600000
/* integration-11: one timed trial at a time (crownlte-trial.h) */
#define XG_PMT_WAIT_MS		2000
static const char xg_pmt_who[] = "GPU PM";
static unsigned int xg_pmt_waits;

/* kbase power_suspend_callback: see the header. Process context. */
void xg_power_suspend(struct kbase_device *kbdev)
{
	struct exynos9810_gpu *g = kbdev->platform_context;
	unsigned long flags;
	ktime_t t = ktime_get();
	const char *pd;

	if (!g)
		return;
	g->nr_sys_suspend++;
	xg_dvfs_suspend(g);
	pd = xg_pd_suspend(g);
	g->sys_pd_last = pd;
	spin_lock_irqsave(&g->lock, flags);
	g->sys_resume_reset = true;
	spin_unlock_irqrestore(&g->lock, flags);
	if (g->nr_sys_suspend <= 8)
		dev_info(g->dev, XG_PFX "system suspend %lu: DVFS parked, MIF floor 0, G3D domain %s, %lld us\n",
			 g->nr_sys_suspend, pd, ktime_us_delta(ktime_get(), t));
	else
		dev_dbg(g->dev, XG_PFX "system suspend %lu: G3D domain %s\n",
			g->nr_sys_suspend, pd);
}

/*
 * From xg_power_on() (kbase pm.lock held, process context), after the domain
 * power-on with its result @pd_ret (< 0: failed). Returns 1 if kbase must
 * reset the GPU.
 *
 * R1-S1: register access is allowed only if the power-on did not fail AND
 * xg_pd_usable() (domain, rail status, mux, no incomplete transition).
 * R1-S3: the reset owed after a system suspend is consumed only by a usable
 * power-on that can return it, whether or not this power-on is the resume
 * one (a fallback in xg_pm_notify() may have cleared sys_suspended first).
 */
int xg_pm_power_on_done(struct exynos9810_gpu *g, int pd_ret)
{
	struct kbase_device *kbdev = g->kbdev;
	u32 cfg = 0, st = 0, pwr = 0, mux = 0;
	unsigned long flags;
	bool resumed, reset, usable;
	int lost = 0;

	spin_lock_irqsave(&g->lock, flags);
	resumed = g->sys_suspended;
	g->sys_suspended = false;
	spin_unlock_irqrestore(&g->lock, flags);
	if (resumed) {
		g->nr_sys_resume++;
		xg_dvfs_resume(g);
	}

	/* read the registers first so the fence line shows them even when pd_ret < 0 */
	usable = xg_pd_usable(g, &cfg, &st, &pwr, &mux);
	if (pd_ret < 0 || !usable) {
		if (!g->fenced) {
			g->fenced = true;
			g->nr_fence++;
			WRITE_ONCE(kbdev->reg_fenced, true);
			dev_crit(g->dev, XG_PFX "G3D domain not usable at GPU power-on (power-on %d, incomplete %d, PMU cfg %#x status %#x, PWR status %#x, CMU mux %#x): GPU register access fenced, kbase sees the GPU removed\n",
				 pd_ret, READ_ONCE(g->pd_incomplete), cfg, st,
				 pwr, mux);
		}
		return 0;	/* no reset against a fenced GPU; any owed reset stays */
	}

	spin_lock_irqsave(&g->lock, flags);
	reset = g->sys_resume_reset;
	g->sys_resume_reset = false;
	spin_unlock_irqrestore(&g->lock, flags);
	if (reset)
		lost = 1;
	if (g->fenced) {
		WRITE_ONCE(kbdev->reg_fenced, false);
		g->fenced = false;
		g->nr_unfence++;
		dev_warn(g->dev, XG_PFX "G3D domain usable again: fence lifted, kbase resets the GPU\n");
		lost = 1;
	}
	return lost;
}

/*
 * Fallback only: kbase's .resume powers the GPU on, which clears the flag.
 * If a suspend ended without that power-on, DVFS must not stay blocked.
 */
static int xg_pm_notify(struct notifier_block *nb, unsigned long action,
			void *data)
{
	struct exynos9810_gpu *g = exynos9810_gpu;
	unsigned long flags;
	bool stuck;

	if (!g || (action != PM_POST_SUSPEND && action != PM_POST_HIBERNATION))
		return NOTIFY_DONE;
	spin_lock_irqsave(&g->lock, flags);
	stuck = g->sys_suspended;
	g->sys_suspended = false;
	spin_unlock_irqrestore(&g->lock, flags);
	if (stuck) {
		g->nr_sys_late_resume++;
		dev_warn(g->dev, XG_PFX "system resume without a GPU power-on: DVFS unblocked (the next power-on still resets the GPU)\n");
		xg_dvfs_resume(g);
	}
	return NOTIFY_DONE;
}

static struct notifier_block xg_pm_nb = {
	.notifier_call = xg_pm_notify,
};

/* ---- PM trial: one kbase suspend/resume cycle, the system-suspend path ---- */

static bool xg_pmt_powered(struct kbase_device *kbdev)
{
	unsigned long flags;
	bool on;

	spin_lock_irqsave(&kbdev->hwaccess_lock, flags);
	on = kbdev->pm.backend.gpu_powered;
	spin_unlock_irqrestore(&kbdev->hwaccess_lock, flags);
	return on;
}

static void xg_pmt_work(struct work_struct *w)
{
	struct exynos9810_gpu *g = container_of(to_delayed_work(w),
						 struct exynos9810_gpu,
						 pm_test_work);
	struct kbase_device *kbdev = g->kbdev;
	unsigned long s0 = g->nr_sys_suspend, r0 = g->nr_sys_resume;
	unsigned long fence0 = g->nr_fence;
	bool parked, susp_flag, dom_on, powered = false;
	const char *why = NULL, *pd = "?";
	ktime_t t0, t1, t2;
	u32 cfg, st, pwr, mux, id = 0;
	int ret, i;

	/* integration-11: not while another timed trial runs; tried again */
	if (!crownlte_trial_claim(xg_pmt_who)) {
		if (!xg_pmt_waits++)
			dev_info(g->dev, XG_PMT_PFX "waits for the %s trial to end\n",
				 crownlte_trial_holder() ?: "other");
		queue_delayed_work(system_freezable_wq, &g->pm_test_work,
				   msecs_to_jiffies(XG_PMT_WAIT_MS));
		return;
	}

	/*
	 * kbase_device_suspend()/kbase_device_resume() without the device PM
	 * core: kbase_pm_suspend() waits for running atoms (job scheduling is
	 * stopped first; bounded by job completion and kbase's job timeouts).
	 * Freezable work: a real system suspend waits for the cycle to end.
	 */
	t0 = ktime_get();
	ret = kbase_pm_suspend(kbdev);
	t1 = ktime_get();
	t2 = t1;
	if (ret) {
		why = "kbase_pm_suspend failed";
		goto out;
	}
	kbase_pm_metrics_stop(kbdev);	/* as kbase_device_suspend() */
	susp_flag = READ_ONCE(g->sys_suspended);
	parked = xg_dvfs_metrics_parked(g);
	dom_on = xg_pd_is_on(g, &cfg, &st);
	pd = g->sys_pd_last ? g->sys_pd_last : "?";
	msleep(XG_PMT_OFF_MS);
	kbase_pm_resume(kbdev);
	kbase_pm_metrics_start(kbdev);	/* as kbase_device_resume() */
	t2 = ktime_get();

	if (g->nr_sys_suspend != s0 + 1)
		why = "power_suspend callback not called once";
	else if (!susp_flag || !parked)
		why = "DVFS not parked/blocked while suspended";
	else if (g->pd_mode == XG_PD_RUNTIME && dom_on)
		why = "G3D domain still on while suspended (runtime control)";

	/* a GPU power-up after the resume: domain on, GPU_ID as at probe */
	kbase_pm_context_active(kbdev);
	for (i = 0; i < XG_PMT_POWERED_MS / 5 && !powered; i++) {
		powered = xg_pmt_powered(kbdev);
		if (!powered)
			usleep_range(5000, 6000);
	}
	if (powered && !READ_ONCE(kbdev->reg_fenced))
		id = kbase_reg_read(kbdev, GPU_CONTROL_REG(GPU_ID));
	kbase_pm_context_idle(kbdev);

	if (!why && g->nr_sys_resume != r0 + 1)
		why = "no resume power-on";
	else if (!why && READ_ONCE(g->sys_suspended))
		why = "DVFS still blocked after resume";
	else if (!why && (g->nr_fence != fence0 || g->fenced))
		why = "register fence raised";
	else if (!why && !powered)
		why = "GPU not powered after context_active";
	else if (!why && id != g->gpu_id)
		why = "GPU_ID differs after resume";
	else if (!why && !xg_pd_usable(g, &cfg, &st, &pwr, &mux))
		why = "G3D domain not usable after resume";
out:
	snprintf(g->pm_test_result, sizeof(g->pm_test_result),
		 "%s%s suspend_ms=%lld cycle_ms=%lld pd=\"%s\" gpu_id=%#x suspends=%lu resumes=%lu",
		 why ? "FAIL " : "PASS", why ? why : "",
		 ktime_ms_delta(t1, t0), ktime_ms_delta(t2, t0),
		 pd, id, g->nr_sys_suspend, g->nr_sys_resume);
	if (why)
		dev_err(g->dev, XG_PMT_PFX "%s\n", g->pm_test_result);
	else
		dev_info(g->dev, XG_PMT_PFX "%s\n", g->pm_test_result);
	crownlte_trial_release(xg_pmt_who);
}

/* ---- sysfs /sys/kernel/gpu/gpu_pm ---- */

static ssize_t gpu_pm_show(struct kobject *k, struct kobj_attribute *a,
			   char *buf)
{
	struct exynos9810_gpu *g = exynos9810_gpu;

	if (!g)
		return -ENODEV;
	return sysfs_emit(buf,
			  "suspends=%lu resumes=%lu pd_off=%lu pd_already_off=%lu pd_kept=%lu pd_fail=%lu late_resume=%lu last_pd=\"%s\" power_control=%s pd_dead=%d fenced=%d fences=%lu unfences=%lu trial=%s\n",
			  g->nr_sys_suspend, g->nr_sys_resume, g->nr_sys_pd_off,
			  g->nr_sys_pd_was_off, g->nr_sys_pd_skip,
			  g->nr_sys_pd_fail, g->nr_sys_late_resume,
			  g->sys_pd_last ? g->sys_pd_last : "-",
			  xg_pd_mode_str(g), READ_ONCE(g->pd_dead),
			  READ_ONCE(g->fenced), g->nr_fence, g->nr_unfence,
			  g->pm_test_result[0] ? g->pm_test_result :
			  (g->pm_test_ms ? "pending" : "off"));
}
struct kobj_attribute xg_attr_gpu_pm = __ATTR_RO(gpu_pm);

int xg_pm_init(struct exynos9810_gpu *g)
{
	unsigned long now = jiffies - INITIAL_JIFFIES, at;
	int ret;

	INIT_DELAYED_WORK(&g->pm_test_work, xg_pmt_work);
	ret = register_pm_notifier(&xg_pm_nb);
	if (ret)
		return ret;
	if (of_property_read_u32(g->dev->of_node, "samsung,gpu-pm-test-ms",
				 &g->pm_test_ms))
		return 0;
	g->pm_test_ms = clamp_t(u32, g->pm_test_ms, XG_PMT_MIN_MS, XG_PMT_MAX_MS);
	at = msecs_to_jiffies(g->pm_test_ms);
	queue_delayed_work(system_freezable_wq, &g->pm_test_work,
			   at > now ? at - now : 0);
	dev_info(g->dev, XG_PMT_PFX "armed for %u ms after boot (one kbase suspend/resume cycle, power control %s)\n",
		 g->pm_test_ms, xg_pd_mode_str(g));
	return 0;
}

void xg_pm_term(struct exynos9810_gpu *g)
{
	cancel_delayed_work_sync(&g->pm_test_work);
	unregister_pm_notifier(&xg_pm_nb);
}
