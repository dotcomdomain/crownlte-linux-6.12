/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte (R13 F4): a rate limit with exponential backoff that never ends a
 * function for the rest of the boot (the phone is a daily driver: lhd
 * restarts and hub resets happen over days of uptime). Pure, no locking
 * (callers serialise), host-tested in tools/testing/crownlte.
 *
 * At most `burst` requests per `window_ms`; the next one starts a backoff of
 * base_ms, doubling with every further backoff, capped at max_ms. Each
 * quiet window (one that ended below the burst) lowers the backoff level by
 * one, so after a quiet period the backoff starts at base_ms again.
 */
#ifndef __CROWNLTE_BACKOFF_H
#define __CROWNLTE_BACKOFF_H

struct crownlte_backoff {
	unsigned int burst;
	unsigned long long window_ms, base_ms, max_ms;
	unsigned long long win_start, until;
	unsigned int count, level;
};

#define CROWNLTE_BACKOFF_INIT(b, w, base, max) \
	{ .burst = (b), .window_ms = (w), .base_ms = (base), .max_ms = (max) }

/*
 * now_ms: a monotonic clock in ms (boottime). Returns 0 if the request is
 * allowed (and counted), else the backoff left in ms; *engaged is set when
 * this call started a new backoff.
 */
static inline unsigned long long crownlte_backoff_take(struct crownlte_backoff *b,
						       unsigned long long now_ms,
						       bool *engaged)
{
	unsigned long long d, idle;
	unsigned int i;

	*engaged = false;
	if (b->until) {
		if (now_ms < b->until)
			return b->until - now_ms;
		b->win_start = b->until;
		b->until = 0;
		b->count = 0;
	}
	if (now_ms >= b->win_start + b->window_ms) {
		idle = (now_ms - b->win_start) / b->window_ms;
		b->level = idle >= b->level ? 0 : b->level - (unsigned int)idle;
		b->win_start = now_ms;
		b->count = 0;
	}
	if (b->count >= b->burst) {
		d = b->base_ms;
		for (i = 0; i < b->level && d < b->max_ms; i++)
			d <<= 1;
		if (d > b->max_ms)
			d = b->max_ms;
		if (b->level < 32)
			b->level++;
		b->until = now_ms + d;
		*engaged = true;
		return d;
	}
	b->count++;
	return 0;
}

/*
 * Backoff left in ms at now_ms (0: not backing off), without counting a
 * request or changing any state (integration-8: callers that count events
 * after the fact, e.g. transfer errors, refuse new work while it is > 0).
 */
static inline unsigned long long crownlte_backoff_left(const struct crownlte_backoff *b,
						       unsigned long long now_ms)
{
	return b->until && now_ms < b->until ? b->until - now_ms : 0;
}

#endif /* __CROWNLTE_BACKOFF_H */
