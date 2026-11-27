// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2021 Linaro Ltd.
 * Author: Sam Protsenko <semen.protsenko@linaro.org>
 *
 * Samsung Exynos USI driver (Universal Serial Interface).
 */

#include <linux/array_size.h>
#include <linux/clk.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/suspend.h>

#include <dt-bindings/soc/samsung,exynos-usi.h>
#include <soc/samsung/exynos9810-audio-a1.h>
#include <soc/samsung/exynos9810-sleep.h>

/* USIv2: System Register: SW_CONF register bits */
#define USI_V2_SW_CONF_NONE	0x0
#define USI_V2_SW_CONF_UART	BIT(0)
#define USI_V2_SW_CONF_SPI	BIT(1)
#define USI_V2_SW_CONF_I2C	BIT(2)
#define USI_V2_SW_CONF_MASK	(USI_V2_SW_CONF_UART | USI_V2_SW_CONF_SPI | \
				 USI_V2_SW_CONF_I2C)

/* USIv2: USI register offsets */
#define USI_CON			0x04
#define USI_OPTION		0x08

/* USIv2: USI register bits */
#define USI_CON_RESET		BIT(0)
#define USI_OPTION_CLKREQ_ON	BIT(1)
#define USI_OPTION_CLKSTOP_ON	BIT(2)

enum exynos_usi_ver {
	USI_VER2 = 2,
};

struct exynos_usi_variant {
	enum exynos_usi_ver ver;	/* USI IP-core version */
	unsigned int sw_conf_mask;	/* SW_CONF mask for all protocols */
	size_t min_mode;		/* first index in exynos_usi_modes[] */
	size_t max_mode;		/* last index in exynos_usi_modes[] */
	bool fixed_i2c;		/* dedicated I2C channel: no SW_CONF */
	size_t num_clks;		/* number of clocks to assert */
	const char * const *clk_names;	/* clock names to assert */
	bool sleep_stop_uart;		/* stop a UART block's clock request for deep sleep */
};

struct exynos_usi {
	struct device *dev;
	void __iomem *regs;		/* USI register map */
	struct clk_bulk_data *clks;	/* USI clocks */

	size_t mode;			/* current USI SW_CONF mode index */
	bool clkreq_on;			/* always provide clock to IP */
	bool no_sw_conf;		/* fixed-function block: no SW_CONF */
	bool uart_may_stop;		/* the UART child's report for this suspend */
	u32 option_restore;		/* USI_OPTION bits the deep stop cleared */

	/* System Register */
	struct regmap *sysreg;		/* System Register map */
	unsigned int sw_conf;		/* SW_CONF register offset in sysreg */

	const struct exynos_usi_variant *data;
};

struct exynos_usi_mode {
	const char *name;		/* mode name */
	unsigned int val;		/* mode register value */
};

static const struct exynos_usi_mode exynos_usi_modes[] = {
	[USI_V2_NONE] =	{ .name = "none", .val = USI_V2_SW_CONF_NONE },
	[USI_V2_UART] =	{ .name = "uart", .val = USI_V2_SW_CONF_UART },
	[USI_V2_SPI] =	{ .name = "spi",  .val = USI_V2_SW_CONF_SPI },
	[USI_V2_I2C] =	{ .name = "i2c",  .val = USI_V2_SW_CONF_I2C },
};

static const char * const exynos850_usi_clk_names[] = { "pclk", "ipclk" };
static const struct exynos_usi_variant exynos850_usi_data = {
	.ver		= USI_VER2,
	.sw_conf_mask	= USI_V2_SW_CONF_MASK,
	.min_mode	= USI_V2_NONE,
	.max_mode	= USI_V2_I2C,
	.num_clks	= ARRAY_SIZE(exynos850_usi_clk_names),
	.clk_names	= exynos850_usi_clk_names,
};

/* Exynos9810 USIv2 has the same wrapper offsets and SW_CONF bits.
 * Keep its identity separate from Exynos850. The parent owns the wrapper
 * and configures it before populating the HSI2C child.
 */
static const struct exynos_usi_variant exynos9810_usi_data = {
	.ver		= USI_VER2,
	.sw_conf_mask	= USI_V2_SW_CONF_MASK,
	.min_mode	= USI_V2_NONE,
	.max_mode	= USI_V2_I2C,
	.num_clks	= ARRAY_SIZE(exynos850_usi_clk_names),
	.clk_names	= exynos850_usi_clk_names,
	.sleep_stop_uart = true,
};

/*
 * Odd CMGP HSI2C channels use the shared I2C clock and dedicated pin
 * function. The 4.9 crownlte DT leaves their SW_CONF nodes disabled, but
 * i2c-exynos5 still clears the local USI reset at +0xc4 before use.
 */
static const struct exynos_usi_variant exynos9810_i2c_wrapper_data = {
	.ver = USI_VER2,
	.fixed_i2c = true,
	.num_clks = ARRAY_SIZE(exynos850_usi_clk_names),
	.clk_names = exynos850_usi_clk_names,
};

static const struct of_device_id exynos_usi_dt_match[] = {
	{
		.compatible = "samsung,exynos9810-i2c-wrapper",
		.data = &exynos9810_i2c_wrapper_data,
	},
	{
		.compatible = "samsung,exynos9810-usi",
		.data = &exynos9810_usi_data,
	},
	{
		.compatible = "samsung,exynos850-usi",
		.data = &exynos850_usi_data,
	},
	{ } /* sentinel */
};
MODULE_DEVICE_TABLE(of, exynos_usi_dt_match);

/**
 * exynos_usi_set_sw_conf - Set USI block configuration mode
 * @usi: USI driver object
 * @mode: Mode index
 *
 * Select underlying serial protocol (UART/SPI/I2C) in USI IP-core.
 *
 * Return: 0 on success, or negative error code on failure.
 */
static int exynos_usi_set_sw_conf(struct exynos_usi *usi, size_t mode)
{
	unsigned int val;
	int ret;

	if (mode < usi->data->min_mode || mode > usi->data->max_mode)
		return -EINVAL;

	if (usi->no_sw_conf) {
		usi->mode = mode;
		return 0;
	}

	val = exynos_usi_modes[mode].val;
	ret = regmap_update_bits(usi->sysreg, usi->sw_conf,
				 usi->data->sw_conf_mask, val);
	if (ret)
		return ret;

	usi->mode = mode;
	dev_dbg(usi->dev, "protocol: %s\n", exynos_usi_modes[usi->mode].name);

	return 0;
}

/**
 * exynos_usi_enable - Initialize USI block
 * @usi: USI driver object
 *
 * USI IP-core start state is "reset" (on startup and after CPU resume). This
 * routine enables the USI block by clearing the reset flag. It also configures
 * HWACG behavior (needed e.g. for UART Rx). It should be performed before
 * underlying protocol becomes functional.
 *
 * Return: 0 on success, or negative error code on failure.
 */
static int exynos_usi_enable(const struct exynos_usi *usi)
{
	u32 val;
	int ret;

	ret = clk_bulk_prepare_enable(usi->data->num_clks, usi->clks);
	if (ret)
		return ret;

	/* Enable USI block */
	val = readl(usi->regs + USI_CON);
	val &= ~USI_CON_RESET;
	writel(val, usi->regs + USI_CON);
	udelay(1);

	/* Continuously provide the clock to USI IP w/o gating */
	if (usi->clkreq_on) {
		val = readl(usi->regs + USI_OPTION);
		val &= ~USI_OPTION_CLKSTOP_ON;
		val |= USI_OPTION_CLKREQ_ON;
		writel(val, usi->regs + USI_OPTION);
	}

	/* The diagnostic must retain the configured wrapper state while its
	 * clocks are on. Failure here prevents protocol child population.
	 *
	 * For the samsung,no-sw-conf blocks (UART_BT 0x108400c0, USI10_I2C
	 * 0x109300c0) 4.9 only ever wrote USI_CON/USI_OPTION. Reading them
	 * here, with the wrapper clocks enabled above, is hardware-proven:
	 * B1-read (2026-11-07, recovery 218efc06) logged con=00000000
	 * option=00000003 (UART_BT) and con=00000000 option=00000001
	 * (USI10_I2C) with no abort. Only these two registers are read back.
	 */
	if (usi->data == &exynos9810_usi_data || usi->data->fixed_i2c) {
		bool no_sw_conf = usi->data->fixed_i2c || usi->no_sw_conf;
		u32 sw_conf = 0, con, option;

		if (!no_sw_conf)
			ret = regmap_read(usi->sysreg, usi->sw_conf, &sw_conf);
		con = readl(usi->regs + USI_CON);
		option = readl(usi->regs + USI_OPTION);
		if (!ret && ((!no_sw_conf &&
			      (sw_conf & usi->data->sw_conf_mask) !=
			      exynos_usi_modes[usi->mode].val) ||
			     (con & USI_CON_RESET) ||
			     (usi->clkreq_on &&
			      (option & (USI_OPTION_CLKREQ_ON |
					 USI_OPTION_CLKSTOP_ON)) !=
			      USI_OPTION_CLKREQ_ON)))
			ret = -EIO;
		if (ret)
			dev_err(usi->dev, "USIv2 configuration readback failed: %d\n", ret);
		else if (usi->no_sw_conf)
			dev_info(usi->dev, "USIv2 configured: sw_conf=none con=%08x option=%08x\n",
				 con, option);
		else
			dev_info(usi->dev, "USIv2 configured: sw_conf=%08x con=%08x option=%08x\n",
				 sw_conf, con, option);
	}

	clk_bulk_disable_unprepare(usi->data->num_clks, usi->clks);

	return ret;
}

static int exynos_usi_configure(struct exynos_usi *usi)
{
	int ret;

	if (!usi->data->fixed_i2c) {
		ret = exynos_usi_set_sw_conf(usi, usi->mode);
		if (ret)
			return ret;
	}

	if (usi->data->ver == USI_VER2)
		return exynos_usi_enable(usi);

	return 0;
}

static int exynos_usi_parse_dt(struct device_node *np, struct exynos_usi *usi)
{
	int ret;
	u32 mode;

	if (usi->data->fixed_i2c) {
		usi->clkreq_on = of_property_read_bool(np, "samsung,clkreq-on");
		return 0;
	}

	ret = of_property_read_u32(np, "samsung,mode", &mode);
	if (ret)
		return ret;
	if (mode < usi->data->min_mode || mode > usi->data->max_mode)
		return -EINVAL;
	usi->mode = mode;
	usi->clkreq_on = of_property_read_bool(np, "samsung,clkreq-on");

	/*
	 * Exynos9810 fixed-function blocks (the BT UART, USI10_I2C) sit behind
	 * a USIv2 wrapper but have no SYSREG protocol selector that the 4.9
	 * kernel ever wrote. samsung,no-sw-conf skips the selector lookup,
	 * write and readback; the wrapper reset clear and CLKREQ_ON still apply.
	 */
	usi->no_sw_conf = of_property_read_bool(np, "samsung,no-sw-conf");
	if (usi->no_sw_conf)
		return usi->data == &exynos9810_usi_data ? 0 : -EINVAL;

	usi->sysreg = syscon_regmap_lookup_by_phandle(np, "samsung,sysreg");
	if (IS_ERR(usi->sysreg))
		return PTR_ERR(usi->sysreg);

	ret = of_property_read_u32_index(np, "samsung,sysreg", 1,
					 &usi->sw_conf);
	if (ret)
		return ret;

	return 0;
}

static int exynos_usi_get_clocks(struct exynos_usi *usi)
{
	const size_t num = usi->data->num_clks;
	struct device *dev = usi->dev;
	size_t i;

	if (num == 0)
		return 0;

	usi->clks = devm_kcalloc(dev, num, sizeof(*usi->clks), GFP_KERNEL);
	if (!usi->clks)
		return -ENOMEM;

	for (i = 0; i < num; ++i)
		usi->clks[i].id = usi->data->clk_names[i];

	return devm_clk_bulk_get(dev, num, usi->clks);
}

static int exynos_usi_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct exynos_usi *usi;
	struct resource *res = NULL;
	bool a1_guarded;
	int ret;

	/*
	 * crownlte audio A1 amp bus: no SYSREG, clock or wrapper access (and
	 * no child bus) before the A1 driver armed the CL0 watchdog deadline,
	 * and only one bring-up per boot: a wrapper brought up once is refused
	 * here before anything else (boot-lifetime latch in the A1 driver,
	 * keyed by the MMIO base; suppress_bind_attrs in A1 builds).
	 */
	a1_guarded = of_property_present(np, "samsung,audio-a1-guard");
	if (a1_guarded) {
		res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
		if (!res)
			return dev_err_probe(dev, -EINVAL, "audio A1: no MMIO window\n");
		ret = exynos9810_audio_a1_bus(dev, res->start, EXYNOS9810_A1_BUS_CHECK);
		if (ret)
			return ret;
		ret = exynos9810_audio_a1_guard(dev);
		if (ret)
			return dev_err_probe(dev, ret,
					     "bring-up held back by the audio A1 guard\n");
	}

	usi = devm_kzalloc(dev, sizeof(*usi), GFP_KERNEL);
	if (!usi)
		return -ENOMEM;

	usi->dev = dev;
	platform_set_drvdata(pdev, usi);

	usi->data = of_device_get_match_data(dev);
	if (!usi->data)
		return -EINVAL;

	ret = exynos_usi_parse_dt(np, usi);
	if (ret)
		return ret;

	ret = exynos_usi_get_clocks(usi);
	if (ret)
		return ret;

	if (usi->data->ver == USI_VER2) {
		usi->regs = devm_platform_ioremap_resource(pdev, 0);
		if (IS_ERR(usi->regs))
			return PTR_ERR(usi->regs);
	}

	/* crownlte audio A1: the first SYSREG / clock / wrapper access follows */
	if (a1_guarded) {
		ret = exynos9810_audio_a1_bus(dev, res->start, EXYNOS9810_A1_BUS_CLAIM);
		if (ret)
			return ret;
	}

	ret = exynos_usi_configure(usi);
	if (ret)
		return ret;

	/* Make it possible to embed protocol nodes into USI np */
	return of_platform_populate(np, NULL, NULL, dev);
}

/*
 * Exynos9810: a UART-mode block with CLKREQ_ON keeps requesting its clock
 * through a system sleep. The PMU takes that request as a wakeup source
 * (WAKEUP_STAT2 bit 3, the BT UART in 4.9's wakeup_stat4 table), and every
 * SYS_SLEEP ended at once (sleep-1.md 23). For a deep (mem) suspend, stop the
 * Q-channel once the protocol child has suspended (it has cleared its UCON
 * RX/TX modes), as 4.9's UART suspend did (samsung.c exynos_usi_stop():
 * USI_OPTION CLKSTOP_ON). The crownlte sleep driver's arbiter has already
 * turned a deep request it refuses into s2idle (pm_suspend_target_state).
 * s2idle keeps the clock request, so a wake-enabled UART can still wake.
 * Other SoCs are left alone. resume_noirq configures the block again.
 * fix3 (sleep-1.md 23.8): only after the UART child's suspend_noirq of this
 * suspend said so (exynos9810_usi_uart_may_stop()). A console port does not
 * (it keeps its UCON and prints), so its block keeps the clock request. The
 * report is taken once.
 * The stop writes 4.9's value, CLKSTOP_ON alone (0x4), not a read-modify-write
 * (sleep-1.md 24.7): 4.9 wrote USI_OPTION whole, 0x2 at init and 0x4 at the
 * stop, so its UART ran with bit 0 clear. The value read back goes to one line
 * per stop. resume_noirq puts back the other bits the stop cleared (bit 0 on
 * UART_BT) before it configures the block, so the running value is as before
 * the stop (0x3), after a SYS_SLEEP reset or an aborted suspend alike.
 */
static int __maybe_unused exynos_usi_suspend_noirq(struct device *dev)
{
	struct exynos_usi *usi = dev_get_drvdata(dev);
	bool may_stop = usi->uart_may_stop;
	const u32 stop = USI_OPTION_CLKSTOP_ON;	/* 4.9: USI_HWACG_CLKSTOP_ON */
	u32 before, after;
	int ret;

	usi->uart_may_stop = false;
	if (!usi->data->sleep_stop_uart || !usi->clkreq_on ||
	    usi->mode != USI_V2_UART || !may_stop ||
	    pm_suspend_target_state != PM_SUSPEND_MEM)
		return 0;

	ret = clk_bulk_prepare_enable(usi->data->num_clks, usi->clks);
	if (ret)
		return ret;

	before = readl(usi->regs + USI_OPTION);
	writel(stop, usi->regs + USI_OPTION);
	after = readl(usi->regs + USI_OPTION);
	usi->option_restore = before & ~(USI_OPTION_CLKREQ_ON | USI_OPTION_CLKSTOP_ON);

	clk_bulk_disable_unprepare(usi->data->num_clks, usi->clks);

	dev_info(dev, "USI deep stop: USI_OPTION %#x -> %#x (CLKSTOP_ON only, as 4.9), read back %#x\n",
		 before, stop, after);

	return 0;
}

static int __maybe_unused exynos_usi_resume_noirq(struct device *dev)
{
	struct exynos_usi *usi = dev_get_drvdata(dev);
	int ret;

	if (usi->option_restore) {
		ret = clk_bulk_prepare_enable(usi->data->num_clks, usi->clks);
		if (ret)
			return ret;
		writel(readl(usi->regs + USI_OPTION) | usi->option_restore,
		       usi->regs + USI_OPTION);
		clk_bulk_disable_unprepare(usi->data->num_clks, usi->clks);
		usi->option_restore = 0;
	}

	return exynos_usi_configure(usi);
}

static const struct dev_pm_ops exynos_usi_pm = {
	SET_NOIRQ_SYSTEM_SLEEP_PM_OPS(exynos_usi_suspend_noirq,
				      exynos_usi_resume_noirq)
};

static struct platform_driver exynos_usi_driver = {
	.driver = {
		.name		= "exynos-usi",
		.pm		= &exynos_usi_pm,
		.of_match_table	= exynos_usi_dt_match,
		/* crownlte audio A1 builds: no sysfs unbind/bind of the amp bus */
		.suppress_bind_attrs = IS_ENABLED(CONFIG_EXYNOS9810_AUDIO_A1),
	},
	.probe = exynos_usi_probe,
};

/*
 * wake31-a fix3 (sleep-1.md 23.8): the UART child's report, from its
 * suspend_noirq, which runs before this wrapper's (the parent's). See
 * exynos9810-sleep.h.
 */
void exynos9810_usi_uart_may_stop(struct device *child, bool may_stop)
{
	struct device *parent = child->parent;
	struct exynos_usi *usi;

	if (!parent || parent->driver != &exynos_usi_driver.driver)
		return;
	usi = dev_get_drvdata(parent);
	usi->uart_may_stop = may_stop;
}
EXPORT_SYMBOL_GPL(exynos9810_usi_uart_may_stop);

module_platform_driver(exynos_usi_driver);

MODULE_DESCRIPTION("Samsung USI driver");
MODULE_AUTHOR("Sam Protsenko <semen.protsenko@linaro.org>");
MODULE_LICENSE("GPL");
