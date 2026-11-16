/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte TEE R1 (Sol R1-S1): the SWd log ring reader, pure, so the host
 * fixture (tests/log-reader-fixture.c) uses it verbatim.
 *
 * The trace buffer header (version, length, head) and the messages live in
 * memory the secure world writes at any time; it is untrusted. Each drain:
 *  - fetches version, length and head exactly once (MC_LOG_FETCH32) into a
 *    snapshot and validates the snapshot together with the NWd-owned tail;
 *  - wraps with the snapshot length only;
 *  - copies a whole message (MC_LOG_COPY, 8 bytes) into a local struct
 *    before anything looks at it, and only when the message lies inside the
 *    snapshot length, which itself lies inside the allocation;
 *  - emits at most one buffer's worth of messages.
 * The SWd may change the header or a message at any time: that can only
 * garble log text, never move a read outside the allocation.
 */
#ifndef MC_LOGGING_READER_H
#define MC_LOGGING_READER_H

/* Supported log buffer version */
#define MC_LOG_VERSION			2

struct mc_logmsg {
	u16	ctrl;		/* Type and format of data */
	u16	source;		/* Unique value for each event source */
	u32	log_data;	/* Value, if any */
};

/* MobiCore internal trace buffer structure. */
struct mc_trace_buf {
	u32	version;	/* version of trace buffer */
	u32	length;		/* length of buff */
	u32	head;		/* last write position */
	u8	buff[];		/* start of the log buffer */
};

#ifndef MC_LOG_FETCH32
#define MC_LOG_FETCH32(p)	READ_ONCE(*(p))
#endif
#ifndef MC_LOG_COPY
#define MC_LOG_COPY(dst, src)	memcpy((dst), (src), sizeof(struct mc_logmsg))
#endif

#define MC_LOG_MSG	((u32)sizeof(struct mc_logmsg))

enum mc_log_drain_result {
	MC_LOG_OK = 0,
	MC_LOG_BAD_VERSION = -1,
	MC_LOG_BAD_HEADER = -2,
};

/*
 * Snapshot check. @alloc: bytes of the shared allocation (header included).
 * Every position the drain will read is a message boundary p with
 * p + MC_LOG_MSG <= length <= alloc - header.
 */
static inline int mc_log_snapshot_ok(u32 length, u32 head, u32 tail,
				     unsigned long alloc)
{
	unsigned long max;

	if (alloc < offsetof(struct mc_trace_buf, buff) + MC_LOG_MSG)
		return 0;
	max = alloc - offsetof(struct mc_trace_buf, buff);
	return length >= MC_LOG_MSG && length <= max &&
	       !(head % MC_LOG_MSG) && head <= length - MC_LOG_MSG &&
	       !(tail % MC_LOG_MSG) && tail <= length - MC_LOG_MSG;
}

/* Next read position, from the snapshot length only. */
static inline u32 mc_log_advance(u32 tail, u32 length)
{
	tail += MC_LOG_MSG;
	/* Wrap over if no space left for a complete message */
	if (tail > length - MC_LOG_MSG)
		tail = 0;
	return tail;
}

/*
 * Drain messages from *tail up to the head snapshot, at most one buffer's
 * worth. *tail is updated only on MC_LOG_OK. @emit gets a private copy.
 * On any other result the caller stops forwarding for good.
 */
static inline int mc_log_drain(const struct mc_trace_buf *tb, unsigned long alloc,
			       u32 *tail_io, u32 *v_out, u32 *len_out, u32 *head_out,
			       void (*emit)(const struct mc_logmsg *msg))
{
	const u32 version = MC_LOG_FETCH32(&tb->version);
	const u32 length = MC_LOG_FETCH32(&tb->length);
	const u32 head = MC_LOG_FETCH32(&tb->head);
	u32 tail = *tail_io, budget;

	*v_out = version;
	*len_out = length;
	*head_out = head;
	if (version != MC_LOG_VERSION)
		return MC_LOG_BAD_VERSION;
	if (!mc_log_snapshot_ok(length, head, tail, alloc))
		return MC_LOG_BAD_HEADER;
	budget = length / MC_LOG_MSG;
	while (tail != head && budget) {
		struct mc_logmsg msg;

		/* tail + MC_LOG_MSG <= length <= alloc - header (invariant) */
		MC_LOG_COPY(&msg, &tb->buff[tail]);
		emit(&msg);
		tail = mc_log_advance(tail, length);
		budget--;
	}
	*tail_io = tail;
	return MC_LOG_OK;
}

#endif /* MC_LOGGING_READER_H */
