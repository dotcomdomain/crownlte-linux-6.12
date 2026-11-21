// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Exynos secure-world hardware random number generator
 *
 * Copyright (C) 2016 Samsung Electronics
 * Based on the 4.9 driver by Sehee Kim <sehi.kim@samsung.com>.
 */

#include <linux/arm-smccc.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/hw_random.h>
#include <linux/irqflags.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/string.h>
#include <linux/suspend.h>

#if IS_ENABLED(CONFIG_HW_RANDOM_EXYNOS_SWD)
#include <asm/barrier.h>
#endif

#define EXYSWD_SMC_RANDOM	0x82001012
#define EXYSWD_INIT		0
#define EXYSWD_EXIT		1
#define EXYSWD_GET_DATA		2

#define EXYSWD_RETRY		2
#define EXYSWD_HEALTH_FAILURE	4
#define EXYSWD_TIMEOUT_MS	50
#define EXYSWD_MAX_FAILURES	25

struct exyswd_rng {
	struct hwrng rng;
	struct device *dev;
	void (*smc)(struct exyswd_rng *trng, u32 fid, u32 cmd, u32 arg2, u32 arg3,
		    struct arm_smccc_res *res);
#if IS_ENABLED(CONFIG_HW_RANDOM_EXYNOS_SWD_KUNIT_TEST)
	ktime_t (*test_now)(struct exyswd_rng *trng);
	void (*test_backoff)(struct exyswd_rng *trng);
#endif
	/* Serializes whole firmware transactions and system sleep. */
	struct mutex lock;
	struct notifier_block pm_notifier;
	/* Published without taking lock so a reader can stop retrying. */
	bool pm_preparing;
	bool suspend_pending;
	bool stop_pending;
	bool stopped;
	bool active;
	unsigned int failures;
};

static const struct of_device_id exyswd_of_match[] = {
	{ .compatible = "samsung,exynos9810-cryptomanager-trng" },
	{}
};

static void exyswd_failure(struct exyswd_rng *trng, u32 cmd, int status)
{
	if (trng->failures < EXYSWD_MAX_FAILURES &&
	    ++trng->failures == EXYSWD_MAX_FAILURES)
		dev_err(trng->dev, "ExyRNG disabled after %u failures: SMC command %u status %d\n",
			trng->failures, cmd, status);
	else
		dev_warn_ratelimited(trng->dev, "ExyRNG SMC command %u failed: status %d\n",
				     cmd, status);
}

static ktime_t exyswd_now(struct exyswd_rng *trng)
{
#if IS_ENABLED(CONFIG_HW_RANDOM_EXYNOS_SWD_KUNIT_TEST)
	if (trng->test_now)
		return trng->test_now(trng);
#endif
	return ktime_get();
}

static void exyswd_backoff(struct exyswd_rng *trng)
{
#if IS_ENABLED(CONFIG_HW_RANDOM_EXYNOS_SWD_KUNIT_TEST)
	if (trng->test_backoff) {
		trng->test_backoff(trng);
		return;
	}
#endif
	usleep_range(100, 200);
}

static int exyswd_check(struct exyswd_rng *trng, bool draining, ktime_t deadline)
{
	if (trng->stopped || (!draining && READ_ONCE(trng->stop_pending)))
		return -ESHUTDOWN;
	if (!draining && (READ_ONCE(trng->pm_preparing) ||
			  READ_ONCE(trng->suspend_pending)))
		return -EBUSY;
	if (deadline && !ktime_before(exyswd_now(trng), deadline))
		return -ETIMEDOUT;
	return 0;
}

static int exyswd_call(struct exyswd_rng *trng, u32 cmd,
		       struct arm_smccc_res *res, bool wait, bool draining)
{
	ktime_t deadline = wait ? ktime_add_ms(exyswd_now(trng), EXYSWD_TIMEOUT_MS) : 0;
	bool retry = false;
	int ret, status;

	lockdep_assert_held(&trng->lock);
	for (;;) {
		ret = exyswd_check(trng, draining, retry ? deadline : 0);
		if (ret)
			return ret;
		if (retry) {
			exyswd_backoff(trng);
			ret = exyswd_check(trng, draining, deadline);
			if (ret)
				return ret;
		}

		trng->smc(trng, EXYSWD_SMC_RANDOM, cmd, 0, 0, res);
		status = (s32)res->a0;
		if (status != EXYSWD_RETRY)
			return status ? -EIO : 0;
		if (!wait)
			return -EAGAIN;

		retry = true;
	}
}

static int exyswd_close(struct exyswd_rng *trng, struct arm_smccc_res *res,
			bool wait, bool draining)
{
	int ret;

	if (!trng->active)
		return 0;

	ret = exyswd_call(trng, EXYSWD_EXIT, res, wait, draining);
	/* Leave a cancelled or deferred EXIT to the next owner of the session. */
	trng->active = !draining && (ret == -EAGAIN || ret == -EBUSY || ret == -ESHUTDOWN);
	return ret;
}

static int exyswd_read(struct hwrng *rng, void *data, size_t max, bool wait)
{
	struct exyswd_rng *trng = container_of(rng, struct exyswd_rng, rng);
	struct arm_smccc_res res = {}, exit_res = {};
	u32 cmd = EXYSWD_EXIT;
	size_t done = 0;
	int ret, close_ret;

	if (!max)
		return 0;

	if (wait)
		mutex_lock(&trng->lock);
	else if (!mutex_trylock(&trng->lock))
		return 0;

	ret = exyswd_check(trng, false, 0);
	if (ret)
		goto unlock;
	if (trng->failures >= EXYSWD_MAX_FAILURES) {
		ret = -EIO;
		goto unlock;
	}

	ret = exyswd_close(trng, &res, wait, false);
	if (ret)
		goto result;

	cmd = EXYSWD_INIT;
	ret = exyswd_call(trng, cmd, &res, wait, false);
	/* Stock firmware may need EXIT even if INIT reports a health failure. */
	trng->active = !ret || (ret == -EIO && (s32)res.a0 == EXYSWD_HEALTH_FAILURE);
	if (ret)
		goto close;

	cmd = EXYSWD_GET_DATA;
	while (done < max) {
		u32 words[2];
		size_t len;

		ret = exyswd_call(trng, cmd, &res, wait, false);
		if (ret)
			break;

		words[0] = (u32)res.a2;
		words[1] = (u32)res.a3;
		len = min(max - done, sizeof(words));
		memcpy((u8 *)data + done, words, len);
		done += len;
	}

close:
	close_ret = exyswd_close(trng, &exit_res, wait, false);
	if (close_ret) {
		done = 0;
		if (ret != -EIO || close_ret == -EIO || close_ret == -ETIMEDOUT) {
			ret = close_ret;
			cmd = EXYSWD_EXIT;
			res.a0 = exit_res.a0;
		}
	}

result:
	if (ret == -EIO || (cmd == EXYSWD_EXIT && ret == -ETIMEDOUT)) {
		exyswd_failure(trng, cmd, (s32)res.a0);
		if (cmd != EXYSWD_EXIT && (s32)res.a0 == EXYSWD_HEALTH_FAILURE) {
			ret = -EAGAIN;
			goto unlock;
		}
	} else if (ret == -ETIMEDOUT) {
		dev_warn_ratelimited(trng->dev, "ExyRNG SMC command %u timed out\n", cmd);
	} else if (!ret || (ret == -EAGAIN && done)) {
		trng->failures = 0;
	}

	if (ret == -EAGAIN || !ret)
		ret = done;
unlock:
	mutex_unlock(&trng->lock);
	return ret == -EBUSY && !wait ? 0 : ret;
}

static int exyswd_pm_notify(struct notifier_block *nb, unsigned long event, void *unused)
{
	struct exyswd_rng *trng = container_of(nb, struct exyswd_rng, pm_notifier);

	switch (event) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
		WRITE_ONCE(trng->pm_preparing, true);
		return NOTIFY_OK;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
		WRITE_ONCE(trng->pm_preparing, false);
		return NOTIFY_OK;
	default:
		return NOTIFY_DONE;
	}
}

static void exyswd_drain(struct exyswd_rng *trng)
{
	struct arm_smccc_res res;
	int ret;

	lockdep_assert_held(&trng->lock);
	/* One EXIT attempt. Firmware may still have a session if it fails. */
	ret = exyswd_close(trng, &res, false, true);
	if (ret == -EIO || ret == -EAGAIN)
		exyswd_failure(trng, EXYSWD_EXIT, (s32)res.a0);
}

static void exyswd_suspend(struct exyswd_rng *trng)
{
	WRITE_ONCE(trng->suspend_pending, true);
	mutex_lock(&trng->lock);
	exyswd_drain(trng);
	mutex_unlock(&trng->lock);
}

static void exyswd_resume(struct exyswd_rng *trng)
{
	mutex_lock(&trng->lock);
	/* The notifier may still hold off readers until the post-sleep event. */
	WRITE_ONCE(trng->suspend_pending, false);
	mutex_unlock(&trng->lock);
}

static void exyswd_stop(struct exyswd_rng *trng)
{
	WRITE_ONCE(trng->stop_pending, true);
	mutex_lock(&trng->lock);
	exyswd_drain(trng);
	trng->stopped = true;
	mutex_unlock(&trng->lock);
}

static int exyswd_register(struct exyswd_rng *trng,
			   int (*register_rng)(struct device *dev, struct hwrng *rng))
{
	struct device *dev = trng->dev;

	if (!of_match_device(exyswd_of_match, dev) || !of_device_is_available(dev->of_node))
		return -ENODEV;

	trng->rng.name = "exyswd_rng";
	trng->rng.read = exyswd_read;
	trng->rng.quality = 500;

	return register_rng(dev, &trng->rng);
}

#if IS_ENABLED(CONFIG_HW_RANDOM_EXYNOS_SWD)
static void exyswd_smc(struct exyswd_rng *trng, u32 fid, u32 cmd, u32 arg2, u32 arg3,
		       struct arm_smccc_res *res)
{
	unsigned long flags;

	local_irq_save(flags);
	dsb(sy);
	arm_smccc_smc(fid, cmd, arg2, arg3, 0, 0, 0, 0, res);
	local_irq_restore(flags);
}

static int exyswd_register_hwrng(struct device *dev, struct hwrng *rng)
{
	struct exyswd_rng *trng = container_of(rng, struct exyswd_rng, rng);
	int ret;

	trng->pm_notifier.notifier_call = exyswd_pm_notify;
	ret = register_pm_notifier(&trng->pm_notifier);
	if (ret)
		return ret;

	ret = devm_hwrng_register(dev, rng);
	if (ret)
		unregister_pm_notifier(&trng->pm_notifier);
	return ret;
}

static int exyswd_rng_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct exyswd_rng *trng;
	int ret;

	trng = devm_kzalloc(dev, sizeof(*trng), GFP_KERNEL);
	if (!trng)
		return -ENOMEM;

	mutex_init(&trng->lock);
	trng->dev = dev;
	trng->smc = exyswd_smc;
	platform_set_drvdata(pdev, trng);

	ret = exyswd_register(trng, exyswd_register_hwrng);
	if (ret)
		return ret;

	dev_info(dev, "ExyRNG: hwrng registered\n");
	return 0;
}

static int exyswd_rng_suspend(struct device *dev)
{
	exyswd_suspend(dev_get_drvdata(dev));
	return 0;
}

static int exyswd_rng_resume(struct device *dev)
{
	exyswd_resume(dev_get_drvdata(dev));
	return 0;
}

static void exyswd_rng_shutdown(struct platform_device *pdev)
{
	exyswd_stop(platform_get_drvdata(pdev));
}

static void exyswd_rng_remove(struct platform_device *pdev)
{
	struct exyswd_rng *trng = platform_get_drvdata(pdev);

	exyswd_stop(trng);
	unregister_pm_notifier(&trng->pm_notifier);
	/* The hwrng devres unregisters the stopped source before freeing it. */
}

static DEFINE_SIMPLE_DEV_PM_OPS(exyswd_rng_pm_ops, exyswd_rng_suspend, exyswd_rng_resume);

static struct platform_driver exyswd_rng_driver = {
	.probe = exyswd_rng_probe,
	.remove = exyswd_rng_remove,
	.shutdown = exyswd_rng_shutdown,
	.driver = {
		.name = "exyswd_rng",
		.of_match_table = exyswd_of_match,
		.pm = pm_sleep_ptr(&exyswd_rng_pm_ops),
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(exyswd_rng_driver);
#endif

#if IS_ENABLED(CONFIG_HW_RANDOM_EXYNOS_SWD_KUNIT_TEST)
#include "exyswd-rng-test.c"
#endif
