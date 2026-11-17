// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2014 Samsung Electronics Co.Ltd
 * http://www.samsung.com
 *
 * MCU IPC (AP<->CP mailbox) driver: crownlte 6.12 forward port of the 4.9
 * K49 drivers/misc/mcu_ipc/mcu_ipc.c (Documentation/crownlte/modem-1.md).
 *
 * 6.12 differences, all deliberate:
 *  - the mailbox starts DISARMED: every register write is refused (and
 *    counted) and no interrupt is requested until the modem driver calls
 *    mcu_ipc_arm(), which it does only with the owner gate G-CP armed in
 *    the DT (samsung,crownlte-g-cp). The M0 trial (and any DT without
 *    G-CP) therefore only reads the mailbox (mcu_ipc_snapshot());
 *  - 4.9's probe-time INTCR1 clear moves into mcu_ipc_arm();
 *  - the GATE_MAILBOX_AP2CP clock from the DT is held enabled, so no read
 *    can hit a gated block (6.12 disables unused clocks, 4.9 did not);
 *  - the interrupt is a wakeup source once armed (s2idle needs it to wake
 *    on CP traffic; deep sleep wakes through the PMU mask, as 4.9).
 */

#define pr_fmt(fmt) "mcu_ipc: " fmt

#include <linux/bitops.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/ratelimit.h>
#include <linux/mcu_ipc.h>

#include "regs-mcu_ipc.h"
#include "mcu_ipc.h"

static struct mcu_ipc_drv_data mcu_dat[MCU_MAX];

static inline bool mcu_ipc_valid(enum mcu_ipc_region id)
{
	return id < MCU_MAX && READ_ONCE(mcu_dat[id].ioaddr);
}

static inline void mcu_ipc_writel(enum mcu_ipc_region id, u32 val, long reg)
{
	if (unlikely(!READ_ONCE(mcu_dat[id].armed))) {
		static DEFINE_RATELIMIT_STATE(rs, 5 * HZ, 4);

		atomic_inc(&mcu_dat[id].refused_writes);
		if (__ratelimit(&rs))
			pr_err("mailbox %u not armed: write %#x to +%#lx refused (G-CP closed)\n",
			       id, val, reg);
		return;
	}
	writel(val, mcu_dat[id].ioaddr + reg);
}

static inline u32 mcu_ipc_readl(enum mcu_ipc_region id, long reg)
{
	return readl(mcu_dat[id].ioaddr + reg);
}

void mcu_ipc_reg_dump(enum mcu_ipc_region id)
{
	unsigned long flags;
	u32 i, value;

	if (!mcu_ipc_valid(id))
		return;

	spin_lock_irqsave(&mcu_dat[id].reg_lock, flags);
	for (i = 0; i < 4; i++) {
		value = mcu_ipc_readl(id, EXYNOS_MCU_IPC_ISSR0 + (4 * i));
		dev_info(mcu_dat[id].mcu_ipc_dev, "mbox dump: 0x%02x: 0x%04x\n",
			 i, value);
	}
	spin_unlock_irqrestore(&mcu_dat[id].reg_lock, flags);
}
EXPORT_SYMBOL(mcu_ipc_reg_dump);

/* Read-only snapshot for the M0 trial: ISSR0..63, INTMR/INTSR/INTMSR 0/1. */
void mcu_ipc_snapshot(enum mcu_ipc_region id)
{
	struct device *dev;
	u32 v[8];
	int i, j;

	if (!mcu_ipc_valid(id))
		return;
	dev = mcu_dat[id].mcu_ipc_dev;

	dev_info(dev, "snapshot: MCUCTLR %#x INTMR0 %#x INTSR0 %#x INTMSR0 %#x INTMR1 %#x INTSR1 %#x INTMSR1 %#x\n",
		 mcu_ipc_readl(id, EXYNOS_MCU_IPC_MCUCTLR),
		 mcu_ipc_readl(id, EXYNOS_MCU_IPC_INTMR0),
		 mcu_ipc_readl(id, EXYNOS_MCU_IPC_INTSR0),
		 mcu_ipc_readl(id, EXYNOS_MCU_IPC_INTMSR0),
		 mcu_ipc_readl(id, EXYNOS_MCU_IPC_INTMR1),
		 mcu_ipc_readl(id, EXYNOS_MCU_IPC_INTSR1),
		 mcu_ipc_readl(id, EXYNOS_MCU_IPC_INTMSR1));
	for (i = 0; i < MAX_MBOX_NUM; i += 8) {
		for (j = 0; j < 8; j++)
			v[j] = mcu_ipc_readl(id, EXYNOS_MCU_IPC_ISSR0 + 4 * (i + j));
		dev_info(dev, "snapshot: ISSR%02d..%02d %08x %08x %08x %08x %08x %08x %08x %08x\n",
			 i, i + 7, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
	}
}
EXPORT_SYMBOL(mcu_ipc_snapshot);

static irqreturn_t mcu_ipc_handler(int irq, void *data)
{
	struct mcu_ipc_drv_data *d = data;
	u32 irq_stat, i;
	u32 id = d->id;

	spin_lock(&mcu_dat[id].reg_lock);

	/* Check raised interrupts */
	irq_stat = mcu_ipc_readl(id, EXYNOS_MCU_IPC_INTSR0) & 0xFFFF0000;

	/* Only clear and handle unmasked interrupts */
	irq_stat &= mcu_dat[id].unmasked_irq << 16;

	/* Interrupt Clear */
	mcu_ipc_writel(id, irq_stat, EXYNOS_MCU_IPC_INTCR0);
	spin_unlock(&mcu_dat[id].reg_lock);

	for (i = 0; i < 16; i++) {
		if (irq_stat & (1 << (i + 16))) {
			void (*handler)(void *) = NULL;
			void *hdata = NULL;

			/* a consistent pair: unregister may run on another CPU */
			spin_lock(&mcu_dat[id].reg_lock);
			if ((1 << (i + 16)) & mcu_dat[id].registered_irq) {
				handler = mcu_dat[id].hd[i].handler;
				hdata = mcu_dat[id].hd[i].data;
			}
			spin_unlock(&mcu_dat[id].reg_lock);
			if (handler)
				handler(hdata);
			else
				dev_err_ratelimited(mcu_dat[id].mcu_ipc_dev,
						    "Unregistered INT received.\n");

			irq_stat &= ~(1 << (i + 16));
		}

		if (!irq_stat)
			break;
	}

	return IRQ_HANDLED;
}

int mbox_request_irq(enum mcu_ipc_region id, u32 int_num,
		     void (*handler)(void *), void *data)
{
	unsigned long flags;

	if (!handler || int_num > 15 || id >= MCU_MAX)
		return -EINVAL;

	spin_lock_irqsave(&mcu_dat[id].reg_lock, flags);
	mcu_dat[id].hd[int_num].data = data;
	mcu_dat[id].hd[int_num].handler = handler;
	mcu_dat[id].registered_irq |= 1 << (int_num + 16);
	set_bit(int_num, &mcu_dat[id].unmasked_irq);
	spin_unlock_irqrestore(&mcu_dat[id].reg_lock, flags);

	return 0;
}
EXPORT_SYMBOL(mbox_request_irq);

/* Unmask a single mailbox interrupt. */
int mbox_enable_irq(enum mcu_ipc_region id, u32 int_num)
{
	unsigned long flags;
	unsigned long tmp;

	if (!mcu_ipc_valid(id) || int_num > 15)
		return -EINVAL;
	/* The irq should have been registered. */
	if (!(mcu_dat[id].registered_irq & BIT(int_num + 16)))
		return -EINVAL;

	spin_lock_irqsave(&mcu_dat[id].reg_lock, flags);

	tmp = mcu_ipc_readl(id, EXYNOS_MCU_IPC_INTMR0);

	/* Clear the mask if it was set. */
	if (test_and_clear_bit(int_num + 16, &tmp))
		mcu_ipc_writel(id, tmp, EXYNOS_MCU_IPC_INTMR0);

	/* Mark the irq as unmasked */
	set_bit(int_num, &mcu_dat[id].unmasked_irq);

	spin_unlock_irqrestore(&mcu_dat[id].reg_lock, flags);

	return 0;
}
EXPORT_SYMBOL(mbox_enable_irq);

/*
 * Check (and clear) the status of a masked mailbox interrupt: a masked
 * interrupt sets its status bit without raising the hard interrupt.
 */
int mbox_check_irq(enum mcu_ipc_region id, u32 int_num)
{
	unsigned long flags;
	u32 irq_stat;

	if (!mcu_ipc_valid(id) || int_num > 15)
		return -EINVAL;
	/* Interrupt must have been registered. */
	if (!(mcu_dat[id].registered_irq & BIT(int_num + 16)))
		return -EINVAL;

	spin_lock_irqsave(&mcu_dat[id].reg_lock, flags);

	/* Interrupt must have been masked. */
	if (test_bit(int_num, &mcu_dat[id].unmasked_irq)) {
		spin_unlock_irqrestore(&mcu_dat[id].reg_lock, flags);
		return -EINVAL;
	}

	/* Check and clear the interrupt status bit. */
	irq_stat = mcu_ipc_readl(id, EXYNOS_MCU_IPC_INTSR0) & BIT(int_num + 16);
	if (irq_stat)
		mcu_ipc_writel(id, irq_stat, EXYNOS_MCU_IPC_INTCR0);

	spin_unlock_irqrestore(&mcu_dat[id].reg_lock, flags);

	return irq_stat != 0;
}
EXPORT_SYMBOL(mbox_check_irq);

/* Mask a single mailbox interrupt. */
int mbox_disable_irq(enum mcu_ipc_region id, u32 int_num)
{
	unsigned long flags;
	unsigned long irq_mask;

	if (!mcu_ipc_valid(id) || int_num > 15)
		return -EINVAL;
	/* The interrupt must have been registered. */
	if (!(mcu_dat[id].registered_irq & BIT(int_num + 16)))
		return -EINVAL;

	spin_lock_irqsave(&mcu_dat[id].reg_lock, flags);

	irq_mask = mcu_ipc_readl(id, EXYNOS_MCU_IPC_INTMR0);

	/* Set the mask if it was not already set */
	if (!test_and_set_bit(int_num + 16, &irq_mask)) {
		mcu_ipc_writel(id, irq_mask, EXYNOS_MCU_IPC_INTMR0);

		udelay(5);

		/* Reset the status bit to signal interrupt needs handling */
		mcu_ipc_writel(id, BIT(int_num + 16), EXYNOS_MCU_IPC_INTGR0);

		udelay(5);
	}

	/* Remove the irq from the umasked irqs */
	clear_bit(int_num, &mcu_dat[id].unmasked_irq);

	spin_unlock_irqrestore(&mcu_dat[id].reg_lock, flags);

	return 0;
}
EXPORT_SYMBOL(mbox_disable_irq);

/*
 * Process context only (it may sleep). When it returns, @handler is not
 * running and will not be called again, so its data may be freed.
 */
int mcu_ipc_unregister_handler(enum mcu_ipc_region id, u32 int_num,
			       void (*handler)(void *))
{
	unsigned long flags;

	if (id >= MCU_MAX || int_num > 15 || !handler)
		return -EINVAL;

	spin_lock_irqsave(&mcu_dat[id].reg_lock, flags);
	if (mcu_dat[id].hd[int_num].handler != handler) {
		spin_unlock_irqrestore(&mcu_dat[id].reg_lock, flags);
		return -EINVAL;
	}
	mcu_dat[id].hd[int_num].data = NULL;
	mcu_dat[id].hd[int_num].handler = NULL;
	mcu_dat[id].registered_irq &= ~(1 << (int_num + 16));
	clear_bit(int_num, &mcu_dat[id].unmasked_irq);
	spin_unlock_irqrestore(&mcu_dat[id].reg_lock, flags);

	/* a handler call that took the old pair before the unlock finishes here */
	if (READ_ONCE(mcu_dat[id].irq_installed))
		synchronize_irq(mcu_dat[id].irq);

	return 0;
}
EXPORT_SYMBOL(mcu_ipc_unregister_handler);

void mbox_set_interrupt(enum mcu_ipc_region id, u32 int_num)
{
	/* generate interrupt */
	if (mcu_ipc_valid(id) && int_num < 16)
		mcu_ipc_writel(id, 0x1 << int_num, EXYNOS_MCU_IPC_INTGR1);
}
EXPORT_SYMBOL(mbox_set_interrupt);

void mcu_ipc_send_command(enum mcu_ipc_region id, u32 int_num, u16 cmd)
{
	if (!mcu_ipc_valid(id))
		return;
	/* write command */
	if (int_num < 16)
		mcu_ipc_writel(id, cmd, EXYNOS_MCU_IPC_ISSR0 + (8 * int_num));

	/* generate interrupt */
	mbox_set_interrupt(id, int_num);
}
EXPORT_SYMBOL(mcu_ipc_send_command);

u32 mbox_get_value(enum mcu_ipc_region id, u32 mbx_num)
{
	if (mcu_ipc_valid(id) && mbx_num < MAX_MBOX_NUM)
		return mcu_ipc_readl(id, EXYNOS_MCU_IPC_ISSR0 + (4 * mbx_num));
	return 0;
}
EXPORT_SYMBOL(mbox_get_value);

void mbox_set_value(enum mcu_ipc_region id, u32 mbx_num, u32 msg)
{
	if (mcu_ipc_valid(id) && mbx_num < MAX_MBOX_NUM)
		mcu_ipc_writel(id, msg, EXYNOS_MCU_IPC_ISSR0 + (4 * mbx_num));
}
EXPORT_SYMBOL(mbox_set_value);

u32 mbox_extract_value(enum mcu_ipc_region id, u32 mbx_num, u32 mask, u32 pos)
{
	if (mbx_num < MAX_MBOX_NUM)
		return (mbox_get_value(id, mbx_num) >> pos) & mask;
	return 0;
}
EXPORT_SYMBOL(mbox_extract_value);

void mbox_update_value(enum mcu_ipc_region id, u32 mbx_num,
		       u32 msg, u32 mask, u32 pos)
{
	u32 val;
	unsigned long flags;

	if (!mcu_ipc_valid(id) || mbx_num >= MAX_MBOX_NUM)
		return;

	spin_lock_irqsave(&mcu_dat[id].lock, flags);
	val = mbox_get_value(id, mbx_num);
	val &= ~(mask << pos);
	val |= (msg & mask) << pos;
	mbox_set_value(id, mbx_num, val);
	spin_unlock_irqrestore(&mcu_dat[id].lock, flags);
}
EXPORT_SYMBOL(mbox_update_value);

void mbox_sw_reset(enum mcu_ipc_region id)
{
	u32 reg_val;

	if (!mcu_ipc_valid(id))
		return;
	pr_info("Reset Mailbox registers\n");

	reg_val = mcu_ipc_readl(id, EXYNOS_MCU_IPC_MCUCTLR);
	reg_val |= (0x1 << MCU_IPC_MCUCTLR_MSWRST);
	mcu_ipc_writel(id, reg_val, EXYNOS_MCU_IPC_MCUCTLR);

	udelay(5);
}
EXPORT_SYMBOL(mbox_sw_reset);

bool mcu_ipc_ready(enum mcu_ipc_region id)
{
	return id < MCU_MAX && smp_load_acquire(&mcu_dat[id].probed);
}
EXPORT_SYMBOL(mcu_ipc_ready);

bool mcu_ipc_armed(enum mcu_ipc_region id)
{
	return id < MCU_MAX && READ_ONCE(mcu_dat[id].armed);
}
EXPORT_SYMBOL(mcu_ipc_armed);

unsigned int mcu_ipc_refused_writes(enum mcu_ipc_region id)
{
	return id < MCU_MAX ? atomic_read(&mcu_dat[id].refused_writes) : 0;
}
EXPORT_SYMBOL(mcu_ipc_refused_writes);

static DEFINE_MUTEX(mcu_ipc_arm_lock);

/*
 * Arm the mailbox (G-CP armed only). The interrupt is installed first,
 * disabled (IRQF_NO_AUTOEN), while writes are still refused: if that fails
 * nothing changes (writes stay refused; another call retries the request).
 * Only then are writes allowed, every pending AP-side interrupt cleared as
 * 4.9's probe did (INTCR1), and the interrupt enabled and made a wakeup
 * source. Nothing can fail after writes are allowed, so armed always means
 * the interrupt is installed. Never disarmed.
 */
int mcu_ipc_arm(enum mcu_ipc_region id)
{
	struct mcu_ipc_drv_data *d;
	int err = 0;

	if (!mcu_ipc_ready(id))
		return -EPROBE_DEFER;
	d = &mcu_dat[id];

	mutex_lock(&mcu_ipc_arm_lock);
	if (READ_ONCE(d->armed))
		goto out;

	if (!d->irq_installed) {
		err = devm_request_irq(d->mcu_ipc_dev, d->irq, mcu_ipc_handler,
				       IRQF_NO_AUTOEN, dev_name(d->mcu_ipc_dev), d);
		if (err) {
			dev_err(d->mcu_ipc_dev, "Can't request MCU_IPC IRQ %d (%d): stays disarmed\n",
				d->irq, err);
			goto out;
		}
		WRITE_ONCE(d->irq_installed, true);
	}

	WRITE_ONCE(d->armed, true);
	mcu_ipc_writel(id, 0xFFFF, EXYNOS_MCU_IPC_INTCR1);
	enable_irq(d->irq);

	device_init_wakeup(d->mcu_ipc_dev, true);
	if (enable_irq_wake(d->irq))
		dev_err(d->mcu_ipc_dev, "enable_irq_wake(%d) failed\n", d->irq);
	else
		d->wake_enabled = true;
	dev_info(d->mcu_ipc_dev, "armed (G-CP): writes allowed, irq %d%s\n",
		 d->irq, d->wake_enabled ? ", wakeup" : "");
out:
	mutex_unlock(&mcu_ipc_arm_lock);
	return err;
}
EXPORT_SYMBOL(mcu_ipc_arm);

static int mcu_ipc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mcu_ipc_drv_data *d;
	void __iomem *base;
	struct clk *clk;
	u32 id = 0;
	int irq, err;

	err = of_property_read_u32(dev->of_node, "mcu,id", &id);
	if (err) {
		dev_err(dev, "MCU IPC parse error! [id]\n");
		return err;
	}
	if (id >= MCU_MAX) {
		dev_err(dev, "MCU IPC Invalid ID [%d]\n", id);
		return -EINVAL;
	}
	d = &mcu_dat[id];
	if (d->probed)
		return -EBUSY;

	if (of_property_read_string(dev->of_node, "mcu,name", &d->name)) {
		dev_err(dev, "MCU IPC parse error! [name]\n");
		return -EINVAL;
	}

	/* hold the mailbox gate before the first register access */
	clk = devm_clk_get_optional_enabled(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "mailbox clock\n");

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	spin_lock_init(&d->lock);
	spin_lock_init(&d->reg_lock);
	d->id = id;
	d->irq = irq;
	d->mcu_ipc_dev = dev;
	WRITE_ONCE(d->ioaddr, base);
	smp_store_release(&d->probed, true);

	dev_info(dev, "%s: mcu_ipc probe done (disarmed, clock %s, irq %d not requested yet)\n",
		 d->name, clk ? "held" : "none", irq);
	return 0;
}

static const struct of_device_id exynos_mcu_ipc_dt_match[] = {
	{ .compatible = "samsung,exynos-shd-ipc-mailbox", },
	{},
};
MODULE_DEVICE_TABLE(of, exynos_mcu_ipc_dt_match);

static struct platform_driver mcu_ipc_driver = {
	.probe		= mcu_ipc_probe,
	.driver		= {
		.name = "mcu_ipc",
		.of_match_table = exynos_mcu_ipc_dt_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(mcu_ipc_driver);

MODULE_DESCRIPTION("MCU IPC driver");
MODULE_LICENSE("GPL");
