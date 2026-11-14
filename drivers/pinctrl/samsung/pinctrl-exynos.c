// SPDX-License-Identifier: GPL-2.0+
//
// Exynos specific support for Samsung pinctrl/gpiolib driver with eint support.
//
// Copyright (c) 2012 Samsung Electronics Co., Ltd.
//		http://www.samsung.com
// Copyright (c) 2012 Linaro Ltd
//		http://www.linaro.org
//
// Author: Thomas Abraham <thomas.ab@samsung.com>
//
// This file contains the Samsung Exynos specific information required by the
// the Samsung pinctrl/gpiolib driver. It also includes the implementation of
// external gpio and wakeup interrupt support.

#include <linux/clk.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/irqdomain.h>
#include <linux/irq.h>
#include <linux/irqchip/chained_irq.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/regmap.h>
#include <linux/err.h>
#include <linux/mfd/syscon.h>
#include <linux/syscore_ops.h>
#include <linux/soc/samsung/exynos-pmu.h>
#include <linux/soc/samsung/exynos-regs-pmu.h>

#include <soc/samsung/crownlte_loglimit.h>
#include <soc/samsung/exynos9810-sleep.h>

#include "pinctrl-samsung.h"
#include "pinctrl-exynos.h"

struct exynos_irq_chip {
	struct irq_chip chip;

	u32 eint_con;
	u32 eint_mask;
	u32 eint_pend;
	u32 *eint_wake_mask_value;
	u32 eint_wake_mask_reg;
	void (*set_eint_wakeup_mask)(struct samsung_pinctrl_drv_data *drvdata,
				     struct exynos_irq_chip *irq_chip);
};

static inline struct exynos_irq_chip *to_exynos_irq_chip(struct irq_chip *chip)
{
	return container_of(chip, struct exynos_irq_chip, chip);
}

static void exynos_irq_mask(struct irq_data *irqd)
{
	struct irq_chip *chip = irq_data_get_irq_chip(irqd);
	struct exynos_irq_chip *our_chip = to_exynos_irq_chip(chip);
	struct samsung_pin_bank *bank = irq_data_get_irq_chip_data(irqd);
	unsigned long reg_mask;
	unsigned int mask;
	unsigned long flags;

	if (bank->eint_mask_offset)
		reg_mask = bank->pctl_offset + bank->eint_mask_offset;
	else
		reg_mask = our_chip->eint_mask + bank->eint_offset;

	if (clk_enable(bank->drvdata->pclk)) {
		dev_err(bank->gpio_chip.parent,
			"unable to enable clock for masking IRQ\n");
		return;
	}

	raw_spin_lock_irqsave(&bank->slock, flags);

	mask = readl(bank->eint_base + reg_mask);
	mask |= 1 << irqd->hwirq;
	writel(mask, bank->eint_base + reg_mask);

	raw_spin_unlock_irqrestore(&bank->slock, flags);

	clk_disable(bank->drvdata->pclk);
}

static void exynos_irq_ack(struct irq_data *irqd)
{
	struct irq_chip *chip = irq_data_get_irq_chip(irqd);
	struct exynos_irq_chip *our_chip = to_exynos_irq_chip(chip);
	struct samsung_pin_bank *bank = irq_data_get_irq_chip_data(irqd);
	unsigned long reg_pend;

	if (bank->eint_pend_offset)
		reg_pend = bank->pctl_offset + bank->eint_pend_offset;
	else
		reg_pend = our_chip->eint_pend + bank->eint_offset;

	if (clk_enable(bank->drvdata->pclk)) {
		dev_err(bank->gpio_chip.parent,
			"unable to enable clock to ack IRQ\n");
		return;
	}

	writel(1 << irqd->hwirq, bank->eint_base + reg_pend);

	clk_disable(bank->drvdata->pclk);
}

static void exynos_irq_unmask(struct irq_data *irqd)
{
	struct irq_chip *chip = irq_data_get_irq_chip(irqd);
	struct exynos_irq_chip *our_chip = to_exynos_irq_chip(chip);
	struct samsung_pin_bank *bank = irq_data_get_irq_chip_data(irqd);
	unsigned long reg_mask;
	unsigned int mask;
	unsigned long flags;

	/*
	 * Ack level interrupts right before unmask
	 *
	 * If we don't do this we'll get a double-interrupt.  Level triggered
	 * interrupts must not fire an interrupt if the level is not
	 * _currently_ active, even if it was active while the interrupt was
	 * masked.
	 */
	if (irqd_get_trigger_type(irqd) & IRQ_TYPE_LEVEL_MASK)
		exynos_irq_ack(irqd);

	if (bank->eint_mask_offset)
		reg_mask = bank->pctl_offset + bank->eint_mask_offset;
	else
		reg_mask = our_chip->eint_mask + bank->eint_offset;

	if (clk_enable(bank->drvdata->pclk)) {
		dev_err(bank->gpio_chip.parent,
			"unable to enable clock for unmasking IRQ\n");
		return;
	}

	raw_spin_lock_irqsave(&bank->slock, flags);

	mask = readl(bank->eint_base + reg_mask);
	mask &= ~(1 << irqd->hwirq);
	writel(mask, bank->eint_base + reg_mask);

	raw_spin_unlock_irqrestore(&bank->slock, flags);

	clk_disable(bank->drvdata->pclk);
}

static int exynos_irq_set_type(struct irq_data *irqd, unsigned int type)
{
	struct irq_chip *chip = irq_data_get_irq_chip(irqd);
	struct exynos_irq_chip *our_chip = to_exynos_irq_chip(chip);
	struct samsung_pin_bank *bank = irq_data_get_irq_chip_data(irqd);
	unsigned int shift = EXYNOS_EINT_CON_LEN * irqd->hwirq;
	unsigned int con, trig_type;
	unsigned long reg_con;
	int ret;

	switch (type) {
	case IRQ_TYPE_EDGE_RISING:
		trig_type = EXYNOS_EINT_EDGE_RISING;
		break;
	case IRQ_TYPE_EDGE_FALLING:
		trig_type = EXYNOS_EINT_EDGE_FALLING;
		break;
	case IRQ_TYPE_EDGE_BOTH:
		trig_type = EXYNOS_EINT_EDGE_BOTH;
		break;
	case IRQ_TYPE_LEVEL_HIGH:
		trig_type = EXYNOS_EINT_LEVEL_HIGH;
		break;
	case IRQ_TYPE_LEVEL_LOW:
		trig_type = EXYNOS_EINT_LEVEL_LOW;
		break;
	default:
		pr_err("unsupported external interrupt type\n");
		return -EINVAL;
	}

	if (type & IRQ_TYPE_EDGE_BOTH)
		irq_set_handler_locked(irqd, handle_edge_irq);
	else
		irq_set_handler_locked(irqd, handle_level_irq);

	if (bank->eint_con_offset)
		reg_con = bank->pctl_offset + bank->eint_con_offset;
	else
		reg_con = our_chip->eint_con + bank->eint_offset;

	ret = clk_enable(bank->drvdata->pclk);
	if (ret) {
		dev_err(bank->gpio_chip.parent,
			"unable to enable clock for configuring IRQ type\n");
		return ret;
	}

	con = readl(bank->eint_base + reg_con);
	con &= ~(EXYNOS_EINT_CON_MASK << shift);
	con |= trig_type << shift;
	writel(con, bank->eint_base + reg_con);

	clk_disable(bank->drvdata->pclk);

	return 0;
}

static int exynos_irq_set_affinity(struct irq_data *irqd,
				   const struct cpumask *dest, bool force)
{
	struct samsung_pin_bank *bank = irq_data_get_irq_chip_data(irqd);
	struct samsung_pinctrl_drv_data *d = bank->drvdata;
	struct irq_data *parent = irq_get_irq_data(d->irq);

	if (parent)
		return parent->chip->irq_set_affinity(parent, dest, force);

	return -EINVAL;
}

static int exynos_irq_request_resources(struct irq_data *irqd)
{
	struct samsung_pin_bank *bank = irq_data_get_irq_chip_data(irqd);
	const struct samsung_pin_bank_type *bank_type = bank->type;
	unsigned long reg_con, flags;
	unsigned int shift, mask, con;
	int ret;

	ret = gpiochip_lock_as_irq(&bank->gpio_chip, irqd->hwirq);
	if (ret) {
		dev_err(bank->gpio_chip.parent,
			"unable to lock pin %s-%lu IRQ\n",
			bank->name, irqd->hwirq);
		return ret;
	}

	reg_con = bank->pctl_offset + bank_type->reg_offset[PINCFG_TYPE_FUNC];
	shift = irqd->hwirq * bank_type->fld_width[PINCFG_TYPE_FUNC];
	mask = (1 << bank_type->fld_width[PINCFG_TYPE_FUNC]) - 1;

	ret = clk_enable(bank->drvdata->pclk);
	if (ret) {
		dev_err(bank->gpio_chip.parent,
			"unable to enable clock for configuring pin %s-%lu\n",
			bank->name, irqd->hwirq);
		return ret;
	}

	raw_spin_lock_irqsave(&bank->slock, flags);

	con = readl(bank->pctl_base + reg_con);
	con &= ~(mask << shift);
	con |= EXYNOS_PIN_CON_FUNC_EINT << shift;
	writel(con, bank->pctl_base + reg_con);

	raw_spin_unlock_irqrestore(&bank->slock, flags);

	clk_disable(bank->drvdata->pclk);

	return 0;
}

static void exynos_irq_release_resources(struct irq_data *irqd)
{
	struct samsung_pin_bank *bank = irq_data_get_irq_chip_data(irqd);
	const struct samsung_pin_bank_type *bank_type = bank->type;
	unsigned long reg_con, flags;
	unsigned int shift, mask, con;

	reg_con = bank->pctl_offset + bank_type->reg_offset[PINCFG_TYPE_FUNC];
	shift = irqd->hwirq * bank_type->fld_width[PINCFG_TYPE_FUNC];
	mask = (1 << bank_type->fld_width[PINCFG_TYPE_FUNC]) - 1;

	if (clk_enable(bank->drvdata->pclk)) {
		dev_err(bank->gpio_chip.parent,
			"unable to enable clock for deconfiguring pin %s-%lu\n",
			bank->name, irqd->hwirq);
		return;
	}

	raw_spin_lock_irqsave(&bank->slock, flags);

	con = readl(bank->pctl_base + reg_con);
	con &= ~(mask << shift);
	con |= PIN_CON_FUNC_INPUT << shift;
	writel(con, bank->pctl_base + reg_con);

	raw_spin_unlock_irqrestore(&bank->slock, flags);

	clk_disable(bank->drvdata->pclk);

	gpiochip_unlock_as_irq(&bank->gpio_chip, irqd->hwirq);
}

/*
 * irq_chip for gpio interrupts.
 */
static const struct exynos_irq_chip exynos_gpio_irq_chip __initconst = {
	.chip = {
		.name = "exynos_gpio_irq_chip",
		.irq_unmask = exynos_irq_unmask,
		.irq_mask = exynos_irq_mask,
		.irq_ack = exynos_irq_ack,
		.irq_set_type = exynos_irq_set_type,
		.irq_set_affinity = exynos_irq_set_affinity,
		.irq_request_resources = exynos_irq_request_resources,
		.irq_release_resources = exynos_irq_release_resources,
	},
	.eint_con = EXYNOS_GPIO_ECON_OFFSET,
	.eint_mask = EXYNOS_GPIO_EMASK_OFFSET,
	.eint_pend = EXYNOS_GPIO_EPEND_OFFSET,
	/* eint_wake_mask_value not used */
};

static int exynos_eint_irq_map(struct irq_domain *h, unsigned int virq,
					irq_hw_number_t hw)
{
	struct samsung_pin_bank *b = h->host_data;

	irq_set_chip_data(virq, b);
	irq_set_chip_and_handler(virq, &b->irq_chip->chip,
					handle_level_irq);
	return 0;
}

/*
 * irq domain callbacks for external gpio and wakeup interrupt controllers.
 */
static const struct irq_domain_ops exynos_eint_irqd_ops = {
	.map	= exynos_eint_irq_map,
	.xlate	= irq_domain_xlate_twocell,
};

static irqreturn_t exynos_eint_gpio_irq(int irq, void *data)
{
	struct samsung_pinctrl_drv_data *d = data;
	struct samsung_pin_bank *bank = d->pin_banks;
	unsigned int svc, group, pin;
	int ret;

	if (clk_enable(bank->drvdata->pclk)) {
		dev_err(bank->gpio_chip.parent,
			"unable to enable clock for handling IRQ\n");
		return IRQ_NONE;
	}

	if (bank->eint_con_offset)
		svc = readl(bank->eint_base + EXYNOSAUTO_SVC_OFFSET);
	else
		svc = readl(bank->eint_base + EXYNOS_SVC_OFFSET);

	clk_disable(bank->drvdata->pclk);

	group = EXYNOS_SVC_GROUP(svc);
	pin = svc & EXYNOS_SVC_NUM_MASK;

	if (!group)
		return IRQ_HANDLED;
	bank += (group - 1);

	ret = generic_handle_domain_irq(bank->irq_domain, pin);
	if (ret)
		return IRQ_NONE;

	return IRQ_HANDLED;
}

struct exynos_eint_gpio_save {
	u32 eint_con;
	u32 eint_fltcon0;
	u32 eint_fltcon1;
	u32 eint_mask;
};

/*
 * exynos_eint_gpio_init() - setup handling of external gpio interrupts.
 * @d: driver data of samsung pinctrl driver.
 */
__init int exynos_eint_gpio_init(struct samsung_pinctrl_drv_data *d)
{
	struct samsung_pin_bank *bank;
	struct device *dev = d->dev;
	int ret;
	int i;

	if (!d->irq) {
		dev_err(dev, "irq number not available\n");
		return -EINVAL;
	}

	ret = devm_request_irq(dev, d->irq, exynos_eint_gpio_irq,
					0, dev_name(dev), d);
	if (ret) {
		dev_err(dev, "irq request failed\n");
		return -ENXIO;
	}

	bank = d->pin_banks;
	for (i = 0; i < d->nr_banks; ++i, ++bank) {
		if (bank->eint_type != EINT_TYPE_GPIO)
			continue;

		bank->irq_chip = devm_kmemdup(dev, &exynos_gpio_irq_chip,
					   sizeof(*bank->irq_chip), GFP_KERNEL);
		if (!bank->irq_chip) {
			ret = -ENOMEM;
			goto err_domains;
		}
		bank->irq_chip->chip.name = bank->name;

		bank->irq_domain = irq_domain_create_linear(bank->fwnode,
				bank->nr_pins, &exynos_eint_irqd_ops, bank);
		if (!bank->irq_domain) {
			dev_err(dev, "gpio irq domain add failed\n");
			ret = -ENXIO;
			goto err_domains;
		}

		bank->soc_priv = devm_kzalloc(d->dev,
			sizeof(struct exynos_eint_gpio_save), GFP_KERNEL);
		if (!bank->soc_priv) {
			irq_domain_remove(bank->irq_domain);
			ret = -ENOMEM;
			goto err_domains;
		}

	}

	return 0;

err_domains:
	for (--i, --bank; i >= 0; --i, --bank) {
		if (bank->eint_type != EINT_TYPE_GPIO)
			continue;
		irq_domain_remove(bank->irq_domain);
	}

	return ret;
}

static int exynos_wkup_irq_set_wake(struct irq_data *irqd, unsigned int on)
{
	struct irq_chip *chip = irq_data_get_irq_chip(irqd);
	struct exynos_irq_chip *our_chip = to_exynos_irq_chip(chip);
	struct samsung_pin_bank *bank = irq_data_get_irq_chip_data(irqd);
	unsigned long bit = 1UL << (2 * bank->eint_offset + irqd->hwirq);

	pr_info("wake %s for irq %u (%s-%lu)\n", on ? "enabled" : "disabled",
		irqd->irq, bank->name, irqd->hwirq);

	if (!on)
		*our_chip->eint_wake_mask_value |= bit;
	else
		*our_chip->eint_wake_mask_value &= ~bit;

	return 0;
}

static void
exynos_pinctrl_set_eint_wakeup_mask(struct samsung_pinctrl_drv_data *drvdata,
				    struct exynos_irq_chip *irq_chip)
{
	struct regmap *pmu_regs;

	if (!drvdata->retention_ctrl || !drvdata->retention_ctrl->priv) {
		dev_warn(drvdata->dev,
			 "No retention data configured bank with external wakeup interrupt. Wake-up mask will not be set.\n");
		return;
	}

	pmu_regs = drvdata->retention_ctrl->priv;
	dev_info(drvdata->dev,
		 "Setting external wakeup interrupt mask: 0x%x\n",
		 *irq_chip->eint_wake_mask_value);

	regmap_write(pmu_regs, irq_chip->eint_wake_mask_reg,
		     *irq_chip->eint_wake_mask_value);
}

static void
s5pv210_pinctrl_set_eint_wakeup_mask(struct samsung_pinctrl_drv_data *drvdata,
				    struct exynos_irq_chip *irq_chip)

{
	void __iomem *clk_base;

	if (!drvdata->retention_ctrl || !drvdata->retention_ctrl->priv) {
		dev_warn(drvdata->dev,
			 "No retention data configured bank with external wakeup interrupt. Wake-up mask will not be set.\n");
		return;
	}


	clk_base = (void __iomem *) drvdata->retention_ctrl->priv;

	__raw_writel(*irq_chip->eint_wake_mask_value,
		     clk_base + irq_chip->eint_wake_mask_reg);
}

static u32 eint_wake_mask_value = EXYNOS_EINT_WAKEUP_MASK_DISABLED;
/*
 * irq_chip for wakeup interrupts
 */
static const struct exynos_irq_chip s5pv210_wkup_irq_chip __initconst = {
	.chip = {
		.name = "s5pv210_wkup_irq_chip",
		.irq_unmask = exynos_irq_unmask,
		.irq_mask = exynos_irq_mask,
		.irq_ack = exynos_irq_ack,
		.irq_set_type = exynos_irq_set_type,
		.irq_set_wake = exynos_wkup_irq_set_wake,
		.irq_request_resources = exynos_irq_request_resources,
		.irq_release_resources = exynos_irq_release_resources,
	},
	.eint_con = EXYNOS_WKUP_ECON_OFFSET,
	.eint_mask = EXYNOS_WKUP_EMASK_OFFSET,
	.eint_pend = EXYNOS_WKUP_EPEND_OFFSET,
	.eint_wake_mask_value = &eint_wake_mask_value,
	/* Only differences with exynos4210_wkup_irq_chip: */
	.eint_wake_mask_reg = S5PV210_EINT_WAKEUP_MASK,
	.set_eint_wakeup_mask = s5pv210_pinctrl_set_eint_wakeup_mask,
};

static const struct exynos_irq_chip exynos4210_wkup_irq_chip __initconst = {
	.chip = {
		.name = "exynos4210_wkup_irq_chip",
		.irq_unmask = exynos_irq_unmask,
		.irq_mask = exynos_irq_mask,
		.irq_ack = exynos_irq_ack,
		.irq_set_type = exynos_irq_set_type,
		.irq_set_wake = exynos_wkup_irq_set_wake,
		.irq_request_resources = exynos_irq_request_resources,
		.irq_release_resources = exynos_irq_release_resources,
	},
	.eint_con = EXYNOS_WKUP_ECON_OFFSET,
	.eint_mask = EXYNOS_WKUP_EMASK_OFFSET,
	.eint_pend = EXYNOS_WKUP_EPEND_OFFSET,
	.eint_wake_mask_value = &eint_wake_mask_value,
	.eint_wake_mask_reg = EXYNOS_EINT_WAKEUP_MASK,
	.set_eint_wakeup_mask = exynos_pinctrl_set_eint_wakeup_mask,
};

static const struct exynos_irq_chip exynos7_wkup_irq_chip __initconst = {
	.chip = {
		.name = "exynos7_wkup_irq_chip",
		.irq_unmask = exynos_irq_unmask,
		.irq_mask = exynos_irq_mask,
		.irq_ack = exynos_irq_ack,
		.irq_set_type = exynos_irq_set_type,
		.irq_set_wake = exynos_wkup_irq_set_wake,
		.irq_request_resources = exynos_irq_request_resources,
		.irq_release_resources = exynos_irq_release_resources,
	},
	.eint_con = EXYNOS7_WKUP_ECON_OFFSET,
	.eint_mask = EXYNOS7_WKUP_EMASK_OFFSET,
	.eint_pend = EXYNOS7_WKUP_EPEND_OFFSET,
	.eint_wake_mask_value = &eint_wake_mask_value,
	.eint_wake_mask_reg = EXYNOS5433_EINT_WAKEUP_MASK,
	.set_eint_wakeup_mask = exynos_pinctrl_set_eint_wakeup_mask,
};

static const struct exynos_irq_chip exynosautov920_wkup_irq_chip __initconst = {
	.chip = {
		.name = "exynosautov920_wkup_irq_chip",
		.irq_unmask = exynos_irq_unmask,
		.irq_mask = exynos_irq_mask,
		.irq_ack = exynos_irq_ack,
		.irq_set_type = exynos_irq_set_type,
		.irq_set_wake = exynos_wkup_irq_set_wake,
		.irq_request_resources = exynos_irq_request_resources,
		.irq_release_resources = exynos_irq_release_resources,
	},
	.eint_wake_mask_value = &eint_wake_mask_value,
	.eint_wake_mask_reg = EXYNOS5433_EINT_WAKEUP_MASK,
	.set_eint_wakeup_mask = exynos_pinctrl_set_eint_wakeup_mask,
};

/*
 * Exynos9810 (crownlte) external wakeup interrupts, as the 4.9 vendor
 * kernel ran them (4.9 pinctrl-exynos.c:340-380, 448-466, 600-630, 727-805;
 * exynos-powermode.c:632-640). Documentation/crownlte/sensors-s3.md.
 *
 * Wake mask: PMU EINT_WAKEUP_MASK (0x60c), bit 2 * eint_offset + pin,
 * 1 = masked, so gpa0..gpa3 own bits 0..31 and gpa4 has no bit (4.9 too:
 * its mask was a u32). The bits follow enable_irq_wake()/disable_irq_wake()
 * of the ALIVE controller's EINTs. The register is written only when the DT
 * arms it (samsung,eint-wakeup-mask-offset = <0x60c> and samsung,pmu-syscon
 * on that pinctrl node), from a syscore suspend callback (interrupts off,
 * after every driver's wake setup), read back (a mismatch aborts the sleep)
 * and put back to its earlier value by the syscore resume, so it only
 * differs from its boot value during a system sleep. Without the DT
 * property nothing is written (the 6.12 behaviour: wake is software only).
 * The CMGP controller has no bits in that register (4.9 folded its gpm
 * banks onto the gpa bits, a 4.9 bug): its wake requests stay software
 * only and never touch the ALIVE mask.
 *
 * Filters: 4.9 runs every ALIVE EINT with the digital filter (EN | SEL,
 * 0xc0 per pin, FLTCON 0x800 + 2 * eint_offset, pins 4-7 at +4) and
 * switches to the analog filter (EN, 0x80), which works without the filter
 * clock, at suspend; resume puts the digital filter back. Done here at
 * probe, suspend_late and resume_early of the armed controller only.
 *
 * S1c (the exynos9810-pm suspend diagnostic) programs 0x60c and the gpa2
 * filter itself: if its node is available with "c" in samsung,suspend-s1,
 * this code arms nothing (no register is touched) and says so.
 */
#define E9810_EINT_WAKEUP_MASK		EXYNOS5433_EINT_WAKEUP_MASK	/* 0x60c */
#define E9810_FLTCON_EN			BIT(7)
#define E9810_FLTCON_SEL		BIT(6)	/* 1: digital */
#define E9810_FLTCON_DIGITAL		(E9810_FLTCON_EN | E9810_FLTCON_SEL)
#define E9810_FLTCON_ANALOG		E9810_FLTCON_EN

/* e9810-pure-begin (host test: tools/testing/crownlte/e9810-eint-test.sh) */
/* PMU EINT_WAKEUP_MASK bit of pin @hwirq of a bank at @eint_offset */
static inline bool e9810_wake_bit(u32 eint_offset, unsigned long hwirq,
				  unsigned int *bit)
{
	unsigned long b = 2UL * eint_offset + hwirq;

	if (hwirq >= 8 || b >= 32)
		return false;
	*bit = b;
	return true;
}

/* 1 = masked: a wake-enabled EINT clears its bit */
static inline u32 e9810_wake_mask_set(u32 mask, unsigned int bit, bool on)
{
	return on ? mask & ~(1U << bit) : mask | (1U << bit);
}

/* FLTCON register @r (0: pins 0-3, 1: pins 4-7): each of @nr_pins := @flt */
static inline u32 e9810_fltcon_value(u32 old, unsigned int r,
				     unsigned int nr_pins, u8 flt)
{
	unsigned int pin;

	for (pin = r * 4; pin < nr_pins && pin < r * 4 + 4; pin++) {
		old &= ~(0xffU << (8 * (pin % 4)));
		old |= (u32)flt << (8 * (pin % 4));
	}
	return old;
}

/*
 * Arming decision, taken before any register is touched (R1-S6). NULL: arm;
 * else the reason nothing is written (no EINT_MASK, FLTCON or PMU write).
 */
static inline const char *e9810_arm_refusal(bool has_prop, u32 offset,
					    u32 want_offset, bool s1c_armed,
					    bool already_armed, bool pmu_ok)
{
	if (!has_prop)
		return "no samsung,eint-wakeup-mask-offset";
	if (offset != want_offset)
		return "mask offset is not the PMU EINT_WAKEUP_MASK";
	if (s1c_armed)
		return "the S1c diagnostic owns PMU 0x60c and the gpa filters in this DTB";
	if (already_armed)
		return "another controller is already armed";
	if (!pmu_ok)
		return "no PMU regmap";
	return NULL;
}

/* PMU access for the sleep-time mask (R1-S2): 0 or -errno */
struct e9810_pmu_io {
	void *ctx;
	int (*rd)(void *ctx, u32 *val);
	int (*wr)(void *ctx, u32 val);
};

struct e9810_wake_state {
	u32 saved;	/* the value before the first sleep write */
	bool owned;	/* the register may hold our value: restore owed */
};

/*
 * Put the saved value back; ownership ends only once it reads back. True
 * when nothing is owed any more.
 */
static inline bool e9810_wake_restore(const struct e9810_pmu_io *io,
				      struct e9810_wake_state *st)
{
	u32 rb = 0;

	if (!st->owned)
		return true;
	if (io->wr(io->ctx, st->saved) || io->rd(io->ctx, &rb) ||
	    rb != st->saved)
		return false;
	st->owned = false;
	return true;
}

/*
 * Install @mask for a sleep. The original value is saved only while nothing
 * is owed (a failed earlier restore keeps the first saved value), and
 * ownership starts before the write, so every later failure restores.
 * 0: installed and read back. Else an error, with the saved value restored
 * unless that restore failed too (still owed: retried by the next resume or
 * install).
 */
static inline int e9810_wake_install(const struct e9810_pmu_io *io,
				     struct e9810_wake_state *st, u32 mask,
				     u32 *rb_out)
{
	u32 rb = 0;
	int ret;

	if (!st->owned) {
		ret = io->rd(io->ctx, &st->saved);
		if (ret)
			return ret;	/* nothing written */
		st->owned = true;
	}
	ret = io->wr(io->ctx, mask);
	if (!ret)
		ret = io->rd(io->ctx, &rb);
	*rb_out = rb;
	if (!ret && rb == mask)
		return 0;
	e9810_wake_restore(io, st);
	return ret ? ret : -EIO;
}
/* e9810-pure-end */

struct exynos9810_eint_wake {
	struct samsung_pinctrl_drv_data *d;
	struct regmap *pmu;
	raw_spinlock_t lock;		/* mask */
	u32 mask;			/* 1 = masked */
	struct e9810_pmu_io io;		/* PMU 0x60c through @pmu */
	struct e9810_wake_state st;	/* saved value, restore owed */
};

/* the armed ALIVE controller; NULL: nothing is written (6.12 behaviour) */
static struct exynos9810_eint_wake *exynos9810_wake;
/* software-only tracking when not armed (bounded shifts, per SoC) */
static u32 exynos9810_soft_wake_mask = EXYNOS_EINT_WAKEUP_MASK_DISABLED;

static bool exynos9810_wake_owns(struct samsung_pinctrl_drv_data *d)
{
	struct exynos9810_eint_wake *w = READ_ONCE(exynos9810_wake);

	return w && w->d == d;
}

/*
 * integration-9 (int8 loglimit rule): wake enables/disables come with every
 * sleep (drivers' suspend/resume) and the PMU/filter lines once per sleep:
 * the first 32 of each kind at info, then debug with an hourly count.
 * Refusals and failed restores always print.
 */
static struct crownlte_loglimit e9810_wake_ll =
	CROWNLTE_LOGLIMIT_INIT("exynos9810 EINT wake enable/disable", 32);
static struct crownlte_loglimit e9810_sleep_ll =
	CROWNLTE_LOGLIMIT_INIT("exynos9810 EINT wake/filter sleep lines", 32);

static int exynos9810_wkup_irq_set_wake(struct irq_data *irqd, unsigned int on)
{
	struct samsung_pin_bank *bank = irq_data_get_irq_chip_data(irqd);
	struct exynos9810_eint_wake *w = READ_ONCE(exynos9810_wake);
	unsigned int shift = 0;
	bool has_bit = e9810_wake_bit(bank->eint_offset, irqd->hwirq, &shift);
	unsigned long flags;

	if (!w || w->d != bank->drvdata) {
		if (crownlte_loglimit(&e9810_wake_ll))
			pr_info("wake %s for irq %u (%s-%lu): software only (no PMU EINT wake mask armed for this controller)\n",
				on ? "enabled" : "disabled", irqd->irq, bank->name,
				irqd->hwirq);
		else
			pr_debug("wake %s for irq %u (%s-%lu): software only\n",
				 on ? "enabled" : "disabled", irqd->irq, bank->name,
				 irqd->hwirq);
		if (has_bit && !w)
			exynos9810_soft_wake_mask =
				e9810_wake_mask_set(exynos9810_soft_wake_mask,
						    shift, on);
		return 0;
	}

	if (!has_bit) {
		/* gpa4: no bit in EINT_WAKEUP_MASK (4.9 could not wake on it) */
		if (!on)
			return 0;
		pr_warn("wake refused for irq %u (%s-%lu): no bit for it in PMU EINT_WAKEUP_MASK %#x\n",
			irqd->irq, bank->name, irqd->hwirq,
			E9810_EINT_WAKEUP_MASK);
		return -EINVAL;
	}

	raw_spin_lock_irqsave(&w->lock, flags);
	w->mask = e9810_wake_mask_set(w->mask, shift, on);
	raw_spin_unlock_irqrestore(&w->lock, flags);

	if (crownlte_loglimit(&e9810_wake_ll))
		pr_info("wake %s for irq %u (%s-%lu): PMU EINT wake mask bit %u\n",
			on ? "enabled" : "disabled", irqd->irq, bank->name,
			irqd->hwirq, shift);
	else
		pr_debug("wake %s for irq %u (%s-%lu): PMU EINT wake mask bit %u\n",
			 on ? "enabled" : "disabled", irqd->irq, bank->name,
			 irqd->hwirq, shift);
	return 0;
}

static void
exynos9810_set_eint_wakeup_mask(struct samsung_pinctrl_drv_data *drvdata,
				struct exynos_irq_chip *irq_chip)
{
	/* armed: the syscore suspend writes the final mask */
	if (exynos9810_wake_owns(drvdata))
		return;
	exynos_pinctrl_set_eint_wakeup_mask(drvdata, irq_chip);
}

/*
 * crownlte sleep-1 (drivers/soc/samsung/exynos9810-sleep.c,
 * include/soc/samsung/exynos9810-sleep.h): the armed mask as the next
 * syscore suspend writes it, and the Linux IRQ of a wake bit for the
 * wakeup reason. Read only, any context (raw lock / RCU lookup).
 */
int exynos9810_eint_wake_query(u32 *mask)
{
	struct exynos9810_eint_wake *w = READ_ONCE(exynos9810_wake);
	unsigned long flags;

	if (!w)
		return -ENODEV;
	raw_spin_lock_irqsave(&w->lock, flags);
	*mask = w->mask;
	raw_spin_unlock_irqrestore(&w->lock, flags);
	return 0;
}
EXPORT_SYMBOL_GPL(exynos9810_eint_wake_query);

int exynos9810_eint_wake_virq(unsigned int bit, const char **bank_name,
			      unsigned int *pin)
{
	struct exynos9810_eint_wake *w = READ_ONCE(exynos9810_wake);
	unsigned int i, shift;

	if (!w)
		return -ENODEV;
	for (i = 0; i < w->d->nr_banks; i++) {
		struct samsung_pin_bank *b = &w->d->pin_banks[i];
		unsigned long hw;

		if (b->eint_type != EINT_TYPE_WKUP)
			continue;
		for (hw = 0; hw < b->nr_pins; hw++) {
			if (!e9810_wake_bit(b->eint_offset, hw, &shift) ||
			    shift != bit)
				continue;
			if (bank_name)
				*bank_name = b->name;
			if (pin)
				*pin = hw;
			return b->irq_domain ?
			       (int)irq_find_mapping(b->irq_domain, hw) : 0;
		}
	}
	return -ENOENT;
}
EXPORT_SYMBOL_GPL(exynos9810_eint_wake_virq);

static const struct exynos_irq_chip exynos9810_wkup_irq_chip __initconst = {
	.chip = {
		.name = "exynos9810_wkup_irq_chip",
		.irq_unmask = exynos_irq_unmask,
		.irq_mask = exynos_irq_mask,
		.irq_ack = exynos_irq_ack,
		.irq_set_type = exynos_irq_set_type,
		.irq_set_wake = exynos9810_wkup_irq_set_wake,
		.irq_request_resources = exynos_irq_request_resources,
		.irq_release_resources = exynos_irq_release_resources,
	},
	.eint_con = EXYNOS7_WKUP_ECON_OFFSET,
	.eint_mask = EXYNOS7_WKUP_EMASK_OFFSET,
	.eint_pend = EXYNOS7_WKUP_EPEND_OFFSET,
	.eint_wake_mask_value = &exynos9810_soft_wake_mask,
	.eint_wake_mask_reg = E9810_EINT_WAKEUP_MASK,
	.set_eint_wakeup_mask = exynos9810_set_eint_wakeup_mask,
};

static void __iomem *exynos9810_fltcon(struct samsung_pin_bank *bank)
{
	return bank->eint_base + EXYNOS_GPIO_EFLTCON_OFFSET +
	       2 * bank->eint_offset;
}

/* every pin of @bank to @flt (4.9 exynos_eint_flt_config()); other bytes kept */
static void exynos9810_eint_flt_set(struct samsung_pin_bank *bank, u8 flt)
{
	void __iomem *reg = exynos9810_fltcon(bank);
	unsigned long flags;
	unsigned int r;

	raw_spin_lock_irqsave(&bank->slock, flags);
	for (r = 0; r * 4 < bank->nr_pins; r++)
		writel(e9810_fltcon_value(readl(reg + 4 * r), r, bank->nr_pins,
					  flt), reg + 4 * r);
	raw_spin_unlock_irqrestore(&bank->slock, flags);
}

static bool exynos9810_flt_bank(struct samsung_pin_bank *bank)
{
	return bank->eint_type == EINT_TYPE_WKUP ||
	       bank->eint_type == EINT_TYPE_WKUP_MUX;
}

/* one log line: FLTCON0/1 of every wakeup bank of @d */
/* routine: a per-sleep call (in sleep / after resume), bounded as above */
static void exynos9810_flt_log(struct samsung_pinctrl_drv_data *d,
			       const char *when, bool routine)
{
	char buf[160];
	int i, n = 0;

	if (routine && !crownlte_loglimit(&e9810_sleep_ll))
		return;		/* nothing formatted (register reads skipped) */

	for (i = 0; i < d->nr_banks && n < sizeof(buf); i++) {
		struct samsung_pin_bank *bank = &d->pin_banks[i];
		void __iomem *reg = exynos9810_fltcon(bank);

		if (!exynos9810_flt_bank(bank))
			continue;
		n += scnprintf(buf + n, sizeof(buf) - n, " %s %#x", bank->name,
			       readl(reg));
		if (bank->nr_pins > 4)
			n += scnprintf(buf + n, sizeof(buf) - n, "/%#x",
				       readl(reg + 4));
	}
	dev_info(d->dev, "exynos9810 EINT filters %s:%s\n", when, buf);
}

static int exynos9810_pmu_rd(void *ctx, u32 *val)
{
	struct exynos9810_eint_wake *w = ctx;
	unsigned int v = 0;
	int ret = regmap_read(w->pmu, E9810_EINT_WAKEUP_MASK, &v);

	*val = v;
	return ret;
}

static int exynos9810_pmu_wr(void *ctx, u32 val)
{
	struct exynos9810_eint_wake *w = ctx;

	return regmap_write(w->pmu, E9810_EINT_WAKEUP_MASK, val);
}

/*
 * A restore still owed (a failed restore in an aborted sleep or at resume):
 * retried here. Interrupts off (syscore) or the pinctrl resume_early, which
 * never overlap. Logged.
 */
static void exynos9810_eint_wake_restore_owed(struct exynos9810_eint_wake *w,
					      const char *when)
{
	bool ok;

	if (!w->st.owned)
		return;
	ok = e9810_wake_restore(&w->io, &w->st);
	if (!ok || crownlte_loglimit(&e9810_sleep_ll))	/* a failure always */
		pr_info("exynos9810 EINT wake: PMU %#x back to %#x %s%s\n",
			E9810_EINT_WAKEUP_MASK, w->st.saved, when,
			ok ? "" : ": did NOT read back, still owed (retried at the next resume)");
}

static int exynos9810_eint_wake_syscore_suspend(void)
{
	struct exynos9810_eint_wake *w = READ_ONCE(exynos9810_wake);
	unsigned long flags;
	u32 mask, rb = 0;
	int ret;

	if (!w)
		return 0;

	raw_spin_lock_irqsave(&w->lock, flags);
	mask = w->mask;
	raw_spin_unlock_irqrestore(&w->lock, flags);

	/* R1-S2: ownership from the save on; every failure restores */
	ret = e9810_wake_install(&w->io, &w->st, mask, &rb);
	if (ret) {
		pr_err("exynos9810 EINT wake: PMU %#x write %#x failed (ret %d, read back %#x): sleep refused; %s\n",
		       E9810_EINT_WAKEUP_MASK, mask, ret, rb,
		       w->st.owned ? "original value NOT restored, still owed" :
				     "original value in place");
		return ret;
	}
	if (crownlte_loglimit(&e9810_sleep_ll))
		pr_info("exynos9810 EINT wake: PMU %#x %#x -> %#x for the sleep (clear bits = wake-enabled EINTs)\n",
			E9810_EINT_WAKEUP_MASK, w->st.saved, mask);
	exynos9810_flt_log(w->d, "in sleep (0x80 = analog)", true);
	return 0;
}

static void exynos9810_eint_wake_syscore_resume(void)
{
	struct exynos9810_eint_wake *w = READ_ONCE(exynos9810_wake);

	if (w)
		exynos9810_eint_wake_restore_owed(w, "after the sleep");
}

static struct syscore_ops exynos9810_eint_wake_syscore_ops = {
	.suspend = exynos9810_eint_wake_syscore_suspend,
	.resume = exynos9810_eint_wake_syscore_resume,
};

/*
 * R1-S5: devm action, registered right after the syscore ops: a pinctrl
 * probe that fails later (gpiolib, pinctrl_enable) unregisters them and
 * unpublishes the state before devm frees it (devm runs in reverse order;
 * the state was allocated before this action).
 */
static void exynos9810_eint_wake_release(void *data)
{
	struct exynos9810_eint_wake *w = data;

	unregister_syscore_ops(&exynos9810_eint_wake_syscore_ops);
	if (READ_ONCE(exynos9810_wake) == w)
		WRITE_ONCE(exynos9810_wake, NULL);
	dev_info(w->d->dev, "exynos9810 EINT wake: released (probe unwound)\n");
}

/*
 * Armed DT only, at probe, before the bank's chained parents are installed
 * (S3 adds gpa4's, GIC SPI 446/447): every EINT of the bank masked, as no
 * IRQ of it can be requested yet (request/startup unmasks). An EINT left
 * unmasked by the boot loader would otherwise reach a chained handler with
 * no mapped child and storm. Logged only if it changes something. Called
 * only after exynos9810_eint_wake_prepare() accepted the arming (R1-S6).
 */
static __init void exynos9810_eint_mask_unrequested(struct samsung_pin_bank *bank)
{
	struct samsung_pinctrl_drv_data *d = bank->drvdata;
	void __iomem *reg = bank->eint_base + bank->irq_chip->eint_mask +
			    bank->eint_offset;
	u32 all = GENMASK(bank->nr_pins - 1, 0), old;
	unsigned long flags;

	if (clk_enable(d->pclk))
		return;
	raw_spin_lock_irqsave(&bank->slock, flags);
	old = readl(reg);
	if ((old & all) != all)
		writel(old | all, reg);
	raw_spin_unlock_irqrestore(&bank->slock, flags);
	clk_disable(d->pclk);
	if ((old & all) != all)
		dev_info(d->dev, "%s: EINT mask %#x -> %#x at probe (no IRQ requested yet)\n",
			 bank->name, old, old | all);
}

/*
 * R1-S6: every arming prerequisite is checked here, before the bank loop
 * writes anything: the property, the exact offset, S1c, a second claim,
 * the PMU regmap. NULL: not armed, and no register of this controller is
 * written by this code (no EINT_MASK, FLTCON or PMU write).
 */
static __init struct exynos9810_eint_wake *
exynos9810_eint_wake_prepare(struct samsung_pinctrl_drv_data *d)
{
	struct device_node *np = d->dev->of_node;
	struct device_node *pm;
	struct exynos9810_eint_wake *w;
	struct regmap *pmu = NULL;
	bool has_prop, s1c;
	const char *why;
	u32 reg = 0;

	has_prop = !of_property_read_u32(np, "samsung,eint-wakeup-mask-offset",
					 &reg);
	if (!has_prop)
		return NULL;	/* not armed; quiet (every non-S3 DTB) */
	pm = of_find_compatible_node(NULL, NULL, "samsung,exynos9810-pm");
	s1c = pm && of_device_is_available(pm) &&
	      of_property_match_string(pm, "samsung,suspend-s1", "c") >= 0;
	of_node_put(pm);
	if (reg == E9810_EINT_WAKEUP_MASK && !s1c && !exynos9810_wake) {
		pmu = syscon_regmap_lookup_by_phandle(np, "samsung,pmu-syscon");
		if (IS_ERR(pmu)) {
			dev_err(d->dev, "exynos9810 EINT wake: PMU regmap: %ld\n",
				PTR_ERR(pmu));
			pmu = NULL;
		}
	}
	why = e9810_arm_refusal(has_prop, reg, E9810_EINT_WAKEUP_MASK, s1c,
				exynos9810_wake != NULL, pmu != NULL);
	if (why) {
		dev_warn(d->dev, "exynos9810 EINT wake: not armed, nothing written: %s\n",
			 why);
		return NULL;
	}
	w = devm_kzalloc(d->dev, sizeof(*w), GFP_KERNEL);
	if (!w)
		return NULL;
	w->d = d;
	w->pmu = pmu;
	w->mask = EXYNOS_EINT_WAKEUP_MASK_DISABLED;
	w->io.ctx = w;
	w->io.rd = exynos9810_pmu_rd;
	w->io.wr = exynos9810_pmu_wr;
	raw_spin_lock_init(&w->lock);
	return w;
}

/* after the bank loop: the 4.9 run-time filters, then publish */
static __init void exynos9810_eint_wake_arm(struct exynos9810_eint_wake *w)
{
	struct samsung_pinctrl_drv_data *d = w->d;
	u32 boot = 0;
	int i, ret;

	regmap_read(w->pmu, E9810_EINT_WAKEUP_MASK, &boot);
	if (clk_enable(d->pclk)) {
		dev_err(d->dev, "exynos9810 EINT wake: pclk: not armed\n");
		return;
	}
	exynos9810_flt_log(d, "at boot", false);
	for (i = 0; i < d->nr_banks; i++)
		if (exynos9810_flt_bank(&d->pin_banks[i]))
			exynos9810_eint_flt_set(&d->pin_banks[i],
						E9810_FLTCON_DIGITAL);
	exynos9810_flt_log(d, "now (0xc0 = digital, as 4.9)", false);
	clk_disable(d->pclk);

	WRITE_ONCE(exynos9810_wake, w);
	register_syscore_ops(&exynos9810_eint_wake_syscore_ops);
	ret = devm_add_action_or_reset(d->dev, exynos9810_eint_wake_release, w);
	if (ret) {
		dev_err(d->dev, "exynos9810 EINT wake: devm action %d: not armed\n",
			ret);
		return;
	}
	dev_info(d->dev, "exynos9810 EINT wake: armed; PMU %#x (boot %#x) is written at system sleep from the wake-enabled EINTs and restored at resume\n",
		 E9810_EINT_WAKEUP_MASK, boot);
}

/* suspend_late / resume_early of the 9810 ALIVE controller */
void exynos9810_pinctrl_suspend(struct samsung_pin_bank *bank)
{
	exynos_pinctrl_suspend(bank);
	if (exynos9810_wake_owns(bank->drvdata) && exynos9810_flt_bank(bank))
		exynos9810_eint_flt_set(bank, E9810_FLTCON_ANALOG);
}

void exynos9810_pinctrl_resume(struct samsung_pin_bank *bank)
{
	struct samsung_pinctrl_drv_data *d = bank->drvdata;

	exynos_pinctrl_resume(bank);
	if (!exynos9810_wake_owns(d))
		return;
	if (exynos9810_flt_bank(bank))
		exynos9810_eint_flt_set(bank, E9810_FLTCON_DIGITAL);
	if (bank == &d->pin_banks[d->nr_banks - 1]) {
		exynos9810_flt_log(d, "after resume", true);
		/*
		 * R1-S2: an aborted sleep whose restore failed gets no syscore
		 * resume; retry what is still owed here
		 */
		exynos9810_eint_wake_restore_owed(READ_ONCE(exynos9810_wake),
						  "at resume_early (retry)");
	}
}

/* list of external wakeup controllers supported */
static const struct of_device_id exynos_wkup_irq_ids[] = {
	{ .compatible = "samsung,s5pv210-wakeup-eint",
			.data = &s5pv210_wkup_irq_chip },
	{ .compatible = "samsung,exynos4210-wakeup-eint",
			.data = &exynos4210_wkup_irq_chip },
	{ .compatible = "samsung,exynos7-wakeup-eint",
			.data = &exynos7_wkup_irq_chip },
	{ .compatible = "samsung,exynos9810-wakeup-eint",
			.data = &exynos9810_wkup_irq_chip },
	{ .compatible = "samsung,exynos850-wakeup-eint",
			.data = &exynos7_wkup_irq_chip },
	{ .compatible = "samsung,exynosautov9-wakeup-eint",
			.data = &exynos7_wkup_irq_chip },
	{ .compatible = "samsung,exynosautov920-wakeup-eint",
			.data = &exynosautov920_wkup_irq_chip },
	{ }
};

/* interrupt handler for wakeup interrupts 0..15 */
static void exynos_irq_eint0_15(struct irq_desc *desc)
{
	struct exynos_weint_data *eintd = irq_desc_get_handler_data(desc);
	struct samsung_pin_bank *bank = eintd->bank;
	struct irq_chip *chip = irq_desc_get_chip(desc);

	chained_irq_enter(chip, desc);

	generic_handle_domain_irq(bank->irq_domain, eintd->irq);

	chained_irq_exit(chip, desc);
}

static inline void exynos_irq_demux_eint(unsigned int pend,
						struct irq_domain *domain)
{
	unsigned int irq;

	while (pend) {
		irq = fls(pend) - 1;
		generic_handle_domain_irq(domain, irq);
		pend &= ~(1 << irq);
	}
}

/* interrupt handler for wakeup interrupt 16 */
static void exynos_irq_demux_eint16_31(struct irq_desc *desc)
{
	struct irq_chip *chip = irq_desc_get_chip(desc);
	struct exynos_muxed_weint_data *eintd = irq_desc_get_handler_data(desc);
	unsigned int pend;
	unsigned int mask;
	int i;

	chained_irq_enter(chip, desc);

	/*
	 * just enable the clock once here, to avoid an enable/disable dance for
	 * each bank.
	 */
	if (eintd->nr_banks) {
		struct samsung_pin_bank *b = eintd->banks[0];

		if (clk_enable(b->drvdata->pclk)) {
			dev_err(b->gpio_chip.parent,
				"unable to enable clock for pending IRQs\n");
			goto out;
		}
	}

	for (i = 0; i < eintd->nr_banks; ++i) {
		struct samsung_pin_bank *b = eintd->banks[i];
		pend = readl(b->eint_base + b->irq_chip->eint_pend
				+ b->eint_offset);
		mask = readl(b->eint_base + b->irq_chip->eint_mask
				+ b->eint_offset);
		exynos_irq_demux_eint(pend & ~mask, b->irq_domain);
	}

	if (eintd->nr_banks)
		clk_disable(eintd->banks[0]->drvdata->pclk);

out:
	chained_irq_exit(chip, desc);
}

/*
 * exynos_eint_wkup_init() - setup handling of external wakeup interrupts.
 * @d: driver data of samsung pinctrl driver.
 */
__init int exynos_eint_wkup_init(struct samsung_pinctrl_drv_data *d)
{
	struct device *dev = d->dev;
	struct device_node *wkup_np __free(device_node) = NULL;
	struct device_node *np;
	struct samsung_pin_bank *bank;
	struct exynos_weint_data *weint_data;
	struct exynos_muxed_weint_data *muxed_data;
	const struct exynos_irq_chip *irq_chip;
	unsigned int muxed_banks = 0;
	struct exynos9810_eint_wake *e9810_w = NULL;
	unsigned int i;
	int idx, irq;

	for_each_child_of_node(dev->of_node, np) {
		const struct of_device_id *match;

		match = of_match_node(exynos_wkup_irq_ids, np);
		if (match) {
			irq_chip = match->data;
			wkup_np = np;
			break;
		}
	}
	if (!wkup_np)
		return -ENODEV;

	/* R1-S6: decide (and validate) before any register write */
	if (irq_chip == &exynos9810_wkup_irq_chip)
		e9810_w = exynos9810_eint_wake_prepare(d);

	bank = d->pin_banks;
	for (i = 0; i < d->nr_banks; ++i, ++bank) {
		if (bank->eint_type != EINT_TYPE_WKUP)
			continue;

		bank->irq_chip = devm_kmemdup(dev, irq_chip, sizeof(*irq_chip),
					      GFP_KERNEL);
		if (!bank->irq_chip)
			return -ENOMEM;
		bank->irq_chip->chip.name = bank->name;
		if (e9810_w)
			exynos9810_eint_mask_unrequested(bank);

		bank->irq_domain = irq_domain_create_linear(bank->fwnode,
				bank->nr_pins, &exynos_eint_irqd_ops, bank);
		if (!bank->irq_domain) {
			dev_err(dev, "wkup irq domain add failed\n");
			return -ENXIO;
		}

		if (!fwnode_property_present(bank->fwnode, "interrupts")) {
			bank->eint_type = EINT_TYPE_WKUP_MUX;
			++muxed_banks;
			continue;
		}

		weint_data = devm_kcalloc(dev,
					  bank->nr_pins, sizeof(*weint_data),
					  GFP_KERNEL);
		if (!weint_data)
			return -ENOMEM;

		for (idx = 0; idx < bank->nr_pins; ++idx) {
			irq = irq_of_parse_and_map(to_of_node(bank->fwnode), idx);
			if (!irq) {
				dev_err(dev, "irq number for eint-%s-%d not found\n",
							bank->name, idx);
				continue;
			}
			weint_data[idx].irq = idx;
			weint_data[idx].bank = bank;
			irq_set_chained_handler_and_data(irq,
							 exynos_irq_eint0_15,
							 &weint_data[idx]);
		}
	}

	if (e9810_w)
		exynos9810_eint_wake_arm(e9810_w);

	if (!muxed_banks)
		return 0;

	irq = irq_of_parse_and_map(wkup_np, 0);
	if (!irq) {
		dev_err(dev, "irq number for muxed EINTs not found\n");
		return 0;
	}

	muxed_data = devm_kzalloc(dev, sizeof(*muxed_data)
		+ muxed_banks*sizeof(struct samsung_pin_bank *), GFP_KERNEL);
	if (!muxed_data)
		return -ENOMEM;
	muxed_data->nr_banks = muxed_banks;

	irq_set_chained_handler_and_data(irq, exynos_irq_demux_eint16_31,
					 muxed_data);

	bank = d->pin_banks;
	idx = 0;
	for (i = 0; i < d->nr_banks; ++i, ++bank) {
		if (bank->eint_type != EINT_TYPE_WKUP_MUX)
			continue;

		muxed_data->banks[idx++] = bank;
	}

	return 0;
}

static void exynos_set_wakeup(struct samsung_pin_bank *bank)
{
	struct exynos_irq_chip *irq_chip;

	if (bank->irq_chip) {
		irq_chip = bank->irq_chip;
		irq_chip->set_eint_wakeup_mask(bank->drvdata, irq_chip);
	}
}

void exynos_pinctrl_suspend(struct samsung_pin_bank *bank)
{
	struct exynos_eint_gpio_save *save = bank->soc_priv;
	const void __iomem *regs = bank->eint_base;

	if (bank->eint_type == EINT_TYPE_GPIO) {
		save->eint_con = readl(regs + EXYNOS_GPIO_ECON_OFFSET
				       + bank->eint_offset);
		save->eint_fltcon0 = readl(regs + EXYNOS_GPIO_EFLTCON_OFFSET
					   + 2 * bank->eint_offset);
		save->eint_fltcon1 = readl(regs + EXYNOS_GPIO_EFLTCON_OFFSET
					   + 2 * bank->eint_offset + 4);
		save->eint_mask = readl(regs + bank->irq_chip->eint_mask
					+ bank->eint_offset);

		pr_debug("%s: save     con %#010x\n",
			 bank->name, save->eint_con);
		pr_debug("%s: save fltcon0 %#010x\n",
			 bank->name, save->eint_fltcon0);
		pr_debug("%s: save fltcon1 %#010x\n",
			 bank->name, save->eint_fltcon1);
		pr_debug("%s: save    mask %#010x\n",
			 bank->name, save->eint_mask);
	} else if (bank->eint_type == EINT_TYPE_WKUP) {
		exynos_set_wakeup(bank);
	}
}

void gs101_pinctrl_suspend(struct samsung_pin_bank *bank)
{
	struct exynos_eint_gpio_save *save = bank->soc_priv;
	const void __iomem *regs = bank->eint_base;

	if (bank->eint_type == EINT_TYPE_GPIO) {
		save->eint_con = readl(regs + EXYNOS_GPIO_ECON_OFFSET
				       + bank->eint_offset);

		save->eint_fltcon0 = readl(regs + EXYNOS_GPIO_EFLTCON_OFFSET
					   + bank->eint_fltcon_offset);

		/* fltcon1 register only exists for pins 4-7 */
		if (bank->nr_pins > 4)
			save->eint_fltcon1 = readl(regs +
						EXYNOS_GPIO_EFLTCON_OFFSET
						+ bank->eint_fltcon_offset + 4);

		save->eint_mask = readl(regs + bank->irq_chip->eint_mask
					+ bank->eint_offset);

		pr_debug("%s: save     con %#010x\n",
			 bank->name, save->eint_con);
		pr_debug("%s: save fltcon0 %#010x\n",
			 bank->name, save->eint_fltcon0);
		if (bank->nr_pins > 4)
			pr_debug("%s: save fltcon1 %#010x\n",
				 bank->name, save->eint_fltcon1);
		pr_debug("%s: save    mask %#010x\n",
			 bank->name, save->eint_mask);
	} else if (bank->eint_type == EINT_TYPE_WKUP) {
		exynos_set_wakeup(bank);
	}
}

void exynosautov920_pinctrl_suspend(struct samsung_pin_bank *bank)
{
	struct exynos_eint_gpio_save *save = bank->soc_priv;
	const void __iomem *regs = bank->eint_base;

	if (bank->eint_type == EINT_TYPE_GPIO) {
		save->eint_con = readl(regs + bank->pctl_offset +
				       bank->eint_con_offset);
		save->eint_mask = readl(regs + bank->pctl_offset +
					bank->eint_mask_offset);
		pr_debug("%s: save     con %#010x\n",
			 bank->name, save->eint_con);
		pr_debug("%s: save    mask %#010x\n",
			 bank->name, save->eint_mask);
	} else if (bank->eint_type == EINT_TYPE_WKUP) {
		exynos_set_wakeup(bank);
	}
}

void gs101_pinctrl_resume(struct samsung_pin_bank *bank)
{
	struct exynos_eint_gpio_save *save = bank->soc_priv;

	void __iomem *regs = bank->eint_base;
	void __iomem *eint_fltcfg0 = regs + EXYNOS_GPIO_EFLTCON_OFFSET
		     + bank->eint_fltcon_offset;

	if (bank->eint_type == EINT_TYPE_GPIO) {
		pr_debug("%s:     con %#010x => %#010x\n", bank->name,
			 readl(regs + EXYNOS_GPIO_ECON_OFFSET
			       + bank->eint_offset), save->eint_con);

		pr_debug("%s: fltcon0 %#010x => %#010x\n", bank->name,
			 readl(eint_fltcfg0), save->eint_fltcon0);

		/* fltcon1 register only exists for pins 4-7 */
		if (bank->nr_pins > 4)
			pr_debug("%s: fltcon1 %#010x => %#010x\n", bank->name,
				 readl(eint_fltcfg0 + 4), save->eint_fltcon1);

		pr_debug("%s:    mask %#010x => %#010x\n", bank->name,
			 readl(regs + bank->irq_chip->eint_mask
			       + bank->eint_offset), save->eint_mask);

		writel(save->eint_con, regs + EXYNOS_GPIO_ECON_OFFSET
		       + bank->eint_offset);
		writel(save->eint_fltcon0, eint_fltcfg0);

		if (bank->nr_pins > 4)
			writel(save->eint_fltcon1, eint_fltcfg0 + 4);
		writel(save->eint_mask, regs + bank->irq_chip->eint_mask
		       + bank->eint_offset);
	}
}

void exynos_pinctrl_resume(struct samsung_pin_bank *bank)
{
	struct exynos_eint_gpio_save *save = bank->soc_priv;
	void __iomem *regs = bank->eint_base;

	if (bank->eint_type == EINT_TYPE_GPIO) {
		pr_debug("%s:     con %#010x => %#010x\n", bank->name,
			 readl(regs + EXYNOS_GPIO_ECON_OFFSET
			       + bank->eint_offset), save->eint_con);
		pr_debug("%s: fltcon0 %#010x => %#010x\n", bank->name,
			 readl(regs + EXYNOS_GPIO_EFLTCON_OFFSET
			       + 2 * bank->eint_offset), save->eint_fltcon0);
		pr_debug("%s: fltcon1 %#010x => %#010x\n", bank->name,
			 readl(regs + EXYNOS_GPIO_EFLTCON_OFFSET
			       + 2 * bank->eint_offset + 4),
			 save->eint_fltcon1);
		pr_debug("%s:    mask %#010x => %#010x\n", bank->name,
			 readl(regs + bank->irq_chip->eint_mask
			       + bank->eint_offset), save->eint_mask);

		writel(save->eint_con, regs + EXYNOS_GPIO_ECON_OFFSET
		       + bank->eint_offset);
		writel(save->eint_fltcon0, regs + EXYNOS_GPIO_EFLTCON_OFFSET
		       + 2 * bank->eint_offset);
		writel(save->eint_fltcon1, regs + EXYNOS_GPIO_EFLTCON_OFFSET
		       + 2 * bank->eint_offset + 4);
		writel(save->eint_mask, regs + bank->irq_chip->eint_mask
		       + bank->eint_offset);
	}
}

void exynosautov920_pinctrl_resume(struct samsung_pin_bank *bank)
{
	struct exynos_eint_gpio_save *save = bank->soc_priv;
	void __iomem *regs = bank->eint_base;

	if (bank->eint_type == EINT_TYPE_GPIO) {
		/* exynosautov920 has eint_con_offset for all but one bank */
		if (!bank->eint_con_offset)
			exynos_pinctrl_resume(bank);

		pr_debug("%s:     con %#010x => %#010x\n", bank->name,
			 readl(regs + bank->pctl_offset + bank->eint_con_offset),
			 save->eint_con);
		pr_debug("%s:    mask %#010x => %#010x\n", bank->name,
			 readl(regs + bank->pctl_offset +
			       bank->eint_mask_offset), save->eint_mask);

		writel(save->eint_con,
		       regs + bank->pctl_offset + bank->eint_con_offset);
		writel(save->eint_mask,
		       regs + bank->pctl_offset + bank->eint_mask_offset);
	}
}

static void exynos_retention_enable(struct samsung_pinctrl_drv_data *drvdata)
{
	if (drvdata->retention_ctrl->refcnt)
		atomic_inc(drvdata->retention_ctrl->refcnt);
}

static void exynos_retention_disable(struct samsung_pinctrl_drv_data *drvdata)
{
	struct samsung_retention_ctrl *ctrl = drvdata->retention_ctrl;
	struct regmap *pmu_regs = ctrl->priv;
	int i;

	if (ctrl->refcnt && !atomic_dec_and_test(ctrl->refcnt))
		return;

	for (i = 0; i < ctrl->nr_regs; i++)
		regmap_write(pmu_regs, ctrl->regs[i], ctrl->value);
}

struct samsung_retention_ctrl *
exynos_retention_init(struct samsung_pinctrl_drv_data *drvdata,
		      const struct samsung_retention_data *data)
{
	struct samsung_retention_ctrl *ctrl;
	struct regmap *pmu_regs;
	int i;

	ctrl = devm_kzalloc(drvdata->dev, sizeof(*ctrl), GFP_KERNEL);
	if (!ctrl)
		return ERR_PTR(-ENOMEM);

	pmu_regs = exynos_get_pmu_regmap();
	if (IS_ERR(pmu_regs))
		return ERR_CAST(pmu_regs);

	ctrl->priv = pmu_regs;
	ctrl->regs = data->regs;
	ctrl->nr_regs = data->nr_regs;
	ctrl->value = data->value;
	ctrl->refcnt = data->refcnt;
	ctrl->enable = exynos_retention_enable;
	ctrl->disable = exynos_retention_disable;

	/* Ensure that retention is disabled on driver init */
	for (i = 0; i < ctrl->nr_regs; i++)
		regmap_write(pmu_regs, ctrl->regs[i], ctrl->value);

	return ctrl;
}
