// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte hw3: the microSD card rails as regulators, over the ACPM PMIC
 * transport (Documentation/crownlte/hardware-3.md, gate G-SD; int15
 * sd-audit.md).
 *
 *   "vmmc"  S2MPS18 LDO31, L31CTRL 0x68, fixed 2.8 V (vsel 0x28)
 *   "vqmmc" S2MPS18 LDO2,  L2CTRL1 0x4A, 2.8 V (vsel 0x28) or 1.8 V (0x00)
 *
 * 4.9 used the same LDOs (dw_mmc "vmmc"/"vqmmc" by regulator name) and
 * programmed exactly these values (acpm_mfd_rail.h): for 3.3 V signalling
 * 4.9's mmc_regulator_set_vqmmc() asked "close to vmmc" first and so set
 * LDO2 to 2.8 V, never to 3.3 V; 1.8 V only for UHS. So these regulators
 * offer exactly 2.8 V (vmmc) and 1.8 / 2.8 V (vqmmc); any other voltage has
 * no selector and the regulator core refuses it before a driver call.
 *
 * State is always read from the PMIC (exynos_acpm_read_reg()). Every change
 * goes through exynos_acpm_mfd_rail_update(), whose sealed policy allows the
 * exact requests only with DT samsung,sd-rail-update on the S2MPS18 node
 * (gate G-SD; the read-check and the exact read-back are in acpm_mfd.c).
 * With the gate closed nothing is written: a request that asks for the
 * state the rail is already in succeeds, anything else returns -EPERM and
 * says so once per boot and request kind. So a card works only if the rails
 * are already as needed; the card host reports it. A register that does not
 * decode to on/off at an expected vsel (acpm_mfd_sd_decode()) is an error
 * for every operation, never "already as wanted".
 *
 * int15: DT samsung,sd-rail-selftest (trial DTBs only) runs a self-test of
 * the transport before the rails are registered (no consumer can use them
 * yet): every vsel request that is not 4.9's exact value is refused without
 * a PMIC write, the exact requests for the state each rail is already in
 * are accepted and read back (gate open) or refused (gate closed), and a
 * read-only rail_regs file shows both registers.
 */

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/regulator/of_regulator.h>
#include <linux/sysfs.h>
#include <soc/samsung/acpm_ipc_ctrl.h>
#include <soc/samsung/acpm_mfd.h>

enum { SD_VMMC, SD_VQMMC, SD_NUM };

struct sd_rails {
	struct device *dev;
	bool warned[SD_NUM][3];		/* enable, disable, voltage refused */
};

static u8 sd_id_reg(int id)
{
	return id == SD_VMMC ? ACPM_MFD_SD_L31_REG : ACPM_MFD_SD_L2_REG;
}

static u8 sd_reg(struct regulator_dev *rdev)
{
	return sd_id_reg(rdev_get_id(rdev));
}

static int sd_read(struct regulator_dev *rdev, u8 *v)
{
	return exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, sd_reg(rdev), v);
}

static int sd_change(struct regulator_dev *rdev, int kind, u8 value, u8 mask)
{
	struct sd_rails *s = rdev_get_drvdata(rdev);
	int id = rdev_get_id(rdev);
	int ret;

	if (exynos_acpm_mfd_sd_rails_policy() != 1) {
		if (!s->warned[id][kind]) {
			s->warned[id][kind] = true;
			dev_warn(s->dev, "%s: %s needs a PMIC write: gate G-SD closed, refused\n",
				 rdev_get_name(rdev),
				 kind == 0 ? "enable" : kind == 1 ? "disable" : "voltage change");
		}
		return -EPERM;
	}
	ret = exynos_acpm_mfd_rail_update(ACPM_MFD_TYPE_PMIC, sd_reg(rdev), value,
					  mask, NULL);
	if (ret)
		dev_err(s->dev, "%s: rail update %#04x/%#04x failed: %d\n",
			rdev_get_name(rdev), value, mask, ret);
	return ret;
}

static int sd_state(struct regulator_dev *rdev)
{
	struct sd_rails *s = rdev_get_drvdata(rdev);
	u8 v;
	int ret = sd_read(rdev, &v);

	if (ret)
		return ret;
	ret = acpm_mfd_sd_decode(sd_reg(rdev), v);
	if (ret < 0)
		dev_err_ratelimited(s->dev, "%s: unknown rail state %#04x, refused\n",
				    rdev_get_name(rdev), v);
	return ret;
}

static int sd_is_enabled(struct regulator_dev *rdev)
{
	return sd_state(rdev);
}

/*
 * int15 s3 (Sol R3 S10): the I/O rail is never on while the card supply is
 * off. A design choice on an unverified circuit assumption (a powered I/O
 * rail into an unpowered card may back-power it; the board's pull-up
 * supplies and isolation are not known), enforced conservatively and not
 * hardware-verified (the attended int15-sd run is the evidence needed
 * before G-SD reaches the daily DTB). Enforced where a
 * rail is switched, for every caller (card host power on/off, the regulator
 * core's unused-rail cleanup, regulator_force_disable(), the self-test FAIL
 * cleanup): vmmc goes off only while vqmmc freshly reads off, vqmmc goes on
 * only while vmmc freshly reads on. "Off"/"on" is the enable field (bits
 * 7:6 = 0b00 / 0b11) of a fresh read; a failed read is neither.
 */
static int sd_fresh_mode(struct device *dev, int id, u8 *v)
{
	int ret = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, sd_id_reg(id), v);

	if (ret) {
		dev_err_ratelimited(dev, "%s: state read failed: %d\n",
				    id == SD_VMMC ? "vmmc" : "vqmmc", ret);
		return ret;
	}
	return *v & ACPM_MFD_SD_RAIL_MASK;
}

static bool sd_vqmmc_fresh_off(struct device *dev)
{
	u8 v = 0;
	int m = sd_fresh_mode(dev, SD_VQMMC, &v);

	if (m == ACPM_MFD_SD_RAIL_OFF)
		return true;
	dev_warn_ratelimited(dev, "vmmc: off refused: vqmmc not confirmed off (L2CTRL1(0x4a)=%#04x, %d), vmmc left on\n",
			     v, m);
	return false;
}

static bool sd_vmmc_fresh_on(struct device *dev)
{
	u8 v = 0;
	int m = sd_fresh_mode(dev, SD_VMMC, &v);

	if (m == ACPM_MFD_SD_RAIL_ON)
		return true;
	dev_warn_ratelimited(dev, "vqmmc: on refused: vmmc not confirmed on (L31CTRL(0x68)=%#04x, %d), vqmmc left off\n",
			     v, m);
	return false;
}

static int sd_enable(struct regulator_dev *rdev)
{
	struct sd_rails *s = rdev_get_drvdata(rdev);
	int on = sd_state(rdev);

	if (on < 0)
		return on;	/* read failed or unknown: never "already on" */
	if (on == 1)
		return 0;	/* already as wanted: nothing written */
	if (rdev_get_id(rdev) == SD_VQMMC && !sd_vmmc_fresh_on(s->dev))
		return -EPERM;	/* int15 s3: no I/O rail into an unpowered card */
	return sd_change(rdev, 0, ACPM_MFD_SD_RAIL_ON, ACPM_MFD_SD_RAIL_MASK);
}

/*
 * Every failure of this op (state read failed, undecodable state, gate G-SD
 * closed, ACPM update failed) happens inside ops->disable, before the
 * regulator core touches the consumer reference (_regulator_disable()
 * returns the ops error before use_count and the consumer count change).
 * It is therefore reported as one distinct errno, -ECANCELED ("disable
 * refused, nothing consumed"; the cause is logged here or by sd_state()/
 * sd_change()); the regulator core itself never returns -ECANCELED and these
 * rails have no supply and no coupling. dw_mmc keeps its vqmmc ownership
 * exactly for this errno.
 */
static int sd_disable(struct regulator_dev *rdev)
{
	struct sd_rails *s = rdev_get_drvdata(rdev);
	int ret, on = sd_state(rdev);

	if (on == 0)
		return 0;
	if (on < 0) {
		ret = on;	/* read failed or unknown: never "already off" */
		dev_err_ratelimited(s->dev, "%s: disable: rail state unavailable: %d\n",
				    rdev_get_name(rdev), ret);
	} else if (rdev_get_id(rdev) == SD_VMMC && !sd_vqmmc_fresh_off(s->dev)) {
		/*
		 * int15 s3: vmmc stays on while vqmmc is on or unreadable;
		 * -ECANCELED below: refused, nothing consumed. The card host
		 * keeps its reference (mmc regulator_enabled) and its next power
		 * off retries; the core's one-shot unused-rail cleanup leaves
		 * the rail on (safe: vmmc on with vqmmc on or off).
		 */
		ret = -EBUSY;
	} else {
		ret = sd_change(rdev, 1, ACPM_MFD_SD_RAIL_OFF, ACPM_MFD_SD_RAIL_MASK);
	}
	return ret ? -ECANCELED : 0;
}

/*
 * Selector <-> vsel. vmmc: selector 0 = 2.8 V (0x28). vqmmc: selector 0 =
 * 1.8 V (0x00), 1 = 2.8 V (0x28). Any other vsel is a state 4.9 never set:
 * -EINVAL, no selector, no change offered.
 */
static const unsigned int sd_vmmc_uV[] = { ACPM_MFD_SD_L31_UV };
static const unsigned int sd_vqmmc_uV[] = { ACPM_MFD_SD_L2_1V8_UV, ACPM_MFD_SD_L2_2V8_UV };
static const u8 sd_vqmmc_vsel[] = { ACPM_MFD_SD_L2_VSEL_1V8, ACPM_MFD_SD_L2_VSEL_2V8 };

static int sd_vsel_to_sel(int id, u8 v)
{
	unsigned int i;

	v &= ACPM_MFD_SD_VSEL_MASK;
	if (id == SD_VMMC)
		return v == ACPM_MFD_SD_L31_VSEL ? 0 : -EINVAL;
	for (i = 0; i < ARRAY_SIZE(sd_vqmmc_vsel); i++)
		if (v == sd_vqmmc_vsel[i])
			return i;
	return -EINVAL;
}

static int sd_get_voltage_sel(struct regulator_dev *rdev)
{
	u8 v;
	int ret = sd_read(rdev, &v);

	if (ret)
		return ret;
	return sd_vsel_to_sel(rdev_get_id(rdev), v);
}

static int sd_set_voltage_sel(struct regulator_dev *rdev, unsigned int sel)
{
	int cur = sd_get_voltage_sel(rdev);

	if (cur < 0)
		return cur;
	if (cur == sel)
		return 0;	/* already as wanted: nothing written */
	if (rdev_get_id(rdev) == SD_VMMC || sel >= ARRAY_SIZE(sd_vqmmc_vsel))
		return -EINVAL;
	return sd_change(rdev, 2, sd_vqmmc_vsel[sel], ACPM_MFD_SD_VSEL_MASK);
}

/*
 * 4.9 s2m_set_voltage_time_sel() (s2mps18.c:359-385) with the DT49 ramp
 * (regulator-ramp-delay 12000 uV/us): a rising change waits for the ramp
 * (1.8 -> 2.8 V: 84 us), a falling one does not. The core asks only while
 * the rail is enabled and the selector changes, as 4.9.
 */
static int sd_set_voltage_time_sel(struct regulator_dev *rdev,
				   unsigned int old_sel, unsigned int new_sel)
{
	unsigned int ramp = rdev->constraints->ramp_delay ?
			    rdev->constraints->ramp_delay : rdev->desc->ramp_delay;
	int ret = acpm_mfd_sd_ramp_us(rdev->desc->ops->list_voltage(rdev, old_sel),
				      rdev->desc->ops->list_voltage(rdev, new_sel),
				      ramp);

	if (ret < 0)
		pr_warn("%s: ramp_delay not set\n", rdev->desc->name);
	return ret;
}

static const struct regulator_ops sd_ops = {
	.enable = sd_enable,
	.disable = sd_disable,
	.is_enabled = sd_is_enabled,
	.list_voltage = regulator_list_voltage_table,
	.map_voltage = regulator_map_voltage_iterate,
	.get_voltage_sel = sd_get_voltage_sel,
	.set_voltage_sel = sd_set_voltage_sel,
	.set_voltage_time_sel = sd_set_voltage_time_sel,
};

/*
 * No of_match: the probe parses each node itself (sd_init_data()), so the
 * core takes config.init_data / config.of_node (regulator_register()).
 */
static const struct regulator_desc sd_desc[SD_NUM] = {
	[SD_VMMC] = {
		.name = "vmmc", .id = SD_VMMC,
		.ops = &sd_ops, .type = REGULATOR_VOLTAGE, .owner = THIS_MODULE,
		.volt_table = sd_vmmc_uV, .n_voltages = ARRAY_SIZE(sd_vmmc_uV),
		.enable_time = 128,	/* 4.9 S2MPS18_ENABLE_TIME_LDO */
		.ramp_delay = ACPM_MFD_SD_RAMP_UV_PER_US,	/* DT49 */
	},
	[SD_VQMMC] = {
		.name = "vqmmc", .id = SD_VQMMC,
		.ops = &sd_ops, .type = REGULATOR_VOLTAGE, .owner = THIS_MODULE,
		.volt_table = sd_vqmmc_uV, .n_voltages = ARRAY_SIZE(sd_vqmmc_uV),
		.enable_time = 128,
		.ramp_delay = ACPM_MFD_SD_RAMP_UV_PER_US,
	},
};

/*
 * The node's constraints without apply_uV. 6.12's of_regulator sets it for
 * every min/max pair, and regulator registration then needs the current
 * voltage: a vsel 4.9 never programmed (no selector, -EINVAL) failed the
 * whole probe (seen on hardware: "vqmmc: failed to get the current voltage:
 * -22"), so neither rail, the card host nor the self-test line came up. 4.9
 * read any vsel linearly and wrote nothing here for an in-range one; this
 * provider never writes a vsel at registration either way. An unknown state
 * stays registered and refused by every operation (and reported below).
 */
static struct regulator_init_data *sd_init_data(struct device *dev, int id,
						struct device_node **np)
{
	struct device_node *regs = of_get_child_by_name(dev->of_node, "regulators");
	struct regulator_init_data *init;

	*np = regs ? of_get_child_by_name(regs, id == SD_VMMC ? "vmmc" : "vqmmc") : NULL;
	of_node_put(regs);
	if (!*np)
		return ERR_PTR(-ENODEV);
	init = of_get_regulator_init_data(dev, *np, &sd_desc[id]);
	if (!init) {
		of_node_put(*np);
		return ERR_PTR(-ENOMEM);
	}
	init->constraints.apply_uV = false;
	return init;
}

static const char *sd_state_name(int id, u8 v)
{
	int on = acpm_mfd_sd_decode(sd_id_reg(id), v);

	return on < 0 ? "unknown" : on ? "on" : "off";
}

static const char *sd_volt_name(int id, u8 v)
{
	int sel = sd_vsel_to_sel(id, v);

	if (sel < 0)
		return "?";
	return id == SD_VQMMC && sd_vqmmc_uV[sel] == ACPM_MFD_SD_L2_1V8_UV ?
	       "1.8 V" : "2.8 V";
}

/* ---- int15 trial self-test (DT samsung,sd-rail-selftest) ---- */

struct sd_st {
	struct device *dev;
	int policy;
	unsigned int refused, refused_want;
	unsigned int accepted, accepted_want;
	unsigned int fails;
};

static void sd_st_fail(struct sd_st *t, const char *fmt, ...)
{
	struct va_format vaf;
	va_list args;

	t->fails++;
	va_start(args, fmt);
	vaf.fmt = fmt;
	vaf.va = &args;
	dev_err(t->dev, "int15 selftest: sd-rail detail: %pV\n", &vaf);
	va_end(args);
}

/* a request that must be refused by the policy, with nothing sent */
static void sd_st_refuse(struct sd_st *t, u8 reg, u8 value, u8 mask)
{
	enum acpm_mfd_rail_outcome o = ACPM_MFD_RAIL_OK;
	int ret;

	t->refused_want++;
	ret = exynos_acpm_mfd_rail_update(ACPM_MFD_TYPE_PMIC, reg, value, mask, &o);
	if (ret == -EPERM && o == ACPM_MFD_RAIL_REFUSED)
		t->refused++;
	else
		sd_st_fail(t, "reg %#04x val %#04x mask %#04x not refused: %d outcome %d",
			   reg, value, mask, ret, o);
}

/*
 * The exact request for the field state the rail is already in. Gate open:
 * accepted, the transport reads back the merge, and the register reads the
 * same as before (the card, if any, sees no change). Gate closed: refused,
 * nothing sent. A changed register is put back with the exact request for
 * its previous field value (allowed: the precheck accepted that state).
 */
static void sd_st_exact(struct sd_st *t, u8 reg, u8 before, u8 value, u8 mask)
{
	enum acpm_mfd_rail_outcome o = ACPM_MFD_RAIL_OK;
	u8 after = 0;
	int ret, rr;

	ret = exynos_acpm_mfd_rail_update(ACPM_MFD_TYPE_PMIC, reg, value, mask, &o);
	rr = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, reg, &after);
	if (t->policy != 1) {
		t->refused_want++;
		if (ret == -EPERM && o == ACPM_MFD_RAIL_REFUSED)
			t->refused++;
		else
			sd_st_fail(t, "gate closed: exact reg %#04x val %#04x mask %#04x not refused: %d outcome %d",
				   reg, value, mask, ret, o);
	} else {
		t->accepted_want++;
		if (!ret && o == ACPM_MFD_RAIL_OK)
			t->accepted++;
		else
			sd_st_fail(t, "exact reg %#04x val %#04x mask %#04x not accepted: %d outcome %d",
				   reg, value, mask, ret, o);
	}
	if (rr) {
		sd_st_fail(t, "reg %#04x read after exact request failed: %d", reg, rr);
		return;
	}
	if (after == before)
		return;
	sd_st_fail(t, "reg %#04x changed %#04x -> %#04x by the exact request for its own state",
		   reg, before, after);
	if (t->policy == 1 && acpm_mfd_sd_rail_exact(reg, before & mask, mask)) {
		ret = exynos_acpm_mfd_rail_update(ACPM_MFD_TYPE_PMIC, reg, before & mask,
						  mask, NULL);
		rr = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, reg, &after);
		sd_st_fail(t, "reg %#04x restore %#04x/%#04x: %d, now %#04x (read %d)",
			   reg, before & mask, mask, ret, after, rr);
	}
}

static int sd_selftest(struct device *dev, int policy)
{
	static const u8 regs[SD_NUM] = { ACPM_MFD_SD_L31_REG, ACPM_MFD_SD_L2_REG };
	struct sd_st t = { .dev = dev, .policy = policy };
	ktime_t t0 = ktime_get();
	u8 r0[SD_NUM] = { 0 }, r1[SD_NUM] = { 0 };
	int rr0[SD_NUM], rr1[SD_NUM];
	int i, v;

	for (i = 0; i < SD_NUM; i++)
		rr0[i] = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, regs[i], &r0[i]);
	if (rr0[SD_VMMC] || rr0[SD_VQMMC]) {
		dev_err(dev, "int15 selftest: sd-rail FAIL unavailable: L31CTRL(0x68) read %d, L2CTRL1(0x4a) read %d, nothing requested\n",
			rr0[SD_VMMC], rr0[SD_VQMMC]);
		return -EIO;
	}

	/*
	 * 1. Every vsel request that is not 4.9's exact value, on both rails
	 * (LDO31: no vsel request at all, its only 4.9 value is fixed; LDO2:
	 * all but 0x28 / 0x00), plus the enable field's standby/PWREN modes and
	 * whole-register writes: refused by the policy before any PMIC access.
	 */
	for (i = 0; i < SD_NUM; i++) {
		for (v = 0; v <= ACPM_MFD_SD_VSEL_MASK; v++)
			if (!acpm_mfd_sd_rail_exact(regs[i], v, ACPM_MFD_SD_VSEL_MASK))
				sd_st_refuse(&t, regs[i], v, ACPM_MFD_SD_VSEL_MASK);
		sd_st_refuse(&t, regs[i], 0x40, ACPM_MFD_SD_RAIL_MASK);
		sd_st_refuse(&t, regs[i], 0x80, ACPM_MFD_SD_RAIL_MASK);
		sd_st_refuse(&t, regs[i], ACPM_MFD_SD_RAIL_ON | 0x3c, 0xff);
		sd_st_refuse(&t, regs[i], ACPM_MFD_SD_RAIL_ON | ACPM_MFD_SD_L31_VSEL, 0xff);
	}
	for (i = 0; i < SD_NUM; i++) {
		rr1[i] = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, regs[i], &r1[i]);
		if (rr1[i])
			sd_st_fail(&t, "reg %#04x read after the refusals failed: %d",
				   regs[i], rr1[i]);
		else if (r1[i] != r0[i])
			sd_st_fail(&t, "reg %#04x changed %#04x -> %#04x during refused requests",
				   regs[i], r0[i], r1[i]);
	}

	/*
	 * 2. The exact requests for the state each rail is already in: the
	 * enable field of both rails and the LDO2 vsel. Only from a state 4.9
	 * set; an unknown state must be refused by the precheck instead.
	 */
	for (i = 0; i < SD_NUM; i++) {
		int on = acpm_mfd_sd_decode(regs[i], r0[i]);

		if (rr1[i])
			continue;
		if (on < 0) {
			sd_st_fail(&t, "reg %#04x unknown state %#04x (not 4.9's)",
				   regs[i], r0[i]);
			sd_st_refuse(&t, regs[i], ACPM_MFD_SD_RAIL_OFF, ACPM_MFD_SD_RAIL_MASK);
			continue;
		}
		sd_st_exact(&t, regs[i], r0[i], on ? ACPM_MFD_SD_RAIL_ON : ACPM_MFD_SD_RAIL_OFF,
			    ACPM_MFD_SD_RAIL_MASK);
		if (i == SD_VQMMC)
			sd_st_exact(&t, regs[i], r0[i], r0[i] & ACPM_MFD_SD_VSEL_MASK,
				    ACPM_MFD_SD_VSEL_MASK);
	}

	for (i = 0; i < SD_NUM; i++)
		if (!exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, regs[i], &r1[i]) &&
		    r1[i] != r0[i])
			sd_st_fail(&t, "reg %#04x ends %#04x, was %#04x", regs[i], r1[i], r0[i]);

	if (t.fails)
		dev_err(dev, "int15 selftest: sd-rail FAIL %u check(s), gate G-SD %s: refused %u/%u, accepted %u/%u, L31CTRL(0x68) %#04x -> %#04x, L2CTRL1(0x4a) %#04x -> %#04x, %lld us\n",
			t.fails, policy == 1 ? "OPEN" : "closed", t.refused, t.refused_want,
			t.accepted, t.accepted_want, r0[SD_VMMC], r1[SD_VMMC],
			r0[SD_VQMMC], r1[SD_VQMMC], ktime_us_delta(ktime_get(), t0));
	else
		dev_info(dev, "int15 selftest: sd-rail PASS gate G-SD %s: refused %u/%u with no write (%s), accepted %u/%u with read-back, L31CTRL(0x68)=%#04x (vmmc %s 2.8 V) L2CTRL1(0x4a)=%#04x (vqmmc %s %s) unchanged, %lld us\n",
			 policy == 1 ? "OPEN" : "closed", t.refused, t.refused_want,
			 policy == 1 ? "every non-4.9 value" :
				       "every non-4.9 value and, gate closed, the exact ones",
			 t.accepted, t.accepted_want,
			 r0[SD_VMMC], sd_state_name(SD_VMMC, r0[SD_VMMC]),
			 r0[SD_VQMMC], sd_state_name(SD_VQMMC, r0[SD_VQMMC]),
			 sd_volt_name(SD_VQMMC, r0[SD_VQMMC]),
			 ktime_us_delta(ktime_get(), t0));
	return t.fails ? -EIO : 0;
}

/* read only, trial DTBs with the self-test switch: both registers, live */
static ssize_t rail_regs_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	u8 v[SD_NUM] = { 0 };
	int rr[SD_NUM], i;

	for (i = 0; i < SD_NUM; i++)
		rr[i] = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, sd_id_reg(i), &v[i]);
	if (rr[SD_VMMC] || rr[SD_VQMMC])
		return sysfs_emit(buf, "read failed: L31CTRL(0x68) %d L2CTRL1(0x4a) %d\n",
				  rr[SD_VMMC], rr[SD_VQMMC]);
	return sysfs_emit(buf, "L31CTRL(0x68)=%#04x vmmc %s %s L2CTRL1(0x4a)=%#04x vqmmc %s %s gate G-SD %s\n",
			  v[SD_VMMC], sd_state_name(SD_VMMC, v[SD_VMMC]),
			  sd_volt_name(SD_VMMC, v[SD_VMMC]),
			  v[SD_VQMMC], sd_state_name(SD_VQMMC, v[SD_VQMMC]),
			  sd_volt_name(SD_VQMMC, v[SD_VQMMC]),
			  exynos_acpm_mfd_sd_rails_policy() == 1 ? "OPEN" : "closed");
}
static DEVICE_ATTR_RO(rail_regs);

static struct attribute *sd_attrs[] = {
	&dev_attr_rail_regs.attr,
	NULL
};

static const struct attribute_group sd_attr_group = {
	.attrs = sd_attrs,
};

/*
 * int15 s2 (Sol R2, same pattern as OTG S6): a failed trial self-test with
 * G-SD open registers no rail, so neither the card host nor the regulator
 * core's unused-rail cleanup would ever touch a rail the boot firmware left
 * on: the slot would stay powered for the whole boot. Both rails are switched
 * off instead, I/O rail first (vqmmc, then vmmc: no I/O rail into an
 * unpowered card; also 4.9's order, whose regulator_late_cleanup() reached
 * LDO2 before LDO31), each only through the exact 4.9 "off" request
 * (mask 0xc0, value 0x00) of the policy, which reads the register before
 * and back after. A request that fails is retried: at most SD_OFF_TRIES
 * requests per rail, 1-2 ms apart (the codec rail's bounded verified off,
 * ACPM_MFD_CODEC_OFF_TRIES), every failure logged; the rail counts as off
 * only when a fresh read decodes to off. A state 4.9 never set has no off
 * request (the policy refuses it): left as found and reported. vmmc is
 * switched off only once vqmmc is confirmed off. Nothing is written with
 * the gate closed (the caller checks).
 */
#define SD_OFF_TRIES	3

static int sd_safe_off(struct device *dev, int id, u8 *last)
{
	u8 reg = sd_id_reg(id);
	int i, on, ret = -EIO;

	for (i = 0; i <= SD_OFF_TRIES; i++) {
		if (i)
			usleep_range(1000, 2000);
		ret = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, reg, last);
		if (ret) {
			dev_err(dev, "int15 selftest: sd-rail %s: read %d (%d/%d)\n",
				sd_desc[id].name, ret, i + 1, SD_OFF_TRIES + 1);
			continue;
		}
		on = acpm_mfd_sd_decode(reg, *last);
		if (!on)
			return 0;		/* confirmed off */
		if (on < 0) {
			dev_err(dev, "int15 selftest: sd-rail %s: state %#04x is not 4.9's: no off request, left as found\n",
				sd_desc[id].name, *last);
			return -EIO;
		}
		if (i == SD_OFF_TRIES)
			break;
		/* int15 s3: vmmc only while vqmmc freshly reads off */
		if (id == SD_VMMC && !sd_vqmmc_fresh_off(dev))
			return -EBUSY;
		ret = exynos_acpm_mfd_rail_update(ACPM_MFD_TYPE_PMIC, reg, ACPM_MFD_SD_RAIL_OFF,
						  ACPM_MFD_SD_RAIL_MASK, NULL);
		if (ret)
			dev_err(dev, "int15 selftest: sd-rail %s: off request %d (%d/%d)\n",
				sd_desc[id].name, ret, i + 1, SD_OFF_TRIES);
	}
	return ret ? ret : -EIO;
}

static void sd_fail_off(struct device *dev)
{
	u8 l2 = 0, l31 = 0;
	int r2, r31 = -ECANCELED;

	r2 = sd_safe_off(dev, SD_VQMMC, &l2);
	if (!r2)
		r31 = sd_safe_off(dev, SD_VMMC, &l31);
	if (!r2 && !r31)
		dev_err(dev, "int15 selftest: sd-rail FAIL: rails confirmed off: L2CTRL1(0x4a)=%#04x L31CTRL(0x68)=%#04x\n",
			l2, l31);
	else
		dev_err(dev, "int15 selftest: sd-rail FAIL: rails NOT confirmed off: vqmmc %d L2CTRL1(0x4a)=%#04x, vmmc %d%s\n",
			r2, l2, r31, r2 ? " (not attempted: vqmmc not off)" : "");
}

/*
 * Registration order vqmmc, then vmmc: the regulator core's unused-rail
 * cleanup (regulator_late_cleanup(), 30 s after late init) visits rails in
 * registration order, so rails the boot firmware left on with no card
 * (no consumer) are switched off I/O rail first, as 4.9's cleanup did
 * (LDO2 before LDO31).
 */
static const int sd_reg_order[SD_NUM] = { SD_VQMMC, SD_VMMC };

static bool sd_found_on_warned;	/* the closed-gate warning, once per boot */

static int sd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sd_rails *s;
	int policy, i, ret;
	u8 v[SD_NUM] = { 0 };
	int rr[SD_NUM];
	bool selftest = of_property_read_bool(dev->of_node, "samsung,sd-rail-selftest");
	bool st_failed = false;

	policy = exynos_acpm_mfd_sd_rails_policy();
	if (policy == -EAGAIN)
		return -EPROBE_DEFER;	/* the S2MPS18 node seals the policy */
	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->dev = dev;

	/*
	 * Before registration: no consumer can hold or switch a rail yet. A
	 * FAIL blocks the rails for this boot (int15 s1, Sol S4): nothing is
	 * registered, so the card host stays deferred, no card is probed and
	 * no PMIC write follows; rail_regs stays readable for the diagnosis.
	 */
	if (selftest && sd_selftest(dev, policy))
		st_failed = true;
	/* int15 s2: and no rail stays on as found (gate open only: a write) */
	if (st_failed && policy == 1)
		sd_fail_off(dev);

	rr[SD_VMMC] = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, ACPM_MFD_SD_L31_REG, &v[SD_VMMC]);
	rr[SD_VQMMC] = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, ACPM_MFD_SD_L2_REG, &v[SD_VQMMC]);

	/*
	 * int15: with G-SD closed the rails are not registered, so the card
	 * host stays deferred and no SD stack comes up, exactly what int14 r6
	 * did on hardware (there this probe failed at registration, -EINVAL:
	 * no rail, no host). The daily DTB keeps G-SD closed and so keeps that
	 * behaviour until the int15-sd attended test passes
	 * (Documentation/crownlte/integration-15.md). With the gate open the
	 * rails register as below.
	 */
	for (i = 0; i < SD_NUM && policy == 1 && !st_failed; i++) {
		struct regulator_config cfg = { .dev = dev, .driver_data = s };
		struct regulator_dev *rdev;
		struct device_node *np;
		int id = sd_reg_order[i];

		cfg.init_data = sd_init_data(dev, id, &np);
		if (IS_ERR(cfg.init_data))
			return dev_err_probe(dev, PTR_ERR(cfg.init_data), "%s node\n",
					     sd_desc[id].name);
		cfg.of_node = np;
		rdev = devm_regulator_register(dev, &sd_desc[id], &cfg);
		of_node_put(np);
		if (IS_ERR(rdev))
			return dev_err_probe(dev, PTR_ERR(rdev), "%s\n", sd_desc[id].name);
	}
	if (selftest) {
		ret = devm_device_add_group(dev, &sd_attr_group);
		if (ret)
			dev_warn(dev, "rail_regs: %d\n", ret);
	}
	/*
	 * PASS only if both registers were read and both decode to a state
	 * 4.9 set (on/off, 4.9's vsel); a failed read is "unavailable", an
	 * unknown state FAIL. The rails stay registered either way (each
	 * operation re-reads and refuses what it cannot decode).
	 */
	if (rr[SD_VMMC] || rr[SD_VQMMC])
		dev_err(dev, "hw3 selftest: sd-rails FAIL unavailable: L31CTRL(0x68) read %d, L2CTRL1(0x4a) read %d, gate G-SD %s\n",
			rr[SD_VMMC], rr[SD_VQMMC],
			policy == 1 ? "OPEN" : "closed (read only)");
	else if (acpm_mfd_sd_decode(ACPM_MFD_SD_L31_REG, v[SD_VMMC]) < 0 ||
		 acpm_mfd_sd_decode(ACPM_MFD_SD_L2_REG, v[SD_VQMMC]) < 0)
		dev_err(dev, "hw3 selftest: sd-rails FAIL unknown state L31CTRL(0x68)=%#04x L2CTRL1(0x4a)=%#04x, gate G-SD %s\n",
			v[SD_VMMC], v[SD_VQMMC],
			policy == 1 ? "OPEN" : "closed (read only)");
	else
		dev_info(dev, "hw3 selftest: sd-rails PASS L31CTRL(0x68)=%#04x (vmmc %s) L2CTRL1(0x4a)=%#04x (vqmmc %s %s), gate G-SD %s\n",
			 v[SD_VMMC], sd_state_name(SD_VMMC, v[SD_VMMC]),
			 v[SD_VQMMC], sd_state_name(SD_VQMMC, v[SD_VQMMC]),
			 sd_volt_name(SD_VQMMC, v[SD_VQMMC]),
			 policy == 1 ? "OPEN" : "closed (read only)");
	if (policy != 1)
		dev_info(dev, "G-SD closed: rails not registered, no SD host (int14 r6 behaviour until the int15-sd hardware test)\n");
	/*
	 * int15 s3 (owner, Sol R3): with the gate closed nothing switches a rail
	 * the boot firmware left on (no write is allowed); say so from the two
	 * reads above, strictly once per boot (int15 s4, Sol R4 S13: a static
	 * flag, not per probe: a deferred or repeated probe does not repeat it).
	 */
	if (policy != 1 && !rr[SD_VMMC] && !rr[SD_VQMMC] &&
	    ((v[SD_VMMC] | v[SD_VQMMC]) & ACPM_MFD_SD_RAIL_MASK) &&
	    !sd_found_on_warned) {
		sd_found_on_warned = true;
		dev_warn(dev, "G-SD closed: SD rails found powered at boot (L31CTRL(0x68)=%#04x vmmc %s, L2CTRL1(0x4a)=%#04x vqmmc %s): left unchanged: gate closed\n",
			 v[SD_VMMC], sd_state_name(SD_VMMC, v[SD_VMMC]),
			 v[SD_VQMMC], sd_state_name(SD_VQMMC, v[SD_VQMMC]));
	}
	if (st_failed)
		dev_err(dev, "int15 selftest: sd-rail FAIL: rails not registered this boot, no SD host\n");
	return 0;
}

static const struct of_device_id sd_of_match[] = {
	{ .compatible = "samsung,crownlte-acpm-sd-rails" },
	{ }
};
MODULE_DEVICE_TABLE(of, sd_of_match);

static struct platform_driver sd_driver = {
	.driver = {
		.name = "crownlte-acpm-sd-rails",
		.of_match_table = sd_of_match,
		.suppress_bind_attrs = true,
	},
	.probe = sd_probe,
};
module_platform_driver(sd_driver);

MODULE_DESCRIPTION("crownlte microSD card rails over ACPM (gate G-SD)");
MODULE_LICENSE("GPL");
