// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of the crownlte sleep-2 4.9 brightness port (panel49/): the
 * copied 4.9 dimming.c + panel_brt49.c against what the 4.9 kernel itself
 * printed for this panel (panel-brt-oracle.h, from the last_kmsg captures)
 * and against the 44700 sequence verified byte by byte in
 * Documentation/crownlte/panel-brightness.md.
 */
#include <stdio.h>
#include <string.h>
#include "panel_brt49.h"
#include "panel-brt-oracle.h"

static int checks, fails;

#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* 4.9 print_gamma_table() of gamma[720] = the B3 HBM gamma (DT samsung,hbm-gamma-expect) */
static const unsigned char hbm_b3[34] = {
	0x07, 0x38, 0x30, 0x39, 0x79, 0x79, 0x79, 0x7a, 0x7a, 0x7a, 0x7e, 0x7e, 0x7e, 0x7d, 0x7f,
	0x7d, 0x80, 0x7f, 0x81, 0x7e, 0x7f, 0x7d, 0x72, 0x6f, 0x72, 0x70, 0x75, 0x72, 0x57, 0x36,
	0x4a, 0x00, 0x00, 0x00,
};

struct exp_pkt { unsigned char ofs, len; unsigned char d[35]; };

int main(void)
{
	static struct brt49_panel p;
	struct brt49_seq s;
	int i, b, ret, prev_lum = 0, n_ok = 0;
	const struct exp_pkt row86[] = {
		{ 0, 3, { 0xF0, 0x5A, 0x5A } },
		{ 0, 35, { 0xCA } },	/* + HBM gamma, filled below */
		{ 0, 3, { 0xB1, 0x00, 0x0C } },
		{ 0, 4, { 0xB5, 0x19, 0xDC, 0x00 } },
		{ 22, 2, { 0xB5, 0x3C } },
		{ 0, 3, { 0xF4, 0xEB, 0x26 } },
		{ 0, 7, { 0xB4, 0x00, 0x55, 0x80, 0x65, 0x26, 0x26 } },
		{ 0x0F, 2, { 0xB4, 0x20 } },
		{ 0, 2, { 0x55, 0x02 } },
		{ 18, 18, { 0xB8, 0x25, 0x69, 0xD6, 0x62, 0x06, 0x57, 0x53, 0x89, 0x83, 0x83, 0x83,
			    0x2C, 0x2C, 0x2C, 0x2C, 0x2C, 0x2C } },
		{ 0, 2, { 0xB8, 0x15 } },
		{ 0x06, 11, { 0xB1, 0x01, 0xAF, 0x54, 0x68, 0xCC, 0x78, 0x30, 0xCC, 0x64, 0xFF } },
		{ 0x53, 3, { 0xB8, 0x00, 0x00 } },
		{ 0, 2, { 0xF7, 0x03 } },
		{ 0, 3, { 0xF0, 0xA5, 0xA5 } },
	};

	memcpy(p.mtp, oracle_mtp, sizeof(p.mtp));
	memcpy(p.hbm, hbm_b3, sizeof(p.hbm));
	p.elvss_temp0 = 0x0C;
	p.elvss_temp1 = 0x3C;
	CHECK(brt49_build(&p, 20000, &s) == -22, "build before init refused");
	ret = brt49_init(&p);
	CHECK(ret == 0 && p.ready, "init %d", ret);

	/* 1. the 87 gamma maptbl rows 4.9 printed for this panel */
	for (i = 0; i < 87; i++) {
		CHECK(brt49_row_luminance(i) == (int)oracle_lum[i], "row %d lum %d vs %u", i,
		      brt49_row_luminance(i), oracle_lum[i]);
		if (memcmp(p.gamma[i], oracle_gamma[i], 34)) {
			int j;

			fails++;
			printf("FAIL: gamma[%u] differs:\n  got", oracle_lum[i]);
			for (j = 0; j < 34; j++)
				printf(" %02X", p.gamma[i][j]);
			printf("\n  4.9");
			for (j = 0; j < 34; j++)
				printf(" %02X", oracle_gamma[i][j]);
			printf("\n");
		}
		checks++;
	}

	/* 2. 4.9 log: "plat_br:20000 br[1736]:20014 nit:301(299.39) acl:on(5)" */
	ret = brt49_build(&p, 20000, &s);
	CHECK(!ret && s.step == 1736 && s.brightness_of_step == 20014 && s.luminance == 301 &&
	      s.lum_intrp == 29939 && s.acl_opr == 5 && !s.hbm,
	      "20000: step %d bos %d lum %d intrp %d acl %d hbm %d", s.step,
	      s.brightness_of_step, s.luminance, s.lum_intrp, s.acl_opr, s.hbm);
	/* row 62 gamma (normal rows: the maptbl row as is) */
	CHECK(!memcmp(&s.pkt[1].data[1], p.gamma[62], 34), "20000 uses gamma row 62");

	/* 3. 44700: the verified 4.9 sequence (panel-brightness.md) */
	ret = brt49_build(&p, 44700, &s);
	CHECK(!ret && s.n == 15, "44700 build %d n %d", ret, s.n);
	for (i = 0; i < 15 && i < s.n; i++) {
		struct exp_pkt e = row86[i];

		if (i == 1) {
			memcpy(&e.d[1], hbm_b3, 34);
			e.d[1] &= 0x07;
		}
		CHECK(s.pkt[i].ofs == e.ofs && s.pkt[i].len == e.len &&
		      !memcmp(s.pkt[i].data, e.d, e.len), "44700 packet %d (%02X len %d ofs %#x)",
		      i, s.pkt[i].data[0], s.pkt[i].len, s.pkt[i].ofs);
	}

	/* 4. every brightness builds; luminance never decreases; packet shapes */
	for (b = 0; b <= 44700; b++) {
		ret = brt49_build(&p, b, &s);
		if (ret || s.n != 15 || s.luminance < prev_lum || s.aor < 0 || s.aor > 2984 ||
		    s.pkt[1].len != 35 || s.pkt[9].len != 18) {
			fails++;
			printf("FAIL: brightness %d: ret %d n %d lum %d aor %d\n", b, ret, s.n,
			       s.luminance, s.aor);
			break;
		}
		prev_lum = s.luminance;
		n_ok++;
	}
	checks++;
	CHECK(brt49_build(&p, -1, &s) == -22 && brt49_build(&p, 44701, &s) == -22,
	      "out of range refused");
	/* floor of the owner's 4.9 (0f2943f3): 20000 is row 62, 301 nit */
	CHECK(brt49_index(20000) == 62 && brt49_index(0) == 0 && brt49_index(44700) == 86,
	      "row index");
	/* MTP change after the first computation is refused */
	p.mtp[5] ^= 1;
	CHECK(brt49_init(&p) == -22 && !p.ready, "changed MTP refused");

	printf("panel-brt-test: %d checks, %d failures (%d brightness values built)\n",
	       checks, fails, n_ok);
	return fails != 0;
}
