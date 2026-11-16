// SPDX-License-Identifier: GPL-2.0
/*
 * Host harness for the TEE R1 sticky STOP enforcement windows (Sol review
 * R3-S3/S4/S5). It compiles the REAL functions, extracted from the kernel
 * sources by tools/testing/crownlte/r1-boundary-test.sh, against stubs:
 *   logging.c  log_eol(), log_char()       -> r1-logging.inc
 *   iwp.c      iwp_cmd(), iwp_open_session() -> r1-iwp.inc
 *   mcp.c      mcp_cmd_to_string(), mcp_cmd_r1_guarded(), mcp_cmd() -> r1-mcp.inc
 * The STOP latch is modelled by mc_r1_stop_check() / crownlte_tee_r1_stop().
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

void crownlte_tee_r1_stop(const char *what, const char *detail)
{
	(void)what;
	(void)detail;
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
struct nq_session { int dummy; };

static u32 notified[64];
static int n_notified;
int nq_session_notify(struct nq_session *s, u32 id, u32 payload)
{
	(void)s;
	(void)payload;
	if (n_notified < 64)
		notified[n_notified] = id;
	n_notified++;
	return 0;
}

/* mutex_lock: the hook latches STOP while "waiting" for one chosen mutex */
static struct mutex *latch_on_lock;
static void mutex_lock(struct mutex *m)
{
	if (m == latch_on_lock)
		latched = 1;
	m->held++;
	m->locks++;
}
static void mutex_unlock(struct mutex *m) { m->held--; }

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
	n_notified = 0;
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
	CHECK(ret == 0 && n_notified == 1 && notified[0] == SID_OPEN_TA, "clean GP open: ret %d notified %d", ret, n_notified);
	CHECK(!list_empty(&iwp_lctx.sessions) && s.iws_lock.held == 0, "clean GP open: list/lock");

	/* the GP open passed its first guard, then STOP latched on another CPU */
	iwp_reset(&s);
	s.iws_lock.held = 1;
	CHECK(mc_r1_stop_check("gp-open-session") == 0, "first guard refused");
	latched = 1;
	ret = iwp_open_session(&s, &op, &ta, maps, &gr);
	CHECK(ret == -EPERM, "delayed GP open: ret %d (want -EPERM)", ret);
	CHECK(n_notified == 0, "delayed GP open reached nq_session_notify (%d)", n_notified);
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
				CHECK(ret == -EPERM && n_notified == 0, "SID_OPEN_TA notified after STOP");
			else
				CHECK(ret == 0 && n_notified == 1 && notified[0] == ids[i],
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
static int mcp_notifies;
static union mcp_message *nq_get_mcp_message(void) { return &mcp_buf; }
static int mcp_notify(struct mcp_session *s) { (void)s; mcp_notifies++; return 0; }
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
	mcp_notifies = 0;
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
		CHECK(ret == 0 && mcp_notifies == 1, "cmd 0x%x clean: ret %d notifies %d", guarded[i], ret, mcp_notifies);

		/* latched before entry: refused early, the queue is not even taken
		 * (mcp_cmd() copies the response back into cmd: rebuild it) */
		mcp_reset();
		memset(&cmd, 0, sizeof(cmd));
		cmd.cmd_header.cmd_id = guarded[i];
		latched = 1;
		ret = mcp_cmd(&cmd, 0, &sid, NULL);
		CHECK(ret == -EPERM && mcp_notifies == 0 && mcp_lctx.queue_lock.locks == 0 && sentinel_intact(),
		      "cmd 0x%x latched at entry", guarded[i]);

		/* STOP latches while the command waits for queue_lock */
		mcp_reset();
		memset(&cmd, 0, sizeof(cmd));
		cmd.cmd_header.cmd_id = guarded[i];
		latch_on_lock = &mcp_lctx.queue_lock;
		ret = mcp_cmd(&cmd, 0, &sid, NULL);
		CHECK(ret == -EPERM, "cmd 0x%x latched in queue_lock wait: ret %d (want -EPERM)", guarded[i], ret);
		CHECK(mcp_notifies == 0, "cmd 0x%x latched in queue_lock wait: SWd notified", guarded[i]);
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
		CHECK(ret == 0 && mcp_notifies == 1, "cmd 0x%x refused after STOP (ret %d)", others[i], ret);
	}
}

int main(void)
{
	test_s3_logging();
	test_s4_gp_open();
	test_s5_mcp();
	printf("%s: %lu checks, %lu FAIL\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
