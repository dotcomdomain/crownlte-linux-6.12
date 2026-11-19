// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of the CP memory map table check, drivers/misc/mcu_ipc/
 * shm_ipc_map.h (Documentation/crownlte/modem-1.md section 4.1), compiled
 * unchanged: the table this phone left in RAM on a warm reboot from 4.9
 * (4.9 sec_log 2026-11-19), the 4.9 count/contiguity rule against 4.9's own
 * code (verify_cp_memory_map, K49 shm_ipc.c:395-415, ntohl + strncmp tag
 * match), each placement rule, and random tables against an independent
 * model. Synthetic numbers only.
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
	t.table_id_ver = 0x4d454d30;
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

int main(int argc, char **argv)
{
	unsigned long n = argc > 1 ? strtoul(argv[1], NULL, 0) : 300000;

	fixed();
	randomized(n);
	if (fails) {
		printf("modem-shm-map-test: FAIL %lu of %lu checks\n", fails, checks);
		return 1;
	}
	printf("modem-shm-map-test: PASS %lu checks\n", checks);
	return 0;
}
