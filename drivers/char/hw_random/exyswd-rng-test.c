// SPDX-License-Identifier: GPL-2.0-only
/* Included from exyswd-rng.c to exercise the private transaction helpers. */
#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/iopoll.h>
#include <linux/kthread.h>
#include <linux/sched/task.h>

struct exyswd_step {
	u32 cmd;
	unsigned long status;
};

struct exyswd_mock {
	struct exyswd_rng trng;
	struct kunit *test;
	const struct exyswd_step *steps;
	size_t count;
	size_t next;
	ktime_t now;
	unsigned int step_ms;
	unsigned int backoffs;
	size_t pause_after;
	struct completion in_retry;
	struct completion release_retry;
	unsigned int registered;
};

static void exyswd_mock_smc(struct exyswd_rng *trng, u32 fid, u32 cmd, u32 arg2,
			    u32 arg3, struct arm_smccc_res *res)
{
	struct exyswd_mock *mock = container_of(trng, struct exyswd_mock, trng);
	struct kunit *test = mock->test;
	const struct exyswd_step *step;

	KUNIT_EXPECT_TRUE(test, mutex_is_locked(&trng->lock));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(trng->stopped));
	if (READ_ONCE(trng->pm_preparing) || READ_ONCE(trng->suspend_pending) ||
	    READ_ONCE(trng->stop_pending))
		KUNIT_EXPECT_EQ(test, cmd, 1);
	KUNIT_EXPECT_EQ(test, fid, 0x82001012);
	KUNIT_EXPECT_EQ(test, arg2, 0);
	KUNIT_EXPECT_EQ(test, arg3, 0);

	/* Keep an unexpected call safe even when the script has no steps left. */
	res->a0 = 1;
	KUNIT_EXPECT_LT(test, mock->next, mock->count);
	if (mock->next >= mock->count)
		return;
	step = &mock->steps[mock->next++];
	KUNIT_EXPECT_EQ(test, cmd, step->cmd);
	res->a0 = step->status;
	res->a1 = 0xdeadbeef;
	res->a2 = 0xfedcba9876543210UL;
	res->a3 = 0x0123456789abcdefUL;
	mock->now = ktime_add_ms(mock->now, mock->step_ms);

	if (mock->next == mock->pause_after) {
		complete(&mock->in_retry);
		KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&mock->release_retry, 2 * HZ),
				0);
	}
}

static ktime_t exyswd_mock_now(struct exyswd_rng *trng)
{
	struct exyswd_mock *mock = container_of(trng, struct exyswd_mock, trng);

	return mock->now;
}

static void exyswd_mock_backoff(struct exyswd_rng *trng)
{
	struct exyswd_mock *mock = container_of(trng, struct exyswd_mock, trng);

	mock->backoffs++;
}

static int exyswd_mock_register(struct device *dev, struct hwrng *rng)
{
	struct exyswd_rng *trng = container_of(rng, struct exyswd_rng, rng);
	struct exyswd_mock *mock = container_of(trng, struct exyswd_mock, trng);

	KUNIT_EXPECT_PTR_EQ(mock->test, dev, trng->dev);
	KUNIT_EXPECT_STREQ(mock->test, rng->name, "exyswd_rng");
	KUNIT_EXPECT_EQ(mock->test, rng->quality, 500);
	mock->registered++;
	return 0;
}

static void exyswd_script(struct kunit *test, const struct exyswd_step *steps,
			  size_t count)
{
	struct exyswd_mock *mock = test->priv;

	mock->steps = steps;
	mock->count = count;
	mock->next = 0;
}

static int exyswd_test_init(struct kunit *test)
{
	struct exyswd_mock *mock;

	mock = kunit_kzalloc(test, sizeof(*mock), GFP_KERNEL);
	if (!mock)
		return -ENOMEM;

	mock->trng.dev = kunit_device_register(test, "exyswd-rng-test");
	if (IS_ERR(mock->trng.dev))
		return PTR_ERR(mock->trng.dev);

	mock->test = test;
	mock->trng.smc = exyswd_mock_smc;
	mock->trng.test_now = exyswd_mock_now;
	mock->trng.test_backoff = exyswd_mock_backoff;
	mock->trng.pm_notifier.notifier_call = exyswd_pm_notify;
	mock->trng.rng.read = exyswd_read;
	mutex_init(&mock->trng.lock);
	init_completion(&mock->in_retry);
	init_completion(&mock->release_retry);
	test->priv = mock;
	return 0;
}

static void exyswd_test_exit(struct kunit *test)
{
	struct exyswd_mock *mock = test->priv;

	KUNIT_EXPECT_EQ(test, mock->next, mock->count);
}

static void exyswd_read_test(struct kunit *test)
{
	static const struct exyswd_step steps[] = {
		{ 0, 0 }, { 2, 0 }, { 2, 0 }, { 1, 0 },
	};
	const u32 expected[] = { 0x76543210, 0x89abcdef, 0x76543210 };
	struct exyswd_mock *mock = test->priv;
	struct hwrng *rng = &mock->trng.rng;
	u8 buf[sizeof(expected) + 2];

	memset(buf, 0x5a, sizeof(buf));
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, 0, true), 0);
	exyswd_script(test, steps, ARRAY_SIZE(steps));
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf + 1, sizeof(expected), true),
			sizeof(expected));
	KUNIT_EXPECT_MEMEQ(test, buf + 1, expected, sizeof(expected));
	KUNIT_EXPECT_EQ(test, buf[0], 0x5a);
	KUNIT_EXPECT_EQ(test, buf[sizeof(buf) - 1], 0x5a);
}

static void exyswd_retry_test(struct kunit *test)
{
	static const struct exyswd_step steps[] = {
		{ 0, 2 }, { 0, 0 }, { 2, 2 }, { 2, 0 }, { 1, 2 }, { 1, 0 },
	};
	struct exyswd_mock *mock = test->priv;
	struct hwrng *rng = &mock->trng.rng;
	u8 buf[8];

	exyswd_script(test, steps, ARRAY_SIZE(steps));
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), sizeof(buf));
}

static void exyswd_retry_limit_test(struct kunit *test)
{
	struct exyswd_mock *mock = test->priv;
	struct hwrng *rng = &mock->trng.rng;
	struct exyswd_step steps[53];
	u8 buf[8];
	int i;

	/* Fifty milliseconds of RETRY, followed by a healthy transaction. */
	mock->step_ms = 1;
	for (i = 0; i < 50; i++)
		steps[i] = (struct exyswd_step){ 0, 2 };
	steps[i++] = (struct exyswd_step){ 0, 0 };
	steps[i++] = (struct exyswd_step){ 2, 0 };
	steps[i] = (struct exyswd_step){ 1, 0 };

	exyswd_script(test, steps, ARRAY_SIZE(steps));
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, mock->next, 50);
	KUNIT_EXPECT_EQ(test, mock->backoffs, 49);
	KUNIT_EXPECT_EQ(test, mock->trng.failures, 0);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), sizeof(buf));
}

static void exyswd_of_gate_test(struct kunit *test)
{
	struct exyswd_mock *mock = test->priv;
	struct device *dev = mock->trng.dev;
	char compatible[] = "samsung,exynos9810-cryptomanager-trng";
	char disabled[] = "disabled";
	struct property status = {
		.name = "status",
		.value = disabled,
		.length = sizeof(disabled),
	};
	struct property match = {
		.name = "compatible",
		.value = compatible,
		.length = sizeof(compatible),
		.next = &status,
	};
	struct device_node node = { .properties = &match };

	KUNIT_EXPECT_EQ(test, exyswd_register(&mock->trng, exyswd_mock_register), -ENODEV);
	dev->of_node = &node;
	KUNIT_EXPECT_EQ(test, exyswd_register(&mock->trng, exyswd_mock_register), -ENODEV);
	node.properties = NULL;
	KUNIT_EXPECT_EQ(test, exyswd_register(&mock->trng, exyswd_mock_register), -ENODEV);
	dev->of_node = NULL;
	KUNIT_EXPECT_EQ(test, mock->registered, 0);
}

static void exyswd_register_unready_test(struct kunit *test)
{
	static const struct exyswd_step steps[] = {
		{ 0, 2 }, { 0, 0 }, { 2, 0 }, { 1, 0 },
	};
	struct exyswd_mock *mock = test->priv;
	struct device *dev = mock->trng.dev;
	struct hwrng *rng = &mock->trng.rng;
	char compatible[] = "samsung,exynos9810-cryptomanager-trng";
	struct property match = {
		.name = "compatible",
		.value = compatible,
		.length = sizeof(compatible),
	};
	struct device_node node = { .properties = &match };
	u8 buf[8];

	mock->step_ms = 50;
	exyswd_script(test, steps, ARRAY_SIZE(steps));
	dev->of_node = &node;
	KUNIT_EXPECT_EQ(test, exyswd_register(&mock->trng, exyswd_mock_register), 0);
	dev->of_node = NULL;
	KUNIT_EXPECT_EQ(test, mock->registered, 1);
	KUNIT_EXPECT_EQ(test, mock->next, 0);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), sizeof(buf));
}

static void exyswd_health_failure_test(struct kunit *test)
{
	static const struct exyswd_step steps[] = {
		{ 0, 0 }, { 2, 0 }, { 2, 4 }, { 1, 0 },
		{ 0, 0 }, { 2, 0 }, { 1, 0 },
	};
	struct exyswd_mock *mock = test->priv;
	struct hwrng *rng = &mock->trng.rng;
	u8 buf[16];

	exyswd_script(test, steps, ARRAY_SIZE(steps));
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -EAGAIN);
	KUNIT_EXPECT_EQ(test, mock->trng.failures, 1);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, 8, false), 8);
	KUNIT_EXPECT_EQ(test, mock->trng.failures, 0);
}

static void exyswd_failure_streak_test(struct kunit *test)
{
	struct exyswd_mock *mock = test->priv;
	struct hwrng *rng = &mock->trng.rng;
	struct exyswd_step *steps;
	size_t count = 0;
	u8 buf[8];
	int i;

	steps = kunit_kcalloc(test, 101, sizeof(*steps), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, steps);
	for (i = 0; i < 24; i++) {
		steps[count++] = (struct exyswd_step){ 0, 4 };
		steps[count++] = (struct exyswd_step){ 1, 0 };
	}
	steps[count++] = (struct exyswd_step){ 0, 0 };
	steps[count++] = (struct exyswd_step){ 2, 0 };
	steps[count++] = (struct exyswd_step){ 1, 0 };
	for (i = 0; i < 25; i++) {
		steps[count++] = (struct exyswd_step){ 0, 4 };
		steps[count++] = (struct exyswd_step){ 1, 0 };
	}

	exyswd_script(test, steps, count);
	for (i = 0; i < 24; i++)
		KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -EAGAIN);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), sizeof(buf));
	for (i = 0; i < 25; i++)
		KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -EAGAIN);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -EIO);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), false), -EIO);
}

static void exyswd_exit_failure_test(struct kunit *test)
{
	static const struct exyswd_step steps[] = {
		{ 0, 0 }, { 2, 0 }, { 1, 1 },
		{ 0, 0 }, { 2, 0 }, { 1, 2 },
		{ 0, 0 }, { 2, 0 }, { 1, 0 },
	};
	struct exyswd_mock *mock = test->priv;
	struct hwrng *rng = &mock->trng.rng;
	u8 buf[8];

	mock->step_ms = 50;
	exyswd_script(test, steps, ARRAY_SIZE(steps));
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -EIO);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, mock->trng.failures, 2);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), false), sizeof(buf));
	KUNIT_EXPECT_EQ(test, mock->trng.failures, 0);
}

static void exyswd_sleep_test(struct kunit *test)
{
	static const struct exyswd_step steps[] = {
		{ 0, 0 }, { 2, 0 }, { 1, 2 }, { 1, 0 },
		{ 0, 0 }, { 2, 0 }, { 1, 0 },
	};
	struct exyswd_mock *mock = test->priv;
	struct hwrng *rng = &mock->trng.rng;
	u8 buf[8];

	exyswd_script(test, steps, ARRAY_SIZE(steps));
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), false), 0);
	KUNIT_EXPECT_EQ(test, mock->next, 3);
	exyswd_suspend(&mock->trng);
	KUNIT_EXPECT_EQ(test, mock->next, 4);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), false), 0);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -EBUSY);
	KUNIT_EXPECT_EQ(test, mock->next, 4);
	exyswd_resume(&mock->trng);
	KUNIT_EXPECT_EQ(test, mock->next, 4);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), sizeof(buf));
}

static int exyswd_read_thread(void *data)
{
	struct exyswd_mock *mock = data;
	struct hwrng *rng = &mock->trng.rng;
	u8 buf[8];

	return rng->read(rng, buf, sizeof(buf), true);
}

static int exyswd_suspend_thread(void *data)
{
	struct exyswd_mock *mock = data;

	exyswd_suspend(&mock->trng);
	return 0;
}

static void exyswd_suspend_race_test(struct kunit *test)
{
	static const struct exyswd_step steps[] = {
		{ 0, 0 }, { 2, 2 }, { 2, 2 }, { 1, 0 },
	};
	struct exyswd_mock *mock = test->priv;
	struct task_struct *reader, *suspender = NULL;
	bool pending;
	int ret;

	mock->pause_after = 3;
	exyswd_script(test, steps, ARRAY_SIZE(steps));
	reader = kthread_create(exyswd_read_thread, mock, "exyswd-test-reader");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, reader);
	get_task_struct(reader);
	wake_up_process(reader);
	if (!wait_for_completion_timeout(&mock->in_retry, HZ)) {
		KUNIT_FAIL(test, "reader did not enter its retry loop");
		goto release;
	}

	suspender = kthread_create(exyswd_suspend_thread, mock, "exyswd-test-suspend");
	if (IS_ERR(suspender)) {
		KUNIT_FAIL(test, "could not start suspend thread");
		goto release;
	}
	get_task_struct(suspender);
	wake_up_process(suspender);
	ret = read_poll_timeout(READ_ONCE, pending, pending, 50, 500000, false,
				mock->trng.suspend_pending);
	KUNIT_EXPECT_EQ(test, ret, 0);

release:
	complete(&mock->release_retry);
	ret = kthread_stop(reader);
	KUNIT_EXPECT_EQ(test, ret, -EBUSY);
	put_task_struct(reader);
	if (!IS_ERR_OR_NULL(suspender)) {
		ret = kthread_stop(suspender);
		KUNIT_EXPECT_EQ(test, ret, 0);
		put_task_struct(suspender);
	}
	KUNIT_EXPECT_FALSE(test, mock->trng.active);
	KUNIT_EXPECT_EQ(test, mock->trng.failures, 0);
}

static void exyswd_pm_notifier_test(struct kunit *test)
{
	static const struct exyswd_step steps[] = {
		{ 0, 0 }, { 2, 2 }, { 2, 2 }, { 1, 0 },
		{ 0, 0 }, { 2, 0 }, { 1, 0 },
	};
	struct exyswd_mock *mock = test->priv;
	struct notifier_block *nb = &mock->trng.pm_notifier;
	struct hwrng *rng = &mock->trng.rng;
	struct task_struct *reader;
	u8 buf[8];
	int ret;

	mock->pause_after = 3;
	exyswd_script(test, steps, ARRAY_SIZE(steps));
	reader = kthread_create(exyswd_read_thread, mock, "exyswd-test-reader");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, reader);
	get_task_struct(reader);
	wake_up_process(reader);
	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&mock->in_retry, HZ), 0);

	KUNIT_EXPECT_EQ(test, nb->notifier_call(nb, PM_SUSPEND_PREPARE, NULL), NOTIFY_OK);
	complete(&mock->release_retry);
	ret = kthread_stop(reader);
	put_task_struct(reader);

	/* The freezer can start here, before any device suspend callback. */
	KUNIT_EXPECT_EQ(test, ret, -EBUSY);
	KUNIT_EXPECT_EQ(test, mock->backoffs, 1);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -EBUSY);
	KUNIT_EXPECT_EQ(test, mock->next, 3);
	KUNIT_EXPECT_TRUE(test, mock->trng.active);

	exyswd_suspend(&mock->trng);
	KUNIT_EXPECT_EQ(test, mock->next, 4);
	exyswd_resume(&mock->trng);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), false), 0);
	KUNIT_EXPECT_EQ(test, mock->next, 4);
	KUNIT_EXPECT_EQ(test, nb->notifier_call(nb, PM_POST_SUSPEND, NULL), NOTIFY_OK);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), sizeof(buf));
}

static void exyswd_shutdown_test(struct kunit *test)
{
	static const struct exyswd_step steps[] = {
		{ 0, 0 }, { 2, 0 }, { 1, 2 }, { 1, 2 },
	};
	struct exyswd_mock *mock = test->priv;
	struct hwrng *rng = &mock->trng.rng;
	u8 buf[8];

	exyswd_script(test, steps, ARRAY_SIZE(steps));
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), false), 0);
	exyswd_stop(&mock->trng);
	KUNIT_EXPECT_FALSE(test, mock->trng.active);
	KUNIT_EXPECT_EQ(test, mock->trng.failures, 1);
	KUNIT_EXPECT_EQ(test, mock->backoffs, 0);
	exyswd_stop(&mock->trng);
	exyswd_suspend(&mock->trng);
	exyswd_resume(&mock->trng);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), false), -ESHUTDOWN);
}

static void exyswd_nonblocking_test(struct kunit *test)
{
	static const struct exyswd_step steps[] = {
		{ 0, 2 },
		{ 0, 0 }, { 2, 0 }, { 2, 2 }, { 1, 0 },
		{ 0, 0 }, { 2, 0 }, { 1, 0 },
	};
	struct exyswd_mock *mock = test->priv;
	struct hwrng *rng = &mock->trng.rng;
	u8 buf[16];

	exyswd_script(test, steps, ARRAY_SIZE(steps));
	mutex_lock(&mock->trng.lock);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), false), 0);
	mutex_unlock(&mock->trng.lock);
	KUNIT_EXPECT_EQ(test, mock->next, 0);

	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), false), 0);
	KUNIT_EXPECT_EQ(test, mock->next, 1);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), false), 8);
	KUNIT_EXPECT_EQ(test, mock->next, 5);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, 8, false), 8);
}

static struct kunit_case exyswd_test_cases[] = {
	KUNIT_CASE(exyswd_read_test),
	KUNIT_CASE(exyswd_retry_test),
	KUNIT_CASE(exyswd_retry_limit_test),
	KUNIT_CASE(exyswd_of_gate_test),
	KUNIT_CASE(exyswd_register_unready_test),
	KUNIT_CASE(exyswd_health_failure_test),
	KUNIT_CASE(exyswd_failure_streak_test),
	KUNIT_CASE(exyswd_exit_failure_test),
	KUNIT_CASE(exyswd_sleep_test),
	KUNIT_CASE(exyswd_suspend_race_test),
	KUNIT_CASE(exyswd_pm_notifier_test),
	KUNIT_CASE(exyswd_shutdown_test),
	KUNIT_CASE(exyswd_nonblocking_test),
	{}
};

static struct kunit_suite exyswd_test_suite = {
	.name = "exyswd-rng",
	.init = exyswd_test_init,
	.exit = exyswd_test_exit,
	.test_cases = exyswd_test_cases,
};

kunit_test_suite(exyswd_test_suite);
