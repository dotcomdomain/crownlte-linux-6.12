// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of the crownlte sleep-1 decision model
 * (include/soc/samsung/exynos9810-sleep.h, e9810-sleep-pure block;
 * Documentation/crownlte/sleep-1.md section 8). Built and run by
 * e9810-sleep-test.sh, which extracts the real block from the header.
 *
 * Checks: the USB-host predicate (MAX77705 BC_STATUS), every veto alone
 * and combined, the backoff state machine (directed cases plus a random
 * model with invariants over 200k steps), the EINT wake-mask rule, the
 * EINT wake-source decode (power key = gpa2-4 = 0x60c bit 20) and the
 * WAKEUP_STAT -> SPI table against the 4.9 DT (passed in by the script
 * from exynos9810-crownlte-sleep1.dtsi), and the display gate (sleep-1 Sol
 * R1-S2/S3, sleep-2 item 3): every combination of DPU domain, DECON-F
 * GLOBAL_CONTROL, DPU driver state (powers its domain off, stop opt-in,
 * bound without opt-in or faulted, unbound) and the retention-trial
 * property, before suspend and after it.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pure.h"

static int fails, checks;

#define CHECK(c, ...) do {						\
		checks++;						\
		if (!(c)) {						\
			fails++;					\
			printf("FAIL %s:%d: ", __FILE__, __LINE__);	\
			printf(__VA_ARGS__);				\
			printf("\n");					\
		}							\
	} while (0)

#define B(x) (1U << (x))

static struct e9810_inputs ok_inputs(void)
{
	struct e9810_inputs in = {
		.bc_status = 0x00, .ufs_ok = 1, .dpu_ok = 1, .tmu_ok = 1,
		.eint_armed = 1, .user_allowed = 1,
	};
	return in;
}

static void test_usb(void)
{
	CHECK(e9810_usb_host(-ENODEV) == -1, "no MUIC is unknown");
	CHECK(e9810_usb_host(-EIO) == -1, "read error is unknown");
	CHECK(e9810_usb_host(0x00) == 0, "no VBUS");
	CHECK(e9810_usb_host(0x03) == 0, "DCP bits without VBUS");
	CHECK(e9810_usb_host(0x81) == 1, "SDP");
	CHECK(e9810_usb_host(0x82) == 1, "CDP");
	CHECK(e9810_usb_host(0x83) == 0, "DCP");
	CHECK(e9810_usb_host(0x80) == 1, "VBUS, type 0 (detecting/unknown)");
	CHECK(e9810_usb_host(0xbb) == 0, "DCP with prchgtyp bits");
	CHECK(e9810_usb_host(0xf9) == 1, "SDP with other bits");
}

static void test_vetoes(void)
{
	struct e9810_policy p = { 0 };
	struct e9810_inputs in;

	in = ok_inputs();
	CHECK(e9810_sleep_vetoes(&p, &in, 1000) == 0, "all fine -> deep");

	in = ok_inputs(); in.bc_status = 0x81;
	CHECK(e9810_sleep_vetoes(&p, &in, 0) == B(E9810_VETO_USB_HOST), "usb host");
	in = ok_inputs(); in.bc_status = -ENODEV;
	CHECK(e9810_sleep_vetoes(&p, &in, 0) == B(E9810_VETO_USB_UNKNOWN), "usb unknown");
	in = ok_inputs(); in.bc_status = 0x83;
	CHECK(e9810_sleep_vetoes(&p, &in, 0) == 0, "charger only -> deep");
	in = ok_inputs(); in.ufs_ok = 0;
	CHECK(e9810_sleep_vetoes(&p, &in, 0) == B(E9810_VETO_UFS), "ufs");
	in = ok_inputs(); in.dpu_ok = 0;
	CHECK(e9810_sleep_vetoes(&p, &in, 0) == B(E9810_VETO_DPU), "dpu");
	in = ok_inputs(); in.tmu_ok = 0;
	CHECK(e9810_sleep_vetoes(&p, &in, 0) == B(E9810_VETO_TMU), "tmu");
	in = ok_inputs(); in.eint_armed = 0;
	CHECK(e9810_sleep_vetoes(&p, &in, 0) == B(E9810_VETO_EINT), "eint");
	in = ok_inputs(); in.user_allowed = 0;
	CHECK(e9810_sleep_vetoes(&p, &in, 0) == B(E9810_VETO_USER), "user");

	in = ok_inputs();
	p.faults = B(E9810_FAULT_PSCI);
	CHECK(e9810_sleep_vetoes(&p, &in, 0) == B(E9810_VETO_FAULT), "fault");
	p.faults = 0;
	p.backoff_until_ms = 5000;
	CHECK(e9810_sleep_vetoes(&p, &in, 4999) == B(E9810_VETO_BACKOFF), "backoff active");
	CHECK(e9810_sleep_vetoes(&p, &in, 5000) == 0, "backoff expired");

	in.bc_status = 0x82; in.ufs_ok = 0; in.dpu_ok = 0; in.tmu_ok = 0;
	in.eint_armed = 0; in.user_allowed = 0;
	p.faults = 1; p.backoff_until_ms = 10;
	CHECK(e9810_sleep_vetoes(&p, &in, 0) ==
	      (B(E9810_VETO_USB_HOST) | B(E9810_VETO_UFS) | B(E9810_VETO_DPU) |
	       B(E9810_VETO_TMU) | B(E9810_VETO_EINT) | B(E9810_VETO_FAULT) |
	       B(E9810_VETO_BACKOFF) | B(E9810_VETO_USER)), "all vetoes");
	CHECK(E9810_NR_VETO <= 32 && E9810_NR_FAULT <= 32, "bit masks fit");
	/* int13: the OTG host veto (appended: the old bit numbers stay) */
	p = (struct e9810_policy){ 0 };
	CHECK(E9810_VETO_OTG_HOST == E9810_VETO_USER + 1, "otg-host appended");
	/* sleep-3 R4: display-domain-on appended, alone when only the display falls back */
	CHECK(E9810_VETO_DISPLAY_DOMAIN == E9810_VETO_OTG_HOST + 1, "display-domain-on appended");
	in = ok_inputs(); in.dpu_fallback = 1;
	CHECK(e9810_sleep_vetoes(&p, &in, 0) == B(E9810_VETO_DISPLAY_DOMAIN), "display fallback vetoes deep");
	in = ok_inputs(); in.dpu_fallback = 0;
	CHECK(e9810_sleep_vetoes(&p, &in, 0) == 0, "no display fallback, no veto");
	in = ok_inputs(); in.otg_host = 1;
	CHECK(e9810_sleep_vetoes(&p, &in, 0) == B(E9810_VETO_OTG_HOST), "otg host");
	in = ok_inputs(); in.otg_host = -ENODEV;
	CHECK(e9810_sleep_vetoes(&p, &in, 0) == 0, "no USB-C part: no otg veto");
	in = ok_inputs(); in.otg_host = 0; in.bc_status = 0x81;
	CHECK(e9810_sleep_vetoes(&p, &in, 0) == B(E9810_VETO_USB_HOST), "PC host, phone device");
	in = ok_inputs(); in.otg_host = 1; in.bc_status = 0x81;
	CHECK(e9810_sleep_vetoes(&p, &in, 0) ==
	      (B(E9810_VETO_USB_HOST) | B(E9810_VETO_OTG_HOST)), "own VBUS seen as VBUS + otg host");
}

static void test_backoff_directed(void)
{
	struct e9810_policy p = { 0 };
	struct e9810_inputs in = ok_inputs();
	unsigned long long t = 100000;

	e9810_sleep_record(&p, E9810_OUT_REFUSED, 0, t);
	CHECK(p.refusals_in_row == 1 && !p.backoff_until_ms, "1 refusal: no backoff");
	CHECK(e9810_sleep_vetoes(&p, &in, t) == 0, "1 refusal: deep still tried");
	e9810_sleep_record(&p, E9810_OUT_REFUSED, 0, t);
	CHECK(p.backoff_ms == 60000 && p.backoff_until_ms == t + 60000, "2 refusals: 60 s");
	CHECK(e9810_sleep_vetoes(&p, &in, t + 59999) == B(E9810_VETO_BACKOFF), "inside 60 s");
	CHECK(e9810_sleep_vetoes(&p, &in, t + 60000) == 0, "after 60 s: one try");
	t += 60000;
	e9810_sleep_record(&p, E9810_OUT_REFUSED, 0, t);
	CHECK(p.backoff_ms == 120000, "3rd: 120 s");
	e9810_sleep_record(&p, E9810_OUT_ABORTED, 0, t);
	e9810_sleep_record(&p, E9810_OUT_S2IDLE, 0, t);
	CHECK(p.backoff_ms == 120000 && p.refusals_in_row == 3, "abort/s2idle neutral");
	for (int i = 0; i < 20; i++)
		e9810_sleep_record(&p, E9810_OUT_REFUSED, 0, t);
	CHECK(p.backoff_ms == E9810_BACKOFF_MAX_MS, "capped at 1 h (%u)", p.backoff_ms);
	e9810_sleep_record(&p, E9810_OUT_EARLY, 0, t);
	CHECK(!p.backoff_ms && !p.backoff_until_ms && !p.refusals_in_row, "early return resets");
	e9810_sleep_record(&p, E9810_OUT_REFUSED, 0, t);
	e9810_sleep_record(&p, E9810_OUT_REFUSED, 0, t);
	e9810_sleep_record(&p, E9810_OUT_SLEPT, 0, t);
	CHECK(!p.backoff_ms && !p.backoff_until_ms && !p.refusals_in_row, "sleep resets");
	e9810_sleep_record(&p, E9810_OUT_SLEPT, B(E9810_FAULT_CAL_EXIT), t);
	CHECK(p.faults == B(E9810_FAULT_CAL_EXIT), "fault latched");
	e9810_sleep_record(&p, E9810_OUT_SLEPT, 0, t);
	CHECK(p.faults == B(E9810_FAULT_CAL_EXIT), "fault stays latched");
	CHECK(e9810_sleep_vetoes(&p, &in, t) == B(E9810_VETO_FAULT), "fault vetoes");
}

static unsigned int rnd(void)
{
	static unsigned long long x = 88172645463325252ULL;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	return (unsigned int)x;
}

static int pow2_backoff(unsigned int ms)
{
	unsigned int v;

	if (ms == 0 || ms == E9810_BACKOFF_MAX_MS)
		return 1;
	for (v = E9810_BACKOFF_FIRST_MS; v < E9810_BACKOFF_MAX_MS; v *= 2)
		if (v == ms)
			return 1;
	return 0;
}

static void test_backoff_model(void)
{
	struct e9810_policy p = { 0 };
	struct e9810_inputs in = ok_inputs();
	unsigned long long t = 0;
	unsigned int faults = 0, streak = 0, i, bad = 0;

	for (i = 0; i < 200000; i++) {
		enum e9810_outcome o = (enum e9810_outcome)(rnd() % 6);
		unsigned int f = (rnd() % 1000) == 0 ? B(rnd() % E9810_NR_FAULT) : 0;
		struct e9810_policy before = p;
		unsigned int v;

		t += rnd() % 200000;
		e9810_sleep_record(&p, o, f, t);
		faults |= f;
		if (o == E9810_OUT_REFUSED)
			streak++;
		else if (o == E9810_OUT_SLEPT || o == E9810_OUT_EARLY)
			streak = 0;
		/* invariants */
		if (p.faults != (before.faults | f) || p.faults != faults)
			bad++, printf("model %u: faults %#x want %#x\n", i, p.faults, faults);
		if (p.refusals_in_row != (streak > 0xffff ? 0xffff : streak))
			bad++, printf("model %u: streak %u want %u\n", i, p.refusals_in_row, streak);
		if (!pow2_backoff(p.backoff_ms))
			bad++, printf("model %u: backoff %u not 60 s * 2^k / 1 h\n", i, p.backoff_ms);
		if (streak < E9810_BACKOFF_AFTER && o == E9810_OUT_REFUSED &&
		    p.backoff_until_ms != before.backoff_until_ms)
			bad++, printf("model %u: backoff before %u refusals\n", i, E9810_BACKOFF_AFTER);
		if ((o == E9810_OUT_SLEPT || o == E9810_OUT_EARLY) &&
		    (p.backoff_ms || p.backoff_until_ms))
			bad++, printf("model %u: success did not reset\n", i);
		if ((o == E9810_OUT_ABORTED || o == E9810_OUT_S2IDLE) &&
		    (p.backoff_ms != before.backoff_ms ||
		     p.backoff_until_ms != before.backoff_until_ms ||
		     p.refusals_in_row != before.refusals_in_row))
			bad++, printf("model %u: neutral outcome changed state\n", i);
		if (p.backoff_until_ms && p.backoff_until_ms > t + E9810_BACKOFF_MAX_MS)
			bad++, printf("model %u: backoff longer than 1 h\n", i);
		v = e9810_sleep_vetoes(&p, &in, t);
		if (!!(v & B(E9810_VETO_BACKOFF)) != (p.backoff_until_ms && t < p.backoff_until_ms))
			bad++, printf("model %u: backoff veto mismatch\n", i);
		if (!!(v & B(E9810_VETO_FAULT)) != !!faults)
			bad++, printf("model %u: fault veto mismatch\n", i);
		if (bad > 10)
			break;
	}
	CHECK(bad == 0, "random model: %u invariant violations", bad);
}

static void test_wake(void)
{
	unsigned int pend[4] = { 0 };

	CHECK(e9810_wake_mask_ok(0xffefffff, 0x00100000), "power key only");
	CHECK(!e9810_wake_mask_ok(0xffffffff, 0x00100000), "power key masked");
	CHECK(!e9810_wake_mask_ok(0xffffffff, 0), "nothing can wake");
	CHECK(e9810_wake_mask_ok(0xffef7ffd, 0x00100002), "power key + PMIC (+HOST_REQ)");
	CHECK(!e9810_wake_mask_ok(0xffef7fff, 0x00100002), "PMIC required but masked");
	CHECK(e9810_wake_mask_ok(0x0, 0x00100000), "boot value 0: everything wakes");

	pend[2] = 0x10;		/* gpa2 pin 4 */
	CHECK(e9810_eint_wake_bits(pend, 0xffefffff) == 0x00100000, "power key decode");
	CHECK(e9810_eint_wake_bits(pend, 0xffffffff) == 0, "masked pending ignored");
	pend[0] = 0x02;		/* gpa0 pin 1: PMIC */
	pend[1] = 0x80;		/* gpa1 pin 7: HOST_REQ */
	CHECK(e9810_eint_wake_bits(pend, 0xffef7ffd) == 0x00108002, "three sources");
	pend[3] = 0x1ff;	/* only 8 bits per bank */
	CHECK(e9810_eint_wake_bits(pend, 0) == 0xff108002, "bank 3, 8 bits only");
}

/*
 * wake31-a fix2 (sleep-1.md 23.7): the WAKEUP_STAT2 table from the DT. A bad
 * one is dropped (all 0: raw logging), never a probe failure.
 */
static int stat2_zero(const unsigned int t[32])
{
	int i;

	for (i = 0; i < 32; i++)
		if (t[i])
			return 0;
	return 1;
}

static void stat2_dirty(unsigned int t[32])
{
	int i;

	for (i = 0; i < 32; i++)
		t[i] = 0x5a;
}

static void test_stat2_table(const unsigned int k49_2[32])
{
	unsigned int out[32], in[33] = { 100, 98, 35, 422, 422, 108 };
	int i;

	stat2_dirty(out);
	CHECK(!e9810_wakeup_stat2_table(out, in, 6) &&
	      !memcmp(out, k49_2, sizeof(out)), "STAT2 table: 4.9's 6 cells kept, rest 0");
	stat2_dirty(out);
	CHECK(e9810_wakeup_stat2_table(out, in, -22) == -1 && stat2_zero(out),
	      "STAT2 table: missing (-EINVAL) -> raw");
	stat2_dirty(out);
	CHECK(e9810_wakeup_stat2_table(out, in, -61) == -1 && stat2_zero(out),
	      "STAT2 table: no value (-ENODATA) -> raw");
	stat2_dirty(out);
	CHECK(e9810_wakeup_stat2_table(out, in, -5) == -1 && stat2_zero(out),
	      "STAT2 table: read error -> raw");
	stat2_dirty(out);
	CHECK(e9810_wakeup_stat2_table(out, in, 0) == -1 && stat2_zero(out),
	      "STAT2 table: 0 cells -> raw");
	stat2_dirty(out);
	CHECK(e9810_wakeup_stat2_table(out, in, 33) == -1 && stat2_zero(out),
	      "STAT2 table: 33 cells -> raw, not a probe failure");
	for (i = 0; i < 32; i++)
		in[i] = E9810_GIC_SPI_MAX;
	stat2_dirty(out);
	CHECK(!e9810_wakeup_stat2_table(out, in, 32) && out[0] == 987 && out[31] == 987,
	      "STAT2 table: 32 cells of the last SPI kept");
	in[31] = E9810_GIC_SPI_MAX + 1;
	stat2_dirty(out);
	CHECK(e9810_wakeup_stat2_table(out, in, 32) == -1 && stat2_zero(out),
	      "STAT2 table: an SPI past the GIC -> raw");
	in[0] = 0;
	in[31] = 0;
	stat2_dirty(out);
	CHECK(!e9810_wakeup_stat2_table(out, in, 32) && !out[0] && out[1] == 987,
	      "STAT2 table: 0 is 'none'");
}

static void test_stat(int argc, char **argv)
{
	/* 4.9 exynos9810-crownlte_eur_open_26.dts wakeup_stat_irqno */
	static const unsigned int k49[32] = {
		0, 31, 32, 33, 34, 253, 254, 0, 0, 0, 0, 249, 0, 0, 466, 0,
		94, 95, 0, 68, 440, 441, 442, 75, 69, 74, 71, 0, 0, 70, 0, 0,
	};
	/* 4.9 extra_wakeup_stat_irqno wakeup_stat4 (WAKEUP_STAT2, 0x640) */
	static const unsigned int k49_2[32] = { 100, 98, 35, 422, 422, 108 };
	unsigned int dt[32] = { 0 }, dt2[32] = { 0 };
	int i;

	CHECK(argc == 40 && !strcmp(argv[33], "--"),
	      "the script passes the 32 + 6 DT values (got %d args)", argc - 1);
	for (i = 1; i < argc && i <= 32; i++)
		dt[i - 1] = (unsigned int)strtoul(argv[i], NULL, 0);
	for (i = 34; i < argc && i < 34 + 32; i++)
		dt2[i - 34] = (unsigned int)strtoul(argv[i], NULL, 0);
	CHECK(!memcmp(dt, k49, sizeof(dt)), "dtsi samsung,wakeup-stat-irqno == 4.9 wakeup_stat_irqno");
	CHECK(!memcmp(dt2, k49_2, sizeof(dt2)), "dtsi samsung,wakeup-stat2-irqno == 4.9 wakeup_stat4");
	CHECK(e9810_wakeup_stat2_spi(k49_2, 0) == 100, "STAT2 bit 0 is an SPI");
	CHECK(e9810_wakeup_stat2_spi(k49_2, 3) == 422, "STAT2 bit 3: BT UART SPI 422");
	CHECK(e9810_wakeup_stat2_spi(k49_2, 6) == -1, "STAT2 bit 6 has no SPI");
	CHECK(e9810_wakeup_stat2_spi(k49_2, 32) == -1, "STAT2 out of range");
	test_stat2_table(k49_2);
	CHECK(e9810_wakeup_stat_spi(k49, 0) == -1, "bit 0 is the EINT summary");
	CHECK(e9810_wakeup_stat_spi(k49, 1) == 31, "bit 1 AP RTC alarm SPI 31");
	CHECK(e9810_wakeup_stat_spi(k49, 14) == 466, "bit 14");
	CHECK(e9810_wakeup_stat_spi(k49, 7) == -1, "bit 7 has no SPI");
	CHECK(e9810_wakeup_stat_spi(k49, 32) == -1, "out of range");
}

static void test_display(void)
{
	/* GLOBAL_CONTROL values: SBoot scanout, 4.9 per-frame stop, instant off */
	static const unsigned int gc_scan[] = { 0x103, 0x113, 0x101, 0x110, 0x011 };
	static const unsigned int gc_off[] = { 0x102, 0x100, 0x000, 0x122 };
	/*
	 * drv: 2 powers its domain off (sleep-2), 1 stop opt-in (retention
	 * trial), 0 bound w/o opt-in or faulted, -ENODEV unbound
	 */
	static const int drv[] = { 2, 1, 0, -ENODEV };
	unsigned int i, j, k, t;

	for (i = 0; i < sizeof(gc_scan) / sizeof(gc_scan[0]); i++)
		CHECK(e9810_decon_scanning(gc_scan[i]), "gc %#x scans", gc_scan[i]);
	for (i = 0; i < sizeof(gc_off) / sizeof(gc_off[0]); i++)
		CHECK(!e9810_decon_scanning(gc_off[i]), "gc %#x stopped", gc_off[i]);

	for (j = 0; j < 4; j++) {
		for (t = 0; t < 2; t++) {
			for (k = 0; k < 2; k++) {
				/* domain off: always safe, whatever the driver */
				CHECK(e9810_display_arbiter_ok(0, k, drv[j], t) == 1,
				      "domain off safe (drv %d trial %u)", drv[j], t);
				CHECK(e9810_display_late_ok(0, k, t) == 1,
				      "late: domain off safe (trial %u)", t);
			}
			/* domain on, stopped: only the trial, or a driver that powers off */
			CHECK(e9810_display_arbiter_ok(1, 0, drv[j], t) ==
			      (drv[j] == 2 || t == 1),
			      "stopped: drv %d trial %u", drv[j], t);
			/* scanning: a driver that powers off, or a bound stop opt-in in the trial */
			CHECK(e9810_display_arbiter_ok(1, 1, drv[j], t) ==
			      (drv[j] == 2 || (drv[j] == 1 && t == 1)),
			      "scanning: drv %d trial %u", drv[j], t);
		}
	}
	/* daily DT (no trial): only a domain that is or will be off (sleep-2) */
	CHECK(!e9810_display_arbiter_ok(1, 1, 1, 0), "daily: stop opt-in alone vetoes");
	CHECK(!e9810_display_arbiter_ok(1, 0, 0, 0), "daily: stopped but powered vetoes");
	CHECK(e9810_display_arbiter_ok(1, 1, 2, 0), "daily: sleep-2 power control allows");
	CHECK(!e9810_display_arbiter_ok(1, 1, -ENODEV, 1), "unbound never (R1-S2)");
	/* late: the hardware alone decides */
	CHECK(!e9810_display_late_ok(1, 0, 0), "late daily: powered + stopped refuses");
	CHECK(!e9810_display_late_ok(1, 1, 0), "late daily: scanning refuses");
	CHECK(e9810_display_late_ok(1, 0, 1), "late trial: stopped");
	CHECK(!e9810_display_late_ok(1, 1, 1), "late trial: still scanning refuses");
	CHECK(!e9810_display_late_ok(1, e9810_decon_scanning(0x103), 1), "late: SBoot scanout refuses");
	CHECK(e9810_display_late_ok(1, e9810_decon_scanning(0x102), 1), "late trial: after decon_reg_stop");

	/* the veto wiring: dpu_ok feeds E9810_VETO_DPU */
	{
		struct e9810_policy p = { 0 };
		struct e9810_inputs in = ok_inputs();

		in.dpu_ok = e9810_display_arbiter_ok(1, 1, -ENODEV, 1);
		CHECK(e9810_sleep_vetoes(&p, &in, 0) == B(E9810_VETO_DPU),
		      "unbound DPU with scanout -> veto even in the trial");
		in.dpu_ok = e9810_display_arbiter_ok(0, 0, -ENODEV, 0);
		CHECK(e9810_sleep_vetoes(&p, &in, 0) == 0, "display off -> deep");
		in.dpu_ok = e9810_display_arbiter_ok(1, 1, 2, 0);
		CHECK(e9810_sleep_vetoes(&p, &in, 0) == 0, "sleep-2 power control -> deep");
	}
}

/*
 * int13 r1 (Sol R1-S1): host entry after the arbitration. The arbiter saw
 * no host and allowed deep; a USB-C poll before the freeze then requested
 * host mode for a self-powered device (G-OTG closed: no wakeup source).
 * The late recheck refuses the cycle; the next request is vetoed while the
 * host stays, and deep comes back after the unplug.
 */
static void test_otg_late(void)
{
	struct e9810_policy p = { 0 };
	struct e9810_inputs in = ok_inputs();
	unsigned long long t = 1000;

	CHECK(E9810_REF_OTG_HOST == E9810_REF_SYSCORE + 1, "refusal appended");
	CHECK(e9810_sleep_vetoes(&p, &in, t) == 0, "arbitration before the host entry: deep");
	/* the host entry, then .prepare (after the freeze) and syscore */
	CHECK(e9810_otg_late(1) == E9810_REF_OTG_HOST, "prepare: host entered after arbitration -> refused");
	CHECK(e9810_otg_late(0) == E9810_REF_NONE, "prepare: no host -> no late refusal");
	CHECK(e9810_otg_late(-ENODEV) == E9810_REF_NONE, "prepare: no USB-C part -> no late refusal");
	e9810_sleep_record(&p, E9810_OUT_REFUSED, 0, t);
	CHECK(p.refusals_in_row == 1 && !p.backoff_until_ms, "one late refusal, no backoff yet");
	in.otg_host = 1;
	CHECK(e9810_sleep_vetoes(&p, &in, t + 1) == B(E9810_VETO_OTG_HOST),
	      "next request while host: otg-host veto (s2idle)");
	e9810_sleep_record(&p, E9810_OUT_S2IDLE, 0, t + 1);
	in.otg_host = 0;
	CHECK(e9810_sleep_vetoes(&p, &in, t + 2) == 0, "after the unplug: deep again");
	/* a second late host entry starts the usual backoff (no special case) */
	e9810_sleep_record(&p, E9810_OUT_REFUSED, 0, t + 3);
	CHECK(p.backoff_ms == 60000, "two late refusals: the 60 s backoff");
}

/*
 * deep-b follow-up: the thaw lines bypass the log limit for every cycle with
 * a trial plan and every deep cycle that is not a clean sleep; only a clean
 * sleep (no refusal, back through cpu_resume, CAL exit and CPU0 reset ok)
 * without a plan is left to the limit.
 */
static void test_thaw_log(void)
{
	static const unsigned int plans[] = { 0, 1, 4 };
	unsigned int p, slept, cal_ok;
	int r;

	for (p = 0; p < 3; p++)
		for (r = E9810_REF_NONE; r < E9810_NR_REF; r++)
			for (slept = 0; slept < 2; slept++)
				for (cal_ok = 0; cal_ok < 2; cal_ok++) {
					int clean = !plans[p] && r == E9810_REF_NONE &&
						    slept && cal_ok;

					CHECK(e9810_thaw_log_always(plans[p], r, slept, cal_ok) == !clean,
					      "thaw log: plan %u refusal %d slept %u cal %u",
					      plans[p], r, slept, cal_ok);
				}
}

/*
 * deep-b fix2 (Sol R1-3): a CPU not back overrides every other outcome of a
 * deep cycle (never "slept"), is neutral for the backoff and its fault
 * vetoes deep for the rest of the boot.
 */
static void test_cycle_outcome(void)
{
	unsigned int slept, smc, miss;
	int r;

	for (r = E9810_REF_NONE; r < E9810_NR_REF; r++)
		for (slept = 0; slept < 2; slept++)
			for (smc = 0; smc < 2; smc++)
				for (miss = 0; miss < 3; miss++) {
					enum e9810_outcome want =
						miss ? E9810_OUT_THAW_FAULT :
						r != E9810_REF_NONE ? E9810_OUT_REFUSED :
						slept ? E9810_OUT_SLEPT :
						smc ? E9810_OUT_EARLY : E9810_OUT_ABORTED;
					unsigned int m = miss == 2 ? 0xfe : miss ? 0x20 : 0;

					CHECK(e9810_cycle_outcome(1, r, slept, smc, m) == want,
					      "outcome: refusal %d slept %u smc %u missing %#x",
					      r, slept, smc, m);
					CHECK(e9810_cycle_outcome(0, r, slept, smc, m) == E9810_OUT_S2IDLE,
					      "s2idle whatever the rest");
				}
	{
		struct e9810_policy p = { 0 };
		struct e9810_inputs in = ok_inputs();

		e9810_sleep_record(&p, E9810_OUT_REFUSED, 0, 1000);
		e9810_sleep_record(&p, E9810_OUT_THAW_FAULT, B(E9810_FAULT_THAW), 2000);
		CHECK(p.refusals_in_row == 1 && !p.backoff_until_ms,
		      "thaw fault: streak and backoff untouched");
		CHECK(e9810_sleep_vetoes(&p, &in, 3000) == B(E9810_VETO_FAULT),
		      "thaw fault: deep vetoed for the boot");
		e9810_sleep_record(&p, E9810_OUT_SLEPT, 0, 4000);
		CHECK(p.faults == B(E9810_FAULT_THAW), "the fault stays latched");
	}
}

/* deep-b fix2 (Sol R1-1): .enter skipped, from the suspend core's record */
static void test_enter_skipped(void)
{
	CHECK(e9810_enter_skipped(E9810_CORE_WAKEUP) == E9810_REF_NONE,
	      "a wakeup the core saw is neutral");
	CHECK(e9810_enter_skipped(E9810_CORE_TEST) == E9810_REF_NONE,
	      "pm_test core is neutral");
	CHECK(e9810_enter_skipped(E9810_CORE_SUSPENDING) == E9810_REF_SYSCORE,
	      "resumed from syscore_suspend()'s error path: a later failure");
	CHECK(e9810_enter_skipped(E9810_CORE_ENTER) == E9810_REF_SYSCORE,
	      "->enter() called but not seen: never neutral");
	CHECK(e9810_enter_skipped(7) == E9810_REF_SYSCORE, "unknown: refusal");
}

/* deep-b fix2 (Sol R1-2): CPU0's hand-off armed or not (CPU0 bit 0x10) */
static void test_cpu0_armed(void)
{
	unsigned int inform, en, ev;

	for (inform = 0; inform < 9; inform++)
		for (en = 0; en < 2; en++)
			for (ev = 0; ev < 2; ev++)
				CHECK(e9810_cpu0_armed(inform, 0xef | (en << 4),
						       0x0f | (ev << 4), 0x10) ==
				      (inform || en || ev),
				      "armed: INFORM %u en %u events %u", inform, en, ev);
	CHECK(!e9810_cpu0_armed(0, 0xef, 0xef, 0x10),
	      "other CPUs' bits do not arm CPU0");
}

/*
 * sleep-1.md 20: the GPIO pad restore before the CAL exit is good only
 * when every saved bank came back and read back; both enums appended.
 */
static struct e9810_pad_stat pads_full(void)
{
	struct e9810_pad_stat s = { };
	unsigned int i;

	for (i = 0; i < E9810_NR_PADS; i++)
		s.banks[i] = e9810_pad_banks(i);
	return s;
}

static void test_pads(void)
{
	struct e9810_pad_stat full = pads_full(), s, r;
	unsigned int i, sum = 0;

	CHECK(E9810_REF_PADS == E9810_REF_OTG_HOST + 1 &&
	      E9810_REF_RESTART == E9810_REF_PADS + 1 &&
	      E9810_NR_REF == E9810_REF_RESTART + 1,
	      "pads and restart refusals appended");
	CHECK(E9810_FAULT_PADS == E9810_FAULT_DISARM + 1 &&
	      E9810_NR_FAULT == E9810_FAULT_PADS + 1, "pads fault appended");

	/* fix2 item 2: the crownlte controllers and their banks */
	CHECK(E9810_NR_PADS == 4, "four controllers");
	CHECK(e9810_pad_banks(E9810_PADS_FSYS0) == 1 &&
	      e9810_pad_banks(E9810_PADS_FSYS1) == 2 &&
	      e9810_pad_banks(E9810_PADS_PERIC0) == 7 &&
	      e9810_pad_banks(E9810_PADS_PERIC1) == 7 &&
	      e9810_pad_banks(E9810_NR_PADS) == 0, "banks per controller");
	for (i = 0; i < E9810_NR_PADS; i++)
		sum += e9810_pad_banks(i);
	CHECK(sum == E9810_PAD_BANKS && sum == 17, "17 banks in all");
	CHECK(E9810_PAD_TRIES >= 2, "a retry at least");

	CHECK(e9810_pads_snapshot_ok(&full), "snapshot: complete");
	for (i = 0; i < E9810_NR_PADS; i++) {
		s = full;
		s.banks[i] = 0;
		CHECK(!e9810_pads_snapshot_ok(&s), "snapshot: controller %u not bound", i);
		s.banks[i] = e9810_pad_banks(i) - 1;
		CHECK(!e9810_pads_snapshot_ok(&s), "snapshot: controller %u a bank short", i);
		s.banks[i] = e9810_pad_banks(i) + 1;
		CHECK(!e9810_pads_snapshot_ok(&s), "snapshot: controller %u a bank more", i);
		s = full;
		s.clk_failed = 1U << i;
		CHECK(!e9810_pads_snapshot_ok(&s), "snapshot: controller %u clock", i);
	}
	/* the old test (any banks > 0) passed a snapshot of 3 controllers */
	s = full;
	s.banks[E9810_PADS_FSYS0] = 0;
	s.banks[E9810_PADS_PERIC0] = 8;
	CHECK(!e9810_pads_snapshot_ok(&s), "snapshot: 17 banks, wrong split");
	s = (struct e9810_pad_stat){ };
	CHECK(!e9810_pads_snapshot_ok(&s), "snapshot: nothing bound");
	s = full;
	s.retries = 2;
	s.mismatch = 0;
	CHECK(e9810_pads_snapshot_ok(&s), "snapshot: clock retries are fine");

	r = full;
	CHECK(e9810_pads_restore_ok(&full, 17, &r), "restore: complete");
	r.retries = 5;
	CHECK(e9810_pads_restore_ok(&full, 17, &r), "restore: retries that worked");
	r = full;
	r.mismatch = 1;
	CHECK(!e9810_pads_restore_ok(&full, 17, &r), "restore: a register wrong");
	for (i = 0; i < E9810_NR_PADS; i++) {
		r = full;
		r.banks[i] = 0;
		r.clk_failed = 1U << i;
		CHECK(!e9810_pads_restore_ok(&full, 17 - e9810_pad_banks(i), &r),
		      "restore: controller %u clock failed", i);
		CHECK(!e9810_pads_restore_ok(&full, 17, &r),
		      "restore: controller %u clock failed, count forged", i);
		r = full;
		r.banks[i]--;
		CHECK(!e9810_pads_restore_ok(&full, 16, &r),
		      "restore: controller %u a bank short", i);
	}
	r = full;
	r.banks[E9810_PADS_PERIC0]--;
	r.banks[E9810_PADS_PERIC1]++;
	CHECK(!e9810_pads_restore_ok(&full, 17, &r), "restore: 17 banks, wrong split");
	r = full;
	CHECK(!e9810_pads_restore_ok(&full, 16, &r), "restore: total short");
	CHECK(!e9810_pads_restore_ok(&full, -61, &r), "restore: no snapshot");
	CHECK(!e9810_pads_restore_ok(&full, -5, &r), "restore: an error");
	s = full;
	s.banks[E9810_PADS_FSYS1] = 1;
	r = s;
	CHECK(!e9810_pads_restore_ok(&s, 16, &r), "restore: of an incomplete snapshot");
	s = (struct e9810_pad_stat){ };
	r = s;
	CHECK(!e9810_pads_restore_ok(&s, 0, &r), "restore: nothing is never good");
}

/* wakeclr-a (sleep-1.md 24): the class of the wake status clear */
static void test_wake_clear_class(void)
{
	const unsigned int z[2] = { 0, 0 };
	const unsigned int r22[2] = { 0x80000000U, 0x8 };
	const unsigned int bit3[2] = { 0, 0x8 };
	const unsigned int bit0[2] = { 0x1, 0 };
	const unsigned int mix[2] = { 0x80000000U, 0 };

	CHECK(e9810_wake_clear_class(z, z, z, z) == E9810_WCLR_CLEAN, "clean");
	CHECK(e9810_wake_clear_class(r22, z, z, z) == E9810_WCLR_CLEARED,
	      "write 0 clears, stays clear: stale");
	CHECK(e9810_wake_clear_class(r22, r22, z, z) == E9810_WCLR_CLEARED,
	      "write back clears, stays clear: stale");
	CHECK(e9810_wake_clear_class(r22, z, z, bit3) == E9810_WCLR_BACK,
	      "STAT2 bit 3 set again after a clear: live");
	CHECK(e9810_wake_clear_class(r22, r22, z, r22) == E9810_WCLR_BACK,
	      "w1c clear, both back: live");
	CHECK(e9810_wake_clear_class(r22, r22, r22, r22) == E9810_WCLR_STUCK,
	      "nothing clears: stuck");
	CHECK(e9810_wake_clear_class(r22, r22, mix, r22) == E9810_WCLR_STUCK,
	      "word 0 stuck, word 1 back: stuck wins");
	CHECK(e9810_wake_clear_class(z, z, z, bit0) == E9810_WCLR_NEW,
	      "new EINT bit: new");
	CHECK(e9810_wake_clear_class(r22, z, z, bit0) == E9810_WCLR_NEW,
	      "stale cleared, a new bit 0: new");
	CHECK(e9810_wake_clear_class(mix, z, z, r22) == E9810_WCLR_BACK,
	      "bit 31 back and a new STAT2 bit: back wins over new");
	CHECK(e9810_wake_clear_class(bit3, z, z, bit3) == E9810_WCLR_BACK,
	      "word 1 only (word 0 unused): back");
	CHECK(e9810_wake_clear_class(bit0, bit0, bit0, z) == E9810_WCLR_CLEARED,
	      "self-cleared before the call: not stuck");
}

/* wakewin-a (sleep-1.md 25): which window points the line names */
static void test_win_show(void)
{
	struct e9810_win w = { .n = 0 };
	unsigned int i;

	CHECK(!e9810_win_show(&w, 0), "empty window: nothing");
	w.n = 1;
	CHECK(e9810_win_show(&w, 0) && !e9810_win_show(&w, 1), "one point: it");
	w.n = 5;
	CHECK(e9810_win_show(&w, 0) && !e9810_win_show(&w, 1) &&
	      !e9810_win_show(&w, 3) && e9810_win_show(&w, 4) &&
	      !e9810_win_show(&w, 5), "no change: first and last");
	w.st[2][1] = 0x8;
	w.st[3][1] = 0x8;
	w.st[4][1] = 0x8;
	CHECK(e9810_win_show(&w, 2) && !e9810_win_show(&w, 3),
	      "STAT2 change: named once");
	w.st[3][0] = 0x80000000U;
	CHECK(e9810_win_show(&w, 3) && e9810_win_show(&w, 4),
	      "STAT change, then back: both named");
	w.n = E9810_WIN_MAX + 3;
	for (i = 0; i < E9810_WIN_MAX; i++)
		w.st[i][0] = w.st[i][1] = 0;
	CHECK(e9810_win_show(&w, E9810_WIN_MAX - 1) &&
	      !e9810_win_show(&w, E9810_WIN_MAX) &&
	      !e9810_win_show(&w, E9810_WIN_MAX - 2),
	      "more points than kept: the last kept one");
	CHECK(E9810_WIN_MAX >= 1 + 7 + 1 + 1 + 1 + 8 + 1 + 1 + 1,
	      "room for 8 CPUs and 8 masks");
}

/* wakewin-a TRIAL ONLY (sleep-1.md 25): SPI 422's WAKEUP_STAT2 bits */
static void test_stat2_bits_of_spi(void)
{
	unsigned int t[32] = { 100, 98, 35, 422, 422, 108 };
	unsigned int none[32] = { 0 };

	CHECK(e9810_stat2_bits_of_spi(t, 422) == 0x18, "4.9 table: 422 is bits 3 and 4");
	CHECK(e9810_stat2_bits_of_spi(t, 35) == 0x4, "SPEEDY is bit 2");
	CHECK(e9810_stat2_bits_of_spi(t, 0) == 0, "SPI 0: the unused entries are not matched");
	CHECK(e9810_stat2_bits_of_spi(t, 999) == 0, "not in the table");
	CHECK(e9810_stat2_bits_of_spi(none, 422) == 0, "no table");
	t[31] = 422;
	CHECK(e9810_stat2_bits_of_spi(t, 422) == 0x80000018U, "bit 31 too");
}

int main(int argc, char **argv)
{
	test_usb();
	test_vetoes();
	test_backoff_directed();
	test_backoff_model();
	test_wake();
	test_stat(argc, argv);
	test_display();
	test_otg_late();
	test_thaw_log();
	test_cycle_outcome();
	test_enter_skipped();
	test_cpu0_armed();
	test_pads();
	test_wake_clear_class();
	test_win_show();
	test_stat2_bits_of_spi();
	printf("e9810-sleep-test: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
