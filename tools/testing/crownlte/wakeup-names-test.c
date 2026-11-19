// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of crownlte_trial_ws_format() (include/linux/crownlte_trial_wakeup.h,
 * int16-sleepu-r4): the trial wakeup-source names fit the 64-byte buffer of
 * ep_create_wakeup_source(), keep the registrant when the base is long,
 * sanitize comm, add "-<netlink protocol>" and "/<global tgid>" only when
 * asked, and never overrun (every n from 0 to 80 with a canary).
 */
#include <stdio.h>
#include <string.h>

#include "crownlte_trial_wakeup.h"

static int checks, fails;
#define T(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static const char *fmt(unsigned long n, const char *base, int p, const char *comm, int t, int g)
{
	static char b[128];

	memset(b, 'Z', sizeof(b));
	crownlte_trial_ws_format(b, n, base, p, comm, t, g);
	return b;
}

int main(void)
{
	char big[200];
	unsigned long n;

	T(!strcmp(fmt(64, "NETLINK", 15, "healthd", 412, 1735), "NETLINK-15:healthd:412/1735"));
	T(!strcmp(fmt(64, "NETLINK", 0, "netd", 345, 345), "NETLINK-0:netd:345"));
	T(!strcmp(fmt(64, "eventpoll", -1, "system_suspend", 118, 1200), "eventpoll:system_suspend:118/1200"));
	T(!strcmp(fmt(64, "[timerfd]", -1, "init", 7, 7), "[timerfd]:init:7"));
	/* comm: spaces, ':' kept (printable), control bytes -> '_', at most 15 */
	T(!strcmp(fmt(64, "x", -1, "a b\tc", 1, 1), "x:a_b_c:1"));
	T(!strcmp(fmt(64, "x", -1, "0123456789abcdefXYZ", 2, 2), "x:0123456789abcde:2"));
	T(!strcmp(fmt(64, "x", -1, "", 3, 3), "x::3"));
	T(!strcmp(fmt(64, "x", -1, NULL, 3, 3), "x::3"));
	T(!strcmp(fmt(64, NULL, 2, "c", 3, 3), "-2:c:3"));
	/* a long base is cut, the registrant kept, total 63 + NUL */
	memset(big, 'B', sizeof(big) - 1);
	big[sizeof(big) - 1] = 0;
	{
		const char *r = fmt(64, big, 15, "android.hardwar", 2147483647, -2147483647 - 1);
		const char *tail = "-15:android.hardwar:2147483647/-2147483648";

		T(strlen(r) == 63);
		T(!strcmp(r + 63 - strlen(tail), tail));
		T(r[0] == 'B');
	}
	/* every buffer size: NUL-terminated within n, never writes past n */
	for (n = 0; n <= 80; n++) {
		const char *r = fmt(n, big, 31, "comm_with_15chr", 99999, 4194304);

		if (n == 0) {
			T(r[0] == 'Z');
			continue;
		}
		T(memchr(r, 0, n) != NULL);
		T(r[n] == 'Z');
		T(strlen(r) <= n - 1);
	}
	/* the tail alone longer than n: the tail's start, cut */
	T(!strcmp(fmt(5, "NETLINK", 15, "healthd", 412, 412), "-15:"));
	T(fmt(0, "x", 1, "c", 1, 1)[0] == 'Z');
	crownlte_trial_ws_format(NULL, 64, "x", 1, "c", 1, 1);	/* no crash */
	printf("example: %s\n", fmt(64, "NETLINK", 15, "healthd", 412, 1735));
	printf("wakeup-names-test: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
