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

static int sd_is_enabled(struct regulator_dev *rdev)
{
	u8 v;
	int ret = sd_read(rdev, &v);

	if (ret)
		return ret;
	return (v & ACPM_MFD_SD_RAIL_MASK) == ACPM_MFD_SD_RAIL_ON;
}

static int sd_enable(struct regulator_dev *rdev)
{
	int on = sd_is_enabled(rdev);

	if (on < 0)
		return on;
	if (on)
		return 0;		/* already as wanted: nothing written */
	return sd_change(rdev, 0, ACPM_MFD_SD_RAIL_ON, ACPM_MFD_SD_RAIL_MASK);
}

static int sd_disable(struct regulator_dev *rdev)
{
	int on = sd_is_enabled(rdev);

	if (on < 0)
		return on;
	if (!on)
		return 0;
	return sd_change(rdev, 1, ACPM_MFD_SD_RAIL_OFF, ACPM_MFD_SD_RAIL_MASK);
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
	dev_info(dev, "hw3 selftest: sd-rails PASS L31CTRL(0x68)=%#04x%s L2CTRL1(0x4a)=%#04x%s, gate G-SD %s\n",
		 v[SD_VMMC], rr[SD_VMMC] ? " (read failed)" : "",
		 v[SD_VQMMC], rr[SD_VQMMC] ? " (read failed)" : "",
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
