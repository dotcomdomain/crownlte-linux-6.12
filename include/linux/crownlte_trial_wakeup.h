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
 * <comm> bytes outside 0x21..0x7e become '_' (at most 15 are used).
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
		c[i] = (comm[i] > 0x20 && comm[i] < 0x7f) ? comm[i] : '_';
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
	if (bl)
		memcpy(buf, base, bl);
	memcpy(buf + bl, tail, tl + 1);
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
