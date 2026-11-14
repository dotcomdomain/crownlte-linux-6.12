/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte ACPM exact-rail requests (LDO34 codec DCVDD, LDO37 sensor hub):
 * what happened to a request, independent of its errno (integration-8 r2,
 * Sol R1-S1). The errno a caller gets back is not enough: -EBUSY is both
 * the "on" backoff refusal and an ACPM channel/transport failure, and a
 * transport failure on an "on" may end with the off recovery unconfirmed.
 * Pure, no locking, host-tested in tools/testing/crownlte/rail-outcome-test.
 */
#ifndef __SOC_SAMSUNG_ACPM_MFD_RAIL_H
#define __SOC_SAMSUNG_ACPM_MFD_RAIL_H

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/types.h>
#else
#include <errno.h>
#include <stdbool.h>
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

#endif /* __SOC_SAMSUNG_ACPM_MFD_RAIL_H */
