/*
 * Copyright (c) 2016 Samsung Electronics Co., Ltd.
 *		http://www.samsung.com
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/init.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <soc/samsung/acpm_mfd.h>
#include <soc/samsung/crownlte_backoff.h>
#include <soc/samsung/crownlte_loglimit.h>
#include <soc/samsung/acpm_ipc_ctrl.h>

static struct device_node *acpm_mfd_node;
static int __init exynos9810_acpm_mfd_channel_init(void)
{
	static const char * const compats[] = {
		"samsung,exynos9810-s2mps18-acpm",
		"samsung,exynos9810-acpm-pmic-client",
		"samsung,s2mps18mfd",
	};
	struct device_node *np;
	int i;

	/* First available node wins; a disabled one must not hide the next. */
	for (i = 0; i < ARRAY_SIZE(compats); i++) {
		for_each_compatible_node(np, NULL, compats[i]) {
			if (of_device_is_available(np)) {
				acpm_mfd_node = np;
				return 0;
			}
		}
	}
	return -ENODEV;
}
fs_initcall(exynos9810_acpm_mfd_channel_init);

/*
 * Write gate. Every PMIC write on this phone goes through the three write
 * entry points below (4.9 had no other AP path to the S2MPS18: SPEEDY is
 * driven by the APM firmware). The default policy is all zero = refuse.
 */
static DEFINE_SPINLOCK(acpm_mfd_policy_lock);
static struct acpm_mfd_write_policy acpm_mfd_policy;
static bool acpm_mfd_policy_sealed;

int exynos_acpm_mfd_seal_write_policy(const struct acpm_mfd_write_policy *policy)
{
	unsigned long flags;
	int ret = 0;

	if (!policy)
		return -EINVAL;

	spin_lock_irqsave(&acpm_mfd_policy_lock, flags);
	if (acpm_mfd_policy_sealed)
		ret = -EBUSY;
	else {
		acpm_mfd_policy = *policy;
		acpm_mfd_policy_sealed = true;
	}
	spin_unlock_irqrestore(&acpm_mfd_policy_lock, flags);

	if (ret)
		pr_err(ACPM_MFD_PREFIX "write policy already sealed\n");
	else
		pr_info(ACPM_MFD_PREFIX "write policy sealed: rtc_reg_mask=%#010x update_reg=%#04x forbidden=%#04x exact=%d base=%#04x strobes=%#04x g3d_rail=%d touch_rails=%d codec_rail=%d shub_rail=%d irq_masks=%d (other TOP/PMIC writes always refused)\n",
			policy->rtc_reg_mask, policy->update_reg,
			policy->update_forbidden, policy->update_exact,
			policy->update_base, policy->update_strobes,
			policy->g3d_rail, policy->touch_rails,
			policy->codec_rail, policy->shub_rail,
			policy->irq_masks);
	if (!ret)
		pr_info(ACPM_MFD_PREFIX "microSD rail requests (gate G-SD) %s, NFC rail requests (gate G-NFC-PWR) %s\n",
			policy->sd_rails ? "ALLOWED" : "refused",
			policy->nfc_rail ? "ALLOWED" : "refused");
	return ret;
}

/* -EAGAIN until a policy is sealed, then 1 if touch rail updates are allowed. */
int exynos_acpm_mfd_touch_rails_policy(void)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&acpm_mfd_policy_lock, flags);
	ret = !acpm_mfd_policy_sealed ? -EAGAIN : acpm_mfd_policy.touch_rails;
	spin_unlock_irqrestore(&acpm_mfd_policy_lock, flags);
	return ret;
}

/* -EAGAIN until a policy is sealed, then 1 if LDO34 (codec DCVDD) updates are allowed. */
int exynos_acpm_mfd_codec_rail_policy(void)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&acpm_mfd_policy_lock, flags);
	ret = !acpm_mfd_policy_sealed ? -EAGAIN : acpm_mfd_policy.codec_rail;
	spin_unlock_irqrestore(&acpm_mfd_policy_lock, flags);
	return ret;
}

/* -EAGAIN until a policy is sealed, then 1 if the microSD rails (G-SD) are allowed. */
int exynos_acpm_mfd_sd_rails_policy(void)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&acpm_mfd_policy_lock, flags);
	ret = !acpm_mfd_policy_sealed ? -EAGAIN : acpm_mfd_policy.sd_rails;
	spin_unlock_irqrestore(&acpm_mfd_policy_lock, flags);
	return ret;
}

/* -EAGAIN until a policy is sealed, then 1 if the NFC rail (G-NFC-PWR) is allowed. */
int exynos_acpm_mfd_nfc_rail_policy(void)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&acpm_mfd_policy_lock, flags);
	ret = !acpm_mfd_policy_sealed ? -EAGAIN : acpm_mfd_policy.nfc_rail;
	spin_unlock_irqrestore(&acpm_mfd_policy_lock, flags);
	return ret;
}

/* -EAGAIN until a policy is sealed, then 1 if LDO37 (sensor hub) updates are allowed. */
int exynos_acpm_mfd_shub_rail_policy(void)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&acpm_mfd_policy_lock, flags);
	ret = !acpm_mfd_policy_sealed ? -EAGAIN : acpm_mfd_policy.shub_rail;
	spin_unlock_irqrestore(&acpm_mfd_policy_lock, flags);
	return ret;
}

static bool acpm_mfd_write_allowed(const char *op, u16 type, u8 reg, int count,
				   const u8 *vals, void *caller)
{
	struct acpm_mfd_write_policy p;
	unsigned long flags;
	unsigned int r;
	int i;

	spin_lock_irqsave(&acpm_mfd_policy_lock, flags);
	p = acpm_mfd_policy;
	spin_unlock_irqrestore(&acpm_mfd_policy_lock, flags);

	if (count < 1 || count > 8 || !vals)
		goto deny;
	/* sleep-1 OWNER GATE S-RTC: exact IRQ-mask register/value pairs */
	if (type != ACPM_MFD_TYPE_RTC) {
		if (p.irq_masks && count == 1 &&
		    acpm_mfd_irq_mask_write_ok(type, reg, vals[0]))
			return true;
		goto deny;
	}
	for (i = 0; i < count; i++) {
		r = reg + i;
		if (r >= 32 || !(p.rtc_reg_mask & BIT(r)))
			goto deny;
		if (r == p.update_reg && (vals[i] & p.update_forbidden))
			goto deny;
		if (r == p.update_reg && p.update_exact &&
		    (vals[i] & ~p.update_strobes) != p.update_base)
			goto deny;
	}
	return true;

deny:
	pr_warn_ratelimited(ACPM_MFD_PREFIX "refused %s type=%#x reg=%#04x count=%d from %pS\n",
			    op, type, reg, count, caller);
	return false;
}

static int acpm_mfd_request_channel(unsigned int *id, unsigned int *size)
{
	int ret = acpm_ipc_request_channel(acpm_mfd_node, NULL, id, size);
	if (ret)
		return ret;
	if (*id != 2 || *size != 4 * sizeof(u32)) {
		acpm_ipc_release_channel(acpm_mfd_node, *id);
		return -EPROTO;
	}
	return 0;
}


/* A read-only supplier snapshot. NULL handler does not register a callback. */
bool exynos_acpm_mfd_is_ready(void)
{
	unsigned int channel = 0, size = 0;
	return !acpm_ipc_request_channel(acpm_mfd_node, NULL, &channel, &size) &&
		channel == 2 && size == 4 * sizeof(u32);
}

int exynos_acpm_read_reg(u16 type, u8 reg, u8 *dest)
{
	unsigned int channel_num = 0, size = 0;
	struct ipc_config config;
	unsigned int command[4] = {0,};
	int ret = 0;

	if (!dest)
		return -EINVAL;

	if (!acpm_mfd_request_channel(&channel_num, &size)) {
		config.cmd = command;
		config.cmd[0] = set_protocol(type, TYPE) | set_protocol(reg, REG);
		config.cmd[1] = set_protocol(FUNC_READ, FUNC);
		config.response = true;
		config.indirection = false;

		ACPM_MFD_PRINT("%s - addr: 0x%03x\n",
				__func__, set_protocol(type, TYPE) | set_protocol(reg, REG));

		ret = acpm_ipc_send_data(channel_num, &config);
		if (ret) {
			pr_err(ACPM_MFD_PREFIX "%s - acpm_ipc_send_data fail.\n", __func__);
			/* int15: the channel request is released on every path */
			acpm_ipc_release_channel(acpm_mfd_node, channel_num);
			return ret;
		}

		*dest = read_protocol(config.cmd[1], DEST);
		ret = read_protocol(config.cmd[1], RETURN);
		if (ret) {
			pr_err(ACPM_MFD_PREFIX "%s - APM's speedy_rx fail.\n", __func__);
			acpm_ipc_release_channel(acpm_mfd_node, channel_num);
			return -EREMOTEIO;
		}

		ACPM_MFD_PRINT("%s - data = 0x%02x ret = 0x%02x\n",
						__func__, *dest, ret);

		acpm_ipc_release_channel(acpm_mfd_node, channel_num);
	} else {
		pr_err(ACPM_MFD_PREFIX "%s ipc request_channel fail, id:%u, size:%u\n",
				__func__, channel_num, size);
		ret = -EBUSY;
	}

	return ret;
}

int exynos_acpm_bulk_read(u16 type, u8 reg, int count, u8 *buf)
{
	unsigned int channel_num = 0, size = 0;
	struct ipc_config config;
	unsigned int command[4] = {0,};
	int i, ret = 0;

	if (!buf || count < 1 || count > 8)
		return -EINVAL;

	if (!acpm_mfd_request_channel(&channel_num, &size)) {
		config.cmd = command;
		config.cmd[0] = set_protocol(type, TYPE) | set_protocol(reg, REG);
		config.cmd[1] = set_protocol(FUNC_BULK_READ, FUNC) | set_protocol(count, CNT);
		config.response = true;
		config.indirection = false;

		ACPM_MFD_PRINT("%s - addr: 0x%03x\n",
				__func__, set_protocol(type, TYPE) | set_protocol(reg, REG));

		ret = acpm_ipc_send_data(channel_num, &config);
		if (ret) {
			pr_err(ACPM_MFD_PREFIX "%s - acpm_ipc_send_data fail.\n", __func__);
			acpm_ipc_release_channel(acpm_mfd_node, channel_num);
			return ret;
		}

		ret = read_protocol(config.cmd[1], RETURN);
		if (ret) {
			pr_err(ACPM_MFD_PREFIX "%s - APM's speedy_rx fail.\n", __func__);
			acpm_ipc_release_channel(acpm_mfd_node, channel_num);
			return -EREMOTEIO;
		}

		for (i = 0; i < count; i++) {
			if (i < 4)
				buf[i] = read_bulk_protocol(config.cmd[2], BULK_VAL, i);
			else
				buf[i] = read_bulk_protocol(config.cmd[3], BULK_VAL , i - 4);
		}

		acpm_ipc_release_channel(acpm_mfd_node, channel_num);
	} else {
		pr_err(ACPM_MFD_PREFIX "%s ipc request_channel fail, id:%u, size:%u\n",
				__func__, channel_num, size);
		ret = -EBUSY;
	}

	return ret;
}

int exynos_acpm_write_reg(u16 type, u8 reg, u8 value)
{
	unsigned int channel_num = 0, size = 0;
	struct ipc_config config;
	unsigned int command[4] = {0,};
	int ret = 0;

	if (!acpm_mfd_write_allowed("write", type, reg, 1, &value,
				    __builtin_return_address(0)))
		return -EPERM;

	if (!acpm_mfd_request_channel(&channel_num, &size)) {
		config.cmd = command;
		config.cmd[0] = set_protocol(type, TYPE) | set_protocol(reg, REG);
		config.cmd[1] = set_protocol(FUNC_WRITE, FUNC) | set_protocol(value, WRITE_VAL);
		config.response = true;
		config.indirection = false;

		ACPM_MFD_PRINT("%s - addr: 0x%03x val: 0x%02x\n",
				__func__, set_protocol(type, TYPE) | set_protocol(reg, REG), value);

		ret = acpm_ipc_send_data(channel_num, &config);
		if (ret) {
			pr_err(ACPM_MFD_PREFIX "%s - acpm_ipc_send_data fail.\n", __func__);
			acpm_ipc_release_channel(acpm_mfd_node, channel_num);
			return ret;
		}

		ret = read_protocol(config.cmd[1], RETURN);
		if (ret) {
			pr_err(ACPM_MFD_PREFIX "%s - APM's speedy_tx fail.\n", __func__);
			acpm_ipc_release_channel(acpm_mfd_node, channel_num);
			return -EREMOTEIO;
		}

		ACPM_MFD_PRINT("%s - read(ret) val: 0x%02x\n", __func__, ret);

		acpm_ipc_release_channel(acpm_mfd_node, channel_num);
	} else {
		pr_err(ACPM_MFD_PREFIX "%s ipc request_channel fail, id:%u, size:%u\n",
				__func__, channel_num, size);
		ret = -EBUSY;
	}

	return ret;
}

int exynos_acpm_bulk_write(u16 type, u8 reg, int count, u8 *buf)
{
	unsigned int channel_num = 0, size = 0;
	struct ipc_config config;
	unsigned int command[4] = {0,};
	int ret = 0;
	int i;

	if (!buf || count < 1 || count > 8)
		return -EINVAL;

	if (!acpm_mfd_write_allowed("bulk_write", type, reg, count, buf,
				    __builtin_return_address(0)))
		return -EPERM;

	if (!acpm_mfd_request_channel(&channel_num, &size)) {
		config.cmd = command;
		config.cmd[0] = set_protocol(type, TYPE) | set_protocol(reg, REG);
		config.cmd[1] = set_protocol(FUNC_BULK_WRITE, FUNC) | set_protocol(count, CNT);
		config.response = true;
		config.indirection = false;

		ACPM_MFD_PRINT("%s - addr: 0x%03x\n cnt: 0x%02x\n",
				__func__, set_protocol(type, TYPE) | set_protocol(reg, REG), count);

		for (i = 0; i < count; i++) {
			if (i < 4)
				config.cmd[2] |= set_bulk_protocol(buf[i], BULK_VAL, i);
			else
				config.cmd[3] |= set_bulk_protocol(buf[i], BULK_VAL, i - 4);
		}

		ret = acpm_ipc_send_data(channel_num, &config);
		if (ret) {
			pr_err(ACPM_MFD_PREFIX "%s - acpm_ipc_send_data fail.\n", __func__);
			acpm_ipc_release_channel(acpm_mfd_node, channel_num);
			return ret;
		}

		ret = read_protocol(config.cmd[1], RETURN);
		if (ret) {
			pr_err(ACPM_MFD_PREFIX "%s - APM's speedy_tx fail.\n", __func__);
			acpm_ipc_release_channel(acpm_mfd_node, channel_num);
			return -EREMOTEIO;
		}

		acpm_ipc_release_channel(acpm_mfd_node, channel_num);
	} else {
		pr_err(ACPM_MFD_PREFIX "%s ipc request_channel fail, id:%u, size:%u\n",
				__func__, channel_num, size);
		ret = -EBUSY;
	}

	return ret;
}

/* Exactly the two 4.9 cal_pd_control() G3D rail requests, see acpm_mfd.h. */
static bool acpm_mfd_g3d_rail_allowed(u16 type, u8 reg, u8 value, u8 mask)
{
	unsigned long flags;
	bool allowed;

	if (type != ACPM_MFD_TYPE_G3D_RAIL || reg != ACPM_MFD_G3D_RAIL_REG ||
	    mask != ACPM_MFD_G3D_RAIL_MASK ||
	    (value != ACPM_MFD_G3D_RAIL_ON && value != ACPM_MFD_G3D_RAIL_OFF))
		return false;
	spin_lock_irqsave(&acpm_mfd_policy_lock, flags);
	allowed = acpm_mfd_policy_sealed && acpm_mfd_policy.g3d_rail;
	spin_unlock_irqrestore(&acpm_mfd_policy_lock, flags);
	return allowed;
}

/*
 * The four touch rail requests, see acpm_mfd.h. Exact match on all of
 * type, reg, value and mask.
 */
static bool acpm_mfd_touch_rail_request(u16 type, u8 reg, u8 value, u8 mask)
{
	if (type != ACPM_MFD_TYPE_PMIC || mask != ACPM_MFD_TOUCH_RAIL_MASK)
		return false;
	if (reg == ACPM_MFD_TOUCH_L35_REG)
		return value == ACPM_MFD_TOUCH_L35_ON ||
		       value == ACPM_MFD_TOUCH_RAIL_OFF;
	if (reg == ACPM_MFD_TOUCH_L43_REG)
		return value == ACPM_MFD_TOUCH_L43_ON ||
		       value == ACPM_MFD_TOUCH_RAIL_OFF;
	return false;
}

static DEFINE_MUTEX(acpm_mfd_touch_lock);	/* read-check-update, on counts */
static unsigned int acpm_mfd_touch_l35_on, acpm_mfd_touch_l43_on;

static bool acpm_mfd_touch_mode_ok(u8 v, u8 vsel, u8 on)
{
	u8 mode = v & ACPM_MFD_TOUCH_RAIL_MASK;

	return (v & ACPM_MFD_TOUCH_VSEL_MASK) == vsel &&
	       (mode == ACPM_MFD_TOUCH_RAIL_OFF || mode == on);
}

/* Caller holds acpm_mfd_touch_lock. Reads 0x6c and 0x74 before every update. */
static int acpm_mfd_touch_rail_check(u8 reg, u8 value)
{
	const char *why;
	u8 l35 = 0, l43 = 0;
	int ret;

	ret = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, ACPM_MFD_TOUCH_L35_REG, &l35);
	if (!ret)
		ret = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC,
					   ACPM_MFD_TOUCH_L43_REG, &l43);
	if (ret) {
		pr_err(ACPM_MFD_PREFIX "touch rail reg %#04x val %#04x refused: precheck read failed %d\n",
		       reg, value, ret);
		return ret;
	}

	if (reg == ACPM_MFD_TOUCH_L35_REG && value == ACPM_MFD_TOUCH_L35_ON) {
		why = "LDO35 not vsel 0x2c with mode 00/10";
		if (!acpm_mfd_touch_mode_ok(l35, ACPM_MFD_TOUCH_L35_VSEL,
					    ACPM_MFD_TOUCH_L35_ON))
			goto deny;
		why = "LDO35 on-request limit reached";
		if (acpm_mfd_touch_l35_on >= ACPM_MFD_TOUCH_MAX_ON)
			goto deny;
		acpm_mfd_touch_l35_on++;
	} else if (reg == ACPM_MFD_TOUCH_L43_REG &&
		   value == ACPM_MFD_TOUCH_L43_ON) {
		why = "LDO35 not on (0x6c != 0xac)";
		if (l35 != (ACPM_MFD_TOUCH_L35_VSEL | ACPM_MFD_TOUCH_L35_ON))
			goto deny;
		why = "LDO43 not vsel 0x30 with mode 00/11";
		if (!acpm_mfd_touch_mode_ok(l43, ACPM_MFD_TOUCH_L43_VSEL,
					    ACPM_MFD_TOUCH_L43_ON))
			goto deny;
		why = "LDO43 on-request limit reached";
		if (acpm_mfd_touch_l43_on >= ACPM_MFD_TOUCH_MAX_ON)
			goto deny;
		acpm_mfd_touch_l43_on++;
	} else if (reg == ACPM_MFD_TOUCH_L35_REG) {
		why = "LDO43 still on (off order is LDO43, then LDO35)";
		if (l43 & ACPM_MFD_TOUCH_RAIL_MASK)
			goto deny;
	}
	/* LDO43 off needs no precondition: AVDD may always go first. */
	return 0;

deny:
	pr_err(ACPM_MFD_PREFIX "touch rail reg %#04x val %#04x refused: %s (0x6c=%#04x 0x74=%#04x)\n",
	       reg, value, why, l35, l43);
	return -EPERM;
}

/* The two LDO34 requests, see acpm_mfd.h. Exact match on type, reg, value, mask. */
static bool acpm_mfd_codec_rail_request(u16 type, u8 reg, u8 value, u8 mask)
{
	return type == ACPM_MFD_TYPE_PMIC && reg == ACPM_MFD_CODEC_L34_REG &&
	       mask == ACPM_MFD_CODEC_RAIL_MASK &&
	       (value == ACPM_MFD_CODEC_L34_ON || value == ACPM_MFD_CODEC_RAIL_OFF);
}

/*
 * integration-8 r1: per-rail counters (rail_stats, s2mps18-acpm.c) and
 * bounded routine logging. Each rail's counters are updated under its
 * mutex. Successful on/off lines: the first ACPM_MFD_RAIL_LOG_FIRST at
 * info, then debug with an hourly summary; failures and refusals always.
 */
#define ACPM_MFD_RAIL_LOG_FIRST		16

struct acpm_mfd_rail_stat {
	unsigned long on, off, failed, backoff, refused;
};

/* r2 (Sol R1-S1): by outcome; -EBUSY is also an ACPM transport failure */
static void acpm_mfd_rail_count(struct acpm_mfd_rail_stat *st, bool on,
				enum acpm_mfd_rail_outcome o)
{
	switch (o) {
	case ACPM_MFD_RAIL_OK:
		if (on)
			st->on++;
		else
			st->off++;
		break;
	case ACPM_MFD_RAIL_BACKOFF:
		st->backoff++;
		break;
	case ACPM_MFD_RAIL_REFUSED:
		st->refused++;
		break;
	default:		/* FAILED, UNSAFE */
		st->failed++;
		break;
	}
}

static struct crownlte_loglimit acpm_mfd_codec_ll =
	CROWNLTE_LOGLIMIT_INIT("ACPM-MFD codec rail (LDO34) on/off updates", ACPM_MFD_RAIL_LOG_FIRST);
static struct crownlte_loglimit acpm_mfd_codec_wait_ll =
	CROWNLTE_LOGLIMIT_INIT("ACPM-MFD codec rail (LDO34) off-to-on waits", ACPM_MFD_RAIL_LOG_FIRST);
static struct crownlte_loglimit acpm_mfd_shub_ll =
	CROWNLTE_LOGLIMIT_INIT("ACPM-MFD shub rail (LDO37) on/off updates", ACPM_MFD_RAIL_LOG_FIRST);

static DEFINE_MUTEX(acpm_mfd_codec_lock);	/* read-check-update-verify, on rate */
static struct acpm_mfd_rail_stat acpm_mfd_codec_stat;	/* under acpm_mfd_codec_lock */
static unsigned int acpm_mfd_codec_on;	/* "on" requests past precheck and rate limit */
/* integration-8: "on" requests rate-limited with backoff, never a per-boot end */
static struct crownlte_backoff acpm_mfd_codec_on_rl =
	CROWNLTE_BACKOFF_INIT(ACPM_MFD_CODEC_ON_BURST, ACPM_MFD_CODEC_ON_WINDOW_MS,
			      ACPM_MFD_CODEC_ON_BACKOFF_MS, ACPM_MFD_CODEC_ON_BACKOFF_MAX_MS);
static bool acpm_mfd_codec_unsafe;	/* off not confirmed once: latched for the boot */
static bool acpm_mfd_codec_closed;	/* shutdown: no "on" request for the rest of the boot */
static ktime_t acpm_mfd_codec_last_off;	/* last confirmed off; 0 = none in this boot */

/* Caller holds acpm_mfd_codec_lock. Keep the off-to-on interval of 4.9. */
static void acpm_mfd_codec_off_on_wait(void)
{
	s64 left;

	if (!acpm_mfd_codec_last_off)
		return;
	left = ACPM_MFD_CODEC_OFF_ON_US -
	       ktime_us_delta(ktime_get(), acpm_mfd_codec_last_off);
	if (left <= 0)
		return;
	if (crownlte_loglimit(&acpm_mfd_codec_wait_ll))
		pr_info(ACPM_MFD_PREFIX "codec rail: LDO34 on waits %lld us (off-to-on %u us)\n",
			left, ACPM_MFD_CODEC_OFF_ON_US);
	else
		pr_debug(ACPM_MFD_PREFIX "codec rail: LDO34 on waits %lld us (off-to-on %u us)\n",
			 left, ACPM_MFD_CODEC_OFF_ON_US);
	fsleep((unsigned long)left);
}

/* true once an LDO34 off could not be confirmed (see acpm_mfd.h) */
bool exynos_acpm_mfd_codec_rail_unsafe(void)
{
	bool unsafe;

	mutex_lock(&acpm_mfd_codec_lock);
	unsafe = acpm_mfd_codec_unsafe;
	mutex_unlock(&acpm_mfd_codec_lock);
	return unsafe;
}

/*
 * Shutdown (Sol R3 A3): from now on every "on" request is refused, so the
 * final off of the shutdown cannot be undone by a later resume of the
 * codec (e.g. the A3 self-test work during a reboot). Taken under the
 * codec-rail mutex: an "on" already in progress finishes first, and the
 * caller's final off then runs after it. Off requests stay allowed.
 */
void exynos_acpm_mfd_codec_rail_close(void)
{
	mutex_lock(&acpm_mfd_codec_lock);
	acpm_mfd_codec_closed = true;
	mutex_unlock(&acpm_mfd_codec_lock);
	pr_info(ACPM_MFD_PREFIX "codec rail: closed for shutdown, LDO34 on requests refused from now on\n");
}

/* "on" requests that passed the precheck and the rate limit in this boot (A3 self-test report) */
unsigned int exynos_acpm_mfd_codec_rail_on_count(void)
{
	unsigned int n;

	mutex_lock(&acpm_mfd_codec_lock);
	n = acpm_mfd_codec_on;
	mutex_unlock(&acpm_mfd_codec_lock);
	return n;
}

/*
 * Caller holds acpm_mfd_codec_lock. Reads 0x6a and 0x6b before every update.
 * *kind says why it refused (r2, Sol R1-S1: the errno alone is ambiguous).
 */
static int acpm_mfd_codec_rail_check(u8 value, u8 *l33, u8 *l34,
				     enum acpm_mfd_rail_check *kind)
{
	const char *why;
	u8 mode;
	int ret;

	*kind = ACPM_MFD_CHK_READ_FAILED;
	ret = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, ACPM_MFD_CODEC_L33_REG, l33);
	if (!ret)
		ret = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC,
					   ACPM_MFD_CODEC_L34_REG, l34);
	if (ret) {
		pr_err(ACPM_MFD_PREFIX "codec rail val %#04x refused: precheck read failed %d\n",
		       value, ret);
		return ret;
	}

	mode = *l34 & ACPM_MFD_CODEC_RAIL_MASK;
	why = "LDO34 vsel not 0x28 (1.2 V)";
	if ((*l34 & ACPM_MFD_CODEC_VSEL_MASK) != ACPM_MFD_CODEC_L34_VSEL)
		goto deny;
	why = "LDO34 mode not 0b00/0b11";
	if (mode != ACPM_MFD_CODEC_RAIL_OFF && mode != ACPM_MFD_CODEC_L34_ON)
		goto deny;
	if (value == ACPM_MFD_CODEC_L34_ON) {
		unsigned long long left;
		bool engaged;

		why = "LDO33 (codec 1.8 V I/O rail) not on (0x6a != 0xec)";
		if (*l33 != ACPM_MFD_CODEC_L33_ON)
			goto deny;
		left = crownlte_backoff_take(&acpm_mfd_codec_on_rl,
					     ktime_get_boottime_ns() / NSEC_PER_MSEC,
					     &engaged);
		if (engaged)
			pr_warn(ACPM_MFD_PREFIX "codec rail: more than %d LDO34 on-requests in %d s: backing off for %llu s\n",
				ACPM_MFD_CODEC_ON_BURST, ACPM_MFD_CODEC_ON_WINDOW_MS / 1000,
				left / 1000);
		if (left) {
			pr_err_ratelimited(ACPM_MFD_PREFIX "codec rail val %#04x refused: LDO34 on-request backoff, %llu s left (0x6a=%#04x 0x6b=%#04x)\n",
					   value, (left + 999) / 1000, *l33, *l34);
			*kind = ACPM_MFD_CHK_BACKOFF;
			return -EBUSY;
		}
		acpm_mfd_codec_on++;
	}
	*kind = ACPM_MFD_CHK_OK;
	return 0;

deny:
	pr_err(ACPM_MFD_PREFIX "codec rail val %#04x refused: %s (0x6a=%#04x 0x6b=%#04x)\n",
	       value, why, *l33, *l34);
	*kind = ACPM_MFD_CHK_DENIED;
	return -EPERM;
}

/* Caller holds acpm_mfd_codec_lock. */
static int acpm_mfd_codec_rail_verify(u8 value, u8 *l34)
{
	int ret;

	ret = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, ACPM_MFD_CODEC_L34_REG, l34);
	if (ret) {
		pr_err(ACPM_MFD_PREFIX "codec rail val %#04x: read-back failed %d\n",
		       value, ret);
		return ret;
	}
	if (*l34 != (ACPM_MFD_CODEC_L34_VSEL | value)) {
		pr_err(ACPM_MFD_PREFIX "codec rail val %#04x: read-back 0x6b=%#04x, expected %#04x\n",
		       value, *l34, ACPM_MFD_CODEC_L34_VSEL | value);
		return -EIO;
	}
	return 0;
}

static int acpm_mfd_send_update(u16 type, u8 reg, u8 value, u8 mask);

/*
 * Caller holds acpm_mfd_codec_lock. Establish LDO34 off: bounded rounds of
 * precheck (vsel/mode; an off never counts as an "on"), done if 0x6b
 * already reads 0x28, else the exact off request and its read-back. Only
 * value 0x00 is ever sent here. Latches acpm_mfd_codec_unsafe if off is
 * not confirmed.
 */
static int acpm_mfd_codec_rail_off(const char *why, u8 *l33, u8 *before, u8 *after)
{
	enum acpm_mfd_rail_check kind;
	int i, ret = -EIO;

	for (i = 0; i < ACPM_MFD_CODEC_OFF_TRIES; i++) {
		if (i)
			usleep_range(1000, 2000);
		ret = acpm_mfd_codec_rail_check(ACPM_MFD_CODEC_RAIL_OFF, l33, after, &kind);
		if (!i)
			*before = *after;
		if (kind == ACPM_MFD_CHK_DENIED)
			break;		/* register not as the policy expects: send nothing */
		if (ret)
			continue;	/* precheck read failed: next round */
		if (*after == ACPM_MFD_CODEC_L34_VSEL)
			break;		/* reads off */
		ret = acpm_mfd_send_update(ACPM_MFD_TYPE_PMIC, ACPM_MFD_CODEC_L34_REG,
					   ACPM_MFD_CODEC_RAIL_OFF,
					   ACPM_MFD_CODEC_RAIL_MASK);
		if (!ret)
			ret = acpm_mfd_codec_rail_verify(ACPM_MFD_CODEC_RAIL_OFF, after);
		if (!ret)
			break;
	}
	if (!ret)
		acpm_mfd_codec_last_off = ktime_get();	/* also "already off" */
	if (ret) {
		acpm_mfd_codec_unsafe = true;
		pr_emerg(ACPM_MFD_PREFIX "codec rail: LDO34 off NOT confirmed (%s) after %d round(s): %d, 0x6b=%#04x; rail latched unconfirmed, further LDO34 on refused\n",
			 why, i < ACPM_MFD_CODEC_OFF_TRIES ? i + 1 : i, ret, *after);
	} else if (i) {
		pr_warn(ACPM_MFD_PREFIX "codec rail: LDO34 off confirmed (%s) in round %d\n",
			why, i + 1);
	}
	return ret;
}

/* The two LDO37 requests, see acpm_mfd.h. Exact match on type, reg, value, mask. */
static bool acpm_mfd_shub_rail_request(u16 type, u8 reg, u8 value, u8 mask)
{
	return type == ACPM_MFD_TYPE_PMIC && reg == ACPM_MFD_SHUB_L37_REG &&
	       mask == ACPM_MFD_SHUB_RAIL_MASK &&
	       (value == ACPM_MFD_SHUB_L37_ON || value == ACPM_MFD_SHUB_RAIL_OFF);
}

static DEFINE_MUTEX(acpm_mfd_shub_lock);	/* read-check-update-verify, on rate */
static struct acpm_mfd_rail_stat acpm_mfd_shub_stat;	/* under acpm_mfd_shub_lock */
/* R13 F4: "on" requests rate-limited with backoff, never a per-boot end */
static struct crownlte_backoff acpm_mfd_shub_on_rl =
	CROWNLTE_BACKOFF_INIT(ACPM_MFD_SHUB_ON_BURST, ACPM_MFD_SHUB_ON_WINDOW_MS,
			      ACPM_MFD_SHUB_ON_BACKOFF_MS, ACPM_MFD_SHUB_ON_BACKOFF_MAX_MS);

/* Caller holds acpm_mfd_shub_lock. Reads 0x6e before every update; *kind as the codec check. */
static int acpm_mfd_shub_rail_check(u8 value, u8 *l37, enum acpm_mfd_rail_check *kind)
{
	const char *why;
	u8 mode;
	int ret;

	*kind = ACPM_MFD_CHK_READ_FAILED;
	ret = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, ACPM_MFD_SHUB_L37_REG, l37);
	if (ret) {
		pr_err(ACPM_MFD_PREFIX "shub rail val %#04x refused: precheck read failed %d\n",
		       value, ret);
		return ret;
	}

	mode = *l37 & ACPM_MFD_SHUB_RAIL_MASK;
	why = "LDO37 vsel not 0x2c (1.8 V)";
	if ((*l37 & ACPM_MFD_SHUB_VSEL_MASK) != ACPM_MFD_SHUB_L37_VSEL)
		goto deny;
	why = "LDO37 mode not 0b00/0b11";
	if (mode != ACPM_MFD_SHUB_RAIL_OFF && mode != ACPM_MFD_SHUB_L37_ON)
		goto deny;
	if (value == ACPM_MFD_SHUB_L37_ON) {
		unsigned long long left;
		bool engaged;

		left = crownlte_backoff_take(&acpm_mfd_shub_on_rl,
					     ktime_get_boottime_ns() / NSEC_PER_MSEC,
					     &engaged);
		if (engaged)
			pr_warn(ACPM_MFD_PREFIX "shub rail: more than %d LDO37 on-requests in %d s: backing off for %llu s\n",
				ACPM_MFD_SHUB_ON_BURST, ACPM_MFD_SHUB_ON_WINDOW_MS / 1000,
				left / 1000);
		if (left) {
			pr_err_ratelimited(ACPM_MFD_PREFIX "shub rail val %#04x refused: LDO37 on-request backoff, %llu s left (0x6e=%#04x)\n",
					   value, (left + 999) / 1000, *l37);
			*kind = ACPM_MFD_CHK_BACKOFF;
			return -EBUSY;
		}
	}
	*kind = ACPM_MFD_CHK_OK;
	return 0;

deny:
	pr_err(ACPM_MFD_PREFIX "shub rail val %#04x refused: %s (0x6e=%#04x)\n",
	       value, why, *l37);
	*kind = ACPM_MFD_CHK_DENIED;
	return -EPERM;
}

/* Caller holds acpm_mfd_shub_lock. */
static int acpm_mfd_shub_rail_verify(u8 value, u8 *l37)
{
	int ret;

	ret = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, ACPM_MFD_SHUB_L37_REG, l37);
	if (ret) {
		pr_err(ACPM_MFD_PREFIX "shub rail val %#04x: read-back failed %d\n",
		       value, ret);
		return ret;
	}
	if (*l37 != (ACPM_MFD_SHUB_L37_VSEL | value)) {
		pr_err(ACPM_MFD_PREFIX "shub rail val %#04x: read-back 0x6e=%#04x, expected %#04x\n",
		       value, *l37, ACPM_MFD_SHUB_L37_VSEL | value);
		return -EIO;
	}
	return 0;
}

/*
 * The microSD requests (gate G-SD, acpm_mfd_rail.h): exactly LDO31 enable
 * (mask 0xc0, 0xc0/0x00), LDO2 enable (mask 0xc0, 0xc0/0x00) and LDO2 vsel
 * (mask 0x3f, 0x28 = 2.8 V, 4.9's 3.3 V signalling / 0x00 = 1.8 V, UHS).
 * Every other value, mask or register is not an SD request and falls
 * through to the refusal at the end of acpm_mfd_update().
 */
static bool acpm_mfd_sd_rail_request(u16 type, u8 reg, u8 value, u8 mask)
{
	return type == ACPM_MFD_TYPE_PMIC && acpm_mfd_sd_rail_exact(reg, value, mask);
}

static DEFINE_MUTEX(acpm_mfd_sd_lock);	/* read-check-update-verify, on rate */
static struct acpm_mfd_rail_stat acpm_mfd_sd_stat;	/* under acpm_mfd_sd_lock */
/* one "on" rate limit per rail: [0] LDO31 vmmc, [1] LDO2 vqmmc */
static struct crownlte_backoff acpm_mfd_sd_on_rl[2] = {
	CROWNLTE_BACKOFF_INIT(ACPM_MFD_SD_ON_BURST, ACPM_MFD_SD_ON_WINDOW_MS,
			      ACPM_MFD_SD_ON_BACKOFF_MS, ACPM_MFD_SD_ON_BACKOFF_MAX_MS),
	CROWNLTE_BACKOFF_INIT(ACPM_MFD_SD_ON_BURST, ACPM_MFD_SD_ON_WINDOW_MS,
			      ACPM_MFD_SD_ON_BACKOFF_MS, ACPM_MFD_SD_ON_BACKOFF_MAX_MS),
};
static struct crownlte_loglimit acpm_mfd_sd_ll =
	CROWNLTE_LOGLIMIT_INIT("acpm-mfd microSD rail updates", 32);

/*
 * Caller holds acpm_mfd_sd_lock. Reads the register; refuses every state
 * 4.9 never set (acpm_mfd_sd_decode(): vsel not 4.9's, mode 0b01/0b10).
 */
static int acpm_mfd_sd_rail_check(u8 reg, u8 value, u8 mask, u8 *cur,
				  enum acpm_mfd_rail_check *kind)
{
	int ret;

	*kind = ACPM_MFD_CHK_READ_FAILED;
	ret = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, reg, cur);
	if (ret) {
		pr_err(ACPM_MFD_PREFIX "sd rail %#04x val %#04x refused: precheck read failed %d\n",
		       reg, value, ret);
		return ret;
	}
	if (acpm_mfd_sd_decode(reg, *cur) < 0) {
		pr_err(ACPM_MFD_PREFIX "sd rail %#04x val %#04x mask %#04x refused: unexpected state %#04x\n",
		       reg, value, mask, *cur);
		*kind = ACPM_MFD_CHK_DENIED;
		return -EPERM;
	}
	if (mask == ACPM_MFD_SD_RAIL_MASK && value == ACPM_MFD_SD_RAIL_ON) {
		unsigned long long left;
		bool engaged;

		left = crownlte_backoff_take(&acpm_mfd_sd_on_rl[reg == ACPM_MFD_SD_L2_REG],
					     ktime_get_boottime_ns() / NSEC_PER_MSEC,
					     &engaged);
		if (left) {
			pr_err_ratelimited(ACPM_MFD_PREFIX "sd rail %#04x on refused: backoff, %llu s left\n",
					   reg, (left + 999) / 1000);
			*kind = ACPM_MFD_CHK_BACKOFF;
			return -EBUSY;
		}
	}
	*kind = ACPM_MFD_CHK_OK;
	return 0;
}

/* Caller holds acpm_mfd_sd_lock: the register must read exactly the merge. */
static int acpm_mfd_sd_rail_verify(u8 reg, u8 value, u8 mask, u8 before, u8 *after)
{
	u8 want = acpm_mfd_sd_merge(before, value, mask);
	int ret;

	ret = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, reg, after);
	if (ret)
		return ret;
	if (*after != want) {
		pr_err(ACPM_MFD_PREFIX "sd rail %#04x: read-back %#04x, expected %#04x\n",
		       reg, *after, want);
		return -EIO;
	}
	return 0;
}

static int acpm_mfd_send_update(u16 type, u8 reg, u8 value, u8 mask);

/*
 * The NFC rail request (gate G-NFC-PWR, acpm_mfd.h). Exact match: LDO38
 * L38CTRL 0x6f, mask 0xc0, value 0x80 (on, the 4.9 opmode). No "off".
 */
static bool acpm_mfd_nfc_rail_request(u16 type, u8 reg, u8 value, u8 mask)
{
	return type == ACPM_MFD_TYPE_PMIC && reg == ACPM_MFD_NFC_L38_REG &&
	       mask == ACPM_MFD_NFC_RAIL_MASK && value == ACPM_MFD_NFC_RAIL_ON;
}

static DEFINE_MUTEX(acpm_mfd_nfc_lock);
static struct acpm_mfd_rail_stat acpm_mfd_nfc_stat;	/* under acpm_mfd_nfc_lock */
static struct crownlte_backoff acpm_mfd_nfc_on_rl =
	CROWNLTE_BACKOFF_INIT(ACPM_MFD_NFC_ON_BURST, ACPM_MFD_NFC_ON_WINDOW_MS,
			      ACPM_MFD_NFC_ON_BACKOFF_MS, ACPM_MFD_NFC_ON_BACKOFF_MAX_MS);

/*
 * Caller holds acpm_mfd_nfc_lock. vsel must be 1.8 V and the rail off
 * (mode 0b00): every other state is refused.
 */
static int acpm_mfd_nfc_rail_check(u8 value, u8 *cur, enum acpm_mfd_rail_check *kind)
{
	u8 mode;
	int ret;

	*kind = ACPM_MFD_CHK_READ_FAILED;
	ret = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, ACPM_MFD_NFC_L38_REG, cur);
	if (ret) {
		pr_err(ACPM_MFD_PREFIX "nfc rail val %#04x refused: precheck read failed %d\n",
		       value, ret);
		return ret;
	}
	mode = *cur & ACPM_MFD_NFC_RAIL_MASK;
	if ((*cur & ACPM_MFD_NFC_VSEL_MASK) != ACPM_MFD_NFC_L38_VSEL ||
	    mode != ACPM_MFD_NFC_RAIL_OFF) {
		pr_err(ACPM_MFD_PREFIX "nfc rail val %#04x refused: unexpected state 0x6f=%#04x\n",
		       value, *cur);
		*kind = ACPM_MFD_CHK_DENIED;
		return -EPERM;
	}
	{
		unsigned long long left;
		bool engaged;

		left = crownlte_backoff_take(&acpm_mfd_nfc_on_rl,
					     ktime_get_boottime_ns() / NSEC_PER_MSEC,
					     &engaged);
		if (left) {
			pr_err_ratelimited(ACPM_MFD_PREFIX "nfc rail on refused: backoff, %llu s left\n",
					   (left + 999) / 1000);
			*kind = ACPM_MFD_CHK_BACKOFF;
			return -EBUSY;
		}
	}
	*kind = ACPM_MFD_CHK_OK;
	return 0;
}

static int acpm_mfd_nfc_rail_update(u16 type, u8 reg, u8 value, u8 mask,
				    enum acpm_mfd_rail_outcome *out, void *caller)
{
	struct acpm_mfd_rail_step st = { .chk = ACPM_MFD_CHK_OK };
	enum acpm_mfd_rail_outcome o;
	u8 before = 0, after = 0, want;
	int ret;

	might_sleep();
	mutex_lock(&acpm_mfd_nfc_lock);
	ret = acpm_mfd_nfc_rail_check(value, &before, &st.chk);
	if (!ret) {
		st.sent = true;
		ret = acpm_mfd_send_update(type, reg, value, mask);
	}
	if (!ret) {
		want = (before & ~mask) | value;
		ret = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, reg, &after);
		if (!ret && after != want) {
			pr_err(ACPM_MFD_PREFIX "nfc rail: read-back 0x6f=%#04x, expected %#04x\n",
			       after, want);
			ret = -EIO;
		}
	}
	st.ret = ret;
	o = acpm_mfd_rail_classify(&st);
	acpm_mfd_rail_count(&acpm_mfd_nfc_stat, value == ACPM_MFD_NFC_RAIL_ON, o);
	mutex_unlock(&acpm_mfd_nfc_lock);
	pr_info(ACPM_MFD_PREFIX "nfc rail update reg=%#04x val=%#04x mask=%#04x %#04x -> %#04x from %pS: %d\n",
		reg, value, mask, before, after, caller, ret);
	if (out)
		*out = o;
	return ret;
}

static int acpm_mfd_sd_rail_update(u16 type, u8 reg, u8 value, u8 mask,
				   enum acpm_mfd_rail_outcome *out, void *caller)
{
	struct acpm_mfd_rail_step st = { .chk = ACPM_MFD_CHK_OK };
	enum acpm_mfd_rail_outcome o;
	u8 before = 0, after = 0;
	int ret;

	might_sleep();
	mutex_lock(&acpm_mfd_sd_lock);
	ret = acpm_mfd_sd_rail_check(reg, value, mask, &before, &st.chk);
	if (!ret) {
		st.sent = true;
		ret = acpm_mfd_send_update(type, reg, value, mask);
	}
	if (!ret)
		ret = acpm_mfd_sd_rail_verify(reg, value, mask, before, &after);
	st.ret = ret;
	o = acpm_mfd_rail_classify(&st);
	acpm_mfd_rail_count(&acpm_mfd_sd_stat,
			    mask == ACPM_MFD_SD_RAIL_MASK && value == ACPM_MFD_SD_RAIL_ON, o);
	mutex_unlock(&acpm_mfd_sd_lock);
	if (ret || crownlte_loglimit(&acpm_mfd_sd_ll))
		pr_info(ACPM_MFD_PREFIX "sd rail update reg=%#04x val=%#04x mask=%#04x %#04x -> %#04x from %pS: %d\n",
			reg, value, mask, before, after, caller, ret);
	if (out)
		*out = o;
	return ret;
}

static int acpm_mfd_send_update(u16 type, u8 reg, u8 value, u8 mask)
{
	unsigned int channel_num = 0, size = 0;
	struct ipc_config config;
	unsigned int command[4] = {0,};
	int ret;

	ret = acpm_mfd_request_channel(&channel_num, &size);
	if (ret) {
		pr_err(ACPM_MFD_PREFIX "%s ipc request_channel fail: %d\n", __func__, ret);
		return -EBUSY;
	}
	config.cmd = command;
	config.cmd[0] = set_protocol(type, TYPE) | set_protocol(reg, REG);
	config.cmd[1] = set_protocol(FUNC_UPDATE, FUNC)
			| set_protocol(value, UPDATE_VAL)
			| set_protocol(mask, UPDATE_MASK);
	config.response = true;
	config.indirection = false;

	ret = acpm_ipc_send_data(channel_num, &config);
	acpm_ipc_release_channel(acpm_mfd_node, channel_num);
	if (ret) {
		pr_err(ACPM_MFD_PREFIX "%s - acpm_ipc_send_data fail: %d\n", __func__, ret);
		return ret;
	}
	ret = read_protocol(config.cmd[1], RETURN);
	if (ret) {
		pr_err(ACPM_MFD_PREFIX "update type=%#x reg=%#04x val=%#04x: firmware status %#x\n",
		       type, reg, value, ret);
		return -EREMOTEIO;
	}
	/* Success only means "request handled": callers verify the result. */
	return 0;
}

/*
 * integration-8 r1: the counters behind the s2mps18-pmic rail_stats file
 * (read-only). Each rail is read under its own mutex.
 */
ssize_t exynos_acpm_mfd_rail_stats(char *buf)
{
	struct acpm_mfd_rail_stat c, h;
	bool unsafe, closed;

	mutex_lock(&acpm_mfd_codec_lock);
	c = acpm_mfd_codec_stat;
	unsafe = acpm_mfd_codec_unsafe;
	closed = acpm_mfd_codec_closed;
	mutex_unlock(&acpm_mfd_codec_lock);
	mutex_lock(&acpm_mfd_shub_lock);
	h = acpm_mfd_shub_stat;
	mutex_unlock(&acpm_mfd_shub_lock);
	return sysfs_emit(buf,
			  "codec LDO34: on %lu off %lu failed %lu backoff %lu refused %lu unconfirmed %d closed %d\n"
			  "shub LDO37: on %lu off %lu failed %lu backoff %lu refused %lu\n",
			  c.on, c.off, c.failed, c.backoff, c.refused, unsafe, closed,
			  h.on, h.off, h.failed, h.backoff, h.refused);
}

static int acpm_mfd_update(u16 type, u8 reg, u8 value, u8 mask,
			   enum acpm_mfd_rail_outcome *out, void *caller)
{
	struct acpm_mfd_rail_step st = { .chk = ACPM_MFD_CHK_OK };
	enum acpm_mfd_rail_outcome o;
	int ret;

	/*
	 * A generic firmware-side read-modify-write (FUNC_UPDATE: cmd[1] = 2 |
	 * value << 8 | mask << 16) is never sent: the firmware would write bits
	 * the policy cannot see. The exceptions, each only if the sealed policy
	 * enables it: the G3D rail request of cal_pd_control(), which the APM
	 * firmware never forwards as a SPEEDY RMW, the four touch rail
	 * requests, whose mask 0xc0 limits the firmware RMW to the LDO35/LDO43
	 * enable field and which are checked against the PMIC state first,
	 * the two LDO34 (codec DCVDD) requests and the two LDO37 (sensor hub)
	 * requests, same mask, checked before and read back after.
	 */
	if (acpm_mfd_codec_rail_request(type, reg, value, mask) &&
	    exynos_acpm_mfd_codec_rail_policy() == 1) {
		u8 l33 = 0, before = 0, after = 0, b2 = 0;
		int rec;

		might_sleep();
		mutex_lock(&acpm_mfd_codec_lock);
		if (value == ACPM_MFD_CODEC_RAIL_OFF) {
			/* every off is a bounded, verified off */
			st.sent = true;	/* (or may have been) */
			ret = acpm_mfd_codec_rail_off("off request", &l33, &before, &after);
		} else if (acpm_mfd_codec_unsafe) {
			st.refused_early = true;
			ret = -EPERM;
			pr_err(ACPM_MFD_PREFIX "codec rail val %#04x refused: an earlier LDO34 off was not confirmed\n",
			       value);
		} else if (acpm_mfd_codec_closed) {
			st.refused_early = true;
			ret = -ESHUTDOWN;
			pr_warn(ACPM_MFD_PREFIX "codec rail val %#04x refused: closed for shutdown\n",
				value);
		} else {
			acpm_mfd_codec_off_on_wait();
			ret = acpm_mfd_codec_rail_check(value, &l33, &before, &st.chk);
			if (!ret) {
				/* sent: from here on the firmware may have switched it on */
				st.sent = true;
				ret = acpm_mfd_send_update(type, reg, value, mask);
				if (!ret)
					ret = acpm_mfd_codec_rail_verify(value, &after);
				if (ret) {
					rec = acpm_mfd_codec_rail_off("failed on request",
								      &l33, &b2, &after);
					pr_err(ACPM_MFD_PREFIX "codec rail on failed (%d): off recovery %s (%d), 0x6b=%#04x\n",
					       ret, rec ? "FAILED" : "confirmed", rec, after);
				}
			}
		}
		st.ret = ret;
		st.unsafe = acpm_mfd_codec_unsafe;
		o = acpm_mfd_rail_classify(&st);
		acpm_mfd_rail_count(&acpm_mfd_codec_stat, value == ACPM_MFD_CODEC_L34_ON, o);
		mutex_unlock(&acpm_mfd_codec_lock);
		if (ret || crownlte_loglimit(&acpm_mfd_codec_ll))
			pr_info(ACPM_MFD_PREFIX "codec rail update reg=%#04x val=%#04x mask=%#04x 0x6a=%#04x 0x6b %#04x -> %#04x from %pS: %d\n",
				reg, value, mask, l33, before, after,
				caller, ret);
		else
			pr_debug(ACPM_MFD_PREFIX "codec rail update reg=%#04x val=%#04x mask=%#04x 0x6a=%#04x 0x6b %#04x -> %#04x from %pS: %d\n",
				 reg, value, mask, l33, before, after,
				 caller, ret);
		if (out)
			*out = o;
		return ret;
	}
	if (acpm_mfd_sd_rail_request(type, reg, value, mask) &&
	    exynos_acpm_mfd_sd_rails_policy() == 1)
		return acpm_mfd_sd_rail_update(type, reg, value, mask, out, caller);
	if (acpm_mfd_nfc_rail_request(type, reg, value, mask) &&
	    exynos_acpm_mfd_nfc_rail_policy() == 1)
		return acpm_mfd_nfc_rail_update(type, reg, value, mask, out, caller);
	if (acpm_mfd_shub_rail_request(type, reg, value, mask) &&
	    exynos_acpm_mfd_shub_rail_policy() == 1) {
		u8 before = 0, after = 0;

		might_sleep();
		mutex_lock(&acpm_mfd_shub_lock);
		ret = acpm_mfd_shub_rail_check(value, &before, &st.chk);
		if (!ret) {
			st.sent = true;
			ret = acpm_mfd_send_update(type, reg, value, mask);
		}
		if (!ret)
			ret = acpm_mfd_shub_rail_verify(value, &after);
		st.ret = ret;
		o = acpm_mfd_rail_classify(&st);	/* no unsafe latch for LDO37 */
		acpm_mfd_rail_count(&acpm_mfd_shub_stat, value == ACPM_MFD_SHUB_L37_ON, o);
		mutex_unlock(&acpm_mfd_shub_lock);
		if (ret || crownlte_loglimit(&acpm_mfd_shub_ll))
			pr_info(ACPM_MFD_PREFIX "shub rail update reg=%#04x val=%#04x mask=%#04x 0x6e %#04x -> %#04x from %pS: %d\n",
				reg, value, mask, before, after,
				caller, ret);
		else
			pr_debug(ACPM_MFD_PREFIX "shub rail update reg=%#04x val=%#04x mask=%#04x 0x6e %#04x -> %#04x from %pS: %d\n",
				 reg, value, mask, before, after,
				 caller, ret);
		if (out)
			*out = o;
		return ret;
	}
	if (acpm_mfd_touch_rail_request(type, reg, value, mask) &&
	    exynos_acpm_mfd_touch_rails_policy() == 1) {
		might_sleep();
		mutex_lock(&acpm_mfd_touch_lock);
		ret = acpm_mfd_touch_rail_check(reg, value);
		if (!ret)
			ret = acpm_mfd_send_update(type, reg, value, mask);
		mutex_unlock(&acpm_mfd_touch_lock);
		pr_info(ACPM_MFD_PREFIX "touch rail update reg=%#04x val=%#04x mask=%#04x from %pS: %d\n",
			reg, value, mask, caller, ret);
		if (out)
			*out = ret ? ACPM_MFD_RAIL_FAILED : ACPM_MFD_RAIL_OK;
		return ret;
	}

	if (!acpm_mfd_g3d_rail_allowed(type, reg, value, mask)) {
		pr_warn_ratelimited(ACPM_MFD_PREFIX "refused update type=%#x reg=%#04x val=%#04x mask=%#04x from %pS\n",
				    type, reg, value, mask, caller);
		if (out)
			*out = ACPM_MFD_RAIL_REFUSED;	/* also: rail policy not sealed */
		return -EPERM;
	}

	ret = acpm_mfd_send_update(type, reg, value, mask);
	if (ret == -EREMOTEIO)
		pr_err(ACPM_MFD_PREFIX "G3D rail %s: firmware refused the request\n",
		       value ? "on" : "off");
	if (out)
		*out = ret ? ACPM_MFD_RAIL_FAILED : ACPM_MFD_RAIL_OK;
	return ret;
}

int exynos_acpm_update_reg(u16 type, u8 reg, u8 value, u8 mask)
{
	return acpm_mfd_update(type, reg, value, mask, NULL, __builtin_return_address(0));
}

/* r2 (Sol R1-S1): see acpm_mfd.h; *out is always set */
int exynos_acpm_mfd_rail_update(u16 type, u8 reg, u8 value, u8 mask,
				enum acpm_mfd_rail_outcome *out)
{
	return acpm_mfd_update(type, reg, value, mask, out, __builtin_return_address(0));
}
