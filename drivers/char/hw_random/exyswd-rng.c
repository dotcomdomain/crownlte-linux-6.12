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
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/string.h>

#if IS_ENABLED(CONFIG_HW_RANDOM_EXYNOS_SWD)
#include <asm/barrier.h>
#endif

#define EXYSWD_SMC_RANDOM	0x82001012
#define EXYSWD_INIT		0
#define EXYSWD_EXIT		1
#define EXYSWD_GET_DATA		2

#define EXYSWD_RETRY		2
#define EXYSWD_HEALTH_FAILURE	4
#define EXYSWD_MAX_TRIES	20

struct exyswd_rng {
	struct hwrng rng;
	struct device *dev;
	void (*smc)(struct exyswd_rng *trng, u32 fid, u32 cmd, u32 arg2, u32 arg3,
		    struct arm_smccc_res *res);
	/* Serializes whole firmware transactions and system sleep. */
	struct mutex lock;
	bool active;
	bool suspended;
	bool disabled;
};

static void exyswd_disable(struct exyswd_rng *trng, u32 cmd, int status)
{
	if (!trng->disabled)
		dev_err(trng->dev, "ExyRNG disabled: SMC command %u status %d\n",
			cmd, status);
	trng->disabled = true;
}

static int exyswd_call(struct exyswd_rng *trng, u32 cmd,
		       struct arm_smccc_res *res, bool wait)
{
	int status, tries;

	lockdep_assert_held(&trng->lock);
	for (tries = 0; tries < EXYSWD_MAX_TRIES; tries++) {
		if (tries)
			usleep_range(50, 100);

		trng->smc(trng, EXYSWD_SMC_RANDOM, cmd, 0, 0, res);
		status = (s32)res->a0;
		if (!status)
			return 0;
		if (status != EXYSWD_RETRY) {
			exyswd_disable(trng, cmd, status);
			return -EIO;
		}
		if (!wait)
			return -EAGAIN;
	}

	if (cmd == EXYSWD_EXIT)
		exyswd_disable(trng, cmd, status);
	else
		dev_warn_ratelimited(trng->dev, "ExyRNG SMC command %u timed out\n", cmd);
	return -ETIMEDOUT;
}

static int exyswd_close(struct exyswd_rng *trng, bool wait)
{
	struct arm_smccc_res res;
	int ret;

	if (!trng->active)
		return 0;

	ret = exyswd_call(trng, EXYSWD_EXIT, &res, wait);
	/* Leave a nonblocking EXIT that needs a retry for the next read or suspend. */
	trng->active = ret == -EAGAIN;
	return ret;
}

static int exyswd_read(struct hwrng *rng, void *data, size_t max, bool wait)
{
	struct exyswd_rng *trng = container_of(rng, struct exyswd_rng, rng);
	struct arm_smccc_res res;
	size_t done = 0;
	int ret, close_ret;

	if (!max)
		return 0;

	if (wait)
		mutex_lock(&trng->lock);
	else if (!mutex_trylock(&trng->lock))
		return 0;

	if (trng->disabled) {
		ret = -EIO;
		goto unlock;
	}
	if (trng->suspended) {
		ret = wait ? -EBUSY : 0;
		goto unlock;
	}

	ret = exyswd_close(trng, wait);
	if (ret)
		goto unlock;

	ret = exyswd_call(trng, EXYSWD_INIT, &res, wait);
	/* Stock firmware may need EXIT even if INIT reports a health failure. */
	trng->active = !ret || (s32)res.a0 == EXYSWD_HEALTH_FAILURE;
	if (ret)
		goto close;

	while (done < max) {
		u32 words[2];
		size_t len;

		ret = exyswd_call(trng, EXYSWD_GET_DATA, &res, wait);
		if (ret)
			break;

		words[0] = (u32)res.a2;
		words[1] = (u32)res.a3;
		len = min(max - done, sizeof(words));
		memcpy((u8 *)data + done, words, len);
		done += len;
	}

close:
	close_ret = exyswd_close(trng, wait);
	if (close_ret == -EAGAIN)
		done = 0;
	else if (close_ret)
		ret = close_ret;

unlock:
	mutex_unlock(&trng->lock);
	if (ret == -EAGAIN)
		return done;
	return ret ? ret : (int)done;
}

/* Exercise the ordinary transaction once before letting the core credit data. */
static int exyswd_startup_check(struct exyswd_rng *trng)
{
	u32 sample[2];
	int ret;

	ret = exyswd_read(&trng->rng, sample, sizeof(sample), true);
	memzero_explicit(sample, sizeof(sample));
	if (ret < 0)
		return ret;
	return ret == sizeof(sample) ? 0 : -EIO;
}

static void exyswd_suspend(struct exyswd_rng *trng)
{
	mutex_lock(&trng->lock);
	exyswd_close(trng, true);
	trng->suspended = true;
	mutex_unlock(&trng->lock);
}

static void exyswd_resume(struct exyswd_rng *trng)
{
	mutex_lock(&trng->lock);
	/* The next read opens a fresh firmware session. */
	trng->suspended = false;
	mutex_unlock(&trng->lock);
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
	trng->rng.name = "exyswd_rng";
	trng->rng.read = exyswd_read;
	trng->rng.quality = 500;
	platform_set_drvdata(pdev, trng);

	ret = exyswd_startup_check(trng);
	if (ret)
		return dev_err_probe(dev, ret, "ExyRNG startup transaction failed\n");

	ret = devm_hwrng_register(dev, &trng->rng);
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

static DEFINE_SIMPLE_DEV_PM_OPS(exyswd_rng_pm_ops, exyswd_rng_suspend, exyswd_rng_resume);

static struct platform_driver exyswd_rng_driver = {
	.probe = exyswd_rng_probe,
	.driver = {
		.name = "exyswd_rng",
		.pm = pm_sleep_ptr(&exyswd_rng_pm_ops),
		.suppress_bind_attrs = true,
	},
};

static int __init exyswd_rng_init(void)
{
	struct platform_device *pdev;
	int ret;

	if (!of_machine_is_compatible("samsung,crownlte"))
		return 0;

	ret = platform_driver_register(&exyswd_rng_driver);
	if (ret)
		return ret;

	pdev = platform_device_register_simple("exyswd_rng", PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(pdev)) {
		platform_driver_unregister(&exyswd_rng_driver);
		return PTR_ERR(pdev);
	}

	return 0;
}
device_initcall(exyswd_rng_init);
#endif

#if IS_ENABLED(CONFIG_HW_RANDOM_EXYNOS_SWD_KUNIT_TEST)
#include "exyswd-rng-test.c"
#endif
