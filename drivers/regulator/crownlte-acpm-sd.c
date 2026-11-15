// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte hw3: the microSD card rails as regulators, over the ACPM PMIC
 * transport (Documentation/crownlte/hardware-3.md, gate G-SD).
 *
 *   "vmmc"  S2MPS18 LDO31, L31CTRL 0x68, fixed 2.8 V (vsel 0x28)
 *   "vqmmc" S2MPS18 LDO2,  L2CTRL1 0x4A, 3.3 V (vsel 0x3c) or 1.8 V (0x00)
 *
 * 4.9 used the same LDOs (dw_mmc "vmmc"/"vqmmc" by regulator name). State is
 * always read from the PMIC (exynos_acpm_read_reg()). Every change goes
 * through exynos_acpm_mfd_rail_update(), whose sealed policy allows the
 * exact requests only with DT samsung,sd-rail-update on the S2MPS18 node
 * (gate G-SD; acpm_mfd.h has the registers, the read-check and the exact
 * read-back). With the gate closed nothing is written: a request that
 * asks for the state the rail is already in succeeds, anything else
 * returns -EPERM and says so once per boot and request kind. So a card
 * works only if the rails are already as needed; the card host reports it.
 * A register that does not decode to on/off at an expected vsel (sd_decode)
 * is an error for every operation, never "already as wanted".
 */

#include <linux/err.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/regulator/of_regulator.h>
#include <soc/samsung/acpm_ipc_ctrl.h>
#include <soc/samsung/acpm_mfd.h>

enum { SD_VMMC, SD_VQMMC, SD_NUM };

struct sd_rails {
	struct device *dev;
	bool warned[SD_NUM][3];		/* enable, disable, voltage refused */
};

static u8 sd_reg(struct regulator_dev *rdev)
{
	return rdev_get_id(rdev) == SD_VMMC ? ACPM_MFD_SD_L31_REG : ACPM_MFD_SD_L2_REG;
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

/*
 * Decode a control register: 1 = on, 0 = off, -EIO = a state 4.9 never set
 * (mode 0b01/0b10, i.e. a sequencer-controlled or low-power mode, or a vsel
 * other than the expected ones). Every caller rejects -EIO before any
 * "already as wanted" success, so an unknown state is never reported or
 * used as on or off.
 */
static int sd_decode(int id, u8 v)
{
	u8 vsel = v & ACPM_MFD_SD_VSEL_MASK;

	if (id == SD_VMMC ? vsel != ACPM_MFD_SD_L31_VSEL :
	    vsel != ACPM_MFD_SD_L2_VSEL_3V3 && vsel != ACPM_MFD_SD_L2_VSEL_1V8)
		return -EIO;
	switch (v & ACPM_MFD_SD_RAIL_MASK) {
	case ACPM_MFD_SD_RAIL_ON:
		return 1;
	case ACPM_MFD_SD_RAIL_OFF:
		return 0;
	default:
		return -EIO;
	}
}

static int sd_state(struct regulator_dev *rdev)
{
	struct sd_rails *s = rdev_get_drvdata(rdev);
	u8 v;
	int ret = sd_read(rdev, &v);

	if (ret)
		return ret;
	ret = sd_decode(rdev_get_id(rdev), v);
	if (ret < 0)
		dev_err_ratelimited(s->dev, "%s: unknown rail state %#04x, refused\n",
				    rdev_get_name(rdev), v);
	return ret;
}

static int sd_is_enabled(struct regulator_dev *rdev)
{
	return sd_state(rdev);
}

static int sd_enable(struct regulator_dev *rdev)
{
	int on = sd_state(rdev);

	if (on < 0)
		return on;	/* read failed or unknown: never "already on" */
	if (on == 1)
		return 0;	/* already as wanted: nothing written */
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
	} else {
		ret = sd_change(rdev, 1, ACPM_MFD_SD_RAIL_OFF, ACPM_MFD_SD_RAIL_MASK);
	}
	return ret ? -ECANCELED : 0;
}

/* vqmmc selector 0 = 1.8 V (vsel 0x00), 1 = 3.3 V (vsel 0x3c); vmmc: one 2.8 V */
static const unsigned int sd_vqmmc_uV[] = { 1800000, 3300000 };

static int sd_get_voltage_sel(struct regulator_dev *rdev)
{
	u8 v;
	int ret = sd_read(rdev, &v);

	if (ret)
		return ret;
	v &= ACPM_MFD_SD_VSEL_MASK;
	if (rdev_get_id(rdev) == SD_VMMC)
		return v == ACPM_MFD_SD_L31_VSEL ? 0 : -EINVAL;
	if (v == ACPM_MFD_SD_L2_VSEL_1V8)
		return 0;
	if (v == ACPM_MFD_SD_L2_VSEL_3V3)
		return 1;
	return -EINVAL;		/* a state 4.9 never set: no change offered */
}

static int sd_set_voltage_sel(struct regulator_dev *rdev, unsigned int sel)
{
	int cur = sd_get_voltage_sel(rdev);

	if (cur < 0)
		return cur;
	if (cur == sel)
		return 0;
	if (rdev_get_id(rdev) == SD_VMMC || sel > 1)
		return -EINVAL;
	return sd_change(rdev, 2, sel ? ACPM_MFD_SD_L2_VSEL_3V3 : ACPM_MFD_SD_L2_VSEL_1V8,
			 ACPM_MFD_SD_VSEL_MASK);
}

static const struct regulator_ops sd_ops = {
	.enable = sd_enable,
	.disable = sd_disable,
	.is_enabled = sd_is_enabled,
	.list_voltage = regulator_list_voltage_table,
	.map_voltage = regulator_map_voltage_iterate,
	.get_voltage_sel = sd_get_voltage_sel,
	.set_voltage_sel = sd_set_voltage_sel,
};

static const unsigned int sd_vmmc_uV[] = { 2800000 };

static const struct regulator_desc sd_desc[SD_NUM] = {
	[SD_VMMC] = {
		.name = "vmmc", .of_match = "vmmc", .regulators_node = "regulators", .id = SD_VMMC,
		.ops = &sd_ops, .type = REGULATOR_VOLTAGE, .owner = THIS_MODULE,
		.volt_table = sd_vmmc_uV, .n_voltages = ARRAY_SIZE(sd_vmmc_uV),
		.enable_time = 128,	/* 4.9 S2MPS18_ENABLE_TIME_LDO */
	},
	[SD_VQMMC] = {
		.name = "vqmmc", .of_match = "vqmmc", .regulators_node = "regulators", .id = SD_VQMMC,
		.ops = &sd_ops, .type = REGULATOR_VOLTAGE, .owner = THIS_MODULE,
		.volt_table = sd_vqmmc_uV, .n_voltages = ARRAY_SIZE(sd_vqmmc_uV),
		.enable_time = 128,
	},
};

static int sd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct regulator_config cfg = { .dev = dev };
	struct sd_rails *s;
	int policy, i;
	u8 v[SD_NUM] = { 0 };
	int rr[SD_NUM];

	policy = exynos_acpm_mfd_sd_rails_policy();
	if (policy == -EAGAIN)
		return -EPROBE_DEFER;	/* the S2MPS18 node seals the policy */
	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->dev = dev;
	cfg.driver_data = s;
	rr[SD_VMMC] = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, ACPM_MFD_SD_L31_REG, &v[SD_VMMC]);
	rr[SD_VQMMC] = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, ACPM_MFD_SD_L2_REG, &v[SD_VQMMC]);

	for (i = 0; i < SD_NUM; i++) {
		struct regulator_dev *rdev = devm_regulator_register(dev, &sd_desc[i], &cfg);

		if (IS_ERR(rdev))
			return dev_err_probe(dev, PTR_ERR(rdev), "%s\n", sd_desc[i].name);
	}
	/*
	 * PASS only if both registers were read and both decode to a state
	 * 4.9 set (on/off, expected vsel); a failed read is "unavailable",
	 * an unknown state FAIL. The rails stay registered either way (each
	 * operation re-reads and refuses what it cannot decode).
	 */
	if (rr[SD_VMMC] || rr[SD_VQMMC])
		dev_err(dev, "hw3 selftest: sd-rails FAIL unavailable: L31CTRL(0x68) read %d, L2CTRL1(0x4a) read %d, gate G-SD %s\n",
			rr[SD_VMMC], rr[SD_VQMMC],
			policy == 1 ? "OPEN" : "closed (read only)");
	else if (sd_decode(SD_VMMC, v[SD_VMMC]) < 0 ||
		 sd_decode(SD_VQMMC, v[SD_VQMMC]) < 0)
		dev_err(dev, "hw3 selftest: sd-rails FAIL unknown state L31CTRL(0x68)=%#04x L2CTRL1(0x4a)=%#04x, gate G-SD %s\n",
			v[SD_VMMC], v[SD_VQMMC],
			policy == 1 ? "OPEN" : "closed (read only)");
	else
		dev_info(dev, "hw3 selftest: sd-rails PASS L31CTRL(0x68)=%#04x (vmmc %s) L2CTRL1(0x4a)=%#04x (vqmmc %s %s), gate G-SD %s\n",
			 v[SD_VMMC], sd_decode(SD_VMMC, v[SD_VMMC]) ? "on" : "off",
			 v[SD_VQMMC], sd_decode(SD_VQMMC, v[SD_VQMMC]) ? "on" : "off",
			 (v[SD_VQMMC] & ACPM_MFD_SD_VSEL_MASK) == ACPM_MFD_SD_L2_VSEL_3V3 ?
			 "3.3 V" : "1.8 V",
			 policy == 1 ? "OPEN" : "closed (read only)");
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
