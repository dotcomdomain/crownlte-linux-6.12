/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte sensor hub S2: hub session bookkeeping (Sol R4), as pure
 * functions on opaque tokens so tools/testing/crownlte can run them in
 * userspace. crownlte_shub_s2.c wraps them with the kernel objects (owner
 * = the lhd thread group's struct pid, mm = its mm_struct, both held).
 *
 * A session is one execution of the pinned lhd (thread group + address
 * space). Every open hub file holds its session. Exactly one session is
 * current. A file of any other session is stale: its I/O is refused and its
 * release touches nothing of the current session. A current session whose
 * address space has no users left (the execution exited or exec'd) is
 * retired when the next legitimate lhd asks, or by the 1 s watchdog.
 */
#ifndef __CROWNLTE_SHUB_SESSION_H
#define __CROWNLTE_SHUB_SESSION_H

struct shub_sess {
	unsigned long long id;
	const void *owner;	/* thread group of the execution */
	const void *mm;		/* its address space */
	unsigned int files;	/* open hub files of this session */
	bool retired;
};

enum shub_sess_verdict {
	SHUB_SESS_JOIN,		/* the caller is the current execution */
	SHUB_SESS_NEW,		/* no current session: start one */
	SHUB_SESS_RETIRE_NEW,	/* current execution is dead: retire, then start */
	SHUB_SESS_BUSY_OTHER,	/* another live process holds the hub */
	SHUB_SESS_BUSY_EARLIER,	/* this process exec'd; the old execution lives on */
};

/*
 * Liveness (Sol R5 #2): a session is alive only while a thread of the owning
 * thread group, not exiting, still runs on the recorded mm. Other users of
 * that mm (a CLONE_VM child after lhd exec'd, /proc readers) do not count.
 */
struct shub_thread_view {
	const void *mm;		/* the thread's current mm (NULL: none) */
	bool exiting;
};

static inline bool shub_sess_thread_keeps_alive(const void *recorded_mm,
						const void *thread_mm, bool exiting)
{
	return !exiting && thread_mm && thread_mm == recorded_mm;
}

/* threads: every thread of the owning thread group (n = 0: group gone) */
static inline bool shub_sess_alive(const void *recorded_mm,
				   const struct shub_thread_view *threads,
				   unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++)
		if (shub_sess_thread_keeps_alive(recorded_mm, threads[i].mm,
						 threads[i].exiting))
			return true;
	return false;
}

/* for an authorised candidate (owner, mm); cur_dead: !shub_sess_alive() for cur */
static inline enum shub_sess_verdict
shub_sess_decide(const struct shub_sess *cur, const void *owner, const void *mm,
		 bool cur_dead)
{
	if (!cur)
		return SHUB_SESS_NEW;
	if (cur->owner == owner && cur->mm == mm)
		return SHUB_SESS_JOIN;
	if (cur_dead)
		return SHUB_SESS_RETIRE_NEW;
	return cur->owner == owner ? SHUB_SESS_BUSY_EARLIER : SHUB_SESS_BUSY_OTHER;
}

/* file_sess NULL: a sysfs store, judged against the current session */
static inline bool shub_sess_io_ok(const struct shub_sess *cur,
				   const struct shub_sess *file_sess,
				   const void *owner, const void *mm)
{
	const struct shub_sess *s = file_sess ? file_sess : cur;

	return s && s == cur && !s->retired && s->owner == owner && s->mm == mm;
}

/* the file belongs to the current session (else it is stale) */
static inline bool shub_sess_live(const struct shub_sess *cur, const struct shub_sess *s)
{
	return s && s == cur && !s->retired;
}

/*
 * Release of one file of s. Returns true if s is the current session, so the
 * caller must tear down the transport state that file owned; false for a
 * stale file (nothing of the current session may be touched). *ended: the
 * last file of the current session closed, and *cur becomes NULL.
 */
static inline bool shub_sess_close(struct shub_sess **cur, struct shub_sess *s,
				   bool *ended)
{
	bool live = shub_sess_live(*cur, s);

	*ended = false;
	if (s->files)
		s->files--;
	if (live && !s->files) {
		*cur = (struct shub_sess *)0;
		*ended = true;
	}
	return live;
}

/* retire the current session; its files become stale */
static inline struct shub_sess *shub_sess_retire(struct shub_sess **cur)
{
	struct shub_sess *s = *cur;

	if (s) {
		s->retired = true;
		*cur = (struct shub_sess *)0;
	}
	return s;
}

/*
 * Sol R10-S2: "RX link reset owed" across mcu_power writes. A missed link
 * reset after a real chip restart breaks the sensors (the new reliable
 * sequence is rejected); a spurious one at worst admits one duplicate
 * retransmission, so an unknown state errs toward resetting.
 *   owed: sticky, under s2_power_lock (true at boot)
 *   on: the requested state; pre_ok/pre_on: LDO37 read before the write
 *   (pre_on valid only if pre_ok); post_ok/post_on: read after the write.
 * The flag is set by every off attempt (any outcome), by an on attempt that
 * does not start from a verified on, and by a failed preliminary read; it
 * is cleared only by the link reset this returns true for, which happens
 * only after an on that reads back on.
 */
static inline bool shub_power_link_step(bool *owed, bool on, bool pre_ok,
					bool pre_on, bool post_ok, bool post_on)
{
	if (!pre_ok)
		*owed = true;
	if (!on) {
		*owed = true;
		return false;
	}
	if (!(pre_ok && pre_on))
		*owed = true;
	if (post_ok && post_on && *owed) {
		*owed = false;
		return true;
	}
	return false;
}

#endif /* __CROWNLTE_SHUB_SESSION_H */
