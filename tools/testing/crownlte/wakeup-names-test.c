// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of crownlte_trial_ws_format() (include/linux/crownlte_trial_wakeup.h,
 * int16-sleepu-r4): the trial wakeup-source names fit the 64-byte buffer of
 * ep_create_wakeup_source(), keep the registrant when the base is long,
 * sanitize comm (also '%', r5), add "-<netlink protocol>" and "/<global tgid>"
 * only when asked, and never overrun (every n from 0 to 80 with a canary).
 * r5: crownlte_trial_nl_ifname(), the bounded IFLA_IFNAME parser, on exact-size
 * heap buffers (ASan catches any read past @len): valid messages, the name
 * after other attributes, a nested-flag type, truncated copies, bad
 * nlmsg_len, bad rta_len, attributes past nlmsg_len, the 64-attribute cap,
 * sanitizing and truncation, and 200000 random mutations.
 */
#include <stdio.h>
#include <stdlib.h>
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

/* ------------------------------------------------ IFLA_IFNAME parser ---- */
static unsigned char msgb[1024];
static unsigned int mlen;

static void m_start(void)
{
	memset(msgb, 0, sizeof(msgb));
	mlen = 32;			/* nlmsghdr + ifinfomsg */
}

static void m_attr(unsigned short type, const void *data, unsigned short dlen)
{
	unsigned short rlen = (unsigned short)(4 + dlen);

	memcpy(msgb + mlen, &rlen, 2);
	memcpy(msgb + mlen + 2, &type, 2);
	memcpy(msgb + mlen + 4, data, dlen);
	mlen += (rlen + 3u) & ~3u;
}

static void m_end(unsigned int nlmsg_len)
{
	memcpy(msgb, &nlmsg_len, 4);
}

/* run the parser on a heap copy of exactly @len bytes */
static int ifname(unsigned int len, unsigned int total, char *name, unsigned long n)
{
	unsigned char *h = malloc(len ? len : 1);
	int r;

	memcpy(h, msgb, len);
	r = crownlte_trial_nl_ifname(h, len, total, name, n);
	free(h);
	return r;
}

static void ifname_tests(void)
{
	char name[16];
	unsigned int i, mtu = 1500;

	/* the name first, as rtnl_fill_ifinfo() writes it */
	m_start(); m_attr(3, "crownadb0", 10); m_attr(4, &mtu, 4); m_end(mlen);
	T(ifname(mlen, mlen, name, sizeof(name)) == 0 && !strcmp(name, "crownadb0"));
	/* after other attributes; a nested-flag type bit still matches */
	m_start(); m_attr(4, &mtu, 4); m_attr(0x8000 | 3, "rmnet0", 7); m_end(mlen);
	T(ifname(mlen, mlen, name, sizeof(name)) == 0 && !strcmp(name, "rmnet0"));
	/* after an attribute whose length is not a multiple of 4 (RTA_ALIGN) */
	m_start(); m_attr(1, "abcde", 5); m_attr(3, "wlan0", 6); m_end(mlen);
	T(ifname(mlen, mlen, name, sizeof(name)) == 0 && !strcmp(name, "wlan0"));
	/* the bytes copied end inside the name: -1 */
	m_start(); m_attr(4, &mtu, 4); m_attr(3, "wlan0", 6); m_end(mlen);
	T(ifname(mlen - 4, mlen, name, sizeof(name)) == -1 && !name[0]);
	/* copied less than the whole message but the name inside: ok */
	m_start(); m_attr(3, "lo", 3); m_attr(4, &mtu, 4); m_end(mlen);
	T(ifname(40, mlen, name, sizeof(name)) == 0 && !strcmp(name, "lo"));
	/* nlmsg_len too small, larger than the skb, len > total, len < 16 */
	m_start(); m_attr(3, "x0", 3); m_end(31);
	T(ifname(mlen, mlen, name, sizeof(name)) == -1);
	m_end(mlen + 4);
	T(ifname(mlen, mlen, name, sizeof(name)) == -1);
	m_end(mlen);
	T(crownlte_trial_nl_ifname(msgb, mlen, mlen - 1, name, sizeof(name)) == -1);
	T(ifname(15, mlen, name, sizeof(name)) == -1);
	/* rta_len < 4, rta_len past nlmsg_len */
	m_start(); m_attr(3, "x0", 3); { unsigned short z = 3; memcpy(msgb + 32, &z, 2); } m_end(mlen);
	T(ifname(mlen, mlen, name, sizeof(name)) == -1);
	m_start(); m_attr(3, "abcdef", 7); m_end(mlen - 4);	/* message ends inside the attribute */
	T(ifname(mlen, mlen, name, sizeof(name)) == -1);
	/* no IFLA_IFNAME, empty name */
	m_start(); m_attr(4, &mtu, 4); m_end(mlen);
	T(ifname(mlen, mlen, name, sizeof(name)) == -1);
	m_start(); m_attr(3, "", 1); m_end(mlen);
	T(ifname(mlen, mlen, name, sizeof(name)) == -1);
	/* sanitizing ('%', control, space) and truncation to n - 1 */
	m_start(); m_attr(3, "a%b c\001d", 8); m_end(mlen);
	T(ifname(mlen, mlen, name, sizeof(name)) == 0 && !strcmp(name, "a_b_c_d"));
	m_start(); m_attr(3, "0123456789abcdefghij", 21); m_end(mlen);
	T(ifname(mlen, mlen, name, sizeof(name)) == 0 && !strcmp(name, "0123456789abcde"));
	T(ifname(mlen, mlen, name, 4) == 0 && !strcmp(name, "012"));
	/* no NUL inside the attribute: stops at rta_len */
	m_start(); m_attr(3, "eth0", 4); m_attr(4, &mtu, 4); m_end(mlen);
	T(ifname(mlen, mlen, name, sizeof(name)) == 0 && !strcmp(name, "eth0"));
	/* the 64-attribute cap: the name as the 65th attribute is not found */
	m_start();
	for (i = 0; i < 64; i++)
		m_attr(4, &mtu, 4);
	m_attr(3, "late0", 6); m_end(mlen);
	T(ifname(mlen, mlen, name, sizeof(name)) == -1);
	/* NULL and zero-size output */
	T(crownlte_trial_nl_ifname(NULL, 64, 64, name, sizeof(name)) == -1);
	T(crownlte_trial_nl_ifname(msgb, 64, 64, NULL, 16) == -1);
	T(crownlte_trial_nl_ifname(msgb, 64, 64, name, 0) == -1);
	/* random mutations: any result, never a read past len (ASan) */
	srand(7);
	for (i = 0; i < 200000; i++) {
		unsigned int len, total, k;

		m_start();
		m_attr((unsigned short)(rand() % 6), "abcdefgh", (unsigned short)(rand() % 9));
		m_attr(3, "crownadb0", 10);
		m_end(mlen);
		for (k = 0; k < 4; k++)
			msgb[rand() % (mlen + 8)] = (unsigned char)rand();
		len = (unsigned int)(rand() % (mlen + 9));
		total = len + (unsigned int)(rand() % 64);
		if (ifname(len, total, name, sizeof(name)) == 0)
			T(strlen(name) > 0 && strlen(name) < sizeof(name) && !strchr(name, '%'));
	}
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
	T(!strcmp(fmt(64, "x", -1, "%s%n%x", 1, 1), "x:_s_n_x:1"));
	T(!strchr(fmt(64, "y", 0, "%%%%", 1, 1), '%'));
	/* r6: the dentry-derived base is filtered too */
	T(!strcmp(fmt(64, "status%ready", -1, "init", 1, 1), "status_ready:init:1"));
	T(!strcmp(fmt(64, "a b\tc", 0, "x", 2, 2), "a_b_c-0:x:2"));
	T(!strcmp(fmt(64, "[timerfd]", -1, "x", 3, 3), "[timerfd]:x:3"));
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
	ifname_tests();
	printf("example: %s\n", fmt(64, "NETLINK", 15, "healthd", 412, 1735));
	printf("wakeup-names-test: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
