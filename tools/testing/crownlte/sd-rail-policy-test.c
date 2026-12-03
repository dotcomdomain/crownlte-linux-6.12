// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of the microSD (G-SD) part of include/soc/samsung/acpm_mfd_rail.h
 * (crownlte int15, sd-audit.md).
 *  P1 exactly six (reg, value, mask) requests are SD requests: LDO31 0x68
 *     and LDO2 0x4A enable on/off (mask 0xc0), LDO2 vsel 0x28 / 0x00 (mask
 *     0x3f); every other combination of the 2^24 is not.
 *  P2 decode: on/off only at 4.9's vsel with mode 0b11/0b00; all else -EIO.
 *  P3 for every exact request and every register state the precheck
 *     accepts, the read-back the transport demands (merge) changes only the
 *     requested field, decodes, and lands on 4.9's value.
 *  P4 oracle: 4.9's voltage choice (core.c mmc_select_voltage(),
 *     mmc_regulator_set_ocr(), mmc_regulator_set_vqmmc() over the linear
 *     S2MPS18 LDO, 1.8 V + 25 mV, DT49 constraints) and 6.12's choice over
 *     the provider tables (1 x 2.8 V; 1.8 / 2.8 V) give the same vsel for
 *     vmmc and for vqmmc at 3.3 V and 1.8 V signalling: 0x28, 0x28, 0x00.
 *  P5 ramp: rising 1.8 -> 2.8 V = 84 us at 12000 uV/us, falling 0, no rate
 *     -EINVAL (4.9 s2m_set_voltage_time_sel()).
 */
#include <stdio.h>
#include "acpm_mfd_rail.h"

static unsigned long fails;

#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)

/* ---- 4.9 / 6.12 mmc core voltage arithmetic (identical in both) ---- */
#define MMC_VDD_165_195_BIT	7
#define MMC_VDD_35_36_BIT	23

static int ilog2_u32(unsigned int v) { int b = -1; while (v) { v >>= 1; b++; } return b; }
static int fls_u32(unsigned int v) { return ilog2_u32(v) + 1; }

static int vdd_to_ocrbitnum(int vdd, int low_bits)
{
	int bit;

	if (vdd < 1650 || vdd > 3600)
		return -EINVAL;
	if (vdd >= 1650 && vdd <= 1950)
		return MMC_VDD_165_195_BIT;
	if (low_bits)
		vdd -= 1;
	bit = (vdd - 2000) / 100 + 8;
	return bit > MMC_VDD_35_36_BIT ? MMC_VDD_35_36_BIT : bit;
}

static unsigned int vddrange_to_ocrmask(int vmin, int vmax)
{
	unsigned int mask = 0;

	vmax = vdd_to_ocrbitnum(vmax, 0);
	vmin = vdd_to_ocrbitnum(vmin, 1);
	if (vmax < 0 || vmin < 0)
		return 0;
	while (vmax >= vmin)
		mask |= 1u << vmax--;
	return mask;
}

static void ocrbitnum_to_vdd(int bit, int *min_uV, int *max_uV)
{
	int tmp = bit - MMC_VDD_165_195_BIT;

	if (!tmp) {
		*min_uV = 1650000;
		*max_uV = 1950000;
	} else {
		*min_uV = 1900000 + tmp * 100000;
		*max_uV = *min_uV + 100000;
	}
}

/* ---- regulators: a list of voltages, constraints, current selector ---- */
struct reg {
	int n, uV[64];
	int cmin, cmax;		/* machine constraints */
	int sel;		/* current selector */
	int linear;		/* 4.9 map_voltage_linear (1.8 V + 25 mV) */
};

static int list(const struct reg *r, int i)
{
	int v = r->uV[i];

	return (v < r->cmin || v > r->cmax) ? 0 : v;	/* 4.9/6.12 consumer view */
}

static int supported(const struct reg *r, int min, int max)
{
	int i;

	for (i = 0; i < r->n; i++)
		if (list(r, i) >= min && list(r, i) <= max)
			return 1;
	return 0;
}

static int map(const struct reg *r, int min, int max)
{
	int i, best = -1, best_uV = 0x7fffffff;

	if (min < r->cmin)
		min = r->cmin;
	if (max > r->cmax)
		max = r->cmax;
	if (min > max)
		return -EINVAL;
	if (r->linear) {	/* regulator_map_voltage_linear() */
		int sel = min < 1800000 ? 0 : (min - 1800000 + 24999) / 25000;

		if (sel >= r->n || r->uV[sel] > max)
			return -EINVAL;
		return sel;
	}
	for (i = 0; i < r->n; i++)	/* regulator_map_voltage_iterate() */
		if (r->uV[i] >= min && r->uV[i] <= max && r->uV[i] < best_uV) {
			best = i;
			best_uV = r->uV[i];
		}
	return best;
}

static int set_voltage(struct reg *r, int min, int max)
{
	int sel = map(r, min, max);

	if (sel < 0)
		return sel;
	r->sel = sel;
	return 0;
}

static int triplet(struct reg *r, int min, int target, int max)
{
	if (!set_voltage(r, target, max))
		return 0;
	return set_voltage(r, min, max);
}

/* 4.9 core.c:1590-1649 / 6.12 regulator.c:138-222 */
static int set_if_supported(struct reg *r, int min, int target, int max, int v612)
{
	if (!supported(r, min, max))
		return -EINVAL;
	if (v612 && r->uV[r->sel] == target)
		return 1;
	return triplet(r, min, target, max);
}

static int set_vqmmc(struct reg *q, int vdd_bit, int v18, int v612)
{
	int volt, max_uV, min_uV, ret;

	if (v18)
		return set_if_supported(q, 1700000, 1800000, 1950000, v612);
	ocrbitnum_to_vdd(vdd_bit, &volt, &max_uV);
	min_uV = volt - 300000 > 2700000 ? volt - 300000 : 2700000;
	max_uV = max_uV + 200000 < 3600000 ? max_uV + 200000 : 3600000;
	ret = set_if_supported(q, min_uV, volt, max_uV, v612);
	if (v612 ? ret >= 0 : !ret)
		return ret;
	return set_if_supported(q, 2700000, volt, 3600000, v612);
}

static unsigned int ocrmask(const struct reg *r)
{
	unsigned int m = 0;
	int i;

	for (i = 0; i < r->n; i++)
		if (list(r, i) > 0)
			m |= vddrange_to_ocrmask(list(r, i) / 1000, list(r, i) / 1000);
	return m;
}

static u8 vsel_of(const struct reg *r)
{
	if (r->linear)
		return (u8)r->sel;
	/* the provider tables: 2.8 V = 0x28, 1.8 V = 0x00 */
	return r->uV[r->sel] == 2800000 ? 0x28 : r->uV[r->sel] == 1800000 ? 0x00 : 0xff;
}

static void oracle(int v612, u8 out[3])
{
	struct reg vmmc = { 0 }, vqmmc = { 0 };
	unsigned int avail, card_ocr = 0x00ff8000, ocr;
	int i, vdd, min_uV, max_uV;

	if (!v612) {
		vmmc.linear = vqmmc.linear = 1;
		vmmc.n = vqmmc.n = 64;
		for (i = 0; i < 64; i++)
			vmmc.uV[i] = vqmmc.uV[i] = 1800000 + 25000 * i;
		vmmc.cmin = vmmc.cmax = 2800000;	/* DT49 LDO31 */
		vqmmc.cmin = 1700000;			/* DT49 LDO2 */
		vqmmc.cmax = 3300000;
		vqmmc.sel = 0x3c;	/* any start: the choice does not depend on it */
		vmmc.sel = 0x28;
	} else {
		vmmc.n = 1;
		vmmc.uV[0] = ACPM_MFD_SD_L31_UV;
		vmmc.cmin = vmmc.cmax = 2800000;	/* hw3-sd.dtsi */
		vqmmc.n = 2;
		vqmmc.uV[0] = ACPM_MFD_SD_L2_1V8_UV;
		vqmmc.uV[1] = ACPM_MFD_SD_L2_2V8_UV;
		vqmmc.cmin = 1800000;			/* hw3-sd.dtsi */
		vqmmc.cmax = 3300000;
		vqmmc.sel = 0;
	}
	avail = ocrmask(&vmmc);
	CHECK(avail == 0x18000, "v612=%d ocr_avail %#x", v612, avail);
	/* mmc_rescan: mmc_power_up(host->ocr_avail), then select_voltage */
	vdd = fls_u32(avail) - 1;
	ocr = card_ocr & avail;
	/* no MMC_CAP2_FULL_PWR_CYCLE: bit = fls, ocr &= 3 << (bit - 1) */
	i = fls_u32(ocr) - 1;
	ocr &= 3u << (i - 1);
	vdd = fls_u32(ocr) - 1;	/* the power cycle / next power up uses it */
	ocrbitnum_to_vdd(vdd, &min_uV, &max_uV);
	CHECK(!set_voltage(&vmmc, min_uV, max_uV), "v612=%d vmmc set", v612);
	out[0] = vsel_of(&vmmc);
	CHECK(set_vqmmc(&vqmmc, vdd, 0, v612) >= 0, "v612=%d vqmmc 3.3 V signalling", v612);
	out[1] = vsel_of(&vqmmc);
	CHECK(set_vqmmc(&vqmmc, vdd, 1, v612) >= 0, "v612=%d vqmmc 1.8 V signalling", v612);
	out[2] = vsel_of(&vqmmc);
	/* and back to 3.3 V signalling (power cycle after UHS) */
	CHECK(set_vqmmc(&vqmmc, vdd, 0, v612) >= 0 && vsel_of(&vqmmc) == out[1],
	      "v612=%d vqmmc back to 3.3 V signalling", v612);
}

int main(void)
{
	static const u8 regs[2] = { ACPM_MFD_SD_L31_REG, ACPM_MFD_SD_L2_REG };
	unsigned long exact = 0, cases = 0;
	unsigned int reg, value, mask, v;
	u8 o49[3], o612[3];
	int i;

	/* P1 */
	for (reg = 0; reg < 256; reg++)
	for (mask = 0; mask < 256; mask++)
	for (value = 0; value < 256; value++) {
		int want = (reg == 0x68 || reg == 0x4a) && mask == 0xc0 &&
			   (value == 0xc0 || value == 0x00);

		want |= reg == 0x4a && mask == 0x3f && (value == 0x28 || value == 0x00);
		if (acpm_mfd_sd_rail_exact(reg, value, mask)) {
			exact++;
			CHECK(want, "P1 reg %#x val %#x mask %#x allowed", reg, value, mask);
		} else {
			CHECK(!want, "P1 reg %#x val %#x mask %#x refused", reg, value, mask);
		}
		cases++;
	}
	CHECK(exact == 6, "P1 %lu exact requests, want 6", exact);

	/* P2 */
	for (i = 0; i < 2; i++)
		for (v = 0; v < 256; v++) {
			int d = acpm_mfd_sd_decode(regs[i], v);
			int vs = v & 0x3f, mode = v & 0xc0;
			int vok = i == 0 ? vs == 0x28 : (vs == 0x28 || vs == 0x00);
			int want = !vok ? -EIO : mode == 0xc0 ? 1 : mode == 0 ? 0 : -EIO;

			CHECK(d == want, "P2 reg %#x v %#x decode %d want %d", regs[i], v, d, want);
			CHECK(acpm_mfd_sd_vsel_ok(regs[i], v) == vok, "P2 vsel_ok %#x %#x", regs[i], v);
			cases++;
		}
	for (v = 0; v < 256; v++)
		CHECK(acpm_mfd_sd_decode(0x69, v) == -EIO && !acpm_mfd_sd_vsel_ok(0x4b, v),
		      "P2 other reg %#x", v);

	/* P3 */
	for (reg = 0; reg < 256; reg++)
	for (mask = 0; mask < 256; mask++)
	for (value = 0; value < 256; value++) {
		if (!acpm_mfd_sd_rail_exact(reg, value, mask))
			continue;
		for (v = 0; v < 256; v++) {
			u8 m;

			if (acpm_mfd_sd_decode(reg, v) < 0)
				continue;	/* the precheck refuses: nothing sent */
			m = acpm_mfd_sd_merge(v, value, mask);
			CHECK((m & ~mask & 0xff) == (v & ~mask & 0xff), "P3 other field %#x", v);
			CHECK((m & mask) == value, "P3 field %#x", v);
			CHECK(acpm_mfd_sd_decode(reg, m) >= 0, "P3 reg %#x %#x+%#x/%#x -> %#x undecodable",
			      reg, v, value, mask, m);
			if (mask == ACPM_MFD_SD_VSEL_MASK)
				CHECK(m == ((v & 0xc0) | value), "P3 vsel");
			cases++;
		}
	}

	/* P4 */
	oracle(0, o49);
	oracle(1, o612);
	CHECK(o49[0] == 0x28 && o49[1] == 0x28 && o49[2] == 0x00,
	      "P4 4.9 vsel vmmc %#x vqmmc 3.3V-sig %#x 1.8V-sig %#x", o49[0], o49[1], o49[2]);
	for (i = 0; i < 3; i++)
		CHECK(o612[i] == o49[i], "P4 6.12 [%d] %#x != 4.9 %#x", i, o612[i], o49[i]);
	CHECK(acpm_mfd_sd_rail_exact(0x4a, o49[1], 0x3f) && acpm_mfd_sd_rail_exact(0x4a, o49[2], 0x3f),
	      "P4 4.9 vqmmc values allowed");
	CHECK(o49[0] == ACPM_MFD_SD_L31_VSEL, "P4 vmmc vsel define");

	/* P5 */
	CHECK(acpm_mfd_sd_ramp_us(1800000, 2800000, 12000) == 84, "P5 rising");
	CHECK(acpm_mfd_sd_ramp_us(2800000, 1800000, 12000) == 0, "P5 falling");
	CHECK(acpm_mfd_sd_ramp_us(2800000, 2800000, 12000) == 0, "P5 same");
	CHECK(acpm_mfd_sd_ramp_us(1800000, 2800000, 0) == -EINVAL, "P5 no rate");

	printf("%s sd-rail-policy-test: %lu cases, 4.9 vsel vmmc 0x%02x vqmmc 0x%02x/0x%02x, 6.12 0x%02x 0x%02x/0x%02x, %lu failures\n",
	       fails ? "FAIL" : "PASS", cases, o49[0], o49[1], o49[2], o612[0], o612[1], o612[2], fails);
	return fails ? 1 : 0;
}
