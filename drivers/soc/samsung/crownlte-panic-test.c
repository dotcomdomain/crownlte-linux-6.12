// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte panic-test trigger: trial images only (panic-restart design r8,
 * A8). With /chosen crownlte,panic-test-nonce (16 lowercase hex digits)
 * it offers one root-only write to /sys/kernel/crownlte_panic_test/fire:
 * "<nonce> p1" panics from the writing task, "<nonce> p4" suspends to idle
 * from the writing task and panics in this device's suspend_noirq callback
 * once the CL0 watchdog is seen stopped. Both need the trial panic route
 * ARMED. Every refusal line ends in the value the writer gets.
 */
#include <linux/atomic.h>
#include <linux/bits.h>
#include <linux/capability.h>
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/of.h>
#include <linux/panic.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <soc/samsung/crownlte-wdt.h>
#include <soc/samsung/exynos9810-diagnostic-restart.h>

#define PT "panic-test: "
#define PT_NONCE_LEN 16
#define PT_WTCON_PRESCALE_MASK GENMASK(15, 8)

/* p4: IDLE -> ARMED (store) -> FIRING (our noirq) or DONE (cancel/return) */
enum { PT_IDLE, PT_ARMED, PT_FIRING, PT_DONE };
static atomic_t pt_state = ATOMIC_INIT(PT_IDLE);
static atomic_t pt_consumed = ATOMIC_INIT(0);
static struct task_struct *pt_task;
static char pt_nonce[PT_NONCE_LEN + 1];
static bool pt_bound;
static u32 pt_wtdat, pt_prescale;

static bool pt_hex16(const char *s)
{
	unsigned int i;

	for (i = 0; i < PT_NONCE_LEN; i++)
		if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f')))
			return false;
	return true;
}

static ssize_t pt_refuse(const char *why, int err)
{
	pr_emerg(PT "refused: %s (%d)\n", why, err);
	return err;
}

/* Noirq only: ends this attempt and aborts the suspend. */
static int pt_cancel(const char *why)
{
	atomic_set(&pt_state, PT_DONE);
	pr_emerg(PT "p4 cancelled: %s\n", why);
	return -ECANCELED;
}

static ssize_t pt_fire_store(struct kobject *kobj, struct kobj_attribute *attr,
			     const char *buf, size_t count)
{
	struct crownlte_wdt_state st;
	int ret, rc;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;				/* not consumed */
	if (atomic_xchg(&pt_consumed, 1))
		return pt_refuse("duplicate", -EALREADY);
	if ((count != 19 && !(count == 20 && buf[19] == '\n')) ||
	    !pt_hex16(buf) || buf[16] != ' ' || buf[17] != 'p' ||
	    (buf[18] != '1' && buf[18] != '4'))
		return pt_refuse("malformed", -EINVAL);
	if (memcmp(buf, pt_nonce, PT_NONCE_LEN))
		return pt_refuse("wrong nonce", -EACCES);
	if (!crownlte_trial_panic_reset_ready())
		return pt_refuse("panic reset not ready", -ENODEV);
	if (!READ_ONCE(pt_bound))
		return pt_refuse("test device not bound", -ENODEV);
	if (buf[18] == '1') {
		pr_emerg(PT "firing p1 pack %s\n", pt_nonce);
		panic("crownlte panic-test p1");
	}

	/* p4: one s2idle attempt, bound to this task */
	if (!s3c2410wdt_crownlte_state(&st))
		return pt_refuse("no watchdog snapshot", -ENODEV);
	pt_wtdat = st.wtdat;
	pt_prescale = st.wtcon & PT_WTCON_PRESCALE_MASK;
	WRITE_ONCE(pt_task, current);
	atomic_set_release(&pt_state, PT_ARMED);	/* only after a valid write */
	pr_info(PT "p4 pack %s: entering s2idle\n", pt_nonce);
	ret = pm_suspend(PM_SUSPEND_TO_IDLE);		/* autosleep compiled out */
	rc = ret ? ret : -EAGAIN;			/* any return: no firing */
	if (atomic_cmpxchg(&pt_state, PT_ARMED, PT_DONE) == PT_ARMED)
		pr_info(PT "p4 cancelled: suspend returned before noirq\n");
	pr_info(PT "p4 store returns (%d)\n", rc);
	return rc;
}

static struct kobj_attribute pt_fire_attr = __ATTR(fire, 0200, NULL, pt_fire_store);

/*
 * Synchronous (the device never enables async suspend), so it runs in the
 * suspending task, after the watchdog's .suspend stopped the counter.
 */
static int pt_suspend_noirq(struct device *dev)
{
	struct crownlte_wdt_state st;

	if (atomic_read_acquire(&pt_state) != PT_ARMED)
		return 0;				/* no test attempt */
	if (current != READ_ONCE(pt_task))
		return pt_cancel("foreign caller");	/* foreign or async */
	if (atomic_cmpxchg(&pt_state, PT_ARMED, PT_FIRING) != PT_ARMED)
		return 0;
	if (pm_suspend_target_state != PM_SUSPEND_TO_IDLE)
		return pt_cancel("wrong state");
	if (!s3c2410wdt_crownlte_state(&st))
		return pt_cancel("no watchdog snapshot");
	if (st.wtdat != pt_wtdat || !st.wtdat ||
	    (st.wtcon & PT_WTCON_PRESCALE_MASK) != pt_prescale)
		return pt_cancel("watchdog read invalid");
	if (st.enabled)
		return pt_cancel("watchdog running");
	pr_emerg(PT "p4 firing pack %s in s2idle suspend_noirq: WTCON %#x WTDAT %#x WTCNT %#x\n",
		 pt_nonce, st.wtcon, st.wtdat, st.wtcnt);
	panic("crownlte panic-test p4");
}

static int pt_probe(struct platform_device *pdev)
{
	WRITE_ONCE(pt_bound, true);
	return 0;
}

static const struct dev_pm_ops pt_pm_ops = {
	.suspend_noirq = pt_suspend_noirq,
};

static struct platform_driver pt_driver = {
	.probe = pt_probe,
	.driver = {
		.name = "crownlte-panic-test",
		.pm = &pt_pm_ops,
		.suppress_bind_attrs = true,
	},
};

static int __init pt_init(void)
{
	struct platform_device *pdev;
	struct device_node *chosen;
	struct kobject *kobj;
	const char *nonce;
	int len = 0, ret;

	chosen = of_find_node_by_path("/chosen");
	nonce = chosen ? of_get_property(chosen, "crownlte,panic-test-nonce", &len) : NULL;
	if (!nonce) {
		of_node_put(chosen);
		pr_info(PT "no nonce: disabled\n");
		return 0;
	}
	/* exactly one NUL-terminated string of 16 lowercase hex digits */
	if (len != PT_NONCE_LEN + 1 || nonce[PT_NONCE_LEN] || !pt_hex16(nonce)) {
		of_node_put(chosen);
		pr_emerg(PT "malformed nonce: disabled\n");
		return 0;
	}
	memcpy(pt_nonce, nonce, PT_NONCE_LEN);
	of_node_put(chosen);
	pr_info(PT "pack %s\n", pt_nonce);

	ret = platform_driver_register(&pt_driver);
	if (ret)
		goto fail;
	pdev = platform_device_register_simple("crownlte-panic-test",
					       PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(pdev)) {
		ret = PTR_ERR(pdev);
		platform_driver_unregister(&pt_driver);
		goto fail;
	}
	kobj = kobject_create_and_add("crownlte_panic_test", kernel_kobj);
	if (!kobj) {
		ret = -ENOMEM;
		goto unregister;
	}
	ret = sysfs_create_file(kobj, &pt_fire_attr.attr);
	if (ret) {
		kobject_put(kobj);
		goto unregister;
	}
	return 0;
unregister:
	/* no fire file: leave nothing half set up for this boot */
	platform_device_unregister(pdev);
	platform_driver_unregister(&pt_driver);
	WRITE_ONCE(pt_bound, false);
fail:
	pr_emerg(PT "setup failed (%d): no fire file\n", ret);
	return 0;
}
late_initcall(pt_init);
