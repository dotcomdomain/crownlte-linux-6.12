// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of drivers/misc/crownlte-sec-nfc-seq.h (crownlte hw7,
 * Documentation/crownlte/hardware-7.md section 4): the S3NRN82 normal-mode
 * timeline rules of 4.9 + the vendor HAL and the CORE_INIT_RSP version.
 *
 *  A  the 4.9 + HAL timeline (set_mode(1), device_wakeup 20 ms, CORE_RESET,
 *     CORE_INIT, device_sleep, set_mode(0)) and the hw7 self-test with its
 *     failure exits are accepted;
 *  R  the hw5 self-test (NCI with FIRM low: the -ENXIO of the trial) and
 *     every rule broken one at a time are rejected with the right reason
 *     and event;
 *  T  every timing around the 10/20/20 ms limits (exhaustive 0..60 ms);
 *  V  the firmware version from CORE_INIT_RSP (4.9: ... 45 00 51 02), the
 *     exact match and the HAL's comparison (middle byte masked, r1).
 *     The phone's CORE_INIT_RSP (hw7 trial, = 4.9) is checked byte for byte.
 */
#include <stdio.h>
#include <string.h>
#include "crownlte-sec-nfc-seq.h"

static int checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; if (fails < 30) { \
	printf("FAIL: " __VA_ARGS__); printf("\n"); } } } while (0)

enum { VON = SEC_NFC_SEQ_VEN_ON, VOFF = SEC_NFC_SEQ_VEN_OFF, FH = SEC_NFC_SEQ_FIRM_HIGH,
       FL = SEC_NFC_SEQ_FIRM_LOW, NCI = SEC_NFC_SEQ_NCI };

static int run(const struct sec_nfc_seq_ev *e, int n, int *at)
{
	return sec_nfc_seq_check(e, n, at);
}

#define N(a) ((int)(sizeof(a) / sizeof((a)[0])))

static void test_accept(void)
{
	/* 4.9 set_mode(1) + HAL wakeup + 2 NCI + sleep + set_mode(0) */
	static const struct sec_nfc_seq_ev hal[] = {
		{ VOFF, 0 }, { FL, 1 }, { VON, 21 }, { FH, 31 }, { NCI, 51 }, { NCI, 60 },
		{ FL, 70 }, { VOFF, 71 }, { FL, 72 },
	};
	/* hw7 self-test, CORE_RESET failed: sleep then off */
	static const struct sec_nfc_seq_ev fail1[] = {
		{ VOFF, 0 }, { FL, 2 }, { VON, 25 }, { FH, 38 }, { NCI, 60 }, { FL, 561 },
		{ VOFF, 563 }, { FL, 565 },
	};
	/* power on failed after VEN off: off again */
	static const struct sec_nfc_seq_ev fail0[] = { { VOFF, 0 }, { VOFF, 3 }, { FL, 4 } };
	/* the probe's set_mode(OFF) after an unknown state, nothing else */
	static const struct sec_nfc_seq_ev off[] = { { VOFF, 0 }, { FL, 0 } };
	int at;

	CHECK(run(hal, N(hal), &at) == SEC_NFC_SEQ_OK, "A: 4.9 + HAL rejected (%d)", at);
	CHECK(run(fail1, N(fail1), &at) == SEC_NFC_SEQ_OK, "A: failure exit rejected (%d)", at);
	CHECK(run(fail0, N(fail0), &at) == SEC_NFC_SEQ_OK, "A: power-on failure rejected");
	CHECK(run(off, N(off), &at) == SEC_NFC_SEQ_OK, "A: off rejected");
}

static void test_reject(void)
{
	/* the hw5 self-test: CORE_RESET right after the VEN rise, FIRM low */
	static const struct sec_nfc_seq_ev hw5[] = {
		{ VOFF, 0 }, { FL, 1 }, { VON, 21 }, { NCI, 31 }, { VOFF, 35 }, { FL, 36 },
	};
	static const struct sec_nfc_seq_ev rise_firm[] = {
		{ VOFF, 0 }, { FL, 1 }, { FH, 2 }, { VON, 22 }, { VOFF, 30 }, { FL, 31 },
	};
	static const struct sec_nfc_seq_ev rise_short[] = {
		{ VOFF, 0 }, { FL, 1 }, { VON, 19 }, { VOFF, 30 }, { FL, 31 },
	};
	static const struct sec_nfc_seq_ev wake_early[] = {
		{ VOFF, 0 }, { FL, 1 }, { VON, 21 }, { FH, 30 }, { FL, 60 }, { VOFF, 61 },
	};
	static const struct sec_nfc_seq_ev nci_early[] = {
		{ VOFF, 0 }, { FL, 1 }, { VON, 21 }, { FH, 31 }, { NCI, 50 }, { FL, 70 }, { VOFF, 71 },
	};
	static const struct sec_nfc_seq_ev nci_off[] = {
		{ VOFF, 0 }, { FL, 1 }, { FH, 5 }, { NCI, 40 }, { FL, 50 },
	};
	static const struct sec_nfc_seq_ev end_firm[] = {
		{ VOFF, 0 }, { FL, 1 }, { VON, 21 }, { FH, 31 }, { NCI, 51 }, { VOFF, 70 },
	};
	static const struct sec_nfc_seq_ev end_ven[] = {
		{ VOFF, 0 }, { FL, 1 }, { VON, 21 }, { FH, 31 }, { NCI, 51 }, { FL, 70 },
	};
	static const struct sec_nfc_seq_ev start[] = { { FL, 0 }, { VOFF, 1 } };
	static const struct sec_nfc_seq_ev back[] = { { VOFF, 5 }, { FL, 4 } };
	/* asleep again after a sleep: a second NCI without a new wake */
	static const struct sec_nfc_seq_ev resleep[] = {
		{ VOFF, 0 }, { FL, 1 }, { VON, 21 }, { FH, 31 }, { NCI, 51 }, { FL, 60 },
		{ NCI, 2000 }, { VOFF, 2001 },
	};
	struct sec_nfc_seq_ev many[SEC_NFC_SEQ_MAX + 1];
	int at, i;

	CHECK(run(hw5, N(hw5), &at) == SEC_NFC_SEQ_E_NCI_ASLEEP && at == 3,
	      "R: the hw5 self-test (NCI asleep) not rejected at 3 (%d)", at);
	CHECK(run(rise_firm, N(rise_firm), &at) == SEC_NFC_SEQ_E_RISE_FIRM && at == 3, "R: rise with FIRM high");
	CHECK(run(rise_short, N(rise_short), &at) == SEC_NFC_SEQ_E_RISE_SHORT && at == 2, "R: short off");
	CHECK(run(wake_early, N(wake_early), &at) == SEC_NFC_SEQ_E_WAKE_EARLY && at == 3, "R: early wake");
	CHECK(run(nci_early, N(nci_early), &at) == SEC_NFC_SEQ_E_NCI_EARLY && at == 4, "R: early NCI");
	CHECK(run(nci_off, N(nci_off), &at) == SEC_NFC_SEQ_E_NCI_OFF && at == 3, "R: NCI with VEN off");
	CHECK(run(end_firm, N(end_firm), &at) == SEC_NFC_SEQ_E_END && at == N(end_firm), "R: FIRM left high");
	CHECK(run(end_ven, N(end_ven), &at) == SEC_NFC_SEQ_E_END, "R: VEN left on");
	CHECK(run(start, N(start), &at) == SEC_NFC_SEQ_E_START, "R: start");
	CHECK(run(back, N(back), &at) == SEC_NFC_SEQ_E_ORDER, "R: time backwards");
	CHECK(run(resleep, N(resleep), &at) == SEC_NFC_SEQ_E_NCI_ASLEEP && at == 6, "R: NCI after the sleep");
	for (i = 0; i <= SEC_NFC_SEQ_MAX; i++) {
		many[i].op = i ? FL : VOFF;
		many[i].ms = (unsigned int)i;
	}
	CHECK(run(many, SEC_NFC_SEQ_MAX + 1, &at) == SEC_NFC_SEQ_E_ORDER, "R: too many events");
	CHECK(run(many, 0, &at) == SEC_NFC_SEQ_E_ORDER, "R: empty");
	for (i = 0; i <= SEC_NFC_SEQ_E_ORDER; i++)
		CHECK(strcmp(sec_nfc_seq_why(i), "?"), "why %d", i);
}

/* every timing 0..60 ms around the three limits */
static void test_timing(void)
{
	int off, boot, wake, at, r;

	for (off = 0; off <= 60; off++)
		for (boot = 0; boot <= 30; boot++)
			for (wake = 0; wake <= 40; wake++) {
				struct sec_nfc_seq_ev e[] = {
					{ VOFF, 0 }, { FL, 0 },
					{ VON, (unsigned int)off },
					{ FH, (unsigned int)(off + boot) },
					{ NCI, (unsigned int)(off + boot + wake) },
					{ FL, (unsigned int)(off + boot + wake + 1) },
					{ VOFF, (unsigned int)(off + boot + wake + 2) },
				};
				int want = off < 20 ? SEC_NFC_SEQ_E_RISE_SHORT :
					   boot < 10 ? SEC_NFC_SEQ_E_WAKE_EARLY :
					   wake < 20 ? SEC_NFC_SEQ_E_NCI_EARLY : SEC_NFC_SEQ_OK;

				r = run(e, N(e), &at);
				CHECK(r == want, "T: off %d boot %d wake %d -> %d, want %d", off, boot, wake, r, want);
			}
}

static void test_version(void)
{
	/* NCI 1.0 CORE_INIT_RSP: status, features 4, 1 RF interface, ..., mfr id, mfr info 4 */
	static const unsigned char rsp[] = {
		0x40, 0x01, 0x14, 0x00, 0x01, 0x1e, 0x03, 0x00, 0x01, 0x01, 0x02, 0x00, 0x00,
		0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x45, 0x00, 0x51, 0x02,
	};
	unsigned char bad[sizeof(rsp)];
	unsigned char v[3] = { 0 };

	CHECK(!sec_nfc_init_fw_version(rsp, sizeof(rsp), v) && !memcmp(v, sec_nfc_image_version, 3),
	      "V: 45 00 51 not read (%02x %02x %02x)", v[0], v[1], v[2]);
	memcpy(bad, rsp, sizeof(bad));
	bad[3] = 0x01;
	CHECK(sec_nfc_init_fw_version(bad, sizeof(bad), v), "V: failed status accepted");
	memcpy(bad, rsp, sizeof(bad));
	bad[2] = 0x13;
	CHECK(sec_nfc_init_fw_version(bad, sizeof(bad), v), "V: wrong length accepted");
	memcpy(bad, rsp, sizeof(bad));
	bad[1] = 0x00;
	CHECK(sec_nfc_init_fw_version(bad, sizeof(bad), v), "V: CORE_RESET_RSP accepted");
	CHECK(sec_nfc_init_fw_version(rsp, 7, v), "V: too short accepted");
	CHECK(sec_nfc_init_fw_version(rsp, 0, v), "V: empty accepted");
}

/* r1 (Sol R1-S1): the exact match and the HAL's middle-byte-masked comparison */
static void test_compare(void)
{
	/* the hw7 trial's CORE_INIT_RSP, byte-identical to 4.9 */
	static const unsigned char phone[] = {
		0x40, 0x01, 0x14, 0x00, 0x02, 0x0e, 0x02, 0x00, 0x03, 0x01, 0x02, 0x03, 0x02,
		0x2e, 0x04, 0xff, 0x10, 0x00, 0x0e, 0x45, 0x00, 0x51, 0x02,
	};
	static const struct { unsigned char c[3]; int exact, hal; } t[] = {
		{ { 0x45, 0x00, 0x51 }, 1, 1 },	/* equal */
		{ { 0x45, 0x01, 0x51 }, 0, 1 },	/* middle byte only: the HAL does not update */
		{ { 0x45, 0xff, 0x51 }, 0, 1 },
		{ { 0x46, 0x00, 0x51 }, 0, 0 },	/* byte 0 */
		{ { 0x44, 0x00, 0x51 }, 0, 0 },
		{ { 0x45, 0x00, 0x52 }, 0, 0 },	/* byte 2 */
		{ { 0x45, 0x00, 0x50 }, 0, 0 },
		{ { 0x45, 0x01, 0x52 }, 0, 0 },	/* middle and byte 2 */
		{ { 0x00, 0x00, 0x00 }, 0, 0 },
	};
	unsigned char v[3];
	unsigned int i, a, b, c;

	CHECK(!sec_nfc_init_fw_version(phone, sizeof(phone), v) &&
	      sec_nfc_fw_exact(v, sec_nfc_image_version) &&
	      sec_nfc_fw_hal_equal(v, sec_nfc_image_version), "C: the phone's CORE_INIT_RSP");
	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		CHECK(sec_nfc_fw_exact(t[i].c, sec_nfc_image_version) == t[i].exact,
		      "C: exact %02x.%02x.%02x", t[i].c[0], t[i].c[1], t[i].c[2]);
		CHECK(sec_nfc_fw_hal_equal(t[i].c, sec_nfc_image_version) == t[i].hal,
		      "C: HAL %02x.%02x.%02x", t[i].c[0], t[i].c[1], t[i].c[2]);
	}
	/* every version against the image: exact implies HAL-equal; HAL-equal iff bytes 0, 2 */
	for (a = 0; a < 256; a++)
		for (b = 0; b < 256; b += 15)
			for (c = 0; c < 256; c++) {
				unsigned char x[3] = { (unsigned char)a, (unsigned char)b, (unsigned char)c };
				int ex = sec_nfc_fw_exact(x, sec_nfc_image_version);
				int ha = sec_nfc_fw_hal_equal(x, sec_nfc_image_version);

				CHECK(!ex || ha, "C: exact but not HAL-equal");
				CHECK(ha == (a == 0x45 && c == 0x51), "C: HAL rule %02x.%02x.%02x", a, b, c);
				CHECK(ex == (a == 0x45 && b == 0x00 && c == 0x51), "C: exact rule");
			}
}

int main(void)
{
	test_accept();
	test_reject();
	test_timing();
	test_version();
	test_compare();
	printf("sec-nfc-seq-test: %d checks, %d failures\n", checks, fails);
	return fails != 0;
}
