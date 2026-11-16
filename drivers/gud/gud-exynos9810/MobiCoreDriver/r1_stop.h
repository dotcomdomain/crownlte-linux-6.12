/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte TEE R1 (Sol review R2-S3): the sticky STOP latch, pure, so the
 * host fixture (tests/r1-stop-fixture.c) uses it verbatim.
 *
 * Armed only by DT "samsung,tee-r1-stop" (the R1 trial DTBs). Once armed, the
 * first trigger latches it for the rest of the boot; there is no un-latch.
 * Latched, every new TEE open is refused at the guard entry points and again
 * as the last step before every SWd call that starts or loads something new:
 * mcp_cmd() OPEN_SESSION / CHECK_LOAD_TA / LOAD_TOKEN (before and after
 * queue_lock) and iwp_cmd() SID_OPEN_TA (GP open), and finally at NQ
 * admission (Sol R4-S6): with notifications_mutex held, the STOP check and the
 * admission of the start/load notification to the NQ ring or the overflow
 * list happen under the latch lock (mc_r1_stop_admit_begin/end), so every such
 * notification is either refused or admitted before the latch. Admitted means
 * in flight; one in the overflow list may reach the SWd after the latch (it is
 * counted in "inflight"). The SWd log scan latches before the matching line is
 * printed.
 *
 * Triggers (kernel callers of crownlte_tee_r1_stop()):
 *  - the read-only RPMB relay refused a request, a served read failed, or a
 *    request arrived during system suspend;
 *  - the UFS read-only guard refused a SECURITY PROTOCOL command;
 *  - an MCP command returned 32 (DOWNGRADE_NOT_AUTHORIZED);
 *  - a forwarded SWd log line contains one of mc_r1_stop_patterns[].
 * The runner (rom-ram tee-t3-run.c) scans kmsg for the same SWd patterns.
 */
#ifndef MC_R1_STOP_H
#define MC_R1_STOP_H

/* SWd log text (sec driver SRPMB client, CryptoManager; tee-rollback-rpmb.md 1.2) */
static const char *const mc_r1_stop_patterns[] = {
	"check magic fail",
	"Initialized magic number",
	"partition ctx loading fail",
	"RPMB work is out of retry_cnt",
	"read data error in LDFW",
	"write error in LDFW",
	"error in CryptoManager F/W",
	"exceed maximum SMC retry count",
};
#define MC_R1_STOP_NPAT	(sizeof(mc_r1_stop_patterns) / sizeof(mc_r1_stop_patterns[0]))
/* longest pattern; a line cut by the 256-byte line buffer keeps this much */
#define MC_R1_STOP_CARRY	31

#define MC_R1_STOP_REASON	96

struct mc_r1_stop {
	bool armed;
	bool latched;
	unsigned int triggers;		/* trigger events while armed, first included */
	unsigned int refused;		/* opens refused while latched */
	unsigned int inflight;		/* start notifications admitted before the
					 * latch and delivered after it (NQ overflow) */
	char reason[MC_R1_STOP_REASON];	/* the first trigger, never overwritten */
};

/* Index of the first pattern contained in @text, or -1. */
static inline int mc_r1_stop_match(const char *text)
{
	for (unsigned int i = 0; i < MC_R1_STOP_NPAT; i++)
		if (strstr(text, mc_r1_stop_patterns[i]))
			return (int)i;
	return -1;
}

/*
 * One forwarded SWd line. @cut: the line was cut by the line buffer, not
 * ended by the SWd, so its tail is carried into the next scan of the same
 * source (a pattern split across the cut still matches).
 */
struct mc_r1_scan {
	char carry[MC_R1_STOP_CARRY + 1];
	unsigned int source;
	bool have_carry;
};

static inline int mc_r1_stop_scan(struct mc_r1_scan *sc, unsigned int source,
				  const char *line, bool cut)
{
	char buf[MC_R1_STOP_CARRY + 257];
	size_t ll = strlen(line), cl = 0;
	int hit;

	if (sc->have_carry && sc->source == source) {
		cl = strlen(sc->carry);
		memcpy(buf, sc->carry, cl);
	}
	if (ll > sizeof(buf) - 1 - cl)
		ll = sizeof(buf) - 1 - cl;
	memcpy(buf + cl, line, ll);
	buf[cl + ll] = 0;
	hit = mc_r1_stop_match(buf);
	sc->have_carry = cut;
	sc->source = source;
	if (cut) {
		size_t tl = strlen(line), k = tl > MC_R1_STOP_CARRY ? MC_R1_STOP_CARRY : tl;

		memcpy(sc->carry, line + tl - k, k);
		sc->carry[k] = 0;
	}
	return hit;
}

/* Returns true when this call latched (first trigger while armed). */
static inline bool mc_r1_stop_latch(struct mc_r1_stop *s, const char *what,
				    const char *detail)
{
	if (!s->armed)
		return false;
	s->triggers++;
	if (s->latched)
		return false;
	s->latched = true;
	snprintf(s->reason, sizeof(s->reason), "%s: %s", what, detail);
	return true;
}

/* true: refuse this new open (armed and latched); counts the refusal. */
static inline bool mc_r1_stop_refuses(struct mc_r1_stop *s)
{
	if (!s->armed || !s->latched)
		return false;
	s->refused++;
	return true;
}

/*
 * An admitted start/load notification leaves the NQ overflow list: if the
 * latch is set by now it was admitted before the latch (admission and latch
 * are ordered by the latch lock) and is in flight; count it.
 */
static inline bool mc_r1_stop_note_inflight(struct mc_r1_stop *s)
{
	if (!s->armed || !s->latched)
		return false;
	s->inflight++;
	return true;
}

#endif /* MC_R1_STOP_H */
