// SPDX-License-Identifier: GPL-2.0
/*
 * Host fixture for the crownlte TEE R1 sticky STOP latch (r1_stop.h,
 * verbatim; Sol review R2-S3):
 *  - every SWd pattern matches in context; near misses do not;
 *  - a pattern split at every position across a line-buffer cut still
 *    matches (same source); a real line end or another source does not
 *    join lines;
 *  - not armed: no trigger latches, nothing is refused;
 *  - armed: each kernel trigger kind latches; every open kind is refused
 *    afterwards; later triggers never change the first reason; nothing
 *    un-latches (10000 refusals later still latched).
 * Build/run: tools/testing/crownlte/r1-stop-test.sh (from the kernel tree)
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "r1_stop.h"

static unsigned long checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; if (fails <= 30) { \
	printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
	if (fails > 30) { printf("FAIL: stopping after 30 failures\n"); exit(1); } } } while (0)

/* the kernel's trigger calls, as made by the callers */
static const struct { const char *what, *detail; } triggers[] = {
	{ "rpmb relay refused", "wsm-get-write-counter" },
	{ "rpmb relay refused", "wsm-write-data" },
	{ "rpmb relay refused", "wsm-unknown-type" },
	{ "rpmb relay refused", "read-bad-length" },
	{ "rpmb relay refused", "frame-key-programming" },
	{ "rpmb relay refused", "frame-counter-read" },
	{ "rpmb relay refused", "frame-auth-write" },
	{ "rpmb relay refused", "frame-result-read" },
	{ "rpmb relay refused", "frame-dev-config" },
	{ "rpmb relay refused", "frame-other" },
	{ "rpmb relay", "read failed" },
	{ "rpmb relay", "request during system suspend" },
	{ "ufs guard", "refused a SECURITY PROTOCOL command" },
	{ "mcp", "result 32 DOWNGRADE_NOT_AUTHORIZED" },
	{ "swd log", "check magic fail" },
};
#define NTRIG (sizeof(triggers) / sizeof(triggers[0]))

/* every guarded open: guard entry points and the MCP boundary */
static const char *const opens[] = {
	"open-session", "gp-open-session", "open-trustlet", "admin-load-driver",
	"admin-load-check", "mcp-open-session", "mcp-check-load-ta",
};
#define NOPEN (sizeof(opens) / sizeof(opens[0]))

static void test_match(void)
{
	static const char *const misses[] = {
		"check magic ok", "magic fail", "check  magic fail", "CHECK MAGIC FAIL",
		"Initialized magic", "partition ctx loading ok", "RPMB work is out of retry",
		"read data error", "write error in LDF", "error in CryptoManager",
		"exceed maximum SMC retry", "open session: res 32/ret -1", "",
	};
	/* the SWd strings (tee-rollback-rpmb.md 1.2) that must stop the stage */
	static const char *const required[] = {
		"[srpmb] check magic fail", "[srpmb] Initialized magic number to RPMB",
		"[srpmb] partition ctx loading fail", "[srpmb] RPMB work is out of retry_cnt",
		"[srpmb] read data error in LDFW F/W", "[srpmb] write error in LDFW F/W",
		"RPMB: error in CryptoManager F/W", "RPMB: exceed maximum SMC retry count",
	};
	char line[300];

	for (unsigned int i = 0; i < sizeof(required) / sizeof(required[0]); i++)
		CHECK(mc_r1_stop_match(required[i]) >= 0, "required SWd line not matched: %s", required[i]);
	for (unsigned int i = 0; i < MC_R1_STOP_NPAT; i++) {
		snprintf(line, sizeof(line), "[srpmb] %s (ret 0x3)", mc_r1_stop_patterns[i]);
		CHECK(mc_r1_stop_match(line) == (int)i, "pattern %u not matched in context", i);
		CHECK(mc_r1_stop_match(mc_r1_stop_patterns[i]) == (int)i, "pattern %u alone", i);
		CHECK(strlen(mc_r1_stop_patterns[i]) <= MC_R1_STOP_CARRY + 1,
		      "pattern %u longer than the carry", i);
	}
	for (unsigned int i = 0; i < sizeof(misses) / sizeof(misses[0]); i++)
		CHECK(mc_r1_stop_match(misses[i]) == -1, "near miss matched: %s", misses[i]);
}

static void test_scan_cut(void)
{
	unsigned long splits = 0;

	for (unsigned int i = 0; i < MC_R1_STOP_NPAT; i++) {
		const char *p = mc_r1_stop_patterns[i];
		size_t pl = strlen(p);

		for (size_t k = 1; k < pl; k++) {
			char l1[257], l2[257];
			struct mc_r1_scan sc = { 0 };
			size_t pad = 256 - k;

			/* a full 256-byte buffer ending in the first k pattern bytes */
			memset(l1, 'x', pad);
			memcpy(l1 + pad, p, k);
			l1[256] = 0;
			snprintf(l2, sizeof(l2), "%s tail", p + k);
			splits++;
			CHECK(mc_r1_stop_scan(&sc, 0x7f0, l1, true) == -1, "pattern %u: half matched", i);
			CHECK(mc_r1_stop_scan(&sc, 0x7f0, l2, false) == (int)i,
			      "pattern %u split at %zu across a cut not matched", i, k);
			/* not carried over a real line end */
			memset(&sc, 0, sizeof(sc));
			mc_r1_stop_scan(&sc, 0x7f0, l1, false);
			CHECK(mc_r1_stop_scan(&sc, 0x7f0, l2, false) == -1 || strstr(l2, p),
			      "pattern %u joined across a real line end", i);
			/* not carried to another source */
			memset(&sc, 0, sizeof(sc));
			mc_r1_stop_scan(&sc, 0x7f0, l1, true);
			CHECK(mc_r1_stop_scan(&sc, 0x123, l2, false) == -1 || strstr(l2, p),
			      "pattern %u joined across sources", i);
			/* the carry is consumed: a third line does not see it again */
			memset(&sc, 0, sizeof(sc));
			mc_r1_stop_scan(&sc, 0x7f0, l1, true);
			mc_r1_stop_scan(&sc, 0x7f0, "unrelated", false);
			CHECK(mc_r1_stop_scan(&sc, 0x7f0, l2, false) == -1 || strstr(l2, p),
			      "pattern %u: stale carry", i);
		}
	}
	printf("scan: %lu split positions\n", splits);
}

static void test_unarmed(void)
{
	struct mc_r1_stop s = { 0 };

	for (unsigned int t = 0; t < NTRIG; t++)
		CHECK(!mc_r1_stop_latch(&s, triggers[t].what, triggers[t].detail), "unarmed latched");
	for (unsigned int o = 0; o < NOPEN; o++)
		CHECK(!mc_r1_stop_refuses(&s), "unarmed refused %s", opens[o]);
	CHECK(!s.latched && !s.triggers && !s.refused, "unarmed state changed");
}

static void test_each_trigger(void)
{
	for (unsigned int t = 0; t < NTRIG; t++) {
		struct mc_r1_stop s = { .armed = true };
		char want[MC_R1_STOP_REASON];

		for (unsigned int o = 0; o < NOPEN; o++)
			CHECK(!mc_r1_stop_refuses(&s), "trigger %u: refused %s before the latch", t, opens[o]);
		CHECK(mc_r1_stop_latch(&s, triggers[t].what, triggers[t].detail), "trigger %u did not latch", t);
		snprintf(want, sizeof(want), "%s: %s", triggers[t].what, triggers[t].detail);
		CHECK(s.latched && !strcmp(s.reason, want), "trigger %u reason '%s'", t, s.reason);
		for (unsigned int o = 0; o < NOPEN; o++)
			CHECK(mc_r1_stop_refuses(&s), "trigger %u: %s allowed after the latch", t, opens[o]);
		CHECK(s.refused == NOPEN, "trigger %u: refused count %u", t, s.refused);
		/* later triggers: no new latch, first reason kept */
		for (unsigned int u = 0; u < NTRIG; u++)
			CHECK(!mc_r1_stop_latch(&s, triggers[u].what, triggers[u].detail),
			      "trigger %u relatched by %u", t, u);
		CHECK(!strcmp(s.reason, want) && s.triggers == 1 + NTRIG, "trigger %u: reason/triggers changed", t);
		/* no un-latch, however long it runs */
		for (int k = 0; k < 10000; k++)
			if (!mc_r1_stop_refuses(&s)) {
				CHECK(0, "trigger %u: un-latched after %d refusals", t, k);
				break;
			}
		CHECK(s.latched, "trigger %u: latch cleared", t);
	}
}

static void test_swd_trigger_path(void)
{
	/* what log_eol() does: scan, then latch with the matched pattern */
	for (unsigned int i = 0; i < MC_R1_STOP_NPAT; i++) {
		struct mc_r1_stop s = { .armed = true };
		struct mc_r1_scan sc = { 0 };
		char line[257];
		int hit;

		snprintf(line, sizeof(line), "[srpmb] %s", mc_r1_stop_patterns[i]);
		hit = mc_r1_stop_scan(&sc, 0x7f0, line, false);
		if (hit >= 0)
			mc_r1_stop_latch(&s, "swd log", mc_r1_stop_patterns[hit]);
		CHECK(s.latched && mc_r1_stop_refuses(&s), "SWd pattern %u did not stop opens", i);
	}
	{
		struct mc_r1_stop s = { .armed = true };
		struct mc_r1_scan sc = { 0 };

		if (mc_r1_stop_scan(&sc, 0x7f0, "[srpmb] RPMB partition 3 loaded", false) >= 0)
			mc_r1_stop_latch(&s, "swd log", "?");
		CHECK(!s.latched, "a benign SWd line latched");
	}
}

/* Sol R4-S6: an admitted start notification delivered from the NQ overflow
 * list counts as in flight only when the latch is set by then */
static void test_inflight(void)
{
	struct mc_r1_stop s = { 0 };

	CHECK(!mc_r1_stop_note_inflight(&s) && !s.inflight, "unarmed counted in flight");
	s.armed = true;
	CHECK(!mc_r1_stop_note_inflight(&s) && !s.inflight, "counted in flight before the latch");
	mc_r1_stop_latch(&s, "mcp", "result 32 DOWNGRADE_NOT_AUTHORIZED");
	CHECK(mc_r1_stop_note_inflight(&s) && mc_r1_stop_note_inflight(&s) && s.inflight == 2,
	      "in-flight deliveries after the latch not counted (%u)", s.inflight);
	CHECK(s.latched && !s.refused, "in-flight accounting changed the latch or the refusals");
}

static void test_long_reason(void)
{
	struct mc_r1_stop s = { .armed = true };
	char big[400];

	memset(big, 'q', sizeof(big) - 1);
	big[sizeof(big) - 1] = 0;
	CHECK(mc_r1_stop_latch(&s, "x", big), "long reason did not latch");
	CHECK(strlen(s.reason) == MC_R1_STOP_REASON - 1, "reason not bounded (%zu)", strlen(s.reason));
}

int main(void)
{
	test_match();
	test_scan_cut();
	test_unarmed();
	test_each_trigger();
	test_swd_trigger_path();
	test_long_reason();
	test_inflight();
	printf("%s: %lu checks, %lu FAIL\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
