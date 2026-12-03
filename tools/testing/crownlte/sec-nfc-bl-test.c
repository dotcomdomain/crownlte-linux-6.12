// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of drivers/misc/crownlte-sec-nfc-bl.h, the G-NFC-BL packet
 * filter of crownlte-sec-nfc.c (Documentation/crownlte/hardware-5.md
 * section 12). The header is compiled as is.
 *
 * Invariants:
 *  F1 a write is forwarded in a session only if it is exactly the HAL's
 *     command 1: 11 bytes, byte 0 0x00 or 0x80, command 1, length 7 0,
 *     seven zero parameter bytes; checked exhaustively over bytes 0-2
 *     (three values of byte 3), every non-zero value of every parameter
 *     byte, every length 0..600 and random packets against an
 *     independent oracle;
 *  F2 at most one command 1 is delivered per session (a failed transfer
 *     may be repeated, three transfers at most);
 *  F3 a refusal ends the session and latches: every later write is
 *     refused until a mode request, also the HAL's retries and the rest of
 *     a split packet;
 *  F4 a packet is never read when its length is not 11 (NULL passed);
 *  F5 outside a session and without a latch nothing is filtered (normal
 *     mode, or G-NFC-FW open);
 *  F6 the HAL's streams: equal versions pass, an update (and the forced
 *     update of nfc.fw.downloadmode_force) is refused at command 2;
 *  F7 (R3-S2) past the session deadline nothing is forwarded, whatever the
 *     packet, and the refusal latches; outside a session the deadline has
 *     no effect; (R4) a command 1 judged in time whose deadline passes
 *     before the transfer (the recheck under the locks) ends the same way:
 *     refused, latched, not counted as sent.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "crownlte-sec-nfc-bl.h"

static unsigned long checks, fails;

#define CHECK(c, ...) do {						\
	checks++;							\
	if (!(c)) {							\
		fails++;						\
		if (fails < 20) {					\
			printf("FAIL %s:%d: ", __FILE__, __LINE__);	\
			printf(__VA_ARGS__);				\
			printf("\n");					\
		}							\
	}								\
} while (0)

/* the HAL's __send_to_bootloader(): header and parameter in one buffer */
static size_t pkt(u8 *b, int type, int toggle, int cmd, const u8 *param, size_t len)
{
	b[0] = (u8)(type | (toggle ? 0x80 : 0));
	b[1] = (u8)cmd;
	b[2] = (u8)(len & 0xff);
	b[3] = (u8)(len >> 8);
	if (len)
		memcpy(b + 4, param, len);
	return len + 4;
}

/* independent oracle of F1 */
static bool oracle(const u8 *p, size_t n)
{
	static const u8 a[11] = { 0x00, 0x01, 0x07, 0x00 };
	static const u8 b[11] = { 0x80, 0x01, 0x07, 0x00 };

	return n == 11 && (!memcmp(p, a, 11) || !memcmp(p, b, 11));
}

static enum sec_nfc_bl_verdict w(struct sec_nfc_bl *s, const u8 *p, size_t n)
{
	/* F4: the filter never reads a packet whose length is not 11 */
	return sec_nfc_bl_write(s, n == SEC_NFC_BL_INFO_LEN ? p : NULL, n, false);
}

/* the same write, judged after the session deadline */
static enum sec_nfc_bl_verdict wx(struct sec_nfc_bl *s, const u8 *p, size_t n)
{
	return sec_nfc_bl_write(s, n == SEC_NFC_BL_INFO_LEN ? p : NULL, n, true);
}

static void grammar(void)
{
	static const u8 b3s[] = { 0x00, 0x01, 0xff };
	u8 p[600];
	unsigned int b0, b1, b2, i, k, v;
	size_t n;

	memset(p, 0, sizeof(p));
	for (b0 = 0; b0 < 256; b0++)
		for (b1 = 0; b1 < 256; b1++)
			for (b2 = 0; b2 < 256; b2++)
				for (k = 0; k < sizeof(b3s); k++) {
					bool want;

					p[0] = b0, p[1] = b1, p[2] = b2, p[3] = b3s[k];
					want = (b0 == 0x00 || b0 == 0x80) && b1 == 1 &&
					       b2 == 7 && b3s[k] == 0;
					v = sec_nfc_bl_shape(p, 11);
					checks++;
					if ((v == SEC_NFC_BL_FORWARD) != want) {
						fails++;
						if (fails < 20)
							printf("FAIL grammar %02x %02x %02x %02x -> %u\n",
							       b0, b1, b2, b3s[k], v);
					}
				}
	/* toggle-bit variants named */
	memset(p, 0, 11);
	p[1] = 1, p[2] = 7;
	for (b0 = 0; b0 < 256; b0++) {
		p[0] = b0;
		v = sec_nfc_bl_shape(p, 11);
		if (b0 == 0x00 || b0 == 0x80)
			CHECK(v == SEC_NFC_BL_FORWARD, "cmd1 byte0 %02x refused", b0);
		else
			CHECK(v == SEC_NFC_BL_REFUSE_TYPE, "byte0 %02x -> %u", b0, v);
	}
	/* every non-zero value of every parameter byte */
	for (i = 4; i < 11; i++)
		for (k = 1; k < 256; k++) {
			memset(p, 0, 11);
			p[0] = (i & 1) ? 0x80 : 0, p[1] = 1, p[2] = 7, p[i] = (u8)k;
			CHECK(sec_nfc_bl_shape(p, 11) == SEC_NFC_BL_REFUSE_PARAM,
			      "param byte %u = %02x", i, k);
		}
	/* every length but 11, with a valid command 1 in front: never read */
	memset(p, 0, sizeof(p));
	p[1] = 1, p[2] = 7;
	for (n = 0; n <= 600; n++) {
		if (n == 11)
			continue;
		CHECK(sec_nfc_bl_shape(NULL, n) == SEC_NFC_BL_REFUSE_LENGTH, "length %zu", n);
	}
	/* random packets against the oracle */
	srand(5);
	for (i = 0; i < 2000000; i++) {
		n = (i & 1) ? 11 : (size_t)(rand() % 300);
		for (k = 0; k < n; k++)
			p[k] = (rand() & 3) ? 0 : (u8)rand();
		if (n == 11 && (rand() & 1))	/* bias towards near misses */
			p[0] &= 0x80, p[1] = 1, p[2] = 7, p[3] = 0;
		v = sec_nfc_bl_shape(n == 11 ? p : NULL, n);
		CHECK((v == SEC_NFC_BL_FORWARD) == oracle(p, n), "random len %zu", n);
	}
}

static void sessions(void)
{
	static const u8 zero7[7], cmd2p[4] = { 0x2c, 0x00, 0x80, 0x00 };
	static const u8 ff7[7] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	u8 data[256], b[300];
	struct sec_nfc_bl s;
	size_t n;
	int t, i;

	memset(data, 0xa5, sizeof(data));

	/* F5: not filtering outside a session */
	memset(&s, 0, sizeof(s));
	CHECK(!sec_nfc_bl_filtering(&s), "idle filtering");
	n = pkt(b, 0, 0, 2, cmd2p, 4);
	CHECK(sec_nfc_bl_write(&s, b, n, false) == SEC_NFC_BL_FORWARD, "idle forwards");
	CHECK(sec_nfc_bl_write(&s, b, n, true) == SEC_NFC_BL_FORWARD && !s.latched,
	      "F7: the deadline does not apply outside a session");

	/* F6 equal versions: one command 1 per session, either toggle */
	for (t = 0; t < 2; t++) {
		sec_nfc_bl_start(&s);
		CHECK(sec_nfc_bl_filtering(&s), "session filtering");
		n = pkt(b, 0, t, 1, zero7, 7);
		CHECK(n == 11, "cmd1 size");
		CHECK(w(&s, b, n) == SEC_NFC_BL_FORWARD, "cmd1 toggle %d", t);
		sec_nfc_bl_sent(&s, true);
		CHECK(s.active && !s.latched, "session continues after cmd1");
		sec_nfc_bl_end(&s);	/* SET_MODE normal */
		CHECK(!sec_nfc_bl_filtering(&s), "ended");
	}

	/* F2: a second command 1 */
	sec_nfc_bl_start(&s);
	n = pkt(b, 0, 0, 1, zero7, 7);
	CHECK(w(&s, b, n) == SEC_NFC_BL_FORWARD, "first cmd1");
	sec_nfc_bl_sent(&s, true);
	n = pkt(b, 0, 1, 1, zero7, 7);
	CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_AGAIN, "second cmd1");
	CHECK(!s.active && s.latched, "refusal latches");
	CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_LATCHED, "latched");

	/* F2: failed transfers: three at most */
	sec_nfc_bl_start(&s);
	n = pkt(b, 0, 0, 1, zero7, 7);
	for (i = 0; i < 3; i++) {
		CHECK(w(&s, b, n) == SEC_NFC_BL_FORWARD, "cmd1 try %d", i);
		sec_nfc_bl_sent(&s, false);
	}
	CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_AGAIN, "fourth transfer");
	sec_nfc_bl_start(&s);
	CHECK(w(&s, b, n) == SEC_NFC_BL_FORWARD, "try 1");
	sec_nfc_bl_sent(&s, false);
	CHECK(w(&s, b, n) == SEC_NFC_BL_FORWARD, "try 2");
	sec_nfc_bl_sent(&s, true);
	CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_AGAIN, "after a complete transfer");

	/* F6 update: command 1, normal mode, bootloader again, command 2 refused */
	sec_nfc_bl_mode_request(&s);
	sec_nfc_bl_start(&s);
	n = pkt(b, 0, 0, 1, zero7, 7);
	CHECK(w(&s, b, n) == SEC_NFC_BL_FORWARD, "update: cmd1");
	sec_nfc_bl_sent(&s, true);
	sec_nfc_bl_mode_request(&s);
	sec_nfc_bl_end(&s);			/* SET_MODE 1, versions differ */
	sec_nfc_bl_mode_request(&s);
	sec_nfc_bl_start(&s);			/* SET_MODE 2 (0x13d8c) */
	n = pkt(b, 0, 1, 2, cmd2p, 4);
	CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_LENGTH, "update: cmd2 refused");
	for (i = 0; i < 3; i++)		/* the HAL's write retries */
		CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_LATCHED, "cmd2 retry %d", i);
	n = pkt(b, 1, 0, 0, data, 256);	/* hash / signature / sector data */
	CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_LATCHED, "data after refusal");
	n = pkt(b, 0, 0, 1, zero7, 7);
	CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_LATCHED, "cmd1 after refusal");
	sec_nfc_bl_mode_request(&s);		/* SET_MODE 0 */
	CHECK(!sec_nfc_bl_filtering(&s), "mode request clears the latch");

	/* F6 nfc.fw.downloadmode_force: the first bootloader packet is command 2 */
	sec_nfc_bl_start(&s);
	n = pkt(b, 0, 0, 2, cmd2p, 4);
	CHECK(w(&s, b, n) != SEC_NFC_BL_FORWARD && s.latched, "forced update cmd2");

	/* commands 4 and 5, every type, every toggle: refused even at length 11 */
	for (t = 0; t < 2; t++) {
		static const int cmds[] = { 0, 2, 3, 4, 5, 6, 0x7f, 0x81, 0xff };

		for (i = 0; i < (int)(sizeof(cmds) / sizeof(cmds[0])); i++) {
			sec_nfc_bl_start(&s);
			n = pkt(b, 0, t, cmds[i], zero7, 7);
			CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_CMD, "cmd %d toggle %d", cmds[i], t);
			sec_nfc_bl_start(&s);
			n = pkt(b, 0, t, cmds[i], data, 256);
			CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_LENGTH, "cmd %d 256 toggle %d", cmds[i], t);
		}
		/* a data packet shaped like command 1 */
		sec_nfc_bl_start(&s);
		n = pkt(b, 1, t, 1, zero7, 7);
		CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_TYPE, "data cmd1 shape toggle %d", t);
		sec_nfc_bl_start(&s);
		n = pkt(b, 0, t, 1, ff7, 7);
		CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_PARAM, "cmd1 non-zero param toggle %d", t);
		/* length field 7 + 256, 0, 8, 6 at count 11 */
		sec_nfc_bl_start(&s);
		n = pkt(b, 0, t, 1, zero7, 7);
		b[3] = 1;
		CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_PLEN, "plen 0x107");
		for (i = 0; i < 256; i++) {
			if (i == 7)
				continue;
			sec_nfc_bl_start(&s);
			n = pkt(b, 0, t, 1, zero7, 7);
			b[2] = (u8)i;
			CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_PLEN, "plen %d", i);
		}
	}

	/* F3 split and fragmented command 1: every split point, both orders */
	for (i = 1; i < 11; i++) {
		u8 whole[11];

		pkt(whole, 0, 0, 1, zero7, 7);
		sec_nfc_bl_start(&s);
		CHECK(w(&s, whole, (size_t)i) == SEC_NFC_BL_REFUSE_LENGTH, "first fragment %d", i);
		CHECK(w(&s, whole + i, (size_t)(11 - i)) == SEC_NFC_BL_REFUSE_LATCHED,
		      "second fragment %d", i);
		/* 11 bytes of which only the tail is the packet: a shifted copy */
		memset(b, 0, sizeof(b));
		memcpy(b + i, whole, 11 - i);
		sec_nfc_bl_start(&s);
		CHECK(w(&s, b, 11) != SEC_NFC_BL_FORWARD || i == 0, "shifted %d", i);
	}
	/* command 1 plus trailing bytes (two packets in one write) */
	sec_nfc_bl_start(&s);
	n = pkt(b, 0, 0, 1, zero7, 7);
	n += pkt(b + n, 0, 1, 2, cmd2p, 4);
	CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_LENGTH, "cmd1+cmd2 in one write");
	/* an oversized or unreadable write is passed as length 0 */
	sec_nfc_bl_start(&s);
	CHECK(w(&s, NULL, 0) == SEC_NFC_BL_REFUSE_LENGTH && s.latched, "length 0");

	/* timeout: latched, cleared by a mode request; a new session resets */
	sec_nfc_bl_start(&s);
	sec_nfc_bl_expire(&s);
	n = pkt(b, 0, 0, 1, zero7, 7);
	CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_LATCHED, "after timeout");
	sec_nfc_bl_mode_request(&s);
	sec_nfc_bl_start(&s);
	CHECK(w(&s, b, n) == SEC_NFC_BL_FORWARD, "new session after timeout");

	/* F7: the deadline (R3-S2) */
	sec_nfc_bl_start(&s);
	n = pkt(b, 0, 0, 1, zero7, 7);
	CHECK(wx(&s, b, n) == SEC_NFC_BL_REFUSE_EXPIRED && !s.active && s.latched,
	      "cmd1 after the deadline");
	CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_LATCHED, "latched after expiry");
	CHECK(wx(&s, b, n) == SEC_NFC_BL_REFUSE_LATCHED, "latched and expired");
	sec_nfc_bl_mode_request(&s);
	CHECK(!sec_nfc_bl_filtering(&s), "mode request clears the expiry latch");
	sec_nfc_bl_start(&s);
	CHECK(w(&s, b, n) == SEC_NFC_BL_FORWARD, "new session after expiry");
	sec_nfc_bl_sent(&s, false);
	CHECK(wx(&s, b, n) == SEC_NFC_BL_REFUSE_EXPIRED, "repeat after a failed send, expired");
	sec_nfc_bl_start(&s);
	CHECK(w(&s, b, n) == SEC_NFC_BL_FORWARD, "cmd1 in time");
	sec_nfc_bl_sent(&s, true);
	CHECK(wx(&s, b, n) == SEC_NFC_BL_REFUSE_EXPIRED, "second cmd1 expired");
	sec_nfc_bl_start(&s);
	n = pkt(b, 0, 1, 2, cmd2p, 4);
	CHECK(wx(&s, b, n) == SEC_NFC_BL_REFUSE_EXPIRED, "cmd2 expired");
	sec_nfc_bl_start(&s);
	CHECK(wx(&s, NULL, 0) == SEC_NFC_BL_REFUSE_EXPIRED, "unreadable expired");
	srand(7);
	for (i = 0; i < 200000; i++) {
		size_t k;

		n = (i & 1) ? 11 : (size_t)(rand() % 300);
		for (k = 0; k < n; k++)
			b[k] = (u8)rand();
		if (i & 2)
			pkt(b, 0, i & 4, 1, zero7, 7), n = 11;
		sec_nfc_bl_start(&s);
		if (i & 8)
			sec_nfc_bl_sent(&s, false);
		CHECK(wx(&s, b, n) == SEC_NFC_BL_REFUSE_EXPIRED && s.latched,
		      "random expired %d", i);
	}

	/* F7 (R4): the deadline passes between the judgement and the transfer */
	for (t = 0; t < 2; t++) {
		sec_nfc_bl_mode_request(&s);
		sec_nfc_bl_start(&s);
		if (t)
			sec_nfc_bl_sent(&s, false);	/* a repeat after a failed send */
		n = pkt(b, 0, t, 1, zero7, 7);
		CHECK(w(&s, b, n) == SEC_NFC_BL_FORWARD, "R4 judged in time %d", t);
		CHECK(sec_nfc_bl_send_expired(&s) == SEC_NFC_BL_REFUSE_EXPIRED &&
		      !s.active && s.latched, "R4 late at the transfer %d", t);
		CHECK(!s.info_done && s.info_tries == (unsigned int)t, "R4 late send not counted %d", t);
		CHECK(w(&s, b, n) == SEC_NFC_BL_REFUSE_LATCHED, "R4 retry latched %d", t);
		CHECK(wx(&s, b, n) == SEC_NFC_BL_REFUSE_LATCHED, "R4 retry latched, expired %d", t);
		sec_nfc_bl_mode_request(&s);
		CHECK(!sec_nfc_bl_filtering(&s), "R4 mode request clears %d", t);
		sec_nfc_bl_start(&s);
		CHECK(w(&s, b, n) == SEC_NFC_BL_FORWARD, "R4 new session %d", t);
	}

	/* every verdict has a reason text */
	for (i = SEC_NFC_BL_FORWARD; i <= SEC_NFC_BL_REFUSE_EXPIRED; i++)
		CHECK(strcmp(sec_nfc_bl_why((enum sec_nfc_bl_verdict)i), "?"), "why %d", i);
}

int main(void)
{
	grammar();
	sessions();
	printf("sec-nfc-bl-test: %lu checks, %lu failures\n", checks, fails);
	return fails ? 1 : 0;
}
