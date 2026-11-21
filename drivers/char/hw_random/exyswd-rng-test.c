// SPDX-License-Identifier: GPL-2.0-only
/* Included from exyswd-rng.c to exercise the private transaction helpers. */
#include <kunit/device.h>
#include <kunit/test.h>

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
};

static void exyswd_mock_smc(struct exyswd_rng *trng, u32 fid, u32 cmd, u32 arg2,
			    u32 arg3, struct arm_smccc_res *res)
{
	struct exyswd_mock *mock = container_of(trng, struct exyswd_mock, trng);
	struct kunit *test = mock->test;
	const struct exyswd_step *step;

	KUNIT_EXPECT_TRUE(test, mutex_is_locked(&trng->lock));
	KUNIT_EXPECT_FALSE(test, trng->suspended);
	KUNIT_EXPECT_EQ(test, fid, 0x82001012);
	KUNIT_EXPECT_EQ(test, arg2, 0);
	KUNIT_EXPECT_EQ(test, arg3, 0);

	/* Keep an unexpected call safe even when the script has no steps left. */
	res->a0 = 1;
	KUNIT_ASSERT_LT(test, mock->next, mock->count);
	step = &mock->steps[mock->next++];
	KUNIT_EXPECT_EQ(test, cmd, step->cmd);
	res->a0 = step->status;
	res->a1 = 0xdeadbeef;
	res->a2 = 0xfedcba9876543210UL;
	res->a3 = 0x0123456789abcdefUL;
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
	mock->trng.rng.read = exyswd_read;
	mutex_init(&mock->trng.lock);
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
	struct exyswd_step steps[23];
	u8 buf[8];
	int i;

	for (i = 0; i < 20; i++)
		steps[i] = (struct exyswd_step){ 0, 2 };
	steps[i++] = (struct exyswd_step){ 0, 0 };
	steps[i++] = (struct exyswd_step){ 2, 0 };
	steps[i] = (struct exyswd_step){ 1, 0 };

	exyswd_script(test, steps, ARRAY_SIZE(steps));
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, mock->next, 20);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), sizeof(buf));
}

static void exyswd_startup_test(struct kunit *test)
{
	static const struct exyswd_step steps[] = {
		{ 0, 0 }, { 2, 2 }, { 2, 0 }, { 1, 0 },
	};
	struct exyswd_mock *mock = test->priv;

	exyswd_script(test, steps, ARRAY_SIZE(steps));
	KUNIT_EXPECT_EQ(test, exyswd_startup_check(&mock->trng), 0);
	KUNIT_EXPECT_FALSE(test, mock->trng.active);
}

static void exyswd_startup_failure_test(struct kunit *test)
{
	static const struct exyswd_step steps[] = {
		{ 0, 0 }, { 2, 0xc }, { 1, 0 },
	};
	struct exyswd_mock *mock = test->priv;
	struct hwrng *rng = &mock->trng.rng;
	u8 buf[8];

	exyswd_script(test, steps, ARRAY_SIZE(steps));
	KUNIT_EXPECT_EQ(test, exyswd_startup_check(&mock->trng), -EIO);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -EIO);
}

static void exyswd_health_failure_test(struct kunit *test)
{
	static const struct exyswd_step steps[] = {
		{ 0, 0 }, { 2, 0 }, { 2, 4 }, { 1, 0 },
	};
	struct exyswd_mock *mock = test->priv;
	struct hwrng *rng = &mock->trng.rng;
	u8 buf[16];

	exyswd_script(test, steps, ARRAY_SIZE(steps));
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -EIO);
	exyswd_suspend(&mock->trng);
	exyswd_resume(&mock->trng);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), false), -EIO);
}

static void exyswd_init_failure_test(struct kunit *test)
{
	static const struct exyswd_step steps[] = {
		{ 0, 4 }, { 1, 0 },
	};
	struct exyswd_mock *mock = test->priv;
	struct hwrng *rng = &mock->trng.rng;
	u8 buf[8];

	exyswd_script(test, steps, ARRAY_SIZE(steps));
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -EIO);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -EIO);
}

static void exyswd_exit_failure_test(struct kunit *test)
{
	static const struct exyswd_step steps[] = {
		{ 0, 0 }, { 2, 0 }, { 1, 1 },
	};
	struct exyswd_mock *mock = test->priv;
	struct hwrng *rng = &mock->trng.rng;
	u8 buf[8];

	exyswd_script(test, steps, ARRAY_SIZE(steps));
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -EIO);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), false), -EIO);
}

static void exyswd_sleep_test(struct kunit *test)
{
	static const struct exyswd_step steps[] = {
		{ 0, 0 }, { 2, 0 }, { 1, 2 }, { 1, 2 }, { 1, 0 },
		{ 0, 0 }, { 2, 0 }, { 1, 0 },
	};
	struct exyswd_mock *mock = test->priv;
	struct hwrng *rng = &mock->trng.rng;
	u8 buf[8];

	exyswd_script(test, steps, ARRAY_SIZE(steps));
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), false), 0);
	KUNIT_EXPECT_EQ(test, mock->next, 3);
	exyswd_suspend(&mock->trng);
	KUNIT_EXPECT_EQ(test, mock->next, 5);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), false), 0);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), -EBUSY);
	KUNIT_EXPECT_EQ(test, mock->next, 5);
	exyswd_resume(&mock->trng);
	KUNIT_EXPECT_EQ(test, mock->next, 5);
	KUNIT_EXPECT_EQ(test, rng->read(rng, buf, sizeof(buf), true), sizeof(buf));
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
	KUNIT_CASE(exyswd_startup_test),
	KUNIT_CASE(exyswd_startup_failure_test),
	KUNIT_CASE(exyswd_health_failure_test),
	KUNIT_CASE(exyswd_init_failure_test),
	KUNIT_CASE(exyswd_exit_failure_test),
	KUNIT_CASE(exyswd_sleep_test),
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
