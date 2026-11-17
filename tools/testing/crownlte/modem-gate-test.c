// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of the crownlte modem owner gate G-CP and the boot ioctl state
 * machine: builds the real drivers/misc/modem_v1/modem_gate.c and the user
 * ABI header include/modem_ioctl.h (Documentation/crownlte/modem-1.md).
 *
 *   cc -O1 -Wall -Werror -I<tree>/drivers/misc/modem_v1 \
 *      tools/testing/crownlte/modem-gate-test.c \
 *      <tree>/drivers/misc/modem_v1/modem_gate.c -o modem-gate-test
 *
 * Checks:
 *  T1 every 4.9 boot0 ioctl in every gate state against a table;
 *  T2 the 4.9 boot sequence of LOG49 (first boot, silent reset, re-init
 *     failures) through the state machine;
 *  T3 random sequences against an independent reference model, with the
 *     safety properties: nothing that writes the CP, the mailbox or the PMU
 *     is allowed with G-CP closed; XMIT_BOOT is never allowed while the
 *     BOOT window is secured; CP dumps / RAM logging never; CP_UPLOAD is
 *     log only (errno 0) in every state; after a failed CP status read
 *     or init nothing but MODEM_OFF and status/read requests is allowed,
 *     and a partly powered CP is still stopped at shutdown; a confirmed
 *     stop clears the powered/running state (keeping the latch and the
 *     secured window), a failed stop keeps the CP "possibly powered".
 * Exit status 0 = PASS. Prints "modem-gate-test: PASS <n> checks".
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include "modem_gate.h"
#include "include/modem_ioctl.h"

static unsigned long checks, fails;

#define CHECK(cond, ...) do {					\
	checks++;						\
	if (!(cond)) {						\
		fails++;					\
		if (fails < 40) {				\
			printf("FAIL %s:%d: ", __func__, __LINE__);	\
			printf(__VA_ARGS__);			\
			printf("\n");				\
		}						\
	}							\
} while (0)

/* gate states: C closed (no flags), R readonly (M0), A armed unpowered,
 * P armed powered, S armed powered + secured, B both DT flags (closed),
 * F armed, cal_cp_init() started and failed (CP partly powered),
 * Q armed, the CP status read failed (nothing powered),
 * X armed, booted, then stopped with the reset confirmed (R2 S9),
 * Y armed, booted, then the stop failed: possibly powered (R2 S8) */
enum st { ST_C, ST_R, ST_A, ST_P, ST_S, ST_B, ST_F, ST_Q, ST_X, ST_Y, NR_ST };
static const char *const stn[NR_ST] = { "closed", "readonly", "armed", "powered", "secured",
					"both-flags", "init-failed", "status-failed", "stopped",
					"stop-failed" };

static void mk(struct modem_gate *g, enum st s)
{
	switch (s) {
	case ST_C: mg_init(g, false, false); break;
	case ST_R: mg_init(g, false, true); break;
	case ST_A: mg_init(g, true, false); break;
	case ST_P: mg_init(g, true, false); mg_cp_powered(g); break;
	case ST_S: mg_init(g, true, false); mg_cp_powered(g);
		mg_sec_req_post(g, CP_BOOT_MODE_NORMAL, 0); break;
	case ST_B: mg_init(g, true, true); break;
	case ST_F: mg_init(g, true, false); mg_cp_init_begin(g); mg_cp_init_failed(g); break;
	case ST_Q: mg_init(g, true, false); mg_cp_init_failed(g); break;
	case ST_X: mg_init(g, true, false); mg_cp_init_begin(g); mg_cp_powered(g);
		mg_cp_stopped(g); break;
	case ST_Y: mg_init(g, true, false); mg_cp_init_begin(g); mg_cp_powered(g);
		mg_cp_stop_failed(g); break;
	default: break;
	}
}

#define A MG_ALLOW
#define X MG_REFUSE_CLOSED
#define N MG_REFUSE_NOT_POWERED
#define U MG_REFUSE_UNSUPPORTED
#define L MG_LOG_ONLY
#define F MG_REFUSE_CP_FAILED

static const struct {
	unsigned int cmd;
	const char *name;
	enum mg_verdict v[NR_ST];	/* C R A P S B F Q X Y */
} table[] = {
	{ IOCTL_MODEM_ON, "ON 0x19", { X, X, N, A, A, X, F, F, N, F } },
	{ IOCTL_MODEM_OFF, "OFF 0x20", { X, X, A, A, A, X, A, A, A, A } },
	{ IOCTL_MODEM_RESET, "RESET 0x21", { X, X, A, A, A, X, F, F, A, F } },
	{ IOCTL_MODEM_BOOT_ON, "BOOT_ON 0x22", { X, X, N, A, A, X, F, F, N, F } },
	{ IOCTL_MODEM_BOOT_OFF, "BOOT_OFF 0x23", { X, X, N, A, A, X, F, F, N, F } },
	{ IOCTL_MODEM_BOOT_DONE, "BOOT_DONE 0x24", { A, A, A, A, A, A, A, A, A, A } },
	{ IOCTL_MODEM_PROTOCOL_SUSPEND, "PROT_SUSPEND 0x25", { A, A, A, A, A, A, A, A, A, A } },
	{ IOCTL_MODEM_PROTOCOL_RESUME, "PROT_RESUME 0x26", { A, A, A, A, A, A, A, A, A, A } },
	{ IOCTL_MODEM_STATUS, "STATUS 0x27", { A, A, A, A, A, A, A, A, A, A } },
	{ IOCTL_MODEM_DL_START, "DL_START 0x28", { X, X, N, A, A, X, F, F, N, F } },
	{ IOCTL_MODEM_FW_UPDATE, "FW_UPDATE 0x29", { X, X, A, A, A, X, F, F, A, F } },
	{ IOCTL_MODEM_NET_SUSPEND, "NET_SUSPEND 0x30", { A, A, A, A, A, A, A, A, A, A } },
	{ IOCTL_MODEM_NET_RESUME, "NET_RESUME 0x31", { A, A, A, A, A, A, A, A, A, A } },
	{ IOCTL_MODEM_DUMP_START, "DUMP_START 0x32", { U, U, U, U, U, U, U, U, U, U } },
	{ IOCTL_MODEM_DUMP_UPDATE, "DUMP_UPDATE 0x33", { A, A, A, A, A, A, A, A, A, A } },
	{ IOCTL_MODEM_FORCE_CRASH_EXIT, "FORCE_CRASH_EXIT 0x34", { X, X, A, A, A, X, F, F, A, F } },
	{ IOCTL_MODEM_CP_UPLOAD, "CP_UPLOAD 0x35", { L, L, L, L, L, L, L, L, L, L } },
	{ IOCTL_MODEM_SET_TX_LINK, "SET_TX_LINK 0x37", { A, A, A, A, A, A, A, A, A, A } },
	{ IOCTL_MODEM_XMIT_BOOT, "XMIT_BOOT 0x40", { X, X, A, A, A, X, F, F, A, F } },
	{ IOCTL_MODEM_GET_SHMEM_SRINFO, "GET_SRINFO 0x45", { A, A, A, A, A, A, A, A, A, A } },
	{ IOCTL_MODEM_SET_SHMEM_SRINFO, "SET_SRINFO 0x46", { X, X, A, A, A, X, F, F, A, F } },
	{ IOCTL_MODEM_GET_CP_BOOTLOG, "GET_CP_BOOTLOG 0x47", { A, A, A, A, A, A, A, A, A, A } },
	{ IOCTL_MODEM_CLR_CP_BOOTLOG, "CLR_CP_BOOTLOG 0x48", { X, X, A, A, A, X, F, F, A, F } },
	{ IOCTL_MIF_LOG_DUMP, "MIF_LOG_DUMP 0x51", { A, A, A, A, A, A, A, A, A, A } },
	{ IOCTL_SECURITY_REQ, "SECURITY_REQ 0x53", { X, X, A, A, A, X, F, F, A, F } },
	{ IOCTL_SHMEM_FULL_DUMP, "SHMEM_DUMP 0x54", { U, U, U, U, U, U, U, U, U, U } },
	{ IOCTL_MODEM_CRASH_REASON, "CRASH_REASON 0x55", { A, A, A, A, A, A, A, A, A, A } },
	{ IOCTL_MODEM_AIRPLANE_MODE, "AIRPLANE 0x56", { A, A, A, A, A, A, A, A, A, A } },
	{ IOCTL_VSS_FULL_DUMP, "VSS_DUMP 0x57", { U, U, U, U, U, U, U, U, U, U } },
	{ IOCTL_ACPM_FULL_DUMP, "ACPM_DUMP 0x58", { U, U, U, U, U, U, U, U, U, U } },
	{ IOCTL_CPLOG_FULL_DUMP, "CPLOG_DUMP 0x59", { U, U, U, U, U, U, U, U, U, U } },
	{ IOCTL_MODEM_RAMDUMP_START, "RAMDUMP_START 0xce", { U, U, U, U, U, U, U, U, U, U } },
	{ IOCTL_MODEM_RAMDUMP_STOP, "RAMDUMP_STOP 0xcf", { A, A, A, A, A, A, A, A, A, A } },
	/* commands without a 4.9 handler (cbd 0x36/0x65/0xde, RIL 0x61): 4.9 -EINVAL path */
	{ _IO('o', 0x36), "cbd 0x36", { A, A, A, A, A, A, A, A, A, A } },
	{ _IO('o', 0x65), "cbd 0x65", { A, A, A, A, A, A, A, A, A, A } },
	{ _IO('o', 0xde), "cbd 0xde", { A, A, A, A, A, A, A, A, A, A } },
	{ _IO('o', 0x61), "RIL 0x61", { A, A, A, A, A, A, A, A, A, A } },
};

static void t1_table(void)
{
	struct modem_gate g;
	unsigned int i;
	int s;

	for (i = 0; i < sizeof(table) / sizeof(table[0]); i++)
		for (s = 0; s < NR_ST; s++) {
			enum mg_verdict v;

			mk(&g, s);
			v = mg_ioctl(&g, table[i].cmd);
			CHECK(v == table[i].v[s], "%s in %s: got %s want %s",
			      table[i].name, stn[s], mg_verdict_str(v),
			      mg_verdict_str(table[i].v[s]));
			CHECK(mg_errno(v) == ((v == A || v == L) ? 0 : -EPERM),
			      "%s errno", table[i].name);
		}

	/* hardware paths */
	for (s = 0; s < NR_ST; s++) {
		mk(&g, s);
		CHECK(mg_hw_allowed(&g) == (s == ST_A || s == ST_P || s == ST_S ||
					    s == ST_F || s == ST_Q || s == ST_X || s == ST_Y),
		      "hw_allowed in %s", stn[s]);
		CHECK(mg_cp_stop_needed(&g) == (s == ST_P || s == ST_S || s == ST_F || s == ST_Y),
		      "cp_stop_needed in %s", stn[s]);
		CHECK(mg_cp_running(&g) == (s == ST_P || s == ST_S),
		      "cp_running in %s", stn[s]);
	}
	/* mg_cp_powered()/mg_cp_init_begin() must not power a closed gate */
	mk(&g, ST_R);
	mg_cp_init_begin(&g);
	mg_cp_powered(&g);
	CHECK(!g.cp_powered && !g.cp_partial && !mg_cp_stop_needed(&g), "closed gate powered");
	/* nor power, or un-fail, a CP whose init failed */
	mk(&g, ST_F);
	mg_cp_powered(&g);
	mg_cp_init_begin(&g);
	CHECK(!g.cp_powered && g.cp_failed && mg_cp_stop_needed(&g) && !mg_cp_running(&g),
	      "failed init powered");
	/* a failure report after a completed init changes nothing */
	mk(&g, ST_P);
	mg_cp_init_failed(&g);
	CHECK(g.cp_powered && !g.cp_failed && mg_cp_running(&g), "failure after power");
	CHECK(mg_errno(F) == -EPERM, "cp failed errno");

	/* XMIT_BOOT and SECURITY_REQ details */
	for (s = 0; s < NR_ST; s++) {
		mk(&g, s);
		int failed = s == ST_F || s == ST_Q || s == ST_Y;

		CHECK(mg_xmit_boot(&g, 0) ==
		      (!g.armed ? X : failed ? F : (s == ST_S ? MG_REFUSE_SECURED : A)),
		      "xmit mode 0 in %s", stn[s]);
		CHECK(mg_xmit_boot(&g, 1) == (!g.armed ? X : U), "xmit dump mode in %s", stn[s]);
		CHECK(mg_sec_req_pre(&g, CP_BOOT_MODE_NORMAL) == (g.armed ? (failed ? F : A) : X),
		      "sec 0 %s", stn[s]);
		CHECK(mg_sec_req_pre(&g, CP_BOOT_RE_INIT) == (g.armed ? (failed ? F : A) : X),
		      "sec 2 %s", stn[s]);
		CHECK(mg_sec_req_pre(&g, 7) == (g.armed ? (failed ? F : A) : X), "sec 7 %s", stn[s]);
		CHECK(mg_sec_req_pre(&g, CP_BOOT_MODE_DUMP) == (g.armed ? U : X), "sec 1 %s", stn[s]);
		CHECK(mg_sec_req_pre(&g, CP_BOOT_REQ_CP_RAM_LOGGING) == (g.armed ? U : X),
		      "sec 5 %s", stn[s]);
	}
	CHECK(mg_sec_req_unmap_boot(0) && !mg_sec_req_unmap_boot(2) &&
	      !mg_sec_req_unmap_boot(1), "unmap only before mode 0");
}

/* LOG49:940-1162 first boot, then a silent reset and re-inits */
static void t2_log49(void)
{
	struct modem_gate g;
	int i;

	mg_init(&g, true, false);
	/* 20.645 GET_SHMEM_SRINFO */
	CHECK(mg_ioctl(&g, IOCTL_MODEM_GET_SHMEM_SRINFO) == A, "srinfo");
	/* SECURITY_REQ mode 2 -> cal_cp_init -> CP_NOT_WORKING (0xb) */
	CHECK(mg_ioctl(&g, IOCTL_SECURITY_REQ) == A && mg_sec_req_pre(&g, 2) == A, "sec2");
	mg_cp_powered(&g);
	mg_sec_req_post(&g, 2, 0xb);
	CHECK(!g.secured && g.cp_powered, "after first mode 2");
	/* 4 x XMIT_BOOT */
	for (i = 0; i < 4; i++)
		CHECK(mg_xmit_boot(&g, 0) == A, "xmit stage %d", i);
	/* SECURITY_REQ mode 0 -> CP_NO_ERROR */
	CHECK(mg_sec_req_pre(&g, 0) == A, "sec0");
	mg_sec_req_post(&g, 0, 0);
	CHECK(g.secured, "secured after mode 0");
	CHECK(mg_xmit_boot(&g, 0) == MG_REFUSE_SECURED, "xmit after mode 0 refused");
	/* MODEM_ON, BOOT_ON, DL_START, BOOT_OFF, CLR_CP_BOOTLOG */
	CHECK(mg_ioctl(&g, IOCTL_MODEM_ON) == A, "on");
	CHECK(mg_ioctl(&g, IOCTL_MODEM_BOOT_ON) == A, "boot_on");
	CHECK(mg_ioctl(&g, IOCTL_MODEM_DL_START) == A, "dl_start");
	CHECK(mg_ioctl(&g, IOCTL_MODEM_BOOT_OFF) == A, "boot_off");
	CHECK(mg_ioctl(&g, IOCTL_MODEM_CLR_CP_BOOTLOG) == A, "clr bootlog");

	/* silent reset: cbd restarts, mode 2 re-init returns CP_NO_ERROR */
	mg_sec_req_post(&g, 2, 0);
	CHECK(!g.secured, "re-init released the window");
	CHECK(mg_xmit_boot(&g, 0) == A, "xmit after re-init");
	mg_sec_req_post(&g, 0, 0);
	CHECK(g.secured, "secured again");

	/* re-init refused by EL3: the window stays secured */
	mg_sec_req_post(&g, 2, 0xc /* CP_ALREADY_WORKING */);
	CHECK(g.secured, "failed re-init keeps it secured");
	CHECK(mg_xmit_boot(&g, 0) == MG_REFUSE_SECURED, "xmit refused after failed re-init");
	/* a failed mode 0 still secures (EL3 may have programmed TZASC) */
	mg_init(&g, true, false);
	mg_cp_powered(&g);
	mg_sec_req_post(&g, 0, 0x13 /* CP_INVALID_CP_BASE */);
	CHECK(g.secured, "failed mode 0 counts as secured");

	/* M0: cbd's first boot ioctls are refused, status still works */
	mg_init(&g, false, true);
	CHECK(mg_ioctl(&g, IOCTL_MODEM_GET_SHMEM_SRINFO) == A, "m0 srinfo");
	CHECK(mg_ioctl(&g, IOCTL_SECURITY_REQ) == X, "m0 sec refused");
	CHECK(mg_xmit_boot(&g, 0) == X, "m0 xmit refused");
	CHECK(mg_ioctl(&g, IOCTL_MODEM_ON) == X, "m0 on refused");
	CHECK(mg_ioctl(&g, IOCTL_MODEM_STATUS) == A, "m0 status");
	CHECK(mg_ioctl(&g, IOCTL_MODEM_CP_UPLOAD) == L, "m0 cp_upload log only");

	/* M1, first SECURITY_REQ: cal_cp_init() times out (a PMUCAL wait) */
	mg_init(&g, true, false);
	CHECK(mg_sec_req_pre(&g, 2) == A, "sec2 before init");
	mg_cp_init_begin(&g);
	CHECK(mg_cp_stop_needed(&g) && !mg_cp_running(&g), "init running: stop needed, not running");
	mg_cp_init_failed(&g);
	CHECK(!g.cp_powered && g.cp_partial && g.cp_failed, "failed init state");
	CHECK(mg_sec_req_pre(&g, 2) == F && mg_sec_req_pre(&g, 0) == F, "no SMC after failed init");
	CHECK(mg_xmit_boot(&g, 0) == F, "no XMIT_BOOT after failed init");
	CHECK(mg_ioctl(&g, IOCTL_MODEM_ON) == F && mg_ioctl(&g, IOCTL_MODEM_RESET) == F &&
	      mg_ioctl(&g, IOCTL_MODEM_BOOT_ON) == F, "no boot ioctl after failed init");
	CHECK(mg_ioctl(&g, IOCTL_MODEM_OFF) == A && mg_cp_stop_needed(&g),
	      "a partly powered CP is still stopped");
	CHECK(mg_ioctl(&g, IOCTL_MODEM_STATUS) == A, "status after failed init");
	/* the status read fails before anything is written */
	mg_init(&g, true, false);
	mg_cp_init_failed(&g);
	CHECK(!mg_cp_stop_needed(&g) && mg_sec_req_pre(&g, 2) == F, "status read failure");

	/* R2 S9: a full boot, then MODEM_OFF with the reset confirmed */
	mg_init(&g, true, false);
	mg_cp_init_begin(&g);
	mg_cp_powered(&g);
	mg_sec_req_post(&g, 2, 0xb);
	mg_sec_req_post(&g, 0, 0);
	CHECK(mg_cp_running(&g) && g.secured, "booted");
	CHECK(mg_ioctl(&g, IOCTL_MODEM_OFF) == A, "off allowed");
	mg_cp_stopped(&g);
	CHECK(!g.cp_powered && !g.cp_partial && !mg_cp_running(&g) && !mg_cp_stop_needed(&g),
	      "confirmed stop: not running, nothing to stop");
	CHECK(g.secured && mg_xmit_boot(&g, 0) == MG_REFUSE_SECURED, "stop keeps the window secured");
	CHECK(mg_ioctl(&g, IOCTL_MODEM_ON) == N && mg_ioctl(&g, IOCTL_MODEM_BOOT_ON) == N,
	      "no boot handshake after a stop");
	CHECK(mg_ioctl(&g, IOCTL_SECURITY_REQ) == A && mg_sec_req_pre(&g, 2) == A,
	      "re-init after a stop goes through first init again");
	/* a stop keeps the failed-init latch */
	mg_init(&g, true, false);
	mg_cp_init_begin(&g);
	mg_cp_init_failed(&g);
	mg_cp_stopped(&g);
	CHECK(g.cp_failed && !mg_cp_stop_needed(&g) && mg_sec_req_pre(&g, 2) == F,
	      "stop after a failed init: latch kept, nothing to stop");

	/* R2 S8: the stop fails (reset not confirmed) */
	mg_init(&g, true, false);
	mg_cp_init_begin(&g);
	mg_cp_powered(&g);
	mg_cp_stop_failed(&g);
	CHECK(!mg_cp_running(&g) && mg_cp_stop_needed(&g) && g.cp_failed,
	      "failed stop: possibly powered, latched");
	CHECK(mg_ioctl(&g, IOCTL_MODEM_OFF) == A && mg_sec_req_pre(&g, 2) == F &&
	      mg_ioctl(&g, IOCTL_MODEM_RESET) == F && mg_xmit_boot(&g, 0) == F,
	      "failed stop: only another stop");
	mg_cp_powered(&g);
	CHECK(!g.cp_powered, "no power after a failed stop");
	mg_cp_stopped(&g);
	CHECK(!mg_cp_stop_needed(&g) && g.cp_failed, "a later confirmed stop clears possibly-powered");
	/* stop transitions do nothing on a closed gate or an unpowered CP */
	mg_init(&g, false, true);
	mg_cp_stop_failed(&g);
	CHECK(!g.cp_failed && !g.cp_partial, "closed gate: stop failure ignored");
	mg_init(&g, true, false);
	mg_cp_stop_failed(&g);
	CHECK(!g.cp_failed && !g.cp_partial, "unpowered: stop failure ignored");
}

/* reference model, written independently of modem_gate.c */
struct ref { int armed, powered, secured, partial, failed; };

static unsigned int rnd(void) { return (unsigned int)rand(); }

static void t3_random(void)
{
	static const unsigned int cmds[] = {
		IOCTL_MODEM_ON, IOCTL_MODEM_OFF, IOCTL_MODEM_RESET, IOCTL_MODEM_BOOT_ON,
		IOCTL_MODEM_BOOT_OFF, IOCTL_MODEM_STATUS, IOCTL_MODEM_DL_START,
		IOCTL_MODEM_DUMP_START, IOCTL_MODEM_FORCE_CRASH_EXIT, IOCTL_MODEM_CP_UPLOAD,
		IOCTL_MODEM_XMIT_BOOT, IOCTL_SECURITY_REQ, IOCTL_SHMEM_FULL_DUMP,
		IOCTL_MODEM_CLR_CP_BOOTLOG, IOCTL_MODEM_SET_SHMEM_SRINFO,
		IOCTL_MODEM_RAMDUMP_START, IOCTL_VSS_FULL_DUMP,
	};
	int seq, step;

	srand(12345);
	for (seq = 0; seq < 5000; seq++) {
		struct modem_gate g;
		struct ref r;
		int gcp = rnd() & 1, ro = !(rnd() % 3);

		mg_init(&g, gcp, ro);
		r.armed = gcp && !ro;
		r.powered = 0;
		r.secured = 0;
		r.partial = 0;
		r.failed = 0;
		for (step = 0; step < 60; step++) {
			unsigned int cmd = cmds[rnd() % (sizeof(cmds) / sizeof(cmds[0]))];
			enum mg_verdict v = mg_ioctl(&g, cmd);
			int writes = cmd != IOCTL_MODEM_STATUS && cmd != IOCTL_MODEM_CP_UPLOAD;

			if (!r.armed && writes)
				CHECK(mg_errno(v) != 0, "closed gate allowed 0x%x", cmd);
			if (r.failed && writes && cmd != IOCTL_MODEM_OFF &&
			    v != MG_REFUSE_UNSUPPORTED)
				CHECK(v == MG_REFUSE_CP_FAILED, "failed CP allowed 0x%x", cmd);
			if (cmd == IOCTL_MODEM_OFF)
				CHECK((v == MG_ALLOW) == !!r.armed, "off 0x%x", cmd);
			/* MODEM_OFF / MODEM_RESET outcomes (R2 S8/S9): 1 in 4 fails */
			if (cmd == IOCTL_MODEM_OFF && v == MG_ALLOW && (r.powered || r.partial)) {
				if (rnd() % 4 == 0) {
					mg_cp_stop_failed(&g);
					r.powered = 0;
					r.partial = 1;
					r.failed = 1;
				} else {
					mg_cp_stopped(&g);
					r.powered = 0;
					r.partial = 0;
				}
			}
			if (cmd == IOCTL_MODEM_RESET && v == MG_ALLOW && r.powered && rnd() % 4 == 0) {
				mg_cp_stop_failed(&g);
				r.powered = 0;
				r.partial = 1;
				r.failed = 1;
			}
			if (cmd == IOCTL_MODEM_CP_UPLOAD)
				CHECK(v == MG_LOG_ONLY && mg_errno(v) == 0, "cp_upload");
			if (cmd == IOCTL_MODEM_DUMP_START || cmd == IOCTL_SHMEM_FULL_DUMP ||
			    cmd == IOCTL_MODEM_RAMDUMP_START || cmd == IOCTL_VSS_FULL_DUMP)
				CHECK(v == MG_REFUSE_UNSUPPORTED, "dump 0x%x", cmd);
			if ((cmd == IOCTL_MODEM_ON || cmd == IOCTL_MODEM_BOOT_ON ||
			     cmd == IOCTL_MODEM_DL_START) && r.armed)
				CHECK((v == MG_ALLOW) == !!r.powered, "power rule 0x%x", cmd);
			if (cmd == IOCTL_MODEM_XMIT_BOOT && v == MG_ALLOW) {
				unsigned int mode = rnd() % 3;
				enum mg_verdict xv = mg_xmit_boot(&g, mode);

				CHECK((xv == MG_ALLOW) == (r.armed && !r.secured && mode == 0 && !r.failed),
				      "xmit mode %u armed %d secured %d -> %s", mode,
				      r.armed, r.secured, mg_verdict_str(xv));
			}
			if (cmd == IOCTL_SECURITY_REQ && v == MG_ALLOW) {
				unsigned int mode = rnd() % 6;
				enum mg_verdict sv = mg_sec_req_pre(&g, mode);
				int ret = (rnd() % 4) ? 0 : (int)(rnd() % 21);

				CHECK((sv == MG_ALLOW) == (mode != 1 && mode != 5),
				      "sec pre mode %u", mode);
				CHECK(!r.failed, "sec allowed after a failed init");
				if (sv == MG_ALLOW && (mode == 0 || mode == 2) && !r.powered) {
					/* first power-up: 0 status read fails, 1 init fails */
					unsigned int o = rnd() % 10;

					if (o == 0) {
						mg_cp_init_failed(&g);
						r.failed = 1;
					} else {
						mg_cp_init_begin(&g);
						r.partial = 1;
						if (o == 1) {
							mg_cp_init_failed(&g);
							r.failed = 1;
						} else {
							mg_cp_powered(&g);
							r.powered = 1;
							r.partial = 0;
						}
					}
				}
				if (sv == MG_ALLOW && (mode == 0 || mode == 2) && r.powered) {
					mg_sec_req_post(&g, mode, ret);
					if (mode == 0)
						r.secured = 1;
					else if (ret == 0)
						r.secured = 0;
				}
			}
			CHECK(g.secured == !!r.secured && g.cp_powered == !!r.powered &&
			      g.armed == !!r.armed && g.cp_partial == !!r.partial &&
			      g.cp_failed == !!r.failed, "state drift");
			CHECK(!(g.cp_powered && !g.armed), "powered while closed");
			CHECK(mg_cp_stop_needed(&g) == (r.armed && (r.powered || r.partial)),
			      "stop needed");
			CHECK(mg_cp_running(&g) == (r.armed && r.powered), "running");
		}
	}
}

int main(void)
{
	t1_table();
	t2_log49();
	t3_random();
	if (fails) {
		printf("modem-gate-test: FAIL %lu of %lu checks\n", fails, checks);
		return 1;
	}
	printf("modem-gate-test: PASS %lu checks\n", checks);
	return 0;
}
