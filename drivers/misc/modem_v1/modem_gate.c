// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte 6.12 modem owner gate G-CP and the boot ioctl state machine.
 * Pure decision logic shared with the host test (see modem_gate.h).
 *
 * Gate states (Documentation/crownlte/modem-1.md section 3):
 *  closed  no samsung,crownlte-g-cp (every daily DTB, the M0 trial DTB):
 *          the nodes exist and status/read ioctls work; every request that
 *          could power the CP, write the mailbox, write CP memory or the
 *          PMU is refused with -EPERM and a "G-CP closed" log line.
 *  armed   samsung,crownlte-g-cp (M1 trial DTB): the 4.9 boot protocol,
 *          except that
 *           - the BOOT window (boot loader, MAIN, NV, VSS image) may only
 *             be written while it is not secured: the mode-0 secure-boot
 *             SMC hands it to EL3 (TZASC) and only a mode-2 re-init that
 *             returns CP_NO_ERROR hands it back;
 *           - MODEM_ON, BOOT_ON, BOOT_OFF and DL_START need a CP that
 *             cal_cp_init() powered in this boot (4.9 always issued them
 *             after SECURITY_REQ; AP2CP_CFG is unpowered before that);
 *           - CP dumps (dump boot mode, dump ioctls, RAMDUMP) and CP RAM
 *             logging are refused (debug level LOW never asks, D5/D10);
 *           - if the CP status read or the cal_cp_init() sequence fails,
 *             the secure-boot SMC is skipped and every later request that
 *             could power, reset or boot the CP is refused until reboot
 *             (the CP may be partly powered: only MODEM_OFF and the
 *             shutdown path, which stop it, still run);
 *           - a stop whose reset is confirmed clears the powered and
 *             running state (the next SECURITY_REQ goes through the
 *             first-init status check again); a failed stop leaves the CP
 *             "possibly powered" and latches the same refusal as a failed
 *             init.
 *  IOCTL_MODEM_CP_UPLOAD never panics (D5): log only, in every state.
 */

#ifdef __KERNEL__
#include <linux/errno.h>
#else
#include <errno.h>
#endif

#include "modem_gate.h"
#include "include/modem_ioctl.h"

static const char *const mg_names[MG_NR_VERDICTS] = {
	[MG_ALLOW] = "allowed",
	[MG_REFUSE_CLOSED] = "G-CP closed",
	[MG_REFUSE_SECURED] = "boot window secured by EL3",
	[MG_REFUSE_NOT_POWERED] = "CP not initialised in this boot",
	[MG_REFUSE_UNSUPPORTED] = "CP dump/RAM logging not supported (debug LOW)",
	[MG_LOG_ONLY] = "log only (D5)",
	[MG_REFUSE_CP_FAILED] = "CP init failed in this boot (reboot to retry)",
};

void mg_init(struct modem_gate *g, bool dt_gcp, bool dt_readonly)
{
	g->readonly = dt_readonly;
	g->armed = dt_gcp && !dt_readonly;
	g->cp_powered = false;
	g->cp_partial = false;
	g->cp_failed = false;
	g->secured = false;
	g->refusals = 0;
}

bool mg_hw_allowed(const struct modem_gate *g)
{
	return g->armed;
}

bool mg_cp_running(const struct modem_gate *g)
{
	return g->armed && g->cp_powered;
}

bool mg_cp_stop_needed(const struct modem_gate *g)
{
	return g->armed && (g->cp_powered || g->cp_partial);
}

void mg_cp_init_begin(struct modem_gate *g)
{
	if (g->armed && !g->cp_failed)
		g->cp_partial = true;
}

void mg_cp_powered(struct modem_gate *g)
{
	if (g->armed && !g->cp_failed) {
		g->cp_powered = true;
		g->cp_partial = false;
	}
}

void mg_cp_init_failed(struct modem_gate *g)
{
	if (g->armed && !g->cp_powered)
		g->cp_failed = true;
}

void mg_cp_stopped(struct modem_gate *g)
{
	if (g->armed) {
		g->cp_powered = false;
		g->cp_partial = false;
	}
}

void mg_cp_stop_failed(struct modem_gate *g)
{
	if (g->armed && (g->cp_powered || g->cp_partial)) {
		g->cp_powered = false;
		g->cp_partial = true;
		g->cp_failed = true;
	}
}

static enum mg_verdict armed_or_closed(const struct modem_gate *g)
{
	if (!g->armed)
		return MG_REFUSE_CLOSED;
	return g->cp_failed ? MG_REFUSE_CP_FAILED : MG_ALLOW;
}

static enum mg_verdict needs_power(const struct modem_gate *g)
{
	if (!g->armed)
		return MG_REFUSE_CLOSED;
	if (g->cp_failed)
		return MG_REFUSE_CP_FAILED;
	return g->cp_powered ? MG_ALLOW : MG_REFUSE_NOT_POWERED;
}

enum mg_verdict mg_ioctl(const struct modem_gate *g, unsigned int cmd)
{
	switch (cmd) {
	/* CP power, reset and the boot handshake */
	case IOCTL_MODEM_ON:
	case IOCTL_MODEM_BOOT_ON:
	case IOCTL_MODEM_BOOT_OFF:
	case IOCTL_MODEM_DL_START:
		return needs_power(g);
	/* stopping is always allowed on an armed gate, failed init included */
	case IOCTL_MODEM_OFF:
		return g->armed ? MG_ALLOW : MG_REFUSE_CLOSED;
	case IOCTL_MODEM_RESET:
	case IOCTL_MODEM_FW_UPDATE:
	case IOCTL_MODEM_FORCE_CRASH_EXIT:
	case IOCTL_MODEM_SET_SHMEM_SRINFO:
	case IOCTL_MODEM_CLR_CP_BOOTLOG:
	/* the boot-mode/SMC details are decided by mg_xmit_boot/mg_sec_req_pre */
	case IOCTL_MODEM_XMIT_BOOT:
	case IOCTL_SECURITY_REQ:
		return armed_or_closed(g);

	/* CP crash dumps: debug level LOW never asks for them (D5) */
	case IOCTL_MODEM_DUMP_START:
	case IOCTL_MODEM_RAMDUMP_START:
	case IOCTL_SHMEM_FULL_DUMP:
	case IOCTL_VSS_FULL_DUMP:
	case IOCTL_ACPM_FULL_DUMP:
	case IOCTL_CPLOG_FULL_DUMP:
		return MG_REFUSE_UNSUPPORTED;

	case IOCTL_MODEM_CP_UPLOAD:
		return MG_LOG_ONLY;

	/*
	 * Read-only or kernel-only: STATUS, BOOT_DONE, PROTOCOL_SUSPEND/
	 * RESUME, NET_SUSPEND/RESUME, DUMP_UPDATE, RAMDUMP_STOP, SET_TX_LINK,
	 * GET_SHMEM_SRINFO, GET_CP_BOOTLOG, MIF_LOG_DUMP, CRASH_REASON,
	 * AIRPLANE_MODE, and every unknown command (4.9 returns -EINVAL).
	 */
	default:
		return MG_ALLOW;
	}
}

enum mg_verdict mg_xmit_boot(const struct modem_gate *g, u32 fw_mode)
{
	if (!g->armed)
		return MG_REFUSE_CLOSED;
	if (fw_mode != 0)	/* 1: dump boot loader into the IPC window */
		return MG_REFUSE_UNSUPPORTED;
	if (g->cp_failed)
		return MG_REFUSE_CP_FAILED;
	return g->secured ? MG_REFUSE_SECURED : MG_ALLOW;
}

enum mg_verdict mg_sec_req_pre(const struct modem_gate *g, u32 mode)
{
	if (!g->armed)
		return MG_REFUSE_CLOSED;
	switch (mode) {
	case CP_BOOT_MODE_NORMAL:
	case CP_BOOT_RE_INIT:
		return g->cp_failed ? MG_REFUSE_CP_FAILED : MG_ALLOW;
	case CP_BOOT_MODE_DUMP:
	case CP_BOOT_REQ_CP_RAM_LOGGING:
		return MG_REFUSE_UNSUPPORTED;
	default:
		/* shm_get_security_param*() reject it with -EINVAL, as 4.9 */
		return g->cp_failed ? MG_REFUSE_CP_FAILED : MG_ALLOW;
	}
}

bool mg_sec_req_unmap_boot(u32 mode)
{
	return mode == CP_BOOT_MODE_NORMAL;
}

void mg_sec_req_post(struct modem_gate *g, u32 mode, int smc_ret)
{
	if (mode == CP_BOOT_MODE_NORMAL)
		g->secured = true;	/* whatever EL3 answered */
	else if (mode == CP_BOOT_RE_INIT && smc_ret == 0)
		g->secured = false;	/* CP_NO_ERROR: EL3 released it */
}

int mg_errno(enum mg_verdict v)
{
	return (v == MG_ALLOW || v == MG_LOG_ONLY) ? 0 : -EPERM;
}

const char *mg_verdict_str(enum mg_verdict v)
{
	return (unsigned int)v < MG_NR_VERDICTS ? mg_names[v] : "?";
}

void mg_count(struct modem_gate *g, enum mg_verdict v)
{
	if (mg_errno(v))
		g->refusals++;
}

