// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of include/soc/samsung/acpm_mfd_rail.h (integration-8 r2, Sol
 * R1-S1): every combination of what the ACPM transport can do with one
 * LDO34/LDO37 request (refused early, precheck kind, sent or not, errno,
 * unsafe latch) is classified and handed to the codec DCVDD decision.
 * Invariants:
 *  I1 an unsafe latch (in the outcome or set now) always ends the boot;
 *  I2 BACKOFF only for a backoff precheck with nothing sent, never for a
 *     transport -EBUSY;
 *  I3 the boot is never ended without the unsafe latch;
 *  I4 a backoff and a failed "on" (rail confirmed off) return -EBUSY /
 *     -EAGAIN (transient for runtime PM); success returns 0.
 * The r1 rule (an early return on -EBUSY before the unsafe check) is
 * modelled too and must violate I1 (regression check).
 */
#include <stdio.h>
#include "acpm_mfd_rail.h"

/* r1 a3_dcvdd_enable(): errno only, -EBUSY returned before the latch check */
static int r1_enable(int ret, bool unsafe, bool *fail_trial)
{
	*fail_trial = false;
	if (!ret)
		return 0;
	if (ret == -EBUSY)
		return ret;
	*fail_trial = unsafe;
	if (ret != -EPERM && ret != -ESHUTDOWN && !unsafe)
		return -EAGAIN;
	return ret;
}

int main(void)
{
	static const int errs[] = { 0, -EBUSY, -EIO, -EPERM, -ESHUTDOWN, -EREMOTEIO,
				    -ETIMEDOUT, -EAGAIN, -ENODEV };
	unsigned long cases = 0, bad = 0, r1_missed = 0;
	int on, early, chk, sent, e, unsafe, latch_now;

	for (on = 0; on < 2; on++)
	for (early = 0; early < 2; early++)
	for (chk = ACPM_MFD_CHK_OK; chk <= ACPM_MFD_CHK_BACKOFF; chk++)
	for (sent = 0; sent < 2; sent++)
	for (e = 0; e < (int)(sizeof(errs) / sizeof(errs[0])); e++)
	for (unsafe = 0; unsafe < 2; unsafe++)
	for (latch_now = unsafe; latch_now < 2; latch_now++) {
		struct acpm_mfd_rail_step st = {
			.refused_early = early, .chk = chk, .sent = sent,
			.ret = errs[e], .unsafe = unsafe,
		};
		enum acpm_mfd_rail_outcome o = acpm_mfd_rail_classify(&st);
		bool fail, r1_fail;
		int r = a3_dcvdd_decide(on, errs[e], o, latch_now, &fail);

		cases++;
		/* I1 */
		if ((o == ACPM_MFD_RAIL_UNSAFE || latch_now) && !fail) {
			printf("FAIL I1: on=%d early=%d chk=%d sent=%d ret=%d unsafe=%d\n",
			       on, early, chk, sent, errs[e], unsafe);
			bad++;
		}
		/* I2 */
		if (o == ACPM_MFD_RAIL_BACKOFF &&
		    (sent || chk != ACPM_MFD_CHK_BACKOFF || unsafe || early || !errs[e])) {
			printf("FAIL I2: backoff for on=%d early=%d chk=%d sent=%d ret=%d unsafe=%d\n",
			       on, early, chk, sent, errs[e], unsafe);
			bad++;
		}
		if (sent && errs[e] == -EBUSY && o == ACPM_MFD_RAIL_BACKOFF) {
			printf("FAIL I2: transport -EBUSY classified as backoff\n");
			bad++;
		}
		/* I3 */
		if (fail && !(o == ACPM_MFD_RAIL_UNSAFE || latch_now)) {
			printf("FAIL I3: boot ended without the latch\n");
			bad++;
		}
		/* I4 */
		if (!latch_now) {
			if (o == ACPM_MFD_RAIL_OK && r != 0)
				bad++, printf("FAIL I4: success returned %d\n", r);
			if (o == ACPM_MFD_RAIL_BACKOFF && r != -EBUSY)
				bad++, printf("FAIL I4: backoff returned %d\n", r);
			if (o == ACPM_MFD_RAIL_FAILED && on && r != -EAGAIN)
				bad++, printf("FAIL I4: failed on returned %d\n", r);
			if (o != ACPM_MFD_RAIL_OK && r == 0)
				bad++, printf("FAIL I4: failure returned 0\n");
		}
		/* the r1 rule on the same transport result ("on" requests) */
		if (on) {
			r1_enable(errs[e], latch_now, &r1_fail);
			if ((o == ACPM_MFD_RAIL_UNSAFE || latch_now) && !r1_fail)
				r1_missed++;
		}
	}
	/* the Sol R1-S1 case itself: transport -EBUSY, off recovery failed */
	{
		struct acpm_mfd_rail_step st = { .chk = ACPM_MFD_CHK_OK, .sent = true,
						 .ret = -EBUSY, .unsafe = true };
		bool fail, r1_fail;

		a3_dcvdd_decide(true, -EBUSY, acpm_mfd_rail_classify(&st), true, &fail);
		r1_enable(-EBUSY, true, &r1_fail);
		if (!fail || r1_fail)
			bad++, printf("FAIL R1-S1 case: r2 stop %d (must be 1), r1 stop %d (must be 0)\n",
				      fail, r1_fail);
	}
	printf("%s rail outcome: %lu cases, %lu failed; r1 rule misses the unsafe latch in %lu cases (must be > 0)\n",
	       bad || !r1_missed ? "FAIL" : "PASS", cases, bad, r1_missed);
	return bad || !r1_missed;
}
