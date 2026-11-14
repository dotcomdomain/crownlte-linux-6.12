// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of include/soc/samsung/crownlte_loglimit.h (integration-8 r1):
 * the first N routine events log, later ones do not; a summary at the first
 * quiet event, then at most once per hour while events keep coming; never
 * a summary without an event. Built by loglimit-test.sh with shim headers
 * for atomic_t, atomic64_t, ktime_get_boottime_ns() and pr_info().
 */
#include <stdio.h>
#include <string.h>

static long long fake_now_ns;
static int summaries;
static char last_summary[256];

#include "crownlte_loglimit.h"

static int fails;

#define T(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fails++; } } while (0)

int main(void)
{
	struct crownlte_loglimit l = CROWNLTE_LOGLIMIT_INIT("test events", 16);
	long long hour = 3600LL * 1000000000LL;
	int i, logged = 0;

	/* the first 16 log, no summary */
	fake_now_ns = 5LL * 1000000000LL;
	for (i = 0; i < 16; i++)
		logged += crownlte_loglimit(&l);
	T(logged == 16);
	T(summaries == 0);

	/* the 17th is quiet and prints the summary once, with the count */
	T(!crownlte_loglimit(&l));
	T(summaries == 1);
	T(strstr(last_summary, "test events: 17 since boot") != NULL);

	/* a burst of 10000 more within the hour: quiet, no further summary */
	for (i = 0; i < 10000; i++) {
		fake_now_ns += 1000000;		/* 1 ms apart: 10 s in all */
		T(!crownlte_loglimit(&l));
	}
	T(summaries == 1);

	/* just before the hour: still none; at the hour: one */
	fake_now_ns = 5LL * 1000000000LL + hour - 1;
	T(!crownlte_loglimit(&l));
	T(summaries == 1);
	fake_now_ns = 5LL * 1000000000LL + hour;
	T(!crownlte_loglimit(&l));
	T(summaries == 2);
	T(strstr(last_summary, "10019 since boot") != NULL);

	/* a quiet day without events prints nothing; the next event does */
	fake_now_ns += 24 * hour;
	T(summaries == 2);
	T(!crownlte_loglimit(&l));
	T(summaries == 3);

	/* events once a minute for 10 h: one summary per hour, never more */
	for (i = 0; i < 600; i++) {
		fake_now_ns += 60LL * 1000000000LL;
		T(!crownlte_loglimit(&l));
	}
	T(summaries == 3 + 10);

	/* first = 0: every event quiet, summary at the first */
	{
		struct crownlte_loglimit z = CROWNLTE_LOGLIMIT_INIT("zero", 0);
		int before = summaries;

		T(!crownlte_loglimit(&z));
		T(summaries == before + 1);
	}

	printf("%s loglimit: %d failed, %d summaries\n", fails ? "FAIL" : "PASS", fails, summaries);
	return fails != 0;
}
