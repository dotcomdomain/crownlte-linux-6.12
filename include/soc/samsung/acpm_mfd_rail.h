/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte ACPM exact-rail requests (LDO34 codec DCVDD, LDO37 sensor hub):
 * what happened to a request, independent of its errno (integration-8 r2,
 * Sol R1-S1). The errno a caller gets back is not enough: -EBUSY is both
 * the "on" backoff refusal and an ACPM channel/transport failure, and a
 * transport failure on an "on" may end with the off recovery unconfirmed.
 * Pure, no locking, host-tested in tools/testing/crownlte/rail-outcome-test.
 * int15: also the microSD (G-SD) exact requests and state decoding (end of
 * file), host-tested in tools/testing/crownlte/sd-rail-policy-test.
 */
#ifndef __SOC_SAMSUNG_ACPM_MFD_RAIL_H
#define __SOC_SAMSUNG_ACPM_MFD_RAIL_H

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/types.h>
#else
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
typedef uint8_t u8;
#endif

enum acpm_mfd_rail_outcome {
	ACPM_MFD_RAIL_OK,	/* done and read back */
	ACPM_MFD_RAIL_BACKOFF,	/* "on" refused by the rate limit: nothing sent */
	ACPM_MFD_RAIL_REFUSED,	/* policy refusal (register state, closed, no policy): nothing sent */
	ACPM_MFD_RAIL_FAILED,	/* read/transport failure; LDO34: the rail is confirmed off */
	ACPM_MFD_RAIL_UNSAFE,	/* LDO34 off not confirmed: latched for the boot */
};

/* result of the transport's read-and-check before a request */
enum acpm_mfd_rail_check {
	ACPM_MFD_CHK_OK,
	ACPM_MFD_CHK_READ_FAILED,
	ACPM_MFD_CHK_DENIED,
	ACPM_MFD_CHK_BACKOFF,
};

/* what the transport did with one request */
struct acpm_mfd_rail_step {
	bool refused_early;	/* refused before any read: closed, latched, no policy */
	enum acpm_mfd_rail_check chk;	/* the precheck (ACPM_MFD_CHK_OK if not reached) */
	bool sent;		/* the update went to the firmware (or may have) */
	int ret;		/* the errno returned to the caller */
	bool unsafe;		/* the unsafe latch after the request (LDO34 only) */
};

static inline enum acpm_mfd_rail_outcome
acpm_mfd_rail_classify(const struct acpm_mfd_rail_step *s)
{
	if (!s->ret)
		return ACPM_MFD_RAIL_OK;
	if (s->unsafe)			/* first: whatever the errno */
		return ACPM_MFD_RAIL_UNSAFE;
	if (s->refused_early)
		return ACPM_MFD_RAIL_REFUSED;
	if (!s->sent) {
		if (s->chk == ACPM_MFD_CHK_BACKOFF)
			return ACPM_MFD_RAIL_BACKOFF;
		if (s->chk == ACPM_MFD_CHK_DENIED)
			return ACPM_MFD_RAIL_REFUSED;
	}
	return ACPM_MFD_RAIL_FAILED;
}

/*
 * The codec DCVDD regulator (exynos9810-audio-a3.c) on a request result.
 * Returns the errno for the regulator core (and so for madera's runtime PM)
 * and sets *fail_trial when the boot must end (the existing watchdog final
 * stop). Order (Sol R1-S1): the unsafe latch first, then the outcome; the
 * errno alone never decides.
 *  - unsafe (outcome or latch): end the boot; keep the error (-EIO if none;
 *    a successful request while latched still returns 0, the stop is
 *    idempotent);
 *  - backoff: -EBUSY, nothing sent; runtime PM keeps the codec suspended
 *    without latching runtime_error, the next use retries;
 *  - failed "on" (rail confirmed off): -EAGAIN, same reason;
 *  - refused: the policy's error (-EPERM/-ESHUTDOWN), latched by runtime PM
 *    on purpose (register state not the 4.9 one, or shutting down).
 */
static inline int a3_dcvdd_decide(bool on, int ret, enum acpm_mfd_rail_outcome o,
				  bool unsafe_now, bool *fail_trial)
{
	/* the latch first, even after a successful request (idempotent stop) */
	*fail_trial = o == ACPM_MFD_RAIL_UNSAFE || unsafe_now;
	if (o == ACPM_MFD_RAIL_OK && !ret)
		return 0;
	if (*fail_trial)
		return ret ? ret : -EIO;
	switch (o) {
	case ACPM_MFD_RAIL_BACKOFF:
		return -EBUSY;
	case ACPM_MFD_RAIL_FAILED:
		return on ? -EAGAIN : (ret ? ret : -EIO);
	case ACPM_MFD_RAIL_REFUSED:
	default:
		return ret ? ret : -EPERM;
	}
}

/*
 * microSD card rails, owner gate G-SD (hardware-3.md; int15 sd-audit.md).
 * 4.9: dw_mmc gets "vmmc" and "vqmmc" by regulator name: S2MPS18 LDO31
 * (DT49 2.8-2.8 V) and LDO2 (DT49 1.7-3.3 V), both s2mps18.c LDO_DESC
 * (s2mps18.c:468-469, 526-527): vsel_reg = enable_reg = L31CTRL 0x68 /
 * L2CTRL1 0x4A, 1.8 V + 25 mV steps in bits 5:0, enable bits 7:6 written
 * with opmode 0b11 (no regulator-initial-mode), ramp 12000 uV/us (DT49
 * regulator-ramp-delay; s2m_set_voltage_time_sel(), s2mps18.c:359-385,
 * delays rising changes only). The values 4.9 programmed:
 *   LDO31 0x68 vsel 0x28 (2.8 V): mmc_regulator_set_ocr() asks 2.8-2.9 V
 *              (ios.vdd = 16, the top bit of the 2.8 V OCR mask 0x18000);
 *   LDO2  0x4A vsel 0x28 (2.8 V) for 3.3 V signalling: 4.9
 *              mmc_regulator_set_vqmmc() (core.c:1626-1649) first asks
 *              (2.7, 2.8, 3.1 V) "close to vmmc", i.e. regulator_set_voltage
 *              (2.8 V, 3.1 V) -> map_voltage_linear selector 40 = 0x28;
 *              vsel 0x00 (1.8 V) for UHS signalling ((1.7, 1.8, 1.95 V) ->
 *              selector 0).
 * Exact transport requests, each read-checked before and read back after
 * (anything else is refused without a write):
 *   LDO31 0x68 mask 0xc0 value 0xc0 (on) / 0x00 (off)
 *   LDO2  0x4A mask 0xc0 value 0xc0 / 0x00; mask 0x3f value 0x28 / 0x00
 * Every change is reversed by the opposite request.
 */
#define ACPM_MFD_SD_RAIL_MASK		0xc0
#define ACPM_MFD_SD_VSEL_MASK		0x3f
#define ACPM_MFD_SD_RAIL_ON		0xc0
#define ACPM_MFD_SD_RAIL_OFF		0x00
#define ACPM_MFD_SD_L31_REG		0x68
#define ACPM_MFD_SD_L31_VSEL		0x28	/* 2.8 V */
#define ACPM_MFD_SD_L2_REG		0x4a
#define ACPM_MFD_SD_L2_VSEL_2V8		0x28	/* 2.8 V: 4.9's 3.3 V signalling */
#define ACPM_MFD_SD_L2_VSEL_1V8		0x00	/* 1.8 V: UHS signalling */
#define ACPM_MFD_SD_L31_UV		2800000
#define ACPM_MFD_SD_L2_2V8_UV		2800000
#define ACPM_MFD_SD_L2_1V8_UV		1800000
#define ACPM_MFD_SD_RAMP_UV_PER_US	12000	/* DT49 regulator-ramp-delay */
/*
 * "on" requests: per rail at most 60 per 60 s, then a backoff 10 s doubling
 * to 5 min, never a per-boot end (the integration-8 codec values). A card
 * power-up takes one "on" per rail, and every system resume with a card
 * powers it up again (4.9 too: the deferred resume ran on the POST_SUSPEND
 * card check), so 60 per rail keeps up with one suspend cycle per second.
 */
#define ACPM_MFD_SD_ON_BURST		60
#define ACPM_MFD_SD_ON_WINDOW_MS	60000
#define ACPM_MFD_SD_ON_BACKOFF_MS	10000
#define ACPM_MFD_SD_ON_BACKOFF_MAX_MS	300000

/* the one exact request set above; the transport also checks type = PMIC */
static inline bool acpm_mfd_sd_rail_exact(u8 reg, u8 value, u8 mask)
{
	if (mask == ACPM_MFD_SD_RAIL_MASK &&
	    (reg == ACPM_MFD_SD_L31_REG || reg == ACPM_MFD_SD_L2_REG))
		return value == ACPM_MFD_SD_RAIL_ON || value == ACPM_MFD_SD_RAIL_OFF;
	return reg == ACPM_MFD_SD_L2_REG && mask == ACPM_MFD_SD_VSEL_MASK &&
	       (value == ACPM_MFD_SD_L2_VSEL_2V8 || value == ACPM_MFD_SD_L2_VSEL_1V8);
}

/* the vsel field holds a value 4.9 programmed for this rail */
static inline bool acpm_mfd_sd_vsel_ok(u8 reg, u8 v)
{
	v &= ACPM_MFD_SD_VSEL_MASK;
	if (reg == ACPM_MFD_SD_L31_REG)
		return v == ACPM_MFD_SD_L31_VSEL;
	if (reg == ACPM_MFD_SD_L2_REG)
		return v == ACPM_MFD_SD_L2_VSEL_2V8 || v == ACPM_MFD_SD_L2_VSEL_1V8;
	return false;
}

/*
 * A control register: 1 = on, 0 = off, -EIO = a state 4.9 never set (mode
 * 0b01/0b10, i.e. standby or PWREN-controlled, or an unexpected vsel).
 */
static inline int acpm_mfd_sd_decode(u8 reg, u8 v)
{
	if (!acpm_mfd_sd_vsel_ok(reg, v))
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

/* what the firmware read-modify-write must leave: the exact read-back */
static inline u8 acpm_mfd_sd_merge(u8 before, u8 value, u8 mask)
{
	return (u8)((before & ~mask) | value);
}

/*
 * 4.9 s2m_set_voltage_time_sel(): a rising change waits for the ramp, a
 * falling one does not; no ramp rate is an error (the core then uses 0).
 */
static inline int acpm_mfd_sd_ramp_us(int old_uV, int new_uV, unsigned int ramp)
{
	if (!ramp)
		return -EINVAL;
	if (old_uV < new_uV)
		return (int)((new_uV - old_uV + ramp - 1) / ramp);
	return 0;
}

#endif /* __SOC_SAMSUNG_ACPM_MFD_RAIL_H */
