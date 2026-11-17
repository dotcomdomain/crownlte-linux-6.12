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
	MG_NR_VERDICTS
};

struct modem_gate {
	bool armed;		/* DT samsung,crownlte-g-cp, and not readonly */
	bool readonly;		/* DT samsung,crownlte-cp-readonly (M0) */
	bool cp_powered;	/* cal_cp_init() ran in this boot */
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
/* cal_cp_init() ran (first SECURITY_REQ that reached the SMC) */
void mg_cp_powered(struct modem_gate *g);

/* write-capable paths (mailbox, CP memory, PMU) may run */
bool mg_hw_allowed(const struct modem_gate *g);
/* reboot / power-off must stop the CP (modem_shutdown) */
bool mg_cp_stop_needed(const struct modem_gate *g);

/* -EPERM for every refusal, 0 for MG_ALLOW and MG_LOG_ONLY */
int mg_errno(enum mg_verdict v);
const char *mg_verdict_str(enum mg_verdict v);
void mg_count(struct modem_gate *g, enum mg_verdict v);

/*
 * Make @s (buffer of @n bytes) a printable, NUL-terminated string in place:
 * stops at the first NUL, maps control and non-ASCII bytes to '.', keeps
 * '\n'; always writes a terminator inside @n. Returns the string length.
 */
unsigned int mg_sanitize_text(char *s, unsigned int n);

#endif
