// SPDX-License-Identifier: GPL-2.0
/*
 * Host fixture for the crownlte SWd log ring reader (logging_reader.h,
 * verbatim; Sol R1-S1). The shared buffer is an exact-size heap allocation
 * (ASan reports any byte read past it). A hostile "secure world" hook runs
 * after every header fetch and every message copy and rewrites the header
 * and messages, including the review's case: allocation 262144, length
 * 262132, tail 262120, length raised during the wrap and restored before
 * the next check.
 *
 * Checks: exactly 3 header fetches per drain (version, length, head); every
 * message copy lies inside the snapshot length and the allocation; no copy
 * at all for a bad snapshot; at most length/8 messages per drain; the tail
 * left behind is valid for the snapshot; and functional ordering/wrap of a
 * well-behaved writer.
 *
 * Build/run: tools/testing/crownlte/swd-log-test.sh (from the kernel tree)
 */
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;

struct mc_logmsg;
static u32 host_fetch(const u32 *p);
static void host_copy(struct mc_logmsg *dst, const u8 *src);
#define MC_LOG_FETCH32(p)	host_fetch(p)
#define MC_LOG_COPY(d, s)	host_copy((d), (s))
#include "logging_reader.h"

#define ALLOC	262144UL	/* BIT(LOG_BUF_ORDER = 6) * 4 KiB */
#define HDR	((u32)offsetof(struct mc_trace_buf, buff))
#define MAXLEN	((u32)(ALLOC - HDR))	/* 262132 */

static unsigned long checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; if (fails <= 30) { \
	printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
	if (fails > 30) { printf("FAIL: stopping after 30 failures\n"); exit(1); } } } while (0)

static struct mc_trace_buf *tb;
static unsigned long alloc_now;
static unsigned fetches, copies;
static u32 snap_len;		/* the drain's length snapshot (2nd fetch) */
static int hostile;		/* 0 none, 1 random, 2 review pattern */
static u32 restore_len;
static uint64_t rng = 0x243f6a8885a308d3ULL;

static u32 rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return (u32)(rng >> 11);
}

static u32 evil_value(void)
{
	static const u32 v[] = { 0, 4, 8, 12, 262120, 262124, 262128, 262132, 262136, 262144,
				 0x7ffffff8, 0xfffffff8, 0xffffffff, 0x80000000 };
	return rnd() % 3 ? v[rnd() % (sizeof(v) / sizeof(v[0]))] : rnd();
}

static void swd_meddle(void)
{
	switch (hostile) {
	case 1:
		if (rnd() % 2)
			tb->length = evil_value();
		if (rnd() % 2)
			tb->head = evil_value();
		if (rnd() % 8 == 0)
			tb->version = rnd() % 4;
		/* scribble a message somewhere inside the allocation */
		if (alloc_now > HDR)
			((u8 *)tb)[HDR + rnd() % (alloc_now - HDR)] = (u8)rnd();
		break;
	case 2:
		/* raise the length right after the snapshot fetched it (during the
		 * wrap), restore it after the message copy (before any re-check) */
		if (fetches >= 2 && !copies)
			tb->length = 0xfffffff0;
		else if (copies)
			tb->length = restore_len;
		break;
	}
}

static u32 host_fetch(const u32 *p)
{
	u32 v = *p;

	fetches++;
	if (fetches == 2)
		snap_len = v;
	swd_meddle();
	return v;
}

static void host_copy(struct mc_logmsg *dst, const u8 *src)
{
	long off = (long)(src - tb->buff);

	copies++;
	CHECK(off >= 0 && off % 8 == 0 && (unsigned long)off + 8 <= snap_len &&
	      HDR + (unsigned long)off + 8 <= alloc_now,
	      "copy at offset %ld outside snapshot length %u / allocation %lu", off, snap_len, alloc_now);
	if (off < 0 || HDR + (unsigned long)off + 8 > alloc_now)
		return;		/* keep running after reporting (ASan would abort) */
	memcpy(dst, src, sizeof(*dst));
	swd_meddle();
}

static unsigned emitted;
static struct mc_logmsg seen[70000];

static void emit(const struct mc_logmsg *m)
{
	if (emitted < sizeof(seen) / sizeof(seen[0]))
		seen[emitted] = *m;
	emitted++;
}

static int drain(u32 *tail)
{
	u32 v, l, h;

	fetches = copies = emitted = 0;
	snap_len = 0;
	return mc_log_drain(tb, alloc_now, tail, &v, &l, &h, emit);
}

static void fresh(unsigned long alloc)
{
	free(tb);
	tb = malloc(alloc);
	if (!tb)
		exit(2);
	memset(tb, 0, alloc);
	alloc_now = alloc;
	hostile = 0;
}

/* well-behaved writer: same wrap rule as the reader */
static void swd_write(u32 *head, u32 length, u16 n)
{
	struct mc_logmsg m = { (u16)(n & 0x0fff), (u16)(n ^ 0x5a5a), 0x1000u + n };

	memcpy(&tb->buff[*head], &m, sizeof(m));
	*head = mc_log_advance(*head, length);
	tb->head = *head;
}

static void test_functional(void)
{
	static const u32 lens[] = { 8, 16, 20, 4096, 262124, 262128, 262132 };

	for (unsigned li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
		u32 L = lens[li], head = 0, tail = 0, ring = L / 8;
		u16 n = 0, expect = 0;

		fresh(ALLOC);
		tb->version = MC_LOG_VERSION;
		tb->length = L;
		for (int round = 0; round < 5; round++) {
			/* a ring of L/8 slots holds at most L/8 - 1 unread messages */
			u32 k = (round % 2) ? ring - 1 : (ring / 3 ? ring / 3 : ring - 1);

			for (u32 i = 0; i < k; i++)
				swd_write(&head, L, n++);
			CHECK(drain(&tail) == MC_LOG_OK, "len %u round %d: drain failed", L, round);
			CHECK(fetches == 3, "len %u: %u header fetches", L, fetches);
			CHECK(tail == head, "len %u round %d: tail %u head %u", L, round, tail, head);
			CHECK(emitted == k, "len %u round %d: emitted %u want %u", L, round, emitted, k);
			for (u32 i = 0; i < emitted && i < k; i++, expect++)
				CHECK(seen[i].log_data == 0x1000u + expect && seen[i].ctrl == (expect & 0x0fff),
				      "len %u: message %u out of order", L, i);
		}
		/* empty ring: nothing emitted, still 3 fetches */
		CHECK(drain(&tail) == MC_LOG_OK && emitted == 0 && fetches == 3, "len %u: empty drain", L);
	}
}

static void test_review_case(void)
{
	u32 tail;

	/* allocation 262144, cached length 262132, tail 262120; the SWd raises the
	 * length during the wrap and restores it before the next check */
	fresh(ALLOC);
	tb->version = MC_LOG_VERSION;
	tb->length = 262132;
	tb->head = 0;
	restore_len = 262132;
	hostile = 2;
	tail = 262120;
	CHECK(drain(&tail) == MC_LOG_OK, "review case: drain failed");
	CHECK(fetches == 3, "review case: %u header fetches", fetches);
	CHECK(copies == 1 && tail == 0, "review case: copies %u tail %u (want 1, 0)", copies, tail);
	/* the length is now raised: the next drain must refuse, not read */
	tb->length = 0xfffffff0;
	tb->head = 8;
	hostile = 0;
	CHECK(drain(&tail) == MC_LOG_BAD_HEADER && copies == 0, "raised length accepted");
	/* restored: the same tail is valid again */
	tb->length = 262132;
	CHECK(drain(&tail) == MC_LOG_OK && copies == 1 && tail == 8, "restored length: copies %u tail %u",
	      copies, tail);
}

static void test_bad_snapshots(void)
{
	struct { u32 ver, len, head, tail; int want; const char *what; } c[] = {
		{ 2, 0, 0, 0, MC_LOG_BAD_HEADER, "length 0" },
		{ 2, 7, 0, 0, MC_LOG_BAD_HEADER, "length 7" },
		{ 2, MAXLEN + 1, 0, 0, MC_LOG_BAD_HEADER, "length max+1" },
		{ 2, MAXLEN + 4, 0, 0, MC_LOG_BAD_HEADER, "length max+4 (= allocation)" },
		{ 2, 0xffffffff, 0, 0, MC_LOG_BAD_HEADER, "length 0xffffffff" },
		{ 2, 4096, 4, 0, MC_LOG_BAD_HEADER, "head unaligned" },
		{ 2, 4096, 4096, 0, MC_LOG_BAD_HEADER, "head == length" },
		{ 2, 4092, 4088, 0, MC_LOG_BAD_HEADER, "head + 8 > length" },
		{ 2, 4096, 0xfffffff8, 0, MC_LOG_BAD_HEADER, "head huge" },
		{ 2, 4096, 0, 4096, MC_LOG_BAD_HEADER, "tail == length (length shrank)" },
		{ 2, 4092, 0, 4088, MC_LOG_BAD_HEADER, "tail + 8 > length" },
		{ 2, 4096, 0, 12, MC_LOG_BAD_HEADER, "tail unaligned" },
		{ 1, 4096, 8, 0, MC_LOG_BAD_VERSION, "version 1" },
		{ 3, 4096, 8, 0, MC_LOG_BAD_VERSION, "version 3" },
		{ 2, MAXLEN, MAXLEN - 4, 0, MC_LOG_BAD_HEADER, "head in the unusable tail" },
	};

	for (unsigned i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		u32 tail = c[i].tail;

		fresh(ALLOC);
		tb->version = c[i].ver;
		tb->length = c[i].len;
		tb->head = c[i].head;
		CHECK(drain(&tail) == c[i].want && copies == 0 && tail == c[i].tail,
		      "%s: result/copies/tail wrong (copies %u)", c[i].what, copies);
	}
	/* a too-small allocation is refused whatever the header says */
	{
		u32 tail = 0;

		fresh(HDR + 4);
		tb->version = 2;
		tb->length = 8;
		tb->head = 8;
		CHECK(drain(&tail) == MC_LOG_BAD_HEADER && copies == 0, "tiny allocation accepted");
		/* an allocation smaller than the header must not underflow the bound */
		alloc_now = 8;
		tb->head = 0;
		tail = 0;
		tb->length = 16;
		tb->head = 8;
		CHECK(drain(&tail) == MC_LOG_BAD_HEADER && copies == 0, "allocation below the header size accepted");
	}
}

static void test_hostile_fuzz(void)
{
	static const unsigned long allocs[] = { ALLOC, 4096, 4096 + 12, 64 + 12 };
	unsigned long drains = 0, ok = 0, total_copies = 0;

	for (unsigned ai = 0; ai < sizeof(allocs) / sizeof(allocs[0]); ai++) {
		u32 tail = 0;

		fresh(allocs[ai]);
		for (int i = 0; i < 50000; i++) {
			u32 before = tail, v, l, h;
			int r;

			hostile = 0;
			if (rnd() % 4 == 0)
				tail = evil_value();	/* also exercise a stale/foreign tail */
			before = tail;
			tb->version = rnd() % 16 ? MC_LOG_VERSION : rnd() % 4;
			tb->length = rnd() % 2 ? evil_value() : 8 * (1 + rnd() % (u32)((alloc_now - HDR) / 8));
			tb->head = rnd() % 2 ? evil_value() : 8 * (rnd() % (tb->length / 8 + 1));
			hostile = 1;
			fetches = copies = emitted = 0;
			snap_len = 0;
			r = mc_log_drain(tb, alloc_now, &tail, &v, &l, &h, emit);
			drains++;
			total_copies += copies;
			CHECK(fetches == 3, "fuzz: %u header fetches", fetches);
			if (r == MC_LOG_OK) {
				ok++;
				CHECK(l == snap_len && copies <= l / 8 && copies == emitted,
				      "fuzz: %u copies for length %u", copies, l);
				CHECK(tail % 8 == 0 && tail + 8 <= l, "fuzz: tail %u invalid for length %u", tail, l);
			} else {
				CHECK(copies == 0 && tail == before, "fuzz: refused drain copied %u / moved tail", copies);
				tail = 0;
			}
		}
	}
	printf("hostile fuzz: %lu drains, %lu accepted, %lu message copies\n", drains, ok, total_copies);
}

int main(void)
{
	test_functional();
	test_review_case();
	test_bad_snapshots();
	test_hostile_fuzz();
	free(tb);
	printf("%s: %lu checks, %lu FAIL\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
