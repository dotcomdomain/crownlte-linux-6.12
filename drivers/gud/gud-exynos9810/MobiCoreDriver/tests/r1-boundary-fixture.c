// SPDX-License-Identifier: GPL-2.0
/*
 * Host harness for the TEE R1 sticky STOP enforcement windows (Sol review
 * R3-S3/S4/S5, R4-S6). It compiles the REAL functions, extracted from the
 * kernel sources by tools/testing/crownlte/r1-boundary-test.sh, against stubs:
 *   logging.c  log_eol(), log_char()       -> r1-logging.inc
 *   nq.c       notif_queue_full/push(), nq_notifications_flush(_nolock)(),
 *              nq_session_notify(_r1)(), nq_session_state_update() -> r1-nq.inc
 *   iwp.c      iwp_cmd(), iwp_open_session() -> r1-iwp.inc
 *   mcp.c      mcp_cmd_to_string(), mcp_cmd_r1_guarded(), mcp_notify_r1(),
 *              mcp_cmd(), mcp_notify()     -> r1-mcp.inc
 * so the last step before the SWd (the NQ ring / overflow list) is real code.
 * The STOP latch is modelled by mc_r1_stop_check(), crownlte_tee_r1_stop(),
 * mc_r1_stop_admit_begin/end() (the latch lock: nothing may sleep while it
 * is held, checked in mutex_lock()) and mc_r1_stop_publish_begin/end(). A
 * trigger fired while the latch lock is held takes effect when it is
 * released (a spinning CPU), so the harness can inject one in the middle of
 * the real notif_queue_push() (its barrier macros are hooks).
 *
 * S3: a fatal SWd line latches STOP before the line is printed (also a
 *     pattern split by the 256-byte line buffer).
 * S4: a GP open that passed its first guard (gp-open-session) and is then
 *     delayed while STOP latches never reaches nq_session_notify(); the
 *     error path unwinds (session off the list, both IWS slots put, lock
 *     released); invoke/close/cancel on open sessions still go through.
 * S5: STOP latching while mcp_cmd() waits for queue_lock refuses OPEN_SESSION,
 *     CHECK_LOAD_TA and LOAD_TOKEN before the message is copied or the SWd
 *     is notified, through the normal error exit; other commands proceed.
 * S6: STOP latching while a start/load notification waits for the real
 *     notifications_mutex refuses it at NQ admission (GP open and MCP start,
 *     through their cleanup); nothing reaches the NQ ring or the overflow
 *     list; the next MCP command overwrites the never-notified buffer; a
 *     start notification admitted to the overflow list before the latch is
 *     in flight and delivered by the next flush (counted); after the latch
 *     no start notification is admitted to either; nothing sleeps under the
 *     latch lock.
 * R5-S1: a trigger injected between the in-flight observation and the ring
 *     publication of an overflow entry: every start publication that
 *     completes with STOP latched is counted, and none is counted otherwise.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <linux/types.h>
#include <linux/errno.h>	/* constants only: mcp_command_info has an "errno" member */

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;

#include "public/mc_user.h"
#include "mci/mcimcp.h"
#include "mci/mciiwp.h"
#include "mci/mcinq.h"
/* the kernel BIT() is unsigned long; mc_user.h's host fallback is a signed int */
#undef BIT
#define BIT(n) (1UL << (n))
#ifndef TEEC_SUCCESS
#define TEEC_SUCCESS 0u
#endif
#ifndef TEEC_MEMREF_TEMP_INPUT
#define TEEC_MEMREF_TEMP_INPUT 0x5
#endif

static unsigned long checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __func__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---------------- the STOP latch model */
static int latched;
static int stop_checks;
int mc_r1_stop_check(const char *what)
{
	(void)what;
	stop_checks++;
	return latched ? -EPERM : 0;
}

static int admit_held, pending_latch;
void crownlte_tee_r1_stop(const char *what, const char *detail)
{
	(void)what;
	(void)detail;
	if (admit_held)
		pending_latch = 1;	/* spins until the latch lock is released */
	else
		latched = 1;
}

/* ---------------- common kernel stubs */
#define mc_dev_devel(...) do { } while (0)
#define mc_dev_err(...) do { } while (0)
#define likely(x) (x)
#define unlikely(x) (x)
struct mutex { int held; int locks; };
struct completion { int dummy; };
struct list_head { struct list_head *next, *prev; };
typedef struct { int counter; } atomic_t;
#define atomic_inc(a) ((a)->counter++)
static void INIT_LIST_HEAD(struct list_head *h) { h->next = h->prev = h; }
static void list_add_tail(struct list_head *n, struct list_head *h)
{
	n->prev = h->prev;
	n->next = h;
	h->prev->next = n;
	h->prev = n;
}
static void list_del(struct list_head *n)
{
	n->prev->next = n->next;
	n->next->prev = n->prev;
	n->next = n->prev = NULL;
}
static int list_empty(const struct list_head *h) { return h->next == h; }
static void wait_for_completion(struct completion *c) { (void)c; }
static u64 local_clock(void) { return 0; }
static struct { pid_t pid; } cur_task = { 42 };
#define current (&cur_task)
/* mutex_lock: the hook latches STOP while "waiting" for one chosen mutex */
static struct mutex *latch_on_lock;
static int sleep_under_latch_lock;
static void mutex_lock(struct mutex *m)
{
	if (admit_held)
		sleep_under_latch_lock++;	/* a sleeping lock under the latch spinlock */
	if (m == latch_on_lock)
		latched = 1;
	m->held++;
	m->locks++;
}
static void mutex_unlock(struct mutex *m) { m->held--; }

/* ---------------- NQ (real nq.c code below) */
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define list_first_entry(head, type, member) container_of((head)->next, type, member)
static void list_del_init(struct list_head *n)
{
	n->prev->next = n->next;
	n->next->prev = n->prev;
	INIT_LIST_HEAD(n);
}
/* notif_queue_push() barriers: hooks around the ring publication */
static int inject_mid_push, late_start_publications;
static void hook_mid_push(void)
{
	if (inject_mid_push) {
		inject_mid_push = 0;
		crownlte_tee_r1_stop("inject", "between the slot write and write_cnt");
	}
}
static void hook_end_push(u32 id)
{
	if (latched && id == SID_OPEN_TA)
		late_start_publications++;	/* published with STOP already latched */
}
#define smp_mb() hook_mid_push()
#define rmb() hook_end_push(session_id)
enum nq_scheduler_commands { MC_NQ_YIELD, MC_NQ_NSIQ };
struct nq_session {
	u32 id;
	u32 payload;
	struct list_head list;
	bool r1_start;
	struct mutex mutex;
	enum nq_notif_state { NQ_NOTIF_IDLE, NQ_NOTIF_QUEUED, NQ_NOTIF_SENT, NQ_NOTIF_RECEIVED,
			      NQ_NOTIF_CONSUMED, NQ_NOTIF_DEAD } state;
	u64 cpu_clk;
	bool is_gp;
};
static int admits, admit_refusals, inflight_late;
int mc_r1_stop_admit_begin(const char *what, unsigned long *flags)
{
	(void)what;
	*flags = 0x5a;
	if (admit_held)
		printf("FAIL nested admission\n"), exit(1);
	if (latched) {
		admit_refusals++;
		return -EPERM;
	}
	admit_held = 1;
	admits++;
	return 0;
}
static void latch_lock_release(void)
{
	admit_held = 0;
	if (pending_latch) {
		pending_latch = 0;
		latched = 1;
	}
}
void mc_r1_stop_admit_end(unsigned long flags)
{
	if (!admit_held || flags != 0x5a)
		printf("FAIL admission end without begin\n"), exit(1);
	latch_lock_release();
}
bool mc_r1_stop_publish_begin(unsigned long *flags)
{
	*flags = 0x6b;
	if (admit_held)
		printf("FAIL nested latch lock\n"), exit(1);
	admit_held = 1;
	if (latched) {
		inflight_late++;
		return true;
	}
	return false;
}
void mc_r1_stop_publish_end(unsigned long flags, u32 id, bool late)
{
	(void)id;
	(void)late;
	if (!admit_held || flags != 0x6b)
		printf("FAIL publish end without begin\n"), exit(1);
	latch_lock_release();
}
#define NQ_TEST_SIZE 4
static struct {
	struct notification_queue *tx;
	struct notification_queue *rx;
} nq_q;
static unsigned char nq_mem[sizeof(struct notification_queue) + 64 * sizeof(struct notification)];
static int sched_calls;
static u32 *sched_peek, sched_peeked;
/* the SWd is poked: record what the MCP buffer holds at that moment */
static int sched_cb(enum nq_scheduler_commands c) { (void)c; sched_calls++; if (sched_peek) sched_peeked = *sched_peek; return 0; }
static struct {
	struct { struct notification_queue *tx, *rx; } nq;
	struct mutex notifications_mutex;
	struct list_head notifications;
	int (*scheduler_cb)(enum nq_scheduler_commands);
} nq_lctx;
#define l_ctx nq_lctx
#include "r1-nq.inc"
#undef l_ctx

static void nq_reset(void)
{
	memset(nq_mem, 0, sizeof(nq_mem));
	memset(&nq_lctx, 0, sizeof(nq_lctx));
	nq_lctx.nq.tx = (struct notification_queue *)nq_mem;
	nq_lctx.nq.tx->hdr.queue_size = NQ_TEST_SIZE;
	INIT_LIST_HEAD(&nq_lctx.notifications);
	nq_lctx.scheduler_cb = sched_cb;
	admits = admit_refusals = inflight_late = 0;
	late_start_publications = inject_mid_push = pending_latch = 0;
	sched_calls = 0;
	(void)nq_q;
}

/* notifications published to the SWd ring so far, and the last one's id */
static u32 nq_pushed(void) { return nq_lctx.nq.tx->hdr.write_cnt; }
static u32 nq_last_id(void)
{
	struct notification_queue *tx = nq_lctx.nq.tx;

	return tx->notification[(tx->hdr.write_cnt - 1) % tx->hdr.queue_size].session_id;
}
static void nq_session_reset(struct nq_session *n)
{
	memset(n, 0, sizeof(*n));
	n->id = SID_INVALID;
	INIT_LIST_HEAD(&n->list);
}

/* ================================================================ S3: logging */
#define LOG_LINE_SIZE 256
static struct { void *mcd; } g_ctx;
#include "r1_stop.h"
static struct {
	char line[LOG_LINE_SIZE + 1];
	u32 line_len;
	u16 prev_source;
	bool cut;
	struct mc_r1_scan r1scan;
} log_ctx;
static int prints, prints_matching, prints_matching_latched;
static char last_print[400];
static void stub_print(const char *fmt, ...);
#define dev_info(dev, ...) ((void)(dev), stub_print(__VA_ARGS__))
#include <stdarg.h>
static int print_expect_latch;	/* set by the test for the line that completes a pattern */
static void stub_print(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(last_print, sizeof(last_print), fmt, ap);
	va_end(ap);
	prints++;
	/* the print of the line that completes a pattern: was STOP already latched? */
	if (print_expect_latch) {
		prints_matching++;
		if (latched)
			prints_matching_latched++;
	}
}
#include "r1-logging.inc"
#undef dev_info

static void log_reset(void)
{
	memset(&log_ctx, 0, sizeof(log_ctx));
	latched = 0;
	prints = prints_matching = prints_matching_latched = 0;
	print_expect_latch = 0;
}

static void feed(const char *s, u16 source)
{
	while (*s)
		log_char(*s++, source, 0);
}

static void test_s3_logging(void)
{
	for (unsigned i = 0; i < MC_R1_STOP_NPAT; i++) {
		const char *p = mc_r1_stop_patterns[i];
		char line[300];
		int before;

		/* whole line: latched before its print */
		log_reset();
		snprintf(line, sizeof(line), "[srpmb] %s", p);
		feed(line, 0x7f0);
		before = prints;
		print_expect_latch = 1;
		feed("\n", 0x7f0);
		CHECK(prints == before + 1, "pattern %u: line not printed", i);
		CHECK(prints_matching == 1 && prints_matching_latched == 1,
		      "pattern %u: STOP not latched before the line was printed", i);

		/* split by the 256-byte line buffer at every position */
		for (size_t k = 1; k < strlen(p); k++) {
			char a[300], b[64];

			log_reset();
			memset(a, 'x', 256 - k);
			memcpy(a + 256 - k, p, k);
			a[256] = 0;
			snprintf(b, sizeof(b), "%s tail", p + k);
			feed(a, 0x7f0);
			/* the next char forces the cut line out: nothing to latch yet */
			before = prints;
			feed(b, 0x7f0);
			CHECK(prints == before + 1 && !latched, "pattern %u split %zu: first half", i, k);
			print_expect_latch = 1;
			prints_matching = prints_matching_latched = 0;
			feed("\n", 0x7f0);
			CHECK(prints_matching == 1 && prints_matching_latched == 1,
			      "pattern %u split at %zu: STOP not latched before the completing line was printed", i, k);
		}
	}
	/* a benign line never latches */
	log_reset();
	feed("[srpmb] RPMB partition 3 loaded\n", 0x7f0);
	CHECK(!latched && prints == 1, "benign line latched");
}

/* ================================================================ S4: GP open (IWP) */
struct iwp_session {
	struct nq_session nq_session;
	u32 sid;
	u32 slot;
	struct list_head list;
	struct completion completion;
	struct mutex iws_lock;
};
struct mcp_buffer_map { u32 type; u32 offset; u32 length; u64 phys_addr; };
struct iwp_buffer_map { int dummy; };
static struct { struct mutex sessions_lock; struct list_head sessions; } iwp_lctx;
static struct interworld_session iws_pool[8];
static int slot_puts[8];
static struct interworld_session *slot_to_iws(u32 slot) { return &iws_pool[slot]; }
static void iwp_iws_set_refs(struct interworld_session *iws, const struct iwp_buffer_map *m) { (void)iws; (void)m; }
static void iwp_iws_set_tmpref(struct interworld_session *iws, int i, const struct mcp_buffer_map *m)
{ (void)iws; (void)i; (void)m; }
static void iws_slot_put(u32 slot) { slot_puts[slot]++; }
static void iwp_iws_to_operation(struct interworld_session *iws, struct gp_operation *o) { (void)iws; (void)o; }
static int iwp_set_ret(int ret, struct gp_return *r) { (void)r; return ret; }
#define l_ctx iwp_lctx
#include "r1-iwp.inc"
#undef l_ctx

static void iwp_reset(struct iwp_session *s)
{
	memset(s, 0, sizeof(*s));
	memset(iws_pool, 0, sizeof(iws_pool));
	memset(slot_puts, 0, sizeof(slot_puts));
	memset(&iwp_lctx, 0, sizeof(iwp_lctx));
	INIT_LIST_HEAD(&iwp_lctx.sessions);
	s->slot = 1;
	iws_pool[1].command_id = 2;	/* temp slot */
	iws_pool[1].status = TEEC_SUCCESS;
	nq_reset();
	nq_session_reset(&s->nq_session);
	sched_peek = NULL;
	latched = 0;
	latch_on_lock = NULL;
}

static void test_s4_gp_open(void)
{
	struct iwp_session s;
	struct gp_operation op;
	struct mcp_buffer_map ta = { 0 };
	struct iwp_buffer_map maps[4];
	struct gp_return gr = { 0 };
	int ret;

	/* not latched: the open is notified and the session listed */
	iwp_reset(&s);
	s.iws_lock.held = 1;	/* iwp_open_session_prepare() left it held */
	ret = iwp_open_session(&s, &op, &ta, maps, &gr);
	CHECK(ret == 0 && nq_pushed() == 1 && nq_last_id() == SID_OPEN_TA, "clean GP open: ret %d pushed %u", ret, nq_pushed());
	CHECK(!list_empty(&iwp_lctx.sessions) && s.iws_lock.held == 0, "clean GP open: list/lock");

	/* the GP open passed its first guard, then STOP latched on another CPU */
	iwp_reset(&s);
	s.iws_lock.held = 1;
	CHECK(mc_r1_stop_check("gp-open-session") == 0, "first guard refused");
	latched = 1;
	ret = iwp_open_session(&s, &op, &ta, maps, &gr);
	CHECK(ret == -EPERM, "delayed GP open: ret %d (want -EPERM)", ret);
	CHECK(nq_pushed() == 0 && list_empty(&nq_lctx.notifications) && admits == 0,
	      "delayed GP open reached the NQ (%u pushed)", nq_pushed());
	CHECK(list_empty(&iwp_lctx.sessions), "delayed GP open: session left on the list");
	CHECK(slot_puts[1] == 1 && slot_puts[2] == 1, "delayed GP open: slots put %d/%d (want 1/1)",
	      slot_puts[1], slot_puts[2]);
	CHECK(s.iws_lock.held == 0, "delayed GP open: iws_lock not released");

	/* only SID_OPEN_TA is refused: open sessions still work after STOP */
	{
		static const u32 ids[] = { SID_OPEN_SESSION, SID_INVOKE_COMMAND, SID_CLOSE_SESSION,
					   SID_CANCEL_OPERATION, SID_MEMORY_REFERENCE, SID_OPEN_TA,
					   SID_REQ_TA };

		for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
			iwp_reset(&s);
			latched = 1;
			ret = iwp_cmd(&s, ids[i]);
			if (ids[i] == SID_OPEN_TA)
				CHECK(ret == -EPERM && nq_pushed() == 0, "SID_OPEN_TA notified after STOP");
			else
				CHECK(ret == 0 && nq_pushed() == 1 && nq_last_id() == ids[i],
				      "IWP 0x%x refused after STOP", ids[i]);
		}
	}
}

/* ================================================================ S5: MCP queue_lock */
struct mcp_session { struct nq_session nq_session; u32 sid; };
#define MCP_LOG_SIZE 16
static struct {
	struct mutex queue_lock;
	bool mcp_dead;
	struct mcp_session mcp_session;
	struct mutex last_mcp_cmds_mutex;
	struct mcp_command_info {
		u64 cpu_clk;
		pid_t pid;
		enum cmd_id id;
		u32 session_id;
		char uuid_str[34];
		enum state { UNUSED, PENDING, SENT, COMPLETE, FAILED } state;
		enum mcp_result result;
		int errno;
	} last_mcp_cmds[MCP_LOG_SIZE];
	int last_mcp_cmds_index;
} mcp_lctx;
static atomic_t mcp_cmds_total, mcp_cmds_get_version;
static union mcp_message mcp_buf;
static union mcp_message *nq_get_mcp_message(void) { return &mcp_buf; }
static int wait_mcp_notification(void)
{
	mcp_buf.rsp_header.rsp_id = mcp_buf.cmd_header.cmd_id | FLAG_RESPONSE;
	mcp_buf.rsp_header.result = MC_MCP_RET_OK;
	return 0;
}
#define l_ctx mcp_lctx
#include "r1-mcp.inc"
#undef l_ctx

static void mcp_reset(void)
{
	memset(&mcp_lctx, 0, sizeof(mcp_lctx));
	memset(&mcp_buf, 0xaa, sizeof(mcp_buf));
	nq_reset();
	nq_session_reset(&mcp_lctx.mcp_session.nq_session);
	mcp_lctx.mcp_session.sid = SID_MCP;
	sched_peek = &mcp_buf.cmd_header.cmd_id;
	sched_peeked = 0;
	latched = 0;
	latch_on_lock = NULL;
	stop_checks = 0;
}

static int sentinel_intact(void)
{
	const unsigned char *b = (const unsigned char *)&mcp_buf;

	for (size_t i = 0; i < sizeof(mcp_buf); i++)
		if (b[i] != 0xaa)
			return 0;
	return 1;
}

static void test_s5_mcp(void)
{
	static const enum cmd_id guarded[] = { MC_MCP_CMD_OPEN_SESSION, MC_MCP_CMD_CHECK_LOAD_TA,
					       MC_MCP_CMD_LOAD_TOKEN };
	static const enum cmd_id others[] = { MC_MCP_CMD_CLOSE_SESSION, MC_MCP_CMD_MAP, MC_MCP_CMD_UNMAP,
					      MC_MCP_CMD_SUSPEND, MC_MCP_CMD_RESUME,
					      MC_MCP_CMD_GET_MOBICORE_VERSION, MC_MCP_CMD_CLOSE_MCP };
	union mcp_message cmd;
	u32 sid = 0;
	int ret;

	/* classifier: exactly the three commands that start or load something */
	for (int id = 0; id <= 0x20; id++) {
		bool want = id == MC_MCP_CMD_OPEN_SESSION || id == MC_MCP_CMD_CHECK_LOAD_TA ||
			    id == MC_MCP_CMD_LOAD_TOKEN;

		CHECK(mcp_cmd_r1_guarded((enum cmd_id)id) == want, "classifier cmd 0x%x", id);
	}
	for (unsigned i = 0; i < 3; i++) {
		/* clean: copied and notified */
		mcp_reset();
		memset(&cmd, 0, sizeof(cmd));
		cmd.cmd_header.cmd_id = guarded[i];
		ret = mcp_cmd(&cmd, 0, &sid, NULL);
		CHECK(ret == 0 && nq_pushed() == 1, "cmd 0x%x clean: ret %d pushed %u", guarded[i], ret, nq_pushed());

		/* latched before entry: refused early, the queue is not even taken
		 * (mcp_cmd() copies the response back into cmd: rebuild it) */
		mcp_reset();
		memset(&cmd, 0, sizeof(cmd));
		cmd.cmd_header.cmd_id = guarded[i];
		latched = 1;
		ret = mcp_cmd(&cmd, 0, &sid, NULL);
		CHECK(ret == -EPERM && nq_pushed() == 0 && mcp_lctx.queue_lock.locks == 0 && sentinel_intact(),
		      "cmd 0x%x latched at entry", guarded[i]);

		/* STOP latches while the command waits for queue_lock */
		mcp_reset();
		memset(&cmd, 0, sizeof(cmd));
		cmd.cmd_header.cmd_id = guarded[i];
		latch_on_lock = &mcp_lctx.queue_lock;
		ret = mcp_cmd(&cmd, 0, &sid, NULL);
		CHECK(ret == -EPERM, "cmd 0x%x latched in queue_lock wait: ret %d (want -EPERM)", guarded[i], ret);
		CHECK(nq_pushed() == 0, "cmd 0x%x latched in queue_lock wait: SWd notified", guarded[i]);
		CHECK(sentinel_intact(), "cmd 0x%x latched in queue_lock wait: message copied to the MCP buffer",
		      guarded[i]);
		CHECK(mcp_lctx.queue_lock.held == 0 && mcp_lctx.last_mcp_cmds_mutex.held == 0,
		      "cmd 0x%x: locks not released", guarded[i]);
		CHECK(mcp_lctx.last_mcp_cmds[0].state == FAILED && mcp_lctx.last_mcp_cmds[0].errno == EPERM,
		      "cmd 0x%x: MCP log state %d errno %d (want FAILED/EPERM)", guarded[i],
		      mcp_lctx.last_mcp_cmds[0].state, mcp_lctx.last_mcp_cmds[0].errno);
		CHECK(stop_checks == 2, "cmd 0x%x: %d STOP checks (want early + after the lock)", guarded[i], stop_checks);
	}
	/* existing-state commands still pass after STOP */
	for (unsigned i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
		mcp_reset();
		latched = 1;
		memset(&cmd, 0, sizeof(cmd));
		cmd.cmd_header.cmd_id = others[i];
		ret = mcp_cmd(&cmd, 0, NULL, NULL);
		CHECK(ret == 0 && nq_pushed() == 1, "cmd 0x%x refused after STOP (ret %d)", others[i], ret);
	}
}

/* ================================================================ S6: NQ admission */
static void test_s6_nq(void)
{
	struct iwp_session s;
	struct gp_operation op;
	struct mcp_buffer_map ta = { 0 };
	struct iwp_buffer_map maps[4];
	struct gp_return gr = { 0 };
	union mcp_message cmd;
	struct nq_session other[NQ_TEST_SIZE];
	u32 sid = 0;
	int ret;

	/* GP open: iwp_cmd's own check passes, STOP latches while waiting for the
	 * real notifications_mutex: refused at NQ admission, unwound */
	iwp_reset(&s);
	s.iws_lock.held = 1;
	latch_on_lock = &nq_lctx.notifications_mutex;
	ret = iwp_open_session(&s, &op, &ta, maps, &gr);
	CHECK(ret == -EPERM, "GP open, latch in NQ lock wait: ret %d (want -EPERM)", ret);
	CHECK(admit_refusals == 1 && admits == 0, "GP open: admission refusals %d admits %d", admit_refusals, admits);
	CHECK(nq_pushed() == 0 && list_empty(&nq_lctx.notifications), "GP open: published after STOP");
	CHECK(list_empty(&iwp_lctx.sessions) && slot_puts[1] == 1 && slot_puts[2] == 1 && s.iws_lock.held == 0,
	      "GP open: cleanup after the NQ refusal");
	CHECK(nq_lctx.notifications_mutex.held == 0, "GP open: notifications_mutex not released");
	CHECK(s.nq_session.id == SID_INVALID, "GP open: session id changed before admission");

	/* MCP start: both mcp_cmd checks pass, STOP latches in the NQ lock wait */
	for (int k = 0; k < 3; k++) {
		static const enum cmd_id starts[] = { MC_MCP_CMD_OPEN_SESSION, MC_MCP_CMD_CHECK_LOAD_TA,
						      MC_MCP_CMD_LOAD_TOKEN };

		mcp_reset();
		latch_on_lock = &nq_lctx.notifications_mutex;
		memset(&cmd, 0, sizeof(cmd));
		cmd.cmd_header.cmd_id = starts[k];
		ret = mcp_cmd(&cmd, 0, &sid, NULL);
		CHECK(ret == -EPERM, "MCP 0x%x, latch in NQ lock wait: ret %d", starts[k], ret);
		CHECK(nq_pushed() == 0 && list_empty(&nq_lctx.notifications), "MCP 0x%x published after STOP", starts[k]);
		CHECK(stop_checks == 2 && admit_refusals == 1, "MCP 0x%x: checks %d refusals %d", starts[k],
		      stop_checks, admit_refusals);
		CHECK(mcp_lctx.queue_lock.held == 0 && nq_lctx.notifications_mutex.held == 0,
		      "MCP 0x%x: locks not released", starts[k]);
		CHECK(mcp_lctx.last_mcp_cmds[0].state == FAILED && mcp_lctx.last_mcp_cmds[0].errno == EPERM,
		      "MCP 0x%x: log state %d errno %d", starts[k], mcp_lctx.last_mcp_cmds[0].state,
		      mcp_lctx.last_mcp_cmds[0].errno);
		/* the never-notified message is overwritten by the next command first */
		latch_on_lock = NULL;
		memset(&cmd, 0, sizeof(cmd));
		cmd.cmd_header.cmd_id = MC_MCP_CMD_CLOSE_SESSION;
		ret = mcp_cmd(&cmd, 0, NULL, NULL);
		CHECK(ret == 0 && nq_pushed() == 1 && nq_last_id() == SID_MCP,
		      "MCP CLOSE after a refused 0x%x: ret %d pushed %u", starts[k], ret, nq_pushed());
		CHECK(sched_peeked == MC_MCP_CMD_CLOSE_SESSION,
		      "MCP buffer held 0x%x, not CLOSE, when the SWd was poked after a refused 0x%x", sched_peeked, starts[k]);
	}

	/* overflow: a start notification admitted to the overflow list before
	 * the latch is in flight; the next flush delivers it (counted) */
	iwp_reset(&s);
	for (int k = 0; k < NQ_TEST_SIZE; k++) {
		nq_session_reset(&other[k]);
		CHECK(nq_session_notify(&other[k], 0x100 + k, 0) == 0, "fill %d", k);
	}
	CHECK(notif_queue_full(), "ring not full");
	ret = iwp_cmd(&s, SID_OPEN_TA);
	CHECK(ret == 0 && !list_empty(&nq_lctx.notifications) && s.nq_session.r1_start &&
	      s.nq_session.state == NQ_NOTIF_QUEUED, "start notification not admitted to the overflow list");
	CHECK(nq_pushed() == NQ_TEST_SIZE, "overflow entry pushed early");
	latched = 1;			/* STOP latches after the admission */
	nq_lctx.nq.tx->hdr.read_cnt = nq_lctx.nq.tx->hdr.write_cnt;	/* the SWd drained the ring */
	CHECK(nq_notifications_flush(), "flush did nothing");
	CHECK(nq_pushed() == NQ_TEST_SIZE + 1 && nq_last_id() == SID_OPEN_TA && list_empty(&nq_lctx.notifications),
	      "in-flight start notification not delivered by the flush");
	CHECK(inflight_late == 1, "in-flight delivery after the latch not counted (%d)", inflight_late);

	/* overflow after the latch: neither the list nor the ring takes it */
	iwp_reset(&s);
	for (int k = 0; k < NQ_TEST_SIZE; k++) {
		nq_session_reset(&other[k]);
		nq_session_notify(&other[k], 0x100 + k, 0);
	}
	latched = 1;
	ret = nq_session_notify_r1(&s.nq_session, SID_OPEN_TA, 1, true);
	CHECK(ret == -EPERM && list_empty(&nq_lctx.notifications), "start notification queued after STOP");
	nq_lctx.nq.tx->hdr.read_cnt = nq_lctx.nq.tx->hdr.write_cnt;
	nq_notifications_flush();
	CHECK(nq_pushed() == NQ_TEST_SIZE && inflight_late == 0, "refused start notification delivered later");
	/* non-start notifications still flow after STOP (ring and overflow) */
	ret = nq_session_notify(&s.nq_session, SID_INVOKE_COMMAND, 1);
	CHECK(ret == 0 && nq_pushed() == NQ_TEST_SIZE + 1 && nq_last_id() == SID_INVOKE_COMMAND,
	      "non-start notification refused after STOP");

	/* direct: a start notification before the latch goes to the ring */
	iwp_reset(&s);
	ret = nq_session_notify_r1(&s.nq_session, SID_OPEN_TA, 1, true);
	CHECK(ret == 0 && nq_pushed() == 1 && admits == 1, "clean start notification not published");
	CHECK(sleep_under_latch_lock == 0, "%d sleeping lock(s) taken under the latch lock", sleep_under_latch_lock);
}

/* ================================================================ R5-S1: in-flight count */
static void overflow_with_admitted_start(struct iwp_session *s, struct nq_session *other)
{
	iwp_reset(s);
	for (int k = 0; k < NQ_TEST_SIZE; k++) {
		nq_session_reset(&other[k]);
		nq_session_notify(&other[k], 0x100 + k, 0);
	}
	CHECK(iwp_cmd(s, SID_OPEN_TA) == 0 && s->nq_session.r1_start, "start entry not admitted to overflow");
	nq_lctx.nq.tx->hdr.read_cnt = nq_lctx.nq.tx->hdr.write_cnt;	/* the SWd drained the ring */
}

static void test_r5_inflight(void)
{
	struct iwp_session s;
	struct nq_session other[NQ_TEST_SIZE];
	int ret;

	/* a trigger between the in-flight observation and the publication:
	 * the publication is ordered before the latch, so not counted */
	overflow_with_admitted_start(&s, other);
	inject_mid_push = 1;
	nq_notifications_flush();
	CHECK(latched, "injected trigger lost");
	CHECK(late_start_publications == inflight_late,
	      "mid-publication trigger: %d start publication(s) after STOP, %d counted",
	      late_start_publications, inflight_late);
	CHECK(late_start_publications == 0, "start entry published with STOP latched mid-publication");

	/* STOP latched before the flush: the publication is after it, counted */
	overflow_with_admitted_start(&s, other);
	latched = 1;
	nq_notifications_flush();
	CHECK(late_start_publications == 1 && inflight_late == 1,
	      "latched before the flush: %d late publication(s), %d counted", late_start_publications, inflight_late);

	/* direct admission: a trigger during the ring push waits for the latch
	 * lock, so the admitted notification is published before the latch */
	iwp_reset(&s);
	inject_mid_push = 1;
	ret = nq_session_notify_r1(&s.nq_session, SID_OPEN_TA, 1, true);
	CHECK(ret == 0 && nq_pushed() == 1 && latched && late_start_publications == 0,
	      "direct admission with a mid-push trigger: ret %d pushed %u latched %d late %d",
	      ret, nq_pushed(), latched, late_start_publications);
	CHECK(sleep_under_latch_lock == 0, "%d sleeping lock(s) taken under the latch lock", sleep_under_latch_lock);
}

int main(void)
{
	test_s3_logging();
	test_s4_gp_open();
	test_s5_mcp();
	test_s6_nq();
	test_r5_inflight();
	CHECK(sleep_under_latch_lock == 0, "%d sleeping lock(s) taken under the latch lock", sleep_under_latch_lock);
	printf("%s: %lu checks, %lu FAIL\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
