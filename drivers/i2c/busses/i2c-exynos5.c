// SPDX-License-Identifier: GPL-2.0-only
/*
 * i2c-exynos5.c - Samsung Exynos5 I2C Controller Driver
 *
 * Copyright (C) 2013 Samsung Electronics Co., Ltd.
*/

#include <linux/kernel.h>
#include <linux/module.h>

#include <linux/i2c.h>
#include <linux/time.h>
#include <linux/interrupt.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/err.h>
#include <linux/platform_device.h>
#include <linux/clk.h>
#include <linux/slab.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/pinctrl/consumer.h>
#include <linux/spinlock.h>
#include <soc/samsung/exynos9810-audio-a1.h>

/*
 * HSI2C controller from Samsung supports 2 modes of operation
 * 1. Auto mode: Where in master automatically controls the whole transaction
 * 2. Manual mode: Software controls the transaction by issuing commands
 *    START, READ, WRITE, STOP, RESTART in I2C_MANUAL_CMD register.
 *
 * Operation mode can be selected by setting AUTO_MODE bit in I2C_CONF register
 *
 * Special bits are available for both modes of operation to set commands
 * and for checking transfer status
 */

/* Register Map */
#define HSI2C_CTL		0x00
#define HSI2C_FIFO_CTL		0x04
#define HSI2C_TRAILIG_CTL	0x08
#define HSI2C_CLK_CTL		0x0C
#define HSI2C_CLK_SLOT		0x10
#define HSI2C_INT_ENABLE	0x20
#define HSI2C_INT_STATUS	0x24
#define HSI2C_ERR_STATUS	0x2C
#define HSI2C_FIFO_STATUS	0x30
#define HSI2C_TX_DATA		0x34
#define HSI2C_RX_DATA		0x38
#define HSI2C_CONF		0x40
#define HSI2C_AUTO_CONF		0x44
#define HSI2C_TIMEOUT		0x48
#define HSI2C_MANUAL_CMD	0x4C
#define HSI2C_TRANS_STATUS	0x50
#define HSI2C_TIMING_HS1	0x54
#define HSI2C_TIMING_HS2	0x58
#define HSI2C_TIMING_HS3	0x5C
#define HSI2C_TIMING_FS1	0x60
#define HSI2C_TIMING_FS2	0x64
#define HSI2C_TIMING_FS3	0x68
#define HSI2C_TIMING_SLA	0x6C
#define HSI2C_ADDR		0x70

/* I2C_CTL Register bits */
#define HSI2C_FUNC_MODE_I2C			(1u << 0)
#define HSI2C_MASTER				(1u << 3)
#define HSI2C_RXCHON				(1u << 6)
#define HSI2C_TXCHON				(1u << 7)
#define HSI2C_SW_RST				(1u << 31)

/* I2C_FIFO_CTL Register bits */
#define HSI2C_RXFIFO_EN				(1u << 0)
#define HSI2C_TXFIFO_EN				(1u << 1)
#define HSI2C_RXFIFO_TRIGGER_LEVEL(x)		((x) << 4)
#define HSI2C_TXFIFO_TRIGGER_LEVEL(x)		((x) << 16)

/* I2C_TRAILING_CTL Register bits */
#define HSI2C_TRAILING_COUNT			(0xf)

/* I2C_INT_EN Register bits */
#define HSI2C_INT_TX_ALMOSTEMPTY_EN		(1u << 0)
#define HSI2C_INT_RX_ALMOSTFULL_EN		(1u << 1)
#define HSI2C_INT_TRAILING_EN			(1u << 6)

/* I2C_INT_STAT Register bits */
#define HSI2C_INT_TX_ALMOSTEMPTY		(1u << 0)
#define HSI2C_INT_RX_ALMOSTFULL			(1u << 1)
#define HSI2C_INT_TX_UNDERRUN			(1u << 2)
#define HSI2C_INT_TX_OVERRUN			(1u << 3)
#define HSI2C_INT_RX_UNDERRUN			(1u << 4)
#define HSI2C_INT_RX_OVERRUN			(1u << 5)
#define HSI2C_INT_TRAILING			(1u << 6)
#define HSI2C_INT_I2C				(1u << 9)

#define HSI2C_INT_TRANS_DONE			(1u << 7)
#define HSI2C_INT_TRANS_ABORT			(1u << 8)
#define HSI2C_INT_NO_DEV_ACK			(1u << 9)
#define HSI2C_INT_NO_DEV			(1u << 10)
#define HSI2C_INT_TIMEOUT			(1u << 11)
#define HSI2C_INT_I2C_TRANS			(HSI2C_INT_TRANS_DONE |	\
						HSI2C_INT_TRANS_ABORT |	\
						HSI2C_INT_NO_DEV_ACK |	\
						HSI2C_INT_NO_DEV |	\
						HSI2C_INT_TIMEOUT)

/* I2C_FIFO_STAT Register bits */
#define HSI2C_RX_FIFO_EMPTY			(1u << 24)
#define HSI2C_RX_FIFO_FULL			(1u << 23)
#define HSI2C_RX_FIFO_LVL(x)			((x >> 16) & 0x7f)
#define HSI2C_TX_FIFO_EMPTY			(1u << 8)
#define HSI2C_TX_FIFO_FULL			(1u << 7)
#define HSI2C_TX_FIFO_LVL(x)			((x >> 0) & 0x7f)

/* I2C_CONF Register bits */
#define HSI2C_AUTO_MODE				(1u << 31)
#define HSI2C_10BIT_ADDR_MODE			(1u << 30)
#define HSI2C_HS_MODE				(1u << 29)

/* I2C_AUTO_CONF Register bits */
#define HSI2C_READ_WRITE			(1u << 16)
#define HSI2C_STOP_AFTER_TRANS			(1u << 17)
#define HSI2C_MASTER_RUN			(1u << 31)

/* I2C_TIMEOUT Register bits */
#define HSI2C_TIMEOUT_EN			(1u << 31)
#define HSI2C_TIMEOUT_MASK			0xff

/* I2C_MANUAL_CMD register bits */
#define HSI2C_CMD_READ_DATA			(1u << 4)
#define HSI2C_CMD_SEND_STOP			(1u << 2)

/* I2C_TRANS_STATUS register bits */
#define HSI2C_MASTER_BUSY			(1u << 17)
#define HSI2C_SLAVE_BUSY			(1u << 16)

/* I2C_TRANS_STATUS register bits for Exynos5 variant */
#define HSI2C_TIMEOUT_AUTO			(1u << 4)
#define HSI2C_NO_DEV				(1u << 3)
#define HSI2C_NO_DEV_ACK			(1u << 2)
#define HSI2C_TRANS_ABORT			(1u << 1)
#define HSI2C_TRANS_DONE			(1u << 0)

/* I2C_TRANS_STATUS register bits for Exynos7 variant */
#define HSI2C_MASTER_ST_MASK			0xf
#define HSI2C_MASTER_ST_IDLE			0x0
#define HSI2C_MASTER_ST_START			0x1
#define HSI2C_MASTER_ST_RESTART			0x2
#define HSI2C_MASTER_ST_STOP			0x3
#define HSI2C_MASTER_ST_MASTER_ID		0x4
#define HSI2C_MASTER_ST_ADDR0			0x5
#define HSI2C_MASTER_ST_ADDR1			0x6
#define HSI2C_MASTER_ST_ADDR2			0x7
#define HSI2C_MASTER_ST_ADDR_SR			0x8
#define HSI2C_MASTER_ST_READ			0x9
#define HSI2C_MASTER_ST_WRITE			0xa
#define HSI2C_MASTER_ST_NO_ACK			0xb
#define HSI2C_MASTER_ST_LOSE			0xc
#define HSI2C_MASTER_ST_WAIT			0xd
#define HSI2C_MASTER_ST_WAIT_CMD		0xe

/* I2C_ADDR register bits */
#define HSI2C_SLV_ADDR_SLV(x)			((x & 0x3ff) << 0)
#define HSI2C_SLV_ADDR_MAS(x)			((x & 0x3ff) << 10)
#define HSI2C_MASTER_ID(x)			((x & 0xff) << 24)
#define MASTER_ID(x)				((x & 0x7) + 0x08)

#define EXYNOS5_I2C_TIMEOUT (msecs_to_jiffies(100))

enum i2c_type_exynos {
	I2C_TYPE_EXYNOS5,
	I2C_TYPE_EXYNOS7,
	I2C_TYPE_EXYNOSAUTOV9,
};

struct exynos5_i2c {
	struct i2c_adapter	adap;

	struct i2c_msg		*msg;
	struct completion	msg_complete;
	unsigned int		msg_ptr;

	unsigned int		irq;

	void __iomem		*regs;
	struct clk		*clk;		/* operating clock */
	struct clk		*pclk;		/* bus clock */
	struct device		*dev;
	int			state;

	spinlock_t		lock;		/* IRQ synchronization */

	/*
	 * Since the TRANS_DONE bit is cleared on read, and we may read it
	 * either during an IRQ or after a transaction, keep track of its
	 * state here.
	 */
	int			trans_done;

	/*
	 * Called from atomic context, don't use interrupts.
	 */
	unsigned int		atomic;

	/* Controller operating frequency */
	unsigned int		op_clock;

	/* Version of HS-I2C Hardware */
	const struct exynos_hsi2c_variant *variant;

	/*
	 * crownlte audio A1 read-only mode (DT samsung,crownlte-a1-read-only,
	 * 9810 variant only): only [2-byte register address write][1-byte
	 * read] of a register on the A1 list at MAX98512 0x39/0x3a, no
	 * retries, no stuck-bus recovery clocks; the first failure closes the
	 * adapter for the boot (IRQ off, controller held in reset, base
	 * latched in the A1 driver so no rebind reopens it).
	 * Documentation/crownlte/audio-a1.md.
	 */
	bool			a1_mode;
	bool			a1_closed;
	phys_addr_t		a1_base;	/* A1 bus latch key */

	/* samsung,no-bus-recovery: a stuck bus fails the transfer instead of
	 * being clocked free (another master may be mid-write). */
	bool			no_bus_recovery;
};

/**
 * struct exynos_hsi2c_variant - platform specific HSI2C driver data
 * @fifo_depth: the fifo depth supported by the HSI2C module
 * @hw: the hardware variant of Exynos I2C controller
 * @exynos9810_timings: program vendor bit-pattern timing fields
 *
 * Specifies platform specific configuration of HSI2C module.
 * Note: A structure for driver specific platform data is used for future
 * expansion of its usage.
 */
struct exynos_hsi2c_variant {
	unsigned int		fifo_depth;
	enum i2c_type_exynos	hw;
	bool			exynos9810_timings;
};

static const struct exynos_hsi2c_variant exynos5250_hsi2c_data = {
	.fifo_depth	= 64,
	.hw		= I2C_TYPE_EXYNOS5,
};

static const struct exynos_hsi2c_variant exynos5260_hsi2c_data = {
	.fifo_depth	= 16,
	.hw		= I2C_TYPE_EXYNOS5,
};

static const struct exynos_hsi2c_variant exynos7_hsi2c_data = {
	.fifo_depth	= 16,
	.hw		= I2C_TYPE_EXYNOS7,
};

static const struct exynos_hsi2c_variant exynosautov9_hsi2c_data = {
	.fifo_depth	= 64,
	.hw		= I2C_TYPE_EXYNOSAUTOV9,
};

static const struct exynos_hsi2c_variant exynos9810_hsi2c_data = {
	.fifo_depth = 64,
	.hw = I2C_TYPE_EXYNOSAUTOV9,
	.exynos9810_timings = true,
};

static const struct of_device_id exynos5_i2c_match[] = {
	{
		.compatible = "samsung,exynos9810-hsi2c",
		.data = &exynos9810_hsi2c_data
	},
	{
		.compatible = "samsung,exynos5-hsi2c",
		.data = &exynos5250_hsi2c_data
	}, {
		.compatible = "samsung,exynos5250-hsi2c",
		.data = &exynos5250_hsi2c_data
	}, {
		.compatible = "samsung,exynos5260-hsi2c",
		.data = &exynos5260_hsi2c_data
	}, {
		.compatible = "samsung,exynos7-hsi2c",
		.data = &exynos7_hsi2c_data
	}, {
		.compatible = "samsung,exynosautov9-hsi2c",
		.data = &exynosautov9_hsi2c_data
	}, {},
};
MODULE_DEVICE_TABLE(of, exynos5_i2c_match);

static void exynos5_i2c_clr_pend_irq(struct exynos5_i2c *i2c)
{
	writel(readl(i2c->regs + HSI2C_INT_STATUS),
				i2c->regs + HSI2C_INT_STATUS);
}

/*
 * exynos5_i2c_set_timing: updates the registers with appropriate
 * timing values calculated
 *
 * Timing values for operation are calculated against 100kHz, 400kHz
 * or 1MHz controller operating frequency.
 *
 * Returns 0 on success, -EINVAL if the cycle length cannot
 * be calculated.
 */
static int exynos5_i2c_set_timing(struct exynos5_i2c *i2c, bool hs_timings)
{
	u32 i2c_timing_s1;
	u32 i2c_timing_s2;
	u32 i2c_timing_s3;
	u32 i2c_timing_sla;
	unsigned int t_start_su, t_start_hd;
	unsigned int t_stop_su;
	unsigned int t_data_su, t_data_hd;
	unsigned int t_scl_l, t_scl_h;
	unsigned int t_sr_release;
	unsigned int t_ftl_cycle;
	unsigned int clkin = clk_get_rate(i2c->clk);
	unsigned int op_clk = hs_timings ? i2c->op_clock :
		(i2c->op_clock >= I2C_MAX_FAST_MODE_PLUS_FREQ) ? I2C_MAX_STANDARD_MODE_FREQ :
		i2c->op_clock;
	int div, clk_cycle, temp;

	/*
	 * In case of HSI2C controllers in ExynosAutoV9:
	 *
	 * FSCL = IPCLK / ((CLK_DIV + 1) * 16)
	 * T_SCL_LOW = IPCLK * (CLK_DIV + 1) * (N + M)
	 *   [N : number of 0's in the TSCL_H_HS]
	 *   [M : number of 0's in the TSCL_L_HS]
	 * T_SCL_HIGH = IPCLK * (CLK_DIV + 1) * (N + M)
	 *   [N : number of 1's in the TSCL_H_HS]
	 *   [M : number of 1's in the TSCL_L_HS]
	 *
	 * Result of (N + M) is always 8.
	 * In general case, we don't need to control timing_s1 and timing_s2.
	 */
	/* Vendor Exynos9810 fast-mode timing, scoped to its own compatible.
	 * Source: modified crownlte i2c-exynos5.c, donor adaptation pinned in
	 * Documentation/crownlte/bringup.txt. Keep AutoV9 behavior unchanged.
	 */
	if (i2c->variant->exynos9810_timings) {
		unsigned int mhz = clkin / 1000000, n, s1, s2, s3;
		void __iomem *r1 = i2c->regs + (hs_timings ? HSI2C_TIMING_HS1 : HSI2C_TIMING_FS1);
		void __iomem *r2 = i2c->regs + (hs_timings ? HSI2C_TIMING_HS2 : HSI2C_TIMING_FS2);
		void __iomem *r3 = i2c->regs + (hs_timings ? HSI2C_TIMING_HS3 : HSI2C_TIMING_FS3);

		if (!op_clk || !clkin)
			return -EINVAL;
		div = clkin / (op_clk * 15);
		if (div > 255)
			return -EINVAL;
		n = hs_timings ? (7 * mhz) / ((div + 1) * 100) :
			(9 * mhz) / ((div + 1) * 10);
		s2 = ((0xffffffffU >> min(n, 7U)) << min(n, 7U)) & 0xff;
		n = min(n - 1, 7U);
		s1 = ((0xffffffffU >> n) << n) & 0xff;
		s3 = (readl(r3) & ~0x00ff0000) | (div << 16);
		writel(s3, r3);
		writel((readl(r2) & ~0xff) | s2, r2);
		writel((readl(r1) & ~0x00ff0000) | (s1 << 16), r1);
		dev_info(i2c->dev, "9810 timing: clock=%u bus=%u div=%d SCL=%u\n",
			 clkin, op_clk, div, clkin / ((div + 1) * 16));
		return 0;
	}
	if (i2c->variant->hw == I2C_TYPE_EXYNOSAUTOV9) {
		div = ((clkin / (16 * i2c->op_clock)) - 1);
		i2c_timing_s3 = div << 16;
		if (hs_timings)
			writel(i2c_timing_s3, i2c->regs + HSI2C_TIMING_HS3);
		else
			writel(i2c_timing_s3, i2c->regs + HSI2C_TIMING_FS3);

		return 0;
	}

	/*
	 * In case of HSI2C controller in Exynos5 series
	 * FPCLK / FI2C =
	 * (CLK_DIV + 1) * (TSCLK_L + TSCLK_H + 2) + 8 + 2 * FLT_CYCLE
	 *
	 * In case of HSI2C controllers in Exynos7 series
	 * FPCLK / FI2C =
	 * (CLK_DIV + 1) * (TSCLK_L + TSCLK_H + 2) + 8 + FLT_CYCLE
	 *
	 * clk_cycle := TSCLK_L + TSCLK_H
	 * temp := (CLK_DIV + 1) * (clk_cycle + 2)
	 *
	 * Constraints: 4 <= temp, 0 <= CLK_DIV < 256, 2 <= clk_cycle <= 510
	 *
	 * To split SCL clock into low, high periods appropriately, one
	 * proportion factor for each I2C mode is used, which is calculated
	 * using this formula.
	 * ```
	 * ((t_low_min + (scl_clock - t_low_min - t_high_min) / 2) / scl_clock)
	 * ```
	 * where:
	 * t_low_min is the minimal value of low period of the SCL clock in us;
	 * t_high_min is the minimal value of high period of the SCL clock in us;
	 * scl_clock is converted from SCL clock frequency into us.
	 *
	 * Below are the proportion factors for these I2C modes:
	 *                t_low_min, t_high_min, scl_clock, proportion
	 * Standard Mode:     4.7us,      4.0us,      10us,      0.535
	 * Fast Mode:         1.3us,      0.6us,     2.5us,       0.64
	 * Fast-Plus Mode:    0.5us,     0.26us,       1us,       0.62
	 *
	 */
	t_ftl_cycle = (readl(i2c->regs + HSI2C_CONF) >> 16) & 0x7;
	temp = clkin / op_clk - 8 - t_ftl_cycle;
	if (i2c->variant->hw != I2C_TYPE_EXYNOS7)
		temp -= t_ftl_cycle;
	div = temp / 512;
	clk_cycle = temp / (div + 1) - 2;
	if (temp < 4 || div >= 256 || clk_cycle < 2) {
		dev_err(i2c->dev, "%s clock set-up failed\n",
			hs_timings ? "HS" : "FS");
		return -EINVAL;
	}

	/*
	 * Scale clk_cycle to get t_scl_l using the proption factors for individual I2C modes.
	 */
	if (op_clk <= I2C_MAX_STANDARD_MODE_FREQ)
		t_scl_l = clk_cycle * 535 / 1000;
	else if (op_clk <= I2C_MAX_FAST_MODE_FREQ)
		t_scl_l = clk_cycle * 64 / 100;
	else
		t_scl_l = clk_cycle * 62 / 100;

	if (t_scl_l > 0xFF)
		t_scl_l = 0xFF;
	t_scl_h = clk_cycle - t_scl_l;
	t_start_su = t_scl_l;
	t_start_hd = t_scl_l;
	t_stop_su = t_scl_l;
	t_data_su = t_scl_l / 2;
	t_data_hd = t_scl_l / 2;
	t_sr_release = clk_cycle;

	i2c_timing_s1 = t_start_su << 24 | t_start_hd << 16 | t_stop_su << 8;
	i2c_timing_s2 = t_data_su << 24 | t_scl_l << 8 | t_scl_h << 0;
	i2c_timing_s3 = div << 16 | t_sr_release << 0;
	i2c_timing_sla = t_data_hd << 0;

	dev_dbg(i2c->dev, "tSTART_SU: %X, tSTART_HD: %X, tSTOP_SU: %X\n",
		t_start_su, t_start_hd, t_stop_su);
	dev_dbg(i2c->dev, "tDATA_SU: %X, tSCL_L: %X, tSCL_H: %X\n",
		t_data_su, t_scl_l, t_scl_h);
	dev_dbg(i2c->dev, "nClkDiv: %X, tSR_RELEASE: %X\n",
		div, t_sr_release);
	dev_dbg(i2c->dev, "tDATA_HD: %X\n", t_data_hd);

	if (hs_timings) {
		writel(i2c_timing_s1, i2c->regs + HSI2C_TIMING_HS1);
		writel(i2c_timing_s2, i2c->regs + HSI2C_TIMING_HS2);
		writel(i2c_timing_s3, i2c->regs + HSI2C_TIMING_HS3);
	} else {
		writel(i2c_timing_s1, i2c->regs + HSI2C_TIMING_FS1);
		writel(i2c_timing_s2, i2c->regs + HSI2C_TIMING_FS2);
		writel(i2c_timing_s3, i2c->regs + HSI2C_TIMING_FS3);
	}
	writel(i2c_timing_sla, i2c->regs + HSI2C_TIMING_SLA);

	return 0;
}

static int exynos5_hsi2c_clock_setup(struct exynos5_i2c *i2c)
{
	/* always set Fast Speed timings */
	int ret = exynos5_i2c_set_timing(i2c, false);

	if (ret < 0 || i2c->op_clock < I2C_MAX_FAST_MODE_PLUS_FREQ)
		return ret;

	return exynos5_i2c_set_timing(i2c, true);
}

/*
 * exynos5_i2c_init: configures the controller for I2C functionality
 * Programs I2C controller for Master mode operation
 */
static void exynos5_i2c_init(struct exynos5_i2c *i2c)
{
	u32 i2c_conf = readl(i2c->regs + HSI2C_CONF);
	u32 i2c_timeout = readl(i2c->regs + HSI2C_TIMEOUT);

	/* Clear to disable Timeout */
	i2c_timeout &= ~HSI2C_TIMEOUT_EN;
	writel(i2c_timeout, i2c->regs + HSI2C_TIMEOUT);

	writel((HSI2C_FUNC_MODE_I2C | HSI2C_MASTER),
					i2c->regs + HSI2C_CTL);
	writel(HSI2C_TRAILING_COUNT, i2c->regs + HSI2C_TRAILIG_CTL);

	if (i2c->op_clock >= I2C_MAX_FAST_MODE_PLUS_FREQ) {
		writel(HSI2C_MASTER_ID(MASTER_ID(i2c->adap.nr)),
					i2c->regs + HSI2C_ADDR);
		i2c_conf |= HSI2C_HS_MODE;
	}

	writel(i2c_conf | HSI2C_AUTO_MODE, i2c->regs + HSI2C_CONF);
}

static void exynos5_i2c_reset(struct exynos5_i2c *i2c)
{
	u32 i2c_ctl;

	/* Set and clear the bit for reset */
	i2c_ctl = readl(i2c->regs + HSI2C_CTL);
	i2c_ctl |= HSI2C_SW_RST;
	writel(i2c_ctl, i2c->regs + HSI2C_CTL);

	i2c_ctl = readl(i2c->regs + HSI2C_CTL);
	i2c_ctl &= ~HSI2C_SW_RST;
	writel(i2c_ctl, i2c->regs + HSI2C_CTL);

	/* We don't expect calculations to fail during the run */
	exynos5_hsi2c_clock_setup(i2c);
	/* Initialize the configure registers */
	exynos5_i2c_init(i2c);
}

/*
 * exynos5_i2c_irq: top level IRQ servicing routine
 *
 * INT_STATUS registers gives the interrupt details. Further,
 * FIFO_STATUS or TRANS_STATUS registers are to be check for detailed
 * state of the bus.
 */
static irqreturn_t exynos5_i2c_irq(int irqno, void *dev_id)
{
	struct exynos5_i2c *i2c = dev_id;
	u32 fifo_level, int_status, fifo_status, trans_status;
	unsigned char byte;
	int len = 0;

	i2c->state = -EINVAL;

	spin_lock(&i2c->lock);

	int_status = readl(i2c->regs + HSI2C_INT_STATUS);
	writel(int_status, i2c->regs + HSI2C_INT_STATUS);

	/* handle interrupt related to the transfer status */
	switch (i2c->variant->hw) {
	case I2C_TYPE_EXYNOSAUTOV9:
		fallthrough;
	case I2C_TYPE_EXYNOS7:
		if (int_status & HSI2C_INT_TRANS_DONE) {
			i2c->trans_done = 1;
			i2c->state = 0;
		} else if (int_status & HSI2C_INT_TRANS_ABORT) {
			dev_dbg(i2c->dev, "Deal with arbitration lose\n");
			i2c->state = -EAGAIN;
			goto stop;
		} else if (int_status & HSI2C_INT_NO_DEV_ACK) {
			dev_dbg(i2c->dev, "No ACK from device\n");
			i2c->state = -ENXIO;
			goto stop;
		} else if (int_status & HSI2C_INT_NO_DEV) {
			dev_dbg(i2c->dev, "No device\n");
			i2c->state = -ENXIO;
			goto stop;
		} else if (int_status & HSI2C_INT_TIMEOUT) {
			dev_dbg(i2c->dev, "Accessing device timed out\n");
			i2c->state = -ETIMEDOUT;
			goto stop;
		}

		break;
	case I2C_TYPE_EXYNOS5:
		if (!(int_status & HSI2C_INT_I2C))
			break;

		trans_status = readl(i2c->regs + HSI2C_TRANS_STATUS);
		if (trans_status & HSI2C_NO_DEV_ACK) {
			dev_dbg(i2c->dev, "No ACK from device\n");
			i2c->state = -ENXIO;
			goto stop;
		} else if (trans_status & HSI2C_NO_DEV) {
			dev_dbg(i2c->dev, "No device\n");
			i2c->state = -ENXIO;
			goto stop;
		} else if (trans_status & HSI2C_TRANS_ABORT) {
			dev_dbg(i2c->dev, "Deal with arbitration lose\n");
			i2c->state = -EAGAIN;
			goto stop;
		} else if (trans_status & HSI2C_TIMEOUT_AUTO) {
			dev_dbg(i2c->dev, "Accessing device timed out\n");
			i2c->state = -ETIMEDOUT;
			goto stop;
		} else if (trans_status & HSI2C_TRANS_DONE) {
			i2c->trans_done = 1;
			i2c->state = 0;
		}

		break;
	}

	if ((i2c->msg->flags & I2C_M_RD) && (int_status &
			(HSI2C_INT_TRAILING | HSI2C_INT_RX_ALMOSTFULL))) {
		fifo_status = readl(i2c->regs + HSI2C_FIFO_STATUS);
		fifo_level = HSI2C_RX_FIFO_LVL(fifo_status);
		len = min(fifo_level, i2c->msg->len - i2c->msg_ptr);

		while (len > 0) {
			byte = (unsigned char)
				readl(i2c->regs + HSI2C_RX_DATA);
			i2c->msg->buf[i2c->msg_ptr++] = byte;
			len--;
		}
		i2c->state = 0;
	} else if (int_status & HSI2C_INT_TX_ALMOSTEMPTY) {
		fifo_status = readl(i2c->regs + HSI2C_FIFO_STATUS);
		fifo_level = HSI2C_TX_FIFO_LVL(fifo_status);

		len = i2c->variant->fifo_depth - fifo_level;
		if (len > (i2c->msg->len - i2c->msg_ptr)) {
			u32 int_en = readl(i2c->regs + HSI2C_INT_ENABLE);

			int_en &= ~HSI2C_INT_TX_ALMOSTEMPTY_EN;
			writel(int_en, i2c->regs + HSI2C_INT_ENABLE);
			len = i2c->msg->len - i2c->msg_ptr;
		}

		while (len > 0) {
			byte = i2c->msg->buf[i2c->msg_ptr++];
			writel(byte, i2c->regs + HSI2C_TX_DATA);
			len--;
		}
		i2c->state = 0;
	}

 stop:
	if ((i2c->trans_done && (i2c->msg->len == i2c->msg_ptr)) ||
	    (i2c->state < 0)) {
		writel(0, i2c->regs + HSI2C_INT_ENABLE);
		exynos5_i2c_clr_pend_irq(i2c);
		complete(&i2c->msg_complete);
	}

	spin_unlock(&i2c->lock);

	return IRQ_HANDLED;
}

/*
 * exynos5_i2c_wait_bus_idle
 *
 * Wait for the bus to go idle, indicated by the MASTER_BUSY bit being
 * cleared.
 *
 * Returns -EBUSY if the bus cannot be bought to idle
 */
static int exynos5_i2c_wait_bus_idle(struct exynos5_i2c *i2c)
{
	unsigned long stop_time;
	u32 trans_status;

	/* wait for 100 milli seconds for the bus to be idle */
	stop_time = jiffies + msecs_to_jiffies(100) + 1;
	do {
		trans_status = readl(i2c->regs + HSI2C_TRANS_STATUS);
		if (!(trans_status & HSI2C_MASTER_BUSY))
			return 0;

		usleep_range(50, 200);
	} while (time_before(jiffies, stop_time));

	return -EBUSY;
}

static void exynos5_i2c_bus_recover(struct exynos5_i2c *i2c)
{
	u32 val;

	val = readl(i2c->regs + HSI2C_CTL) | HSI2C_RXCHON;
	writel(val, i2c->regs + HSI2C_CTL);
	val = readl(i2c->regs + HSI2C_CONF) & ~HSI2C_AUTO_MODE;
	writel(val, i2c->regs + HSI2C_CONF);

	/*
	 * Specification says master should send nine clock pulses. It can be
	 * emulated by sending manual read command (nine pulses for read eight
	 * bits + one pulse for NACK).
	 */
	writel(HSI2C_CMD_READ_DATA, i2c->regs + HSI2C_MANUAL_CMD);
	exynos5_i2c_wait_bus_idle(i2c);
	writel(HSI2C_CMD_SEND_STOP, i2c->regs + HSI2C_MANUAL_CMD);
	exynos5_i2c_wait_bus_idle(i2c);

	val = readl(i2c->regs + HSI2C_CTL) & ~HSI2C_RXCHON;
	writel(val, i2c->regs + HSI2C_CTL);
	val = readl(i2c->regs + HSI2C_CONF) | HSI2C_AUTO_MODE;
	writel(val, i2c->regs + HSI2C_CONF);
}

/* 0, or (A1 mode only) -EBUSY: bus stuck, transfer refused without clocks */
static int exynos5_i2c_bus_check(struct exynos5_i2c *i2c)
{
	unsigned long timeout;

	if (i2c->variant->hw == I2C_TYPE_EXYNOS5)
		return 0;

	/*
	 * A1 read-only mode: never clock a stuck bus. Recovery sends nine
	 * manual read clocks plus a STOP outside any message; a slave left in
	 * the middle of a write would take them as address or data bits.
	 */
	if (i2c->a1_mode) {
		u32 st = readl(i2c->regs + HSI2C_TRANS_STATUS);

		if ((st & HSI2C_MASTER_ST_MASK) != HSI2C_MASTER_ST_LOSE)
			return 0;
		dev_err(i2c->dev, "A1 read-only mode: bus stuck before a transfer (TRANS_STATUS %08x): no recovery clocks, transfer refused\n",
			st);
		return -EBUSY;
	}

	/* samsung,no-bus-recovery: exynos5_i2c_xfer_msg() fails a LOSE bus */
	if (i2c->no_bus_recovery)
		return 0;

	/*
	 * HSI2C_MASTER_ST_LOSE state (in Exynos7 and ExynosAutoV9 variants)
	 * before transaction indicates that bus is stuck (SDA is low).
	 * In such case bus recovery can be performed.
	 */
	timeout = jiffies + msecs_to_jiffies(100);
	for (;;) {
		u32 st = readl(i2c->regs + HSI2C_TRANS_STATUS);

		if ((st & HSI2C_MASTER_ST_MASK) != HSI2C_MASTER_ST_LOSE)
			return 0;

		if (time_is_before_jiffies(timeout))
			return 0;

		exynos5_i2c_bus_recover(i2c);
	}
}

/*
 * exynos5_i2c_message_start: Configures the bus and starts the xfer
 * i2c: struct exynos5_i2c pointer for the current bus
 * stop: Enables stop after transfer if set. Set for last transfer of
 *       in the list of messages.
 *
 * Configures the bus for read/write function
 * Sets chip address to talk to, message length to be sent.
 * Enables appropriate interrupts and sends start xfer command.
 */
static int exynos5_i2c_message_start(struct exynos5_i2c *i2c, int stop)
{
	u32 i2c_ctl;
	u32 int_en = 0;
	u32 i2c_auto_conf = 0;
	u32 i2c_addr = 0;
	u32 fifo_ctl;
	unsigned long flags;
	unsigned short trig_lvl;

	if (i2c->variant->hw == I2C_TYPE_EXYNOS5)
		int_en |= HSI2C_INT_I2C;
	else
		int_en |= HSI2C_INT_I2C_TRANS;

	i2c_ctl = readl(i2c->regs + HSI2C_CTL);
	i2c_ctl &= ~(HSI2C_TXCHON | HSI2C_RXCHON);
	fifo_ctl = HSI2C_RXFIFO_EN | HSI2C_TXFIFO_EN;

	if (i2c->msg->flags & I2C_M_RD) {
		i2c_ctl |= HSI2C_RXCHON;

		i2c_auto_conf |= HSI2C_READ_WRITE;

		trig_lvl = (i2c->msg->len > i2c->variant->fifo_depth) ?
			(i2c->variant->fifo_depth * 3 / 4) : i2c->msg->len;
		fifo_ctl |= HSI2C_RXFIFO_TRIGGER_LEVEL(trig_lvl);

		int_en |= (HSI2C_INT_RX_ALMOSTFULL_EN |
			HSI2C_INT_TRAILING_EN);
	} else {
		i2c_ctl |= HSI2C_TXCHON;

		trig_lvl = (i2c->msg->len > i2c->variant->fifo_depth) ?
			(i2c->variant->fifo_depth * 1 / 4) : i2c->msg->len;
		fifo_ctl |= HSI2C_TXFIFO_TRIGGER_LEVEL(trig_lvl);

		int_en |= HSI2C_INT_TX_ALMOSTEMPTY_EN;
	}

	i2c_addr = HSI2C_SLV_ADDR_MAS(i2c->msg->addr);

	if (i2c->op_clock >= I2C_MAX_FAST_MODE_PLUS_FREQ)
		i2c_addr |= HSI2C_MASTER_ID(MASTER_ID(i2c->adap.nr));

	writel(i2c_addr, i2c->regs + HSI2C_ADDR);

	writel(fifo_ctl, i2c->regs + HSI2C_FIFO_CTL);
	writel(i2c_ctl, i2c->regs + HSI2C_CTL);

	/* A1 mode: a stuck bus is refused here, before MASTER_RUN */
	if (exynos5_i2c_bus_check(i2c))
		return -EBUSY;

	/*
	 * Enable interrupts before starting the transfer so that we don't
	 * miss any INT_I2C interrupts.
	 */
	spin_lock_irqsave(&i2c->lock, flags);
	writel(int_en, i2c->regs + HSI2C_INT_ENABLE);

	if (stop == 1)
		i2c_auto_conf |= HSI2C_STOP_AFTER_TRANS;
	i2c_auto_conf |= i2c->msg->len;
	i2c_auto_conf |= HSI2C_MASTER_RUN;
	writel(i2c_auto_conf, i2c->regs + HSI2C_AUTO_CONF);
	spin_unlock_irqrestore(&i2c->lock, flags);
	return 0;
}

/*
 * A1 read-only mode: the first failure closes the adapter for the boot.
 * Controller-local only: interrupts off, then (with hw, i.e. clocks on)
 * the controller is put in software reset and left there. Its SCL/SDA
 * outputs are open drain, so the reset releases both lines to the bus
 * pull-ups and the controller never drives either line again. No manual
 * clocks, no STOP command, no re-initialisation, no retry.
 */
static void exynos5_i2c_a1_close(struct exynos5_i2c *i2c, int err, bool hw)
{
	unsigned long flags;

	/* boot-lifetime: a rebind of this controller is refused from now on */
	exynos9810_audio_a1_bus(i2c->dev, i2c->a1_base, EXYNOS9810_A1_BUS_CLOSE);
	/* atomic transfers run with the IRQ already disabled (synchronously) */
	if (i2c->atomic)
		disable_irq_nosync(i2c->irq);
	else
		disable_irq(i2c->irq);
	spin_lock_irqsave(&i2c->lock, flags);
	if (hw) {
		writel(0, i2c->regs + HSI2C_INT_ENABLE);
		writel(readl(i2c->regs + HSI2C_CTL) | HSI2C_SW_RST,
		       i2c->regs + HSI2C_CTL);
	}
	i2c->a1_closed = true;
	spin_unlock_irqrestore(&i2c->lock, flags);
	dev_err(i2c->dev, "A1 read-only mode: transfer failed (%d): adapter closed for this boot (IRQ off%s, no recovery clocks, no retry)\n",
		err, hw ? ", controller held in reset" : "");
}

/*
 * A1 read-only mode: the only transfer allowed is a plain read of one
 * register on the A1 list (exynos9810_audio_a1_amp_reg_ok(), the list the
 * A1 self-test reads) at MAX98512 0x39 or 0x3a. Whoever sends it (the A1
 * driver, another kernel client, a sysfs new_device client), anything
 * else is refused here, before the clocks, and closes the adapter. The
 * clear-on-read flags 0x0007-0x0009 are not on the list. i2c-dev cannot
 * reach the adapter: CONFIG_EXYNOS9810_AUDIO_A1 depends on I2C_CHARDEV=n.
 */
static int exynos5_i2c_a1_check(struct exynos5_i2c *i2c, struct i2c_msg *msgs,
				int num)
{
	u16 reg;

	if (i2c->a1_closed)
		return -EIO;
	if (num == 2 && msgs[0].addr == msgs[1].addr &&
	    exynos9810_audio_a1_amp_addr_ok(msgs[0].addr) &&
	    (msgs[0].flags & ~I2C_M_DMA_SAFE) == 0 && msgs[0].len == 2 &&
	    msgs[0].buf &&
	    (msgs[1].flags & ~I2C_M_DMA_SAFE) == I2C_M_RD && msgs[1].len == 1) {
		reg = (msgs[0].buf[0] << 8) | msgs[0].buf[1];
		if (exynos9810_audio_a1_amp_reg_ok(reg))
			return 0;
		dev_err(i2c->dev, "A1 read-only mode: transfer refused: register %#06x at %#04x is not on the A1 list\n",
			reg, msgs[0].addr);
	} else {
		dev_err(i2c->dev, "A1 read-only mode: transfer refused (%d messages, first to %#x): only [2-byte register address write][1-byte read] to 0x39/0x3a\n",
			num, num > 0 ? msgs[0].addr : 0);
	}
	exynos5_i2c_a1_close(i2c, -EPERM, false);
	return -EPERM;
}

static bool exynos5_i2c_poll_irqs_timeout(struct exynos5_i2c *i2c,
					  unsigned long timeout)
{
	unsigned long time_left = jiffies + timeout;

	while (time_before(jiffies, time_left) &&
	       !((i2c->trans_done && (i2c->msg->len == i2c->msg_ptr)) ||
	         (i2c->state < 0))) {
		while (readl(i2c->regs + HSI2C_INT_ENABLE) &
		       readl(i2c->regs + HSI2C_INT_STATUS))
			exynos5_i2c_irq(i2c->irq, i2c);
		usleep_range(100, 200);
	}
	return time_before(jiffies, time_left);
}

static int exynos5_i2c_xfer_msg(struct exynos5_i2c *i2c,
			      struct i2c_msg *msgs, int stop)
{
	unsigned long time_left;
	int ret;

	i2c->msg = msgs;
	i2c->msg_ptr = 0;
	i2c->trans_done = 0;

	reinit_completion(&i2c->msg_complete);

	if (i2c->no_bus_recovery && i2c->variant->hw != I2C_TYPE_EXYNOS5 &&
	    (readl(i2c->regs + HSI2C_TRANS_STATUS) & HSI2C_MASTER_ST_MASK) ==
	    HSI2C_MASTER_ST_LOSE) {
		dev_warn(i2c->dev, "bus stuck (LOSE) before transfer; no recovery, failing\n");
		return -EBUSY;
	}

	ret = exynos5_i2c_message_start(i2c, stop);
	if (!ret) {
		if (!i2c->atomic)
			time_left = wait_for_completion_timeout(&i2c->msg_complete,
								EXYNOS5_I2C_TIMEOUT);
		else
			time_left = exynos5_i2c_poll_irqs_timeout(i2c,
								  EXYNOS5_I2C_TIMEOUT);

		if (time_left == 0)
			ret = -ETIMEDOUT;
		else
			ret = i2c->state;

		/*
		 * If this is the last message to be transfered (stop == 1)
		 * Then check if the bus can be brought back to idle.
		 */
		if (ret == 0 && stop)
			ret = exynos5_i2c_wait_bus_idle(i2c);
	}

	if (ret < 0) {
		/* Snapshot before reset, scoped to the diagnostic 9810 variant.
		 * TRANS_STATUS can clear completion state, but this transfer has
		 * already failed. Do not poll or retry a write merely for logging.
		 * Wrapper +0xc4/+0xc8 belongs to the USI parent, never read it here.
		 */
		if (i2c->variant->exynos9810_timings && ret == -ETIMEDOUT)
			dev_warn(i2c->dev,
				 "9810 timeout: addr=%02x len=%u read=%u irq=%u ptr=%u done=%d state=%d "
				 "ctl=%08x inten=%08x intst=%08x fifo=%08x conf=%08x auto=%08x "
				 "trans=%08x fs=%08x/%08x/%08x\n",
				 msgs->addr, msgs->len, !!(msgs->flags & I2C_M_RD),
				 i2c->irq, i2c->msg_ptr, i2c->trans_done, i2c->state,
				 readl(i2c->regs + HSI2C_CTL),
				 readl(i2c->regs + HSI2C_INT_ENABLE),
				 readl(i2c->regs + HSI2C_INT_STATUS),
				 readl(i2c->regs + HSI2C_FIFO_STATUS),
				 readl(i2c->regs + HSI2C_CONF),
				 readl(i2c->regs + HSI2C_AUTO_CONF),
				 readl(i2c->regs + HSI2C_TRANS_STATUS),
				 readl(i2c->regs + HSI2C_TIMING_FS1),
				 readl(i2c->regs + HSI2C_TIMING_FS2),
				 readl(i2c->regs + HSI2C_TIMING_FS3));
		if (i2c->a1_mode)
			exynos5_i2c_a1_close(i2c, ret, true);
		else
			exynos5_i2c_reset(i2c);
		if (ret == -ETIMEDOUT)
			dev_warn(i2c->dev, "%s timeout\n",
				 (msgs->flags & I2C_M_RD) ? "rx" : "tx");
	}

	/* Return the state as in interrupt routine */
	return ret;
}

static int exynos5_i2c_xfer(struct i2c_adapter *adap,
			struct i2c_msg *msgs, int num)
{
	struct exynos5_i2c *i2c = adap->algo_data;
	int i, ret;

	/* before the clocks: a refused or closed A1 transfer touches nothing */
	if (i2c->a1_mode) {
		ret = exynos5_i2c_a1_check(i2c, msgs, num);
		if (ret)
			return ret;
	}

	ret = clk_enable(i2c->pclk);
	if (ret)
		goto err_a1;

	ret = clk_enable(i2c->clk);
	if (ret)
		goto err_pclk;

	for (i = 0; i < num; ++i) {
		/* A1 mode: xfer_msg() closed the adapter on failure */
		ret = exynos5_i2c_xfer_msg(i2c, msgs + i, i + 1 == num);
		if (ret)
			break;
	}

	clk_disable(i2c->clk);
err_pclk:
	clk_disable(i2c->pclk);
err_a1:
	if (ret && i2c->a1_mode && !i2c->a1_closed)
		exynos5_i2c_a1_close(i2c, ret, false);

	return ret ?: num;
}

static int exynos5_i2c_xfer_atomic(struct i2c_adapter *adap,
				   struct i2c_msg *msgs, int num)
{
	struct exynos5_i2c *i2c = adap->algo_data;
	int ret;

	disable_irq(i2c->irq);
	i2c->atomic = true;
	ret = exynos5_i2c_xfer(adap, msgs, num);
	i2c->atomic = false;
	enable_irq(i2c->irq);

	return ret;
}

static u32 exynos5_i2c_func(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C | (I2C_FUNC_SMBUS_EMUL & ~I2C_FUNC_SMBUS_QUICK);
}

static const struct i2c_algorithm exynos5_i2c_algorithm = {
	.master_xfer		= exynos5_i2c_xfer,
	.master_xfer_atomic	= exynos5_i2c_xfer_atomic,
	.functionality		= exynos5_i2c_func,
};

static int exynos5_i2c_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	struct exynos5_i2c *i2c;
	struct resource *res;
	struct pinctrl *a1_pins = NULL;
	struct pinctrl_state *a1_pin_state = NULL;
	bool a1_guarded;
	int ret;

	/*
	 * crownlte audio A1, first: a guarded controller that was brought up
	 * (or closed) once in this boot is refused here, before the guard,
	 * pin mux, clocks or registers (boot-lifetime latch in the A1 driver,
	 * keyed by the MMIO base). In A1 mode the node has no "default" or
	 * "init" pin state, so the driver core selected nothing before this
	 * probe; the bus pins ("a1-bus") are selected below, after the latch
	 * and the guard. suppress_bind_attrs (A1 builds): no sysfs unbind/bind.
	 */
	a1_guarded = of_property_read_bool(np, "samsung,crownlte-a1-read-only") ||
		     of_property_present(np, "samsung,audio-a1-guard");
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (a1_guarded) {
		if (!res)
			return dev_err_probe(&pdev->dev, -EINVAL, "audio A1: no MMIO window\n");
		ret = exynos9810_audio_a1_bus(&pdev->dev, res->start,
					      EXYNOS9810_A1_BUS_CHECK);
		if (ret)
			return dev_err_probe(&pdev->dev, ret, "audio A1 bus check\n");
	}

	i2c = devm_kzalloc(&pdev->dev, sizeof(struct exynos5_i2c), GFP_KERNEL);
	if (!i2c)
		return dev_err_probe(&pdev->dev, -ENOMEM, "no memory\n");

	/*
	 * crownlte audio A1: before anything below touches clocks or the
	 * controller, the A1 driver must have armed the CL0 watchdog deadline
	 * (DT samsung,audio-a1-guard); A1 mode always requires it.
	 */
	i2c->a1_mode = of_property_read_bool(np, "samsung,crownlte-a1-read-only");
	if (a1_guarded)
		i2c->a1_base = res->start;
	if (i2c->a1_mode) {
		const struct exynos_hsi2c_variant *v = of_device_get_match_data(&pdev->dev);

		if (!v || !v->exynos9810_timings)
			return dev_err_probe(&pdev->dev, -EINVAL,
					     "samsung,crownlte-a1-read-only needs samsung,exynos9810-hsi2c\n");
		/* a "default"/"init" state would be selected before this probe */
		if (of_property_match_string(np, "pinctrl-names", PINCTRL_STATE_DEFAULT) >= 0 ||
		    of_property_match_string(np, "pinctrl-names", PINCTRL_STATE_INIT) >= 0)
			return dev_err_probe(&pdev->dev, -EINVAL,
					     "A1 read-only mode: the bus pins must be pinctrl-names \"a1-bus\" only\n");
	}
	if (a1_guarded) {
		ret = exynos9810_audio_a1_guard(&pdev->dev);
		if (ret)
			return dev_err_probe(&pdev->dev, ret,
					     "bring-up held back by the audio A1 guard\n");
	}

	if (of_property_read_u32(np, "clock-frequency", &i2c->op_clock))
		i2c->op_clock = I2C_MAX_STANDARD_MODE_FREQ;
	i2c->no_bus_recovery = of_property_read_bool(np, "samsung,no-bus-recovery");

	strscpy(i2c->adap.name, "exynos5-i2c", sizeof(i2c->adap.name));
	i2c->adap.owner   = THIS_MODULE;
	i2c->adap.algo    = &exynos5_i2c_algorithm;
	/* A1 mode: no automatic retry, not even after arbitration loss */
	i2c->adap.retries = i2c->a1_mode ? 0 : 3;

	i2c->dev = &pdev->dev;
	i2c->clk = devm_clk_get(&pdev->dev, "hsi2c");
	if (IS_ERR(i2c->clk)) {
		/* int13-fix B2: the cause, and a deferral stays a deferral */
		ret = PTR_ERR(i2c->clk);
		return dev_err_probe(&pdev->dev, ret == -EPROBE_DEFER ? ret : -ENOENT,
				     "cannot get clock \"hsi2c\" (%d)\n", ret);
	}

	i2c->pclk = devm_clk_get_optional(&pdev->dev, "hsi2c_pclk");
	if (IS_ERR(i2c->pclk)) {
		return dev_err_probe(&pdev->dev, PTR_ERR(i2c->pclk),
				     "cannot get pclk");
	}

	/* A1 mode: look the bus pin state up now (may defer), select it below */
	if (i2c->a1_mode) {
		a1_pins = devm_pinctrl_get(&pdev->dev);
		if (IS_ERR(a1_pins))
			return dev_err_probe(&pdev->dev, PTR_ERR(a1_pins),
					     "A1 read-only mode: no pinctrl\n");
		a1_pin_state = pinctrl_lookup_state(a1_pins, "a1-bus");
		if (IS_ERR(a1_pin_state))
			return dev_err_probe(&pdev->dev, PTR_ERR(a1_pin_state),
					     "A1 read-only mode: no \"a1-bus\" pin state\n");
	}

	/*
	 * crownlte audio A1: the first pin mux, clock or register access
	 * follows. One hardware bring-up per boot: any later probe, even
	 * after a failure below, is refused by the CHECK above.
	 */
	if (a1_guarded) {
		ret = exynos9810_audio_a1_bus(&pdev->dev, i2c->a1_base,
					      EXYNOS9810_A1_BUS_CLAIM);
		if (ret)
			return dev_err_probe(&pdev->dev, ret, "audio A1 bus claim\n");
	}
	if (a1_pin_state) {
		ret = pinctrl_select_state(a1_pins, a1_pin_state);
		if (ret)
			return dev_err_probe(&pdev->dev, ret,
					     "A1 read-only mode: selecting the \"a1-bus\" pins\n");
	}

	ret = clk_prepare_enable(i2c->pclk);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "enabling \"hsi2c_pclk\"\n");

	ret = clk_prepare_enable(i2c->clk);
	if (ret) {
		dev_err_probe(&pdev->dev, ret, "enabling \"hsi2c\"\n");
		goto err_pclk;
	}

	i2c->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(i2c->regs)) {
		ret = PTR_ERR(i2c->regs);
		dev_err_probe(&pdev->dev, ret, "mapping the registers\n");
		goto err_clk;
	}

	i2c->adap.dev.of_node = np;
	i2c->adap.algo_data = i2c;
	i2c->adap.dev.parent = &pdev->dev;

	/* Clear pending interrupts from u-boot or misc causes */
	exynos5_i2c_clr_pend_irq(i2c);

	spin_lock_init(&i2c->lock);
	init_completion(&i2c->msg_complete);

	i2c->irq = ret = platform_get_irq(pdev, 0);
	if (ret < 0) {
		dev_err_probe(&pdev->dev, ret, "no interrupt\n");
		goto err_clk;
	}

	ret = devm_request_irq(&pdev->dev, i2c->irq, exynos5_i2c_irq,
			       IRQF_NO_SUSPEND, dev_name(&pdev->dev), i2c);
	if (ret != 0) {
		dev_err(&pdev->dev, "cannot request HS-I2C IRQ %d\n", i2c->irq);
		goto err_clk;
	}

	i2c->variant = of_device_get_match_data(&pdev->dev);

	ret = exynos5_hsi2c_clock_setup(i2c);
	if (ret) {
		dev_err_probe(&pdev->dev, ret, "bus clock setup\n");
		goto err_clk;
	}

	exynos5_i2c_reset(i2c);

	ret = i2c_add_adapter(&i2c->adap);
	if (ret < 0) {
		dev_err_probe(&pdev->dev, ret, "adding the adapter\n");
		goto err_clk;
	}

	platform_set_drvdata(pdev, i2c);
	if (i2c->a1_mode)
		dev_info(&pdev->dev, "A1 read-only mode: [2-byte address][1-byte read] of the A1 register list at 0x39/0x3a only, retries 0, no stuck-bus recovery, closed for the boot after the first failure, no rebind\n");

	clk_disable(i2c->clk);
	clk_disable(i2c->pclk);

	return 0;

 err_clk:
	clk_disable_unprepare(i2c->clk);

 err_pclk:
	clk_disable_unprepare(i2c->pclk);
	return ret;
}

static void exynos5_i2c_remove(struct platform_device *pdev)
{
	struct exynos5_i2c *i2c = platform_get_drvdata(pdev);

	i2c_del_adapter(&i2c->adap);

	clk_unprepare(i2c->clk);
	clk_unprepare(i2c->pclk);
}

static int exynos5_i2c_suspend_noirq(struct device *dev)
{
	struct exynos5_i2c *i2c = dev_get_drvdata(dev);

	i2c_mark_adapter_suspended(&i2c->adap);
	clk_unprepare(i2c->clk);
	clk_unprepare(i2c->pclk);

	return 0;
}

static int exynos5_i2c_resume_noirq(struct device *dev)
{
	struct exynos5_i2c *i2c = dev_get_drvdata(dev);
	int ret = 0;

	ret = clk_prepare_enable(i2c->pclk);
	if (ret)
		return ret;

	ret = clk_prepare_enable(i2c->clk);
	if (ret)
		goto err_pclk;

	/* A1 mode, closed: the controller stays in reset */
	if (!i2c->a1_closed) {
		ret = exynos5_hsi2c_clock_setup(i2c);
		if (ret)
			goto err_clk;

		exynos5_i2c_init(i2c);
	}
	clk_disable(i2c->clk);
	clk_disable(i2c->pclk);
	i2c_mark_adapter_resumed(&i2c->adap);

	return 0;

err_clk:
	clk_disable_unprepare(i2c->clk);
err_pclk:
	clk_disable_unprepare(i2c->pclk);
	return ret;
}

static const struct dev_pm_ops exynos5_i2c_dev_pm_ops = {
	NOIRQ_SYSTEM_SLEEP_PM_OPS(exynos5_i2c_suspend_noirq,
				  exynos5_i2c_resume_noirq)
};

static struct platform_driver exynos5_i2c_driver = {
	.probe		= exynos5_i2c_probe,
	.remove_new	= exynos5_i2c_remove,
	.driver		= {
		.name	= "exynos5-hsi2c",
		.pm	= pm_sleep_ptr(&exynos5_i2c_dev_pm_ops),
		.of_match_table = exynos5_i2c_match,
		/* crownlte audio A1 builds: no sysfs unbind/bind of the amp bus */
		.suppress_bind_attrs = IS_ENABLED(CONFIG_EXYNOS9810_AUDIO_A1),
	},
};

module_platform_driver(exynos5_i2c_driver);

#ifndef MODULE
/*
 * int13-fix B2: a controller can stay unbound without any line naming it:
 * the driver core binds the device's pins before calling probe, and a
 * pinctrl -EINVAL there (a pin group under the wrong controller) ends the
 * attempt in really_probe()'s pinctrl_bind_failed path, which prints
 * nothing for the device. After the initcalls (and the deferred-probe
 * flush of late_initcall), report every available node still unbound.
 */
static int __init exynos5_i2c_unbound_check(void)
{
	struct platform_device *pdev;
	struct device_node *np;
	bool bound;

	for_each_matching_node(np, exynos5_i2c_match) {
		if (!of_device_is_available(np))
			continue;
		pdev = of_find_device_by_node(np);
		if (!pdev) {
			pr_err("exynos5-hsi2c: %pOF: no platform device (parent USI not populated?)\n",
			       np);
			continue;
		}
		/* int13-fix r1 (Sol R1-S2): device_is_bound() needs the device lock */
		device_lock(&pdev->dev);
		bound = device_is_bound(&pdev->dev);
		device_unlock(&pdev->dev);
		if (!bound)
			dev_err(&pdev->dev, "exynos5-hsi2c: not bound after the initcalls: probe failed or deferred (devices_deferred), or refused before probe (pinctrl/DMA setup, see the pinctrl lines above)\n");
		put_device(&pdev->dev);
	}
	return 0;
}
late_initcall_sync(exynos5_i2c_unbound_check);
#endif

MODULE_DESCRIPTION("Exynos5 HS-I2C Bus driver");
MODULE_AUTHOR("Naveen Krishna Chatradhi <ch.naveen@samsung.com>");
MODULE_AUTHOR("Taekgyun Ko <taeggyun.ko@samsung.com>");
MODULE_LICENSE("GPL v2");
