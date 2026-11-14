/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Read-only view of the Yama ptrace scope (kernel.yama.ptrace_scope) for
 * in-kernel policy checks: 0 classic, 1 relational, 2 admin-only
 * (CAP_SYS_PTRACE), 3 no attach. Used by the crownlte sensor hub driver,
 * which refuses to talk to the hub unless same-uid ptrace is impossible.
 */
#ifndef _LINUX_YAMA_H
#define _LINUX_YAMA_H

#ifdef CONFIG_SECURITY_YAMA
int yama_ptrace_scope(void);
#else
static inline int yama_ptrace_scope(void)
{
	return 0;
}
#endif

#endif /* _LINUX_YAMA_H */
