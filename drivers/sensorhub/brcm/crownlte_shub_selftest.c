// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte BCM47752 sensor hub, stage S1 self-test (kernel only).
 *
 * Proves bus, pins, power and chip using only what the 4.9 stack does
 * before the RAM patch download, then leaves the chip as found (off).
 * No lhd, no /dev/ttyBCM, no /dev/bbd_*, no patch, no stream frame.
 * See Documentation/crownlte/sensors-s1.md for the sequence, every
 * hardware write and its gate, and the expected log.
 *
 * Binds the 4.9 hub node "ssp,BCM4773" (spi20.0 on spi@13ac0000) only if
 * the DT says samsung,shub-selftest-only: this build has no S2 path.
 *
 * Writes, all reversible, in order:
 *  probe: MCU_REQ (gph0-5) driven 0 (4.9 bcm_spi_probe does the same);
 *  self-test, only with DT samsung,acpm-shub-power and the S2MPS18
 *  samsung,shub-rail-update policy, after a clean pre-dump:
 *   W1 LDO37 L37CTRL 0x6e bits 7:6 := 0b11 (0x2c -> 0xec), ACPM-gated;
 *   W2 GPS_PWR_EN (gpg0-2) := 1 (nSTANDBY released);
 *   SSI debug-mode indirect AHB reads of 16 HSI words (crownlte_shub_ssi.c);
 *   MCU_REQ pulse (hello) then 0 (bye);
 *   power down: MCU_REQ 0, GPS_PWR_EN 0, L37CTRL bits 7:6 := 0b00 (-> 0x2c).
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/spi/spi.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <linux/crownlte_gps.h>
#include <soc/samsung/acpm_mfd.h>

#include "crownlte_shub.h"

#define SHUB_TAG		"shub selftest: "
#define SHUB_OWNER		"shub-s1"
#define SHUB_DEFAULT_MS		112000

/* exynos-usi.c: USI_CON / USI_OPTION offsets from the wrapper base, SW_CONF SPI */
#define SHUB_USI_CON		0x04
#define SHUB_USI_OPTION		0x08
#define SHUB_USI_CON_RESET	BIT(0)
#define SHUB_SW_CONF_MASK	0x7
#define SHUB_SW_CONF_SPI	BIT(1)

#define SHUB_L37_OFF_VAL	(ACPM_MFD_SHUB_L37_VSEL | ACPM_MFD_SHUB_RAIL_OFF)	/* 0x2c */
#define SHUB_L37_ON_VAL		(ACPM_MFD_SHUB_L37_VSEL | ACPM_MFD_SHUB_L37_ON)		/* 0xec */

struct shub_ref {
	const char *name;
	u32 base;
	u32 val[SHUB_HSI_WORDS];	/* LOG49 lines 791-794 (4.9, same phone) */
	u8 must_match;			/* bit i: word i is ROM state that must match */
};

/*
 * 4.9 reference, first ttyBCM open after lhd powered the chip (LOG49):
 *   HSI_CTRL  [00000000] 00000000 [40104094] 00000000 [40104098] 00000007 [4010409C] 000034E8
 *   RNGDMA_RX [40104040] 00914548 [40104044] 00002FFF [40104048] 00000001 [4010404C] 00000000
 *   RNGDMA_TX [40104060] 00917548 [40104064] 000017FF [40104068] 00000000 [4010406C] 00000000
 *   ADL_ABR   [401040A0] 00600000 [401040A4] 00000001 [401040A8] 00000000 [401040AC] 00080000
 * The first word of the session (HSI_CTRL word 0, echo 00000000) is a known
 * artefact of the first frame. RNGDMA words are DMA ring pointers and only
 * reported. HSI_CTRL words 1-3 and ADL_ABR are ROM state and must match.
 */
static const struct shub_ref shub_refs[] = {
	{ "HSI_CTRL ", SHUB_HSI_CTRL,
	  { 0x00000000, 0x00000000, 0x00000007, 0x000034e8 }, 0xe },
	{ "RNGDMA_RX", SHUB_HSI_RNGDMA_RX_BASE_ADDR,
	  { 0x00914548, 0x00002fff, 0x00000001, 0x00000000 }, 0x0 },
	{ "RNGDMA_TX", SHUB_HSI_RNGDMA_TX_BASE_ADDR,
	  { 0x00917548, 0x000017ff, 0x00000000, 0x00000000 }, 0x0 },
	{ "ADL_ABR  ", SHUB_HSI_ADL_ABR_CONTROL,
	  { 0x00600000, 0x00000001, 0x00000000, 0x00080000 }, 0xf },
};

struct shub_s1 {
	struct spi_device *spi;
	struct device *ctrl;		/* the SPI controller platform device */
	struct shub_ssi ssi;
	struct gpio_desc *host_req;	/* gpa1-7, level only (no IRQ in S1) */
	struct regmap *sysreg;		/* CHUB sysreg (SW_CONF) */
	u32 sw_conf_off;
	void __iomem *usi;		/* USI_CHUB00 wrapper, 0x13ac00c0 */
	bool acpm_power;		/* DT samsung,acpm-shub-power */
	u32 selftest_ms;
	struct delayed_work work;
};

static int shub_l37_read(u8 *v)
{
	return exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, ACPM_MFD_SHUB_L37_REG, v);
}

/* W1 / power down: the transport checks vsel and mode first and reads back after. */
static int shub_l37_set(bool on)
{
	return exynos_acpm_update_reg(ACPM_MFD_TYPE_PMIC, ACPM_MFD_SHUB_L37_REG,
				      on ? ACPM_MFD_SHUB_L37_ON : ACPM_MFD_SHUB_RAIL_OFF,
				      ACPM_MFD_SHUB_RAIL_MASK);
}

static unsigned long shub_src_rate(struct shub_s1 *s)
{
	struct clk *clk = clk_get(s->ctrl, "spi_busclk0");
	unsigned long rate;

	if (IS_ERR(clk))
		return 0;
	rate = clk_get_rate(clk);
	clk_put(clk);
	return rate;
}

/* USI_CON / USI_OPTION with the USI clocks held by the controller's runtime PM. */
static int shub_usi_read(struct shub_s1 *s, u32 *con, u32 *opt)
{
	int ret = pm_runtime_resume_and_get(s->ctrl);

	if (ret)
		return ret;
	*con = readl(s->usi + SHUB_USI_CON);
	*opt = readl(s->usi + SHUB_USI_OPTION);
	pm_runtime_mark_last_busy(s->ctrl);
	pm_runtime_put_autosuspend(s->ctrl);
	return 0;
}

static int shub_compare(const struct shub_ref *ref, const u32 *echo, const u32 *val,
			bool first, unsigned int *rom_diff, unsigned int *echo_bad)
{
	int i, match = 0;

	for (i = 0; i < SHUB_HSI_WORDS; i++) {
		bool artefact = first && i == 0;

		if (val[i] == ref->val[i])
			match++;
		else if (ref->must_match & BIT(i))
			(*rom_diff)++;
		if (!artefact && echo[i] != ref->base + 4 * i)
			(*echo_bad)++;
	}
	return match;
}

static void shub_selftest_fn(struct work_struct *work)
{
	struct shub_s1 *s = container_of(to_delayed_work(work), struct shub_s1, work);
	struct device *dev = &s->spi->dev;
	unsigned int rom_diff = 0, echo_bad = 0, polls = 0, words = 0, dead = 0;
	bool claimed = false, ldo_on = false, nstdby = false;
	const char *stage = "none";
	u32 sw_conf = 0, con = 0, opt = 0;
	unsigned long rate_pre, rate_post;
	u8 l37 = 0, l37_end = 0;
	ktime_t t0;
	int i, ret, rret, mreq, err = 0, pwr = -1;

	pr_info(SHUB_TAG "start uptime=%u ms (S1: no lhd, no patch, no ttyBCM)\n",
		jiffies_to_msecs(jiffies - INITIAL_JIFFIES));

	/* 0. Ownership of GPS_PWR_EN; refused if userspace may write it. */
	ret = crownlte_gps_pwr_en_claim(SHUB_OWNER);
	if (ret) {
		stage = "claim GPS_PWR_EN";
		err = ret;
		goto out;
	}
	claimed = true;

	/* 1. Read-only pre-dump. */
	ret = regmap_read(s->sysreg, s->sw_conf_off, &sw_conf);
	if (!ret)
		ret = shub_usi_read(s, &con, &opt);
	if (!ret)
		ret = shub_l37_read(&l37);
	pwr = crownlte_gps_pwr_en_get();
	rate_pre = shub_src_rate(s);
	pr_info(SHUB_TAG "pre sw_conf=%#x usi_con=%#x usi_opt=%#x l37ctrl=%#04x pwr_en=%d mcu_req=%d mcu_resp=%d host_req=%d src_rate=%lu policy=%d\n",
		sw_conf, con, opt, l37, pwr,
		gpiod_get_value_cansleep(s->ssi.mcu_req),
		gpiod_get_value_cansleep(s->ssi.mcu_resp),
		gpiod_get_value_cansleep(s->host_req), rate_pre,
		exynos_acpm_mfd_shub_rail_policy());
	if (ret) {
		stage = "pre-dump read";
		err = ret;
		goto out;
	}
	err = -EPERM;
	if ((sw_conf & SHUB_SW_CONF_MASK) != SHUB_SW_CONF_SPI) {
		stage = "SW_CONF is not SPI";
		goto out;
	}
	if (con & SHUB_USI_CON_RESET) {
		stage = "USI_CON still in reset";
		goto out;
	}
	if (l37 != SHUB_L37_OFF_VAL) {
		stage = "L37CTRL is not 0x2c (1.8 V, off)";
		goto out;
	}
	if (pwr != 0) {
		stage = "GPS_PWR_EN is not 0";
		goto out;
	}
	if (!s->acpm_power) {
		stage = "no samsung,acpm-shub-power (pre-dump only)";
		goto out;
	}
	if (exynos_acpm_mfd_shub_rail_policy() != 1) {
		stage = "ACPM policy refuses LDO37 (S2MPS18 node needs samsung,shub-rail-update)";
		goto out;
	}
	err = 0;

	/* 2. W1: LDO37 on (4.9 set_mcu_power(1): regulator_enable, msleep(20)). */
	ret = shub_l37_set(true);
	ldo_on = true;	/* even on error: the power-down path checks and restores */
	if (ret) {
		stage = "W1 LDO37 on";
		err = ret;
		goto out;
	}
	pr_info(SHUB_TAG "ldo37 on l37ctrl %#04x -> %#04x\n", SHUB_L37_OFF_VAL,
		SHUB_L37_ON_VAL);
	msleep(20);

	/* 3. W2: nSTANDBY released (lhd ClearNstdbyPin, 120 us), then settle. */
	ret = crownlte_gps_pwr_en_set(SHUB_OWNER, 1);
	nstdby = true;
	if (ret) {
		stage = "W2 GPS_PWR_EN := 1";
		err = ret;
		goto out;
	}
	udelay(120);
	msleep(50);
	pr_info(SHUB_TAG "nstdby high (GPS_PWR_EN readback %d), mcu_resp=%d host_req=%d\n",
		crownlte_gps_pwr_en_get(),
		gpiod_get_value_cansleep(s->ssi.mcu_resp),
		gpiod_get_value_cansleep(s->host_req));

	/* 4. The 4.9 bcm_spi_open() register dump (before any hello). */
	for (i = 0; i < ARRAY_SIZE(shub_refs); i++) {
		const struct shub_ref *ref = &shub_refs[i];
		u32 echo[SHUB_HSI_WORDS] = { }, val[SHUB_HSI_WORDS] = { };
		int j, match;

		ret = shub_ssi_reg32_iread(&s->ssi, ref->base, echo, val);
		if (ret) {
			stage = "SSI register read";
			err = ret;
			goto out;
		}
		match = shub_compare(ref, echo, val, i == 0, &rom_diff, &echo_bad);
		for (j = 0; j < SHUB_HSI_WORDS; j++) {
			words++;
			if (val[j] == 0 || val[j] == 0xffffffff)
				dead++;
		}
		pr_info(SHUB_TAG "REG %s @%08x: [%08x] %08x [%08x] %08x [%08x] %08x [%08x] %08x (ref match %d/4)\n",
			ref->name, ref->base, echo[0], val[0], echo[1], val[1],
			echo[2], val[2], echo[3], val[3], match);
	}
	rate_post = shub_src_rate(s);
	pr_info(SHUB_TAG "ssi frames=%u refused=%u echo_bad=%u rom_diff=%u zero_or_ff=%u/%u src_rate=%lu (spi max %u Hz)\n",
		s->ssi.frames, s->ssi.refused, echo_bad, rom_diff, dead, words,
		rate_post, s->spi->max_speed_hz);
	if (echo_bad) {
		stage = "SSI address echo wrong (bus or chip not answering)";
		err = -EIO;
		goto out;
	}
	if (dead == words) {
		stage = "SSI reads all 0 or all 1 (bus dead)";
		err = -EIO;
		goto out;
	}

	/* 5. The 4.9 wake handshake, then bye. */
	t0 = ktime_get();
	ret = shub_ssi_hello(&s->ssi, &polls);
	if (ret) {
		pr_info(SHUB_TAG "hello timeout after %lld ms (%u polls), MCU_RESP never high\n",
			ktime_ms_delta(ktime_get(), t0), polls);
		stage = "hello";
		err = ret;
		goto out;
	}
	pr_info(SHUB_TAG "hello ok after %lld ms (%u polls)\n",
		ktime_ms_delta(ktime_get(), t0), polls);
	shub_ssi_bye(&s->ssi);

out:
	/* 6. Power down, always (only what this run changed is restored). */
	if (claimed) {
		shub_ssi_bye(&s->ssi);
		crownlte_gps_pwr_en_release(SHUB_OWNER);	/* drives 0 */
		pwr = crownlte_gps_pwr_en_get();
	}
	if (ldo_on) {
		ret = shub_l37_set(false);
		if (ret) {
			msleep(10);
			ret = shub_l37_set(false);
		}
		rret = shub_l37_read(&l37_end);
		/*
		 * PASS needs the power-down confirmed (Sol R1 sensors S1):
		 * a failed off, a failed read-back or any end value other
		 * than the probe-time 0x2c fails the verdict.
		 */
		if (ret || rret || l37_end != SHUB_L37_OFF_VAL) {
			pr_err(SHUB_TAG "POWER DOWN FAILED: LDO37 L37CTRL=%#04x (set %d, read %d), LDO37 MAY BE LEFT ON\n",
			       l37_end, ret, rret);
			if (!err)
				err = ret ? ret : rret ? rret : -EIO;
			if (!strcmp(stage, "none"))
				stage = "power down";
		}
	}
	if (claimed) {
		mreq = gpiod_get_value_cansleep(s->ssi.mcu_req);
		pr_info(SHUB_TAG "power down l37ctrl %#04x -> %#04x pwr_en=%d mcu_req=%d (nstdby was %s)\n",
			ldo_on ? SHUB_L37_ON_VAL : l37, ldo_on ? l37_end : l37,
			pwr, mreq, nstdby ? "raised" : "never raised");
		/* GPS_PWR_EN and MCU_REQ must read 0 (a negative value is a read error) */
		if (pwr != 0 || mreq != 0) {
			pr_err(SHUB_TAG "POWER DOWN FAILED: GPS_PWR_EN=%d MCU_REQ=%d (both must read 0)\n",
			       pwr, mreq);
			if (!err)
				err = -EIO;
			if (!strcmp(stage, "none"))
				stage = "power down";
		}
	}

	if (err)
		pr_info(SHUB_TAG "RESULT FAIL stage=%s err=%d\n", stage, err);
	else if (rom_diff)
		pr_info(SHUB_TAG "RESULT PASS-DIFF %u ROM word(s) differ from 4.9 (bus, power and handshake work)\n",
			rom_diff);
	else
		pr_info(SHUB_TAG "RESULT PASS\n");
	dev_dbg(dev, "self-test done\n");
}

static void shub_iounmap(void *addr)
{
	iounmap(addr);
}

static int shub_s1_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct device_node *np = dev->of_node, *usi_np;
	struct gpio_desc *mcu_req, *mcu_resp;
	unsigned long at, up;
	struct shub_s1 *s;
	int ret;

	if (!of_property_read_bool(np, "samsung,shub-selftest-only"))
		return dev_err_probe(dev, -ENODEV,
				     "S1 build: no ttyBCM/lhd path; needs samsung,shub-selftest-only\n");

	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->spi = spi;
	s->ctrl = spi->controller->dev.parent;
	s->acpm_power = of_property_read_bool(np, "samsung,acpm-shub-power");
	if (of_property_read_u32(np, "samsung,shub-selftest-ms", &s->selftest_ms))
		s->selftest_ms = SHUB_DEFAULT_MS;

	/* 4.9 bcm_spi_probe: gpio_direction_output(mcu_req, 0), mcu_resp input */
	mcu_req = devm_gpiod_get(dev, "ssp-mcu-req", GPIOD_OUT_LOW);
	if (IS_ERR(mcu_req))
		return dev_err_probe(dev, PTR_ERR(mcu_req), "ssp-mcu-req gpio\n");
	mcu_resp = devm_gpiod_get(dev, "ssp-mcu-resp", GPIOD_IN);
	if (IS_ERR(mcu_resp))
		return dev_err_probe(dev, PTR_ERR(mcu_resp), "ssp-mcu-resp gpio\n");
	/* level only: the pin keeps its EINT function, no IRQ is requested */
	s->host_req = devm_gpiod_get(dev, "ssp-host-req", GPIOD_ASIS);
	if (IS_ERR(s->host_req))
		return dev_err_probe(dev, PTR_ERR(s->host_req), "ssp-host-req gpio\n");

	usi_np = of_parse_phandle(np, "samsung,shub-usi", 0);
	if (!usi_np)
		return dev_err_probe(dev, -EINVAL, "samsung,shub-usi missing\n");
	s->sysreg = syscon_regmap_lookup_by_phandle(usi_np, "samsung,sysreg");
	ret = PTR_ERR_OR_ZERO(s->sysreg);
	if (!ret)
		ret = of_property_read_u32_index(usi_np, "samsung,sysreg", 1,
						 &s->sw_conf_off);
	if (!ret) {
		/* no request_mem_region: exynos-usi owns the wrapper; S1 only reads */
		s->usi = of_iomap(usi_np, 0);
		ret = s->usi ? devm_add_action_or_reset(dev, shub_iounmap, s->usi) :
			       -ENOMEM;
	}
	of_node_put(usi_np);
	if (ret)
		return dev_err_probe(dev, ret, "USI sysreg/registers\n");

	spi->bits_per_word = 8;
	ret = spi_setup(spi);
	if (ret)
		return dev_err_probe(dev, ret, "spi_setup\n");

	ret = shub_ssi_init(&s->ssi, spi, mcu_req, mcu_resp);
	if (ret)
		return ret;
	spi_set_drvdata(spi, s);

	INIT_DELAYED_WORK(&s->work, shub_selftest_fn);
	at = msecs_to_jiffies(s->selftest_ms);
	up = jiffies - INITIAL_JIFFIES;
	queue_delayed_work(system_long_wq, &s->work, at > up ? at - up : 0);

	dev_info(dev, "BCM47752 hub S1: mode %u, %u Hz, 8 bpw, MCU_REQ driven 0; LDO37 power %s; self-test at ~%u s uptime (ttyBCM, bbd and lhd paths not built)\n",
		 (unsigned int)(spi->mode & SPI_MODE_X_MASK), spi->max_speed_hz,
		 s->acpm_power ? "via ACPM exact-rail policy" : "not allowed (pre-dump only)",
		 s->selftest_ms / 1000);
	return 0;
}

static const struct of_device_id shub_s1_of_match[] = {
	{ .compatible = "ssp,BCM4773" },
	{ }
};
MODULE_DEVICE_TABLE(of, shub_s1_of_match);

static const struct spi_device_id shub_s1_spi_ids[] = {
	{ "BCM4773" },
	{ }
};
MODULE_DEVICE_TABLE(spi, shub_s1_spi_ids);

static struct spi_driver shub_s1_driver = {
	.driver = {
		.name = "crownlte-shub-s1",
		.of_match_table = shub_s1_of_match,
		.suppress_bind_attrs = true,
	},
	.id_table = shub_s1_spi_ids,
	.probe = shub_s1_probe,
};
module_spi_driver(shub_s1_driver);

MODULE_DESCRIPTION("crownlte BCM47752 sensor hub S1 self-test (no lhd, no patch)");
MODULE_LICENSE("GPL");
