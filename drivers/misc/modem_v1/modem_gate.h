/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte 6.12 modem owner gate G-CP and the boot ioctl state machine
 * (Documentation/crownlte/modem-1.md section 3). Pure decision logic: no
 * hardware access, no kernel services, so the host test
 * tools/testing/crownlte/modem-gate-test.c builds this exact file.
 */

#ifndef __MODEM_GATE_H__
#define __MODEM_GATE_H__

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stdint.h>
typedef uint32_t u32;
#endif

enum mg_verdict {
	MG_ALLOW = 0,
	MG_REFUSE_CLOSED,	/* G-CP closed (M0 / any DT without the gate): -EPERM */
	MG_REFUSE_SECURED,	/* boot window owned by EL3 after the secure-boot SMC: -EPERM */
	MG_REFUSE_NOT_POWERED,	/* CP never initialised in this boot: -EPERM */
	MG_REFUSE_UNSUPPORTED,	/* CP dump / RAM logging (D5 debug LOW, D10): -EPERM */
	MG_LOG_ONLY,		/* IOCTL_MODEM_CP_UPLOAD (D5): log, return 0, no panic */
	MG_REFUSE_CP_FAILED,	/* CP status/init failed in this boot: -EPERM until reboot */
	MG_NR_VERDICTS
};

struct modem_gate {
	bool armed;		/* DT samsung,crownlte-g-cp, and not readonly */
	bool readonly;		/* DT samsung,crownlte-cp-readonly (M0) */
	bool cp_powered;	/* cal_cp_init() completed in this boot */
	bool cp_partial;	/* cal_cp_init() started and did not complete:
				 * the CP may be partly powered (stop it at
				 * shutdown) but is not running */
	bool cp_failed;		/* cal_cp_status()/cal_cp_init() failed in this
				 * boot: no further boot request until reboot */
	bool secured;		/* a mode-0 secure-boot SMC was issued and no
				 * mode-2 re-init has returned CP_NO_ERROR since */
	u32 refusals;		/* refused requests, any reason */
};

/* DT flags -> gate. Both flags set is a DT error and closes the gate. */
void mg_init(struct modem_gate *g, bool dt_gcp, bool dt_readonly);

/* @cmd: the full ioctl command word; unknown commands are MG_ALLOW (4.9 -EINVAL path) */
enum mg_verdict mg_ioctl(const struct modem_gate *g, unsigned int cmd);

/* IOCTL_MODEM_XMIT_BOOT with struct modem_firmware.mode */
enum mg_verdict mg_xmit_boot(const struct modem_gate *g, u32 fw_mode);

/* IOCTL_SECURITY_REQ: before the SMC (@mode = struct modem_sec_req.mode) */
enum mg_verdict mg_sec_req_pre(const struct modem_gate *g, u32 mode);
/* true: the BOOT window must be unmapped before this SMC (mode 0) */
bool mg_sec_req_unmap_boot(u32 mode);
/* after the SMC with its return value (smc_err_string index) */
void mg_sec_req_post(struct modem_gate *g, u32 mode, int smc_ret);
/*
 * First SECURITY_REQ that reaches the CP power-up: mg_cp_init_begin() before
 * cal_cp_init(), then mg_cp_powered() if it (or the status read showing an
 * initialised CP) succeeded, or mg_cp_init_failed() if the status read or
 * the init sequence failed; the secure-boot SMC is then skipped.
 */
void mg_cp_init_begin(struct modem_gate *g);
void mg_cp_powered(struct modem_gate *g);
void mg_cp_init_failed(struct modem_gate *g);

/*
 * CP stop (MODEM_OFF, MODEM_RESET's assert, shutdown). mg_cp_stopped(): the
 * reset was asserted and confirmed (the PMUCAL sequence waits for the CP
 * sequencer's reset state): the CP is neither running nor powered by this
 * boot any more; cp_failed and secured are kept. mg_cp_stop_failed(): the
 * sequence failed, so the CP may still be powered: it stays "possibly
 * powered" (cp_partial, so shutdown tries again), stops running, and every
 * request that could power, reset or boot it is refused until reboot.
 */
void mg_cp_stopped(struct modem_gate *g);
void mg_cp_stop_failed(struct modem_gate *g);

/* write-capable paths (mailbox, CP memory, PMU) may run */
bool mg_hw_allowed(const struct modem_gate *g);
/* a CP this boot powered up completely: INIT_END, IPC writes, PM notices */
bool mg_cp_running(const struct modem_gate *g);
/* off / reset / reboot / power-off must stop the CP: powered or partly powered */
bool mg_cp_stop_needed(const struct modem_gate *g);

/* -EPERM for every refusal, 0 for MG_ALLOW and MG_LOG_ONLY */
int mg_errno(enum mg_verdict v);
const char *mg_verdict_str(enum mg_verdict v);
void mg_count(struct modem_gate *g, enum mg_verdict v);

#endif
