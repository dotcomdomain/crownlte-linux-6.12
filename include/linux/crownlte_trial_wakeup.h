/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte trial diagnostic (int16-sleepu-r4): identify the epoll wakeup
 * source that aborts a suspend. CONFIG_CROWNLTE_TRIAL_WAKEUP_NAMES builds it;
 * it acts only when DT /chosen has crownlte,trial-wakeup-names (trial DTBs
 * only, never a daily DTB). Then fs/eventpoll.c names
 *   the per-epoll source  "eventpoll:<comm>:<tgid>[/<global tgid>]"
 *   each item's source    "<dentry>[-<netlink protocol>]:<comm>:<tgid>[/<global tgid>]"
 * after the task that registered it (epoll_ctl), e.g. "NETLINK-15:healthd:412/1735",
 * and net/netlink/af_netlink.c logs netlink deliveries during a system
 * suspend's device phases. Without the property the names are the
 * unchanged "eventpoll" and dentry names.
 */
#ifndef _LINUX_CROWNLTE_TRIAL_WAKEUP_H
#define _LINUX_CROWNLTE_TRIAL_WAKEUP_H

#ifdef __KERNEL__
#include <linux/jump_label.h>
#include <linux/kernel.h>
#include <linux/string.h>
#endif

/*
 * Pure (host-tested, tools/testing/crownlte/wakeup-names-test.sh): @buf =
 * "<base>[-<nlproto>]:<comm>:<tgid>[/<gtgid>]" in at most @n bytes, NUL
 * included. <base> is shortened first, so the registrant always shows;
 * bytes outside 0x21..0x7e, and '%', become '_' in <comm> (at most 15 are
 * used) and, r6 (Sol R2-S13), in <base> too (a dentry name such as a FIFO
 * "status%ready"); the names end up in log text, never use one as a format.
 * @nlproto < 0: not a netlink socket. "/<gtgid>" only when it differs from
 * @tgid (the registrant runs in another PID namespace). @base must not
 * overlap @buf.
 */
static inline void crownlte_trial_ws_format(char *buf, unsigned long n, const char *base,
					    int nlproto, const char *comm, int tgid, int gtgid)
{
	char tail[64], c[16], g[16];
	unsigned long i, tl, bl;

	if (!buf || !n)
		return;
	for (i = 0; comm && comm[i] && i < sizeof(c) - 1; i++)
		c[i] = (comm[i] > 0x20 && comm[i] < 0x7f && comm[i] != '%') ? comm[i] : '_';
	c[i] = 0;
	g[0] = 0;
	if (gtgid != tgid)
		snprintf(g, sizeof(g), "/%d", gtgid);
	if (nlproto >= 0)
		snprintf(tail, sizeof(tail), "-%d:%s:%d%s", nlproto, c, tgid, g);
	else
		snprintf(tail, sizeof(tail), ":%s:%d%s", c, tgid, g);
	tl = strlen(tail);
	if (tl >= n) {
		snprintf(buf, n, "%s", tail);
		return;
	}
	bl = base ? strlen(base) : 0;
	if (bl > n - 1 - tl)
		bl = n - 1 - tl;
	for (i = 0; i < bl; i++)
		buf[i] = (base[i] > 0x20 && base[i] < 0x7f && base[i] != '%') ? base[i] : '_';
	memcpy(buf + bl, tail, tl + 1);
}

/*
 * Pure (host-tested): the IFLA_IFNAME of an RTM_NEWLINK/RTM_DELLINK message
 * (struct nlmsghdr 16 bytes, struct ifinfomsg 16 bytes, then rtattrs, all
 * host-endian). @msg holds the first @len bytes of a buffer of @total bytes
 * (the skb). nlmsg_len must lie in 32..@total; each attribute needs
 * rta_len >= 4 and must end within nlmsg_len, and IFLA_IFNAME must end within
 * @len; at most 64 attributes are looked at. @name gets at most @n - 1 bytes,
 * bytes outside 0x21..0x7e and '%' as '_'. 0, or -1 (no valid name in the
 * bytes given). Reads the name from the message, so it works for a device
 * already unlisted (RTM_DELLINK) and needs no netns lookup.
 */
static inline int crownlte_trial_nl_ifname(const unsigned char *msg, unsigned long len,
					   unsigned long total, char *name, unsigned long n)
{
	unsigned int nlmsg_len;
	unsigned short rlen, rtype;
	unsigned long off, end, i, k = 0;
	int steps = 0;

	if (!name || !n)
		return -1;
	name[0] = 0;
	if (!msg || len < 16 || len > total)
		return -1;
	memcpy(&nlmsg_len, msg, 4);
	if (nlmsg_len < 32 || nlmsg_len > total)
		return -1;
	end = nlmsg_len < len ? nlmsg_len : len;
	for (off = 32; off + 4 <= end && steps < 64; steps++) {
		memcpy(&rlen, msg + off, 2);
		memcpy(&rtype, msg + off + 2, 2);
		if (rlen < 4 || off + rlen > nlmsg_len)
			return -1;
		if ((rtype & 0x3fff) == 3) {	/* IFLA_IFNAME, NLA_TYPE_MASK */
			if (off + rlen > len)
				return -1;
			for (i = 4; i < rlen && k + 1 < n && msg[off + i]; i++, k++)
				name[k] = (msg[off + i] > 0x20 && msg[off + i] < 0x7f &&
					   msg[off + i] != '%') ? (char)msg[off + i] : '_';
			name[k] = 0;
			return k ? 0 : -1;
		}
		off += ((unsigned long)rlen + 3) & ~3UL;
	}
	return -1;
}

#ifdef __KERNEL__
#ifdef CONFIG_CROWNLTE_TRIAL_WAKEUP_NAMES
DECLARE_STATIC_KEY_FALSE(crownlte_trial_wakeup_names);
static inline bool crownlte_trial_wakeup_names_on(void)
{
	return static_branch_unlikely(&crownlte_trial_wakeup_names);
}
#else
static inline bool crownlte_trial_wakeup_names_on(void)
{
	return false;
}
#endif
#endif
#endif
