// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of the CP memory map table check, drivers/misc/mcu_ipc/
 * shm_ipc_map.h (Documentation/crownlte/modem-1.md section 4.1), compiled
 * unchanged: the table this phone left in RAM on a warm reboot from 4.9
 * (4.9 sec_log 2026-11-19), the 4.9 count/contiguity rule against 4.9's own
 * code (verify_cp_memory_map, K49 shm_ipc.c:395-415, ntohl + strncmp tag
 * match), each placement rule, and random tables against an independent
 * model. R6 (Sol R1 S1/S3): the production MEM decoder against 4.9's, the
 * table-to-window extraction and the effective-window check (warm MEM0 as
 * observed, the cold DT fallback, a valid table whose derived VPA window
 * leaves modem_if, an IPC window below the 4 MiB layout, each rule at its
 * boundary, random windows against a model). R7 (S18): ZMB must start where
 * IPC ends, in 64-bit arithmetic. Synthetic numbers only.
 * Usage: modem-shm-map-test [random-count]
 */
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "shm_ipc_map.h"

static unsigned long checks, fails;

#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; if (fails < 40) { \
	printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

/* tag as the CP writes it: the 4.9 match reads bytes 1..3 of ntohl(tag) */
static unsigned int tag_of(const char *s, unsigned int top)
{
	return (top & 0xffu) << 24 | (unsigned int)(unsigned char)s[0] << 16 |
	       (unsigned int)(unsigned char)s[1] << 8 | (unsigned char)s[2];
}

/* 4.9 verbatim (K49 shm_ipc.c:395-415), on a copy */
static int verify49(struct cp_reserved_map_table *tab)
{
	struct cp_reserved_map_table cp_mem_map = *tab;
	unsigned int total_bin = tab->ext_bin_count;
	int i;
	int verify = 1;

	if (tab->ext_bin_count <= 0 || (tab->ext_bin_count > EXTERN_BIN_MAX_COUNT)) {
		verify = 0;
		goto exit;
	}
	for (i = 1; i < total_bin; i++) {
		if (cp_mem_map.sExtBin[i-1].ext_bin_addr + cp_mem_map.sExtBin[i-1].ext_bin_size
				!=  cp_mem_map.sExtBin[i].ext_bin_addr) {
			verify = 0;
			goto exit;
		}
	}
exit:
	return verify;
}

/* 4.9 tag match: ntohl + strncmp on bytes 1..3 */
static int kind49(unsigned int tag)
{
	static const char *n[] = { "IPC", "VSS", "VPA", "ZMC", "LOG" };
	unsigned int tmp = ntohl(tag);
	const char *ptr = ((const char *)&tmp) + 1;

	for (int k = 0; k < 5; k++)
		if (strncmp(ptr, n[k], 3) == 0)
			return k;
	return SHM_BIN_OTHER;
}

/* independent model: 128-bit ends, explicit rules */
static void model(const struct cp_reserved_map_table *t, const struct shm_map_limits *l,
		  struct shm_map_verdict *v)
{
	unsigned int n = t->ext_bin_count;

	v->check = SHM_MAP_PASS; v->bin = 0; v->kind = SHM_BIN_OTHER;
	if (n < 1 || n > 5) { v->check = SHM_MAP_COUNT; return; }
	for (unsigned int i = 1; i < n; i++)
		if ((unsigned int)(t->sExtBin[i - 1].ext_bin_addr + t->sExtBin[i - 1].ext_bin_size) !=
		    t->sExtBin[i].ext_bin_addr) {
			v->check = SHM_MAP_CONTIG; v->bin = i; return;
		}
	for (unsigned int i = 0; i < n; i++) {
		__uint128_t s = (__uint128_t)l->modem_base + t->sExtBin[i].ext_bin_addr;
		__uint128_t e = s + t->sExtBin[i].ext_bin_size;
		int inm = s >= l->modem_base && e <= (__uint128_t)l->modem_base + l->modem_size;
		int inl = l->log_size && l->log_nomap && s >= l->log_base &&
			  e <= (__uint128_t)l->log_base + l->log_size;
		int k = kind49(t->sExtBin[i].ext_bin_tag);
		enum shm_map_check c = SHM_MAP_PASS;

		if (k <= SHM_BIN_ZMC)
			c = inm ? SHM_MAP_PASS : SHM_MAP_OUTSIDE_MODEM;
		else if (k == SHM_BIN_LOG)
			c = !l->log_size ? SHM_MAP_LOG_NO_RESERVATION :
			    !l->log_nomap ? SHM_MAP_LOG_NOT_NOMAP :
			    inl ? SHM_MAP_PASS : SHM_MAP_LOG_OUTSIDE;
		else
			c = inm || inl ? SHM_MAP_PASS : SHM_MAP_OTHER_OUTSIDE;
		if (c != SHM_MAP_PASS) {
			v->check = c; v->bin = i; v->kind = k; return;
		}
	}
}

/* the phone: modem_if 0xF0000000 + 0x09200000, cp_ram_logging 0xF9200000 + 32 MiB */
static const struct shm_map_limits PHONE = {
	.modem_base = 0xF0000000ull, .modem_size = 0x09200000ull,
	.log_base = 0xF9200000ull, .log_size = 0x02000000ull, .log_nomap = 1,
};

/* 4.9 sec_log 2026-11-19 (warm reboot from 4.9): MEM0, 5 bins */
static struct cp_reserved_map_table phone_table(void)
{
	struct cp_reserved_map_table t;

	memset(&t, 0, sizeof(t));
	/*
	 * R6 (Sol R1 S3): the stored value, not the printed text. The phone
	 * printed "version byte 0x30" (4.9: MEM0), so the CP stores 0x4d454d00
	 * (4.9 adds 0x30); round 5 had 0x4d454d30 here, which decodes to 0x60.
	 */
	t.table_id_ver = 0x4d454d00;
	t.dram_size = 0x07900000; t.ext_mem_size = 0x01900000; t.ext_bin_count = 5;
	t.sExtBin[0] = (struct extern_mem_bin_info_tag){ tag_of("VSS", 0), 0x07900000, 0x00700000 };
	t.sExtBin[1] = (struct extern_mem_bin_info_tag){ tag_of("IPC", 0), 0x08000000, 0x00500000 };
	t.sExtBin[2] = (struct extern_mem_bin_info_tag){ tag_of("ZMC", 0), 0x08500000, 0x00B00000 };
	t.sExtBin[3] = (struct extern_mem_bin_info_tag){ tag_of("VPA", 0), 0x09000000, 0x00200000 };
	t.sExtBin[4] = (struct extern_mem_bin_info_tag){ tag_of("LOG", 0), 0x09200000, 0x02000000 };
	return t;
}

static void expect(const char *name, const struct cp_reserved_map_table *t,
		   const struct shm_map_limits *l, int pass, enum shm_map_check c,
		   unsigned int bin, enum shm_bin_kind kind)
{
	struct shm_map_verdict v, m;
	int r = shm_verify_map(t, l, &v);

	model(t, l, &m);
	CHECK(r == pass, "%s: returned %d, expected %d", name, r, pass);
	CHECK(v.check == c, "%s: check %d, expected %d", name, v.check, c);
	if (c != SHM_MAP_PASS && c != SHM_MAP_COUNT)
		CHECK(v.bin == bin, "%s: bin %u, expected %u", name, v.bin, bin);
	if (c >= SHM_MAP_OUTSIDE_MODEM)
		CHECK(v.kind == kind, "%s: kind %d, expected %d", name, v.kind, kind);
	CHECK(m.check == c, "%s: model check %d, expected %d", name, m.check, c);
	/* 4.9's verdict is PASS whenever count and contiguity pass */
	CHECK(verify49((struct cp_reserved_map_table *)t) ==
	      (c != SHM_MAP_COUNT && c != SHM_MAP_CONTIG),
	      "%s: 4.9 verdict differs on count/contiguity", name);
}

static struct cp_reserved_map_table one(const char *tag, unsigned int addr, unsigned int size)
{
	struct cp_reserved_map_table t;

	memset(&t, 0, sizeof(t));
	t.ext_bin_count = 1;
	t.sExtBin[0] = (struct extern_mem_bin_info_tag){ tag_of(tag, 0x5a), addr, size };
	return t;
}

static void fixed(void)
{
	struct cp_reserved_map_table t = phone_table(), u;
	struct shm_map_limits l;
	static const char *known[] = { "IPC", "VSS", "VPA", "ZMC" };

	expect("phone table", &t, &PHONE, 1, SHM_MAP_PASS, 0, 0);

	l = PHONE; l.log_size = 0; l.log_base = 0;
	expect("no cp_ram_logging", &t, &l, 0, SHM_MAP_LOG_NO_RESERVATION, 4, SHM_BIN_LOG);
	l = PHONE; l.log_nomap = 0;
	expect("cp_ram_logging mapped", &t, &l, 0, SHM_MAP_LOG_NOT_NOMAP, 4, SHM_BIN_LOG);
	l = PHONE; l.log_size = 0x01fff000;
	expect("cp_ram_logging 4 KiB short", &t, &l, 0, SHM_MAP_LOG_OUTSIDE, 4, SHM_BIN_LOG);
	l = PHONE; l.log_base += 0x1000;
	expect("cp_ram_logging 4 KiB later", &t, &l, 0, SHM_MAP_LOG_OUTSIDE, 4, SHM_BIN_LOG);
	l = PHONE; l.log_base -= 0x1000;
	expect("cp_ram_logging 4 KiB earlier", &t, &l, 0, SHM_MAP_LOG_OUTSIDE, 4, SHM_BIN_LOG);
	l = PHONE; l.log_base = 0xF8000000ull; l.log_size = 0x03200000ull;	/* larger, LOG fits */
	expect("cp_ram_logging larger, LOG fits", &t, &l, 1, SHM_MAP_PASS, 0, 0);

	/* the old (round 0-2) rule: LOG inside modem_if. Now only cp_ram_logging counts. */
	l = PHONE; l.modem_size = 0x0B200000; l.log_size = 0x01000000;
	expect("modem_if covering LOG", &t, &l, 0, SHM_MAP_LOG_OUTSIDE, 4, SHM_BIN_LOG);

	/* each known bin past the end of modem_if: refused, also inside cp_ram_logging */
	for (int k = 0; k < 4; k++) {
		char n[64];

		u = one(known[k], 0x09200000, 0x00100000);
		snprintf(n, sizeof(n), "%s in cp_ram_logging", known[k]);
		expect(n, &u, &PHONE, 0, SHM_MAP_OUTSIDE_MODEM, 0, (enum shm_bin_kind)k);
		u = one(known[k], 0x09100000, 0x00100001);
		snprintf(n, sizeof(n), "%s 1 byte past modem_if", known[k]);
		expect(n, &u, &PHONE, 0, SHM_MAP_OUTSIDE_MODEM, 0, (enum shm_bin_kind)k);
		u = one(known[k], 0x09100000, 0x00100000);
		snprintf(n, sizeof(n), "%s exactly to the end", known[k]);
		expect(n, &u, &PHONE, 1, SHM_MAP_PASS, 0, 0);
		u = one(known[k], 0x09200000, 0);
		snprintf(n, sizeof(n), "%s empty at the end", known[k]);
		expect(n, &u, &PHONE, 1, SHM_MAP_PASS, 0, 0);
		u = one(known[k], 0x09200001, 0);
		snprintf(n, sizeof(n), "%s empty past the end", known[k]);
		expect(n, &u, &PHONE, 0, SHM_MAP_OUTSIDE_MODEM, 0, (enum shm_bin_kind)k);
		u = one(known[k], 0xFFFFFFFF, 0xFFFFFFFF);
		snprintf(n, sizeof(n), "%s maximal", known[k]);
		expect(n, &u, &PHONE, 0, SHM_MAP_OUTSIDE_MODEM, 0, (enum shm_bin_kind)k);
	}

	/* LOG: only inside cp_ram_logging */
	u = one("LOG", 0x09200000, 0x02000000);
	expect("LOG exactly cp_ram_logging", &u, &PHONE, 1, SHM_MAP_PASS, 0, 0);
	u = one("LOG", 0x09200000, 0x02000001);
	expect("LOG 1 byte past", &u, &PHONE, 0, SHM_MAP_LOG_OUTSIDE, 0, SHM_BIN_LOG);
	u = one("LOG", 0x091ff000, 0x00002000);
	expect("LOG straddling modem_if/cp_ram_logging", &u, &PHONE, 0, SHM_MAP_LOG_OUTSIDE, 0, SHM_BIN_LOG);
	u = one("LOG", 0x01000000, 0x00100000);
	expect("LOG inside modem_if", &u, &PHONE, 0, SHM_MAP_LOG_OUTSIDE, 0, SHM_BIN_LOG);

	/* unknown tags: ignored as 4.9 when inside one no-map reservation */
	u = one("XYZ", 0x01000000, 0x00100000);
	expect("unknown in modem_if", &u, &PHONE, 1, SHM_MAP_PASS, 0, 0);
	u = one("XYZ", 0x0A000000, 0x00100000);
	expect("unknown in cp_ram_logging", &u, &PHONE, 1, SHM_MAP_PASS, 0, 0);
	u = one("XYZ", 0x091ff000, 0x00002000);
	expect("unknown straddling both", &u, &PHONE, 0, SHM_MAP_OTHER_OUTSIDE, 0, SHM_BIN_OTHER);
	u = one("XYZ", 0x0B200000, 0x00001000);
	expect("unknown after cp_ram_logging", &u, &PHONE, 0, SHM_MAP_OTHER_OUTSIDE, 0, SHM_BIN_OTHER);
	l = PHONE; l.log_nomap = 0;
	u = one("XYZ", 0x0A000000, 0x00100000);
	expect("unknown in a mapped cp_ram_logging", &u, &l, 0, SHM_MAP_OTHER_OUTSIDE, 0, SHM_BIN_OTHER);
	u = one("ipc", 0x0A000000, 0x00100000);	/* case matters, as 4.9 strncmp */
	expect("lowercase ipc is unknown", &u, &PHONE, 1, SHM_MAP_PASS, 0, 0);

	/* the 4.9 count and contiguity rules, unchanged */
	u = t; u.ext_bin_count = 0;
	expect("count 0", &u, &PHONE, 0, SHM_MAP_COUNT, 0, 0);
	u = t; u.ext_bin_count = 6;
	expect("count 6", &u, &PHONE, 0, SHM_MAP_COUNT, 0, 0);
	u = t; u.ext_bin_count = 0xffffffff;
	expect("count -1", &u, &PHONE, 0, SHM_MAP_COUNT, 0, 0);
	u = t; u.ext_bin_count = 4;	/* LOG not read */
	expect("count 4 (LOG ignored)", &u, &PHONE, 1, SHM_MAP_PASS, 0, 0);
	l = PHONE; l.log_size = 0;
	expect("count 4 without cp_ram_logging", &u, &l, 1, SHM_MAP_PASS, 0, 0);
	u = t; u.sExtBin[2].ext_bin_addr += 0x1000;
	expect("gap before bin 2", &u, &PHONE, 0, SHM_MAP_CONTIG, 2, 0);
	u = t; u.sExtBin[4].ext_bin_addr -= 0x1000;
	expect("overlap before bin 4", &u, &PHONE, 0, SHM_MAP_CONTIG, 4, 0);
	u = t; u.sExtBin[0].ext_bin_size = 0;
	expect("bin 0 empty", &u, &PHONE, 0, SHM_MAP_CONTIG, 1, 0);
	/* 32-bit wrap: contiguous for 4.9, placement refuses it */
	memset(&u, 0, sizeof(u));
	u.ext_bin_count = 2;
	u.sExtBin[0] = (struct extern_mem_bin_info_tag){ tag_of("XYZ", 0), 0xFFFFF000, 0x2000 };
	u.sExtBin[1] = (struct extern_mem_bin_info_tag){ tag_of("IPC", 0), 0x00001000, 0x1000 };
	expect("32-bit wrap", &u, &PHONE, 0, SHM_MAP_OTHER_OUTSIDE, 0, SHM_BIN_OTHER);
	/* entries past the count are never read */
	u = t; u.ext_bin_count = 3; u.sExtBin[3].ext_bin_addr = 0xdead0000;
	u.sExtBin[4].ext_bin_tag = tag_of("IPC", 0);
	expect("bins past the count", &u, &PHONE, 1, SHM_MAP_PASS, 0, 0);

	/* the tag match equals 4.9's for every top byte and a byte sweep */
	for (unsigned int top = 0; top < 256; top++) {
		static const char *n[] = { "IPC", "VSS", "VPA", "ZMC", "LOG" };

		for (int k = 0; k < 5; k++)
			CHECK(shm_bin_kind(tag_of(n[k], top)) == (enum shm_bin_kind)k,
			      "tag %s top %u", n[k], top);
	}
	for (unsigned int x = 0; x < (1u << 24); x += 7) {
		unsigned int tag = x << 8 | (x & 0xff);

		CHECK((int)shm_bin_kind(tag) == kind49(tag), "tag sweep 0x%08x", tag);
		CHECK((int)shm_bin_kind(x) == kind49(x), "tag sweep 0x%08x", x);
	}
}

static unsigned int rnd(void)
{
	return (unsigned int)rand() << 16 ^ (unsigned int)rand();
}

static void randomized(unsigned long n)
{
	static const char *n5[] = { "IPC", "VSS", "VPA", "ZMC", "LOG", "XYZ", "ipc" };

	srand(20261119);
	for (unsigned long r = 0; r < n; r++) {
		struct cp_reserved_map_table t;
		struct shm_map_limits l = PHONE;
		struct shm_map_verdict v, m;
		unsigned int a;
		int ret;

		memset(&t, 0, sizeof(t));
		t.ext_bin_count = rnd() % 8 == 0 ? rnd() % 8 : 1 + rnd() % 5;
		a = rnd() % 4 ? rnd() % 0x0C000000 : rnd();
		for (unsigned int i = 0; i < EXTERN_BIN_MAX_COUNT; i++) {
			unsigned int s = rnd() % 3 ? rnd() % 0x03000000 : rnd() % 3 ? 0 : rnd();

			t.sExtBin[i].ext_bin_tag = tag_of(n5[rnd() % 7], rnd());
			t.sExtBin[i].ext_bin_addr = rnd() % 16 ? a : rnd();
			t.sExtBin[i].ext_bin_size = s;
			a += s;
		}
		switch (rnd() % 6) {
		case 0: l.log_size = 0; break;
		case 1: l.log_nomap = 0; break;
		case 2: l.log_base = l.modem_base + (rnd() % 0x0C000000); l.log_size = rnd() % 0x04000000; break;
		case 3: l.modem_size = rnd() % 0x0C000000; break;
		default: break;
		}
		ret = shm_verify_map(&t, &l, &v);
		model(&t, &l, &m);
		CHECK(ret == (m.check == SHM_MAP_PASS), "random %lu: returned %d, model %d", r, ret, m.check);
		CHECK(v.check == m.check, "random %lu: check %d, model %d", r, v.check, m.check);
		if (m.check != SHM_MAP_PASS && m.check != SHM_MAP_COUNT)
			CHECK(v.bin == m.bin, "random %lu: bin %u, model %u", r, v.bin, m.bin);
		if (m.check >= SHM_MAP_OUTSIDE_MODEM)
			CHECK(v.kind == m.kind, "random %lu: kind %d, model %d", r, v.kind, m.kind);
		CHECK(verify49(&t) == (m.check != SHM_MAP_COUNT && m.check != SHM_MAP_CONTIG),
		      "random %lu: 4.9 count/contiguity verdict differs", r);
	}
}

/* ------------------------------------------------ R6: decoder and windows */

/* 4.9 shm_probe() MEM detection and the version character it printed */
static int mem49(unsigned int table_id_ver, unsigned int *version)
{
	unsigned int tmp = ntohl(table_id_ver + 0x30);
	char table_id[5];

	if (strncmp((const char *)&tmp, "MEM", 3) != 0)
		return 0;
	memcpy(table_id, &tmp, 4);	/* 4.9: strncpy(table_id_ver, &tmp, 4) */
	*version = (unsigned char)table_id[3];
	return 1;
}

/* independent model of shm_check_windows(): 128-bit ends, same order */
static enum shm_win_check win_model(const struct shm_windows *w, unsigned long long t)
{
	__uint128_t T = t;

	if (!w->ipc_off || !w->ipc_size)
		return SHM_WIN_IPC_EMPTY;
	if (w->ipc_size < 0x400000u)
		return SHM_WIN_IPC_SMALL;
	if ((__uint128_t)w->ipc_off + w->ipc_size > T)
		return SHM_WIN_IPC_OUTSIDE;
	if (!w->zmb_size)
		return SHM_WIN_ZMB_EMPTY;
	if ((__uint128_t)w->zmb_off + w->zmb_size > T)
		return SHM_WIN_ZMB_OUTSIDE;
	if ((__uint128_t)w->ipc_off + w->ipc_size != w->zmb_off)
		return SHM_WIN_ZMB_NOT_AFTER_IPC;
	if (w->cp_size > T)
		return SHM_WIN_CP_OUTSIDE;
	if ((__uint128_t)w->cp_size + w->vss_size > T)
		return SHM_WIN_VSS_OUTSIDE;
	if ((__uint128_t)w->cp_size + w->vss_size + w->ipc_size + w->zmb_size +
	    w->vparam_size > T)
		return SHM_WIN_VPARAM_OUTSIDE;
	return SHM_WIN_OK;
}

static void expect_win(const char *name, const struct shm_windows *w, unsigned long long t,
		       enum shm_win_check want)
{
	enum shm_win_check got = shm_check_windows(w, t), m = win_model(w, t);

	CHECK(got == want, "%s: window check %d, expected %d", name, got, want);
	CHECK(m == want, "%s: model %d, expected %d", name, m, want);
}

/* the production probe path on a table: MEM detection, verify, extract, check */
static enum shm_win_check probe_like(const struct cp_reserved_map_table *t, int *mem, int *verified,
				     struct shm_windows *w)
{
	struct shm_map_verdict v;
	unsigned int ver;

	memset(w, 0, sizeof(*w));
	*mem = shm_mem_table_id(t->table_id_ver, &ver);
	*verified = 0;
	if (!*mem) {
		/* cold boot: the DT sizes (exynos9810-crownlte-modem.dtsi) */
		w->cp_size = 126877696; w->vss_size = 7340032;
		w->ipc_off = 134217728; w->ipc_size = 5242880;
		w->zmb_off = 139460608; w->zmb_size = 11534336;
		return shm_check_windows(w, PHONE.modem_size);
	}
	*verified = shm_verify_map(t, &PHONE, &v);
	if (!*verified)
		return SHM_WIN_OK;
	shm_map_windows(t, w);
	return shm_check_windows(w, PHONE.modem_size);
}

static void windows(void)
{
	struct cp_reserved_map_table t = phone_table(), u;
	struct shm_windows w, x;
	unsigned int ver = 0, ver49 = 0;
	int mem, ok;

	/* the decoder: the observed table, Sol's fixture, 4.9 equivalence */
	CHECK(shm_mem_table_id(0x4d454d00, &ver) && ver == 0x30, "MEM0 stored 0x4d454d00: version 0x%x", ver);
	CHECK(shm_mem_table_id(0x4d454d30, &ver) && ver == 0x60, "0x4d454d30 decodes to 0x60, got 0x%x", ver);
	CHECK(!shm_mem_table_id(0, &ver), "zero page is no MEM table");
	CHECK(!shm_mem_table_id(0x4d454d00 ^ 0x100, &ver), "MEL is no MEM table");
	for (unsigned int x0 = 0; x0 < (1u << 24); x0 += 3) {
		unsigned int vals[3] = { x0 << 8 | (x0 & 0xff), 0x4d454d00 + (x0 & 0xff) - 0x30 + (x0 >> 8 & 1),
					 0x4d450000 + (x0 & 0xffff) };

		for (int k = 0; k < 3; k++) {
			int a = shm_mem_table_id(vals[k], &ver), b = mem49(vals[k], &ver49);

			CHECK(a == b, "MEM detection differs from 4.9 at 0x%08x", vals[k]);
			if (a && b)
				CHECK(ver == ver49, "version differs from 4.9 at 0x%08x", vals[k]);
		}
	}

	/* warm MEM0, the observed table: 4.9 sec_log values */
	CHECK(probe_like(&t, &mem, &ok, &w) == SHM_WIN_OK && mem && ok, "phone table: probe path");
	CHECK(w.cp_size == 0x07900000 && w.vss_size == 0x00700000 && w.vparam_size == 0x00200000 &&
	      w.ipc_off == 0x08000000 && w.ipc_size == 0x00500000 &&
	      w.zmb_off == 0x08500000 && w.zmb_size == 0x00B00000,
	      "phone table windows differ from 4.9's");
	/* S7 (accepted nit, recorded): here the derived VSS/VPA starts equal the bins */
	CHECK(w.cp_size == t.sExtBin[0].ext_bin_addr &&
	      w.cp_size + w.vss_size + w.ipc_size + w.zmb_size == t.sExtBin[3].ext_bin_addr,
	      "phone table: derived VSS/VPA starts differ from the bins");

	/* cold boot: DT sizes, the same windows, no VPA */
	memset(&u, 0, sizeof(u));
	CHECK(probe_like(&u, &mem, &ok, &x) == SHM_WIN_OK && !mem, "cold boot: DT fallback");
	CHECK(x.cp_size == w.cp_size && x.vss_size == w.vss_size && x.ipc_off == w.ipc_off &&
	      x.ipc_size == w.ipc_size && x.zmb_off == w.zmb_off && x.zmb_size == w.zmb_size &&
	      x.vparam_size == 0, "cold boot windows differ from the warm ones");

	/* bins that fit, derived VPA window past modem_if (dram_size 1 MiB larger) */
	u = t; u.dram_size = 0x07A00000;
	CHECK(probe_like(&u, &mem, &ok, &x) == SHM_WIN_VPARAM_OUTSIDE && mem && ok,
	      "derived VPA past modem_if not refused");
	/* dram_size past modem_if, VSS past it */
	u = t; u.dram_size = 0x09200001;
	CHECK(probe_like(&u, &mem, &ok, &x) == SHM_WIN_CP_OUTSIDE, "dram_size past modem_if");
	u = t; u.dram_size = 0x08F00000;
	CHECK(probe_like(&u, &mem, &ok, &x) == SHM_WIN_VSS_OUTSIDE, "VSS past modem_if");
	/* S1: an IPC bin smaller than the 4 MiB layout, table otherwise valid */
	memset(&u, 0, sizeof(u));
	u.table_id_ver = 0x4d454d00; u.dram_size = 0x07900000; u.ext_bin_count = 4;
	u.sExtBin[0] = (struct extern_mem_bin_info_tag){ tag_of("VSS", 0), 0x07900000, 0x00700000 };
	u.sExtBin[1] = (struct extern_mem_bin_info_tag){ tag_of("IPC", 0), 0x08000000, 0x003FF000 };
	u.sExtBin[2] = (struct extern_mem_bin_info_tag){ tag_of("ZMC", 0), 0x083FF000, 0x00B00000 };
	u.sExtBin[3] = (struct extern_mem_bin_info_tag){ tag_of("VPA", 0), 0x08EFF000, 0x00200000 };
	CHECK(probe_like(&u, &mem, &ok, &x) == SHM_WIN_IPC_SMALL && ok, "small IPC bin not refused");
	/* no IPC or ZMC bin in a valid table */
	u = t; u.ext_bin_count = 1;
	CHECK(probe_like(&u, &mem, &ok, &x) == SHM_WIN_IPC_EMPTY && ok, "table without IPC");
	/* the last bin of a kind wins (4.9) */
	memset(&u, 0, sizeof(u));
	u.table_id_ver = 0x4d454d00; u.dram_size = 0x07900000; u.ext_bin_count = 2;
	u.sExtBin[0] = (struct extern_mem_bin_info_tag){ tag_of("IPC", 0), 0x01000000, 0x00400000 };
	u.sExtBin[1] = (struct extern_mem_bin_info_tag){ tag_of("IPC", 0), 0x01400000, 0x00500000 };
	shm_map_windows(&u, &x);
	CHECK(x.ipc_off == 0x01400000 && x.ipc_size == 0x00500000, "last IPC bin does not win");

	/* each window rule at its boundary */
	x = w; expect_win("observed", &x, 0x09200000, SHM_WIN_OK);
	x = w; x.ipc_off = 0; expect_win("ipc_off 0", &x, 0x09200000, SHM_WIN_IPC_EMPTY);
	x = w; x.ipc_size = 0; expect_win("ipc_size 0", &x, 0x09200000, SHM_WIN_IPC_EMPTY);
	x = w; x.ipc_size = 0x3FFFFF; expect_win("ipc 4 MiB - 1", &x, 0x09200000, SHM_WIN_IPC_SMALL);
	x = w; x.ipc_size = 0x400000; x.zmb_off = 0x08400000; x.vparam_size = 0x300000;
	expect_win("ipc 4 MiB", &x, 0x09200000, SHM_WIN_OK);
	x = w; x.ipc_off = 0x08E00001; expect_win("ipc 1 byte past", &x, 0x09200000, SHM_WIN_IPC_OUTSIDE);
	x = w; x.zmb_size = 0; expect_win("zmb 0", &x, 0x09200000, SHM_WIN_ZMB_EMPTY);
	x = w; x.zmb_off = 0x08700001; expect_win("zmb 1 byte past", &x, 0x09200000, SHM_WIN_ZMB_OUTSIDE);
	x = w; x.ipc_off = 0x08200000; x.zmb_off = 0x08700000; x.vparam_size = 0;
	expect_win("zmb exactly to the end", &x, 0x09200000, SHM_WIN_OK);
	/* R7 (Sol R2 S18): ZMB starts where IPC ends (zero-copy offsets are IPC-relative) */
	x = w; x.zmb_off = 0x08500000 + 0x1000; x.zmb_size = 0x00A00000;
	expect_win("zmb a page after IPC", &x, 0x09200000, SHM_WIN_ZMB_NOT_AFTER_IPC);
	x = w; x.zmb_off = 0x08500000 - 1;
	expect_win("zmb overlapping IPC by a byte", &x, 0x09200000, SHM_WIN_ZMB_NOT_AFTER_IPC);
	x = w; x.zmb_off = 0x07400000;
	expect_win("zmb before IPC", &x, 0x09200000, SHM_WIN_ZMB_NOT_AFTER_IPC);
	/* only a 64-bit sum sees this: IPC ends at 4 GiB, ZMB at 0 */
	x = w; x.ipc_off = 0xFFC00000; x.ipc_size = 0x400000; x.zmb_off = 0;
	x.cp_size = 0; x.vss_size = 0; x.vparam_size = 0;
	expect_win("ipc end wraps 32 bits onto zmb", &x, 0x200000000ull, SHM_WIN_ZMB_NOT_AFTER_IPC);
	x.zmb_off = 0x100000000ull & 0xffffffffu;
	CHECK(shm_check_windows(&x, 0x200000000ull) != SHM_WIN_OK, "32-bit wrap accepted");
	/* the cold DT layout satisfies it too */
	memset(&u, 0, sizeof(u));
	CHECK(probe_like(&u, &mem, &ok, &x) == SHM_WIN_OK && x.ipc_off + x.ipc_size == x.zmb_off,
	      "cold DT layout: ZMB not right after IPC");
	x = w; x.vparam_size = 0x200001; expect_win("vparam 1 byte past", &x, 0x09200000, SHM_WIN_VPARAM_OUTSIDE);
	x = w; x.vss_size = 0xFFFFFFFF; expect_win("vss maximal", &x, 0x09200000, SHM_WIN_VSS_OUTSIDE);
	x = w; x.cp_size = 0x09200000; x.vss_size = 0; x.vparam_size = 0;
	expect_win("cp exactly modem_if, vparam window past", &x, 0x09200000, SHM_WIN_VPARAM_OUTSIDE);

	/* random windows against the model */
	for (unsigned long r = 0; r < 200000; r++) {
		unsigned int *f[] = { &x.cp_size, &x.vss_size, &x.vparam_size, &x.ipc_off,
				      &x.ipc_size, &x.zmb_off, &x.zmb_size };

		unsigned long long t_size = rnd() % 4 ? 0x09200000 : rnd() % 0x10000000;

		x = w;
		for (int k = 0; k < 7; k++)
			if (rnd() % 3 == 0)
				*f[k] = rnd() % 4 ? rnd() % 0x0A000000 : rnd();
		expect_win("random", &x, t_size, win_model(&x, t_size));
	}
}

int main(int argc, char **argv)
{
	unsigned long n = argc > 1 ? strtoul(argv[1], NULL, 0) : 300000;

	fixed();
	windows();
	randomized(n);
	if (fails) {
		printf("modem-shm-map-test: FAIL %lu of %lu checks\n", fails, checks);
		return 1;
	}
	printf("modem-shm-map-test: PASS %lu checks\n", checks);
	return 0;
}
