/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte audio stage A2 guard (drivers/soc/samsung/exynos9810-abox-a2.c).
 *
 * A device whose DT node has samsung,abox-a2-guard = <&abox_a2> (the ABOX
 * SysMMU, the ABOX itself) calls exynos9810_abox_a2_guard() first thing in
 * its probe, before it touches a register inside pd-aud. 0: the A2 gate
 * armed and verified the CL0 watchdog deadline (no-deadline gate,
 * integration-8: verified the CL0 watchdog running with the reset
 * enabled), saw pd-aud on in the PMU
 * and took the AUD clocks through the clock framework; -EPROBE_DEFER: the
 * gate has not got that far yet; any other error: the gate refused, the
 * device must not come up in this boot. Without the A2 driver the stub
 * refuses, so a guarded device never comes up unguarded.
 *
 * Audio stage A5 (Documentation/crownlte/audio-a5.md): with
 * samsung,abox-a2-service in the ABOX node, a passed A2 self-test is
 * followed by one more firmware boot that is kept running (the "service").
 * The ABOX ASoC driver (sound/soc/samsung/crownlte/) is its only client:
 * it sends IPC, receives the firmware's non-system messages, reads and
 * writes the ABOX SFR and maps its PCM buffers into A2's IOMMU domain, all
 * through the calls below, which refuse whenever a DSP access may be
 * stalled in the SysMMU or the service is not running.
 */
#ifndef __SOC_SAMSUNG_EXYNOS9810_ABOX_A2_H
#define __SOC_SAMSUNG_EXYNOS9810_ABOX_A2_H

#include <linux/atomic.h>
#include <linux/errno.h>
#include <linux/types.h>
#include <linux/workqueue.h>

struct device;

/*
 * integration-8 r2 (Sol R1-S2): a bounded pd-aud access section. Under the
 * no-deadline gate nothing else bounds an access inside pd-aud (CMU_AUD
 * clock reads/enables, SysMMU registers): a bus stall on one CPU leaves the
 * watchdog petted from the others. begin() arms a timeout on another online
 * CPU and keeps the caller on its CPU (migrate_disable()) until end(); if
 * end() has not run when it expires, the boot ends through the existing
 * final stop (CL0 watchdog stop, else the diagnostic restart, else an
 * orderly reboot). One atomic state decides between end() and the timeout
 * (ARMED -> DONE or ARMED -> FIRED), so it never fires after a completed
 * section; end() also cancels the timeout synchronously. Process context
 * only; the caller serialises the use of one slot. A caller that is
 * already migration-disabled (the pinned A2 worker, and what it calls)
 * keeps its own pin (integration-10). No caller takes the CPU hotplug
 * lock: the timeout is armed by an IPI on the target CPU itself, which is
 * online while the IPI runs, so a later offline migrates the timer
 * (int10 r1, Sol R1-S4). With the trial gate (its deadline bounds
 * everything) both are no-ops.
 */
enum {
	EXYNOS9810_A2_BOUND_IDLE,
	EXYNOS9810_A2_BOUND_ARMED,
	EXYNOS9810_A2_BOUND_DONE,
	EXYNOS9810_A2_BOUND_FIRED,
};

struct exynos9810_a2_bound {
	struct delayed_work work;
	atomic_t state;
	const char *what;
	unsigned int ms;
	int cpu;		/* the guarded section's CPU */
	bool init, active;
	bool pinned;		/* int10: caller already migration-disabled */
};


/* one ABOX_IPC_MSG (4.9 include/sound/samsung/abox_ipc.h): tx_ack - tx */
#define ABOX_SVC_MSG_SIZE	0x2fc

enum abox_svc_state {
	ABOX_SVC_OFF,		/* not requested in DT */
	ABOX_SVC_PENDING,	/* A2 self-test or the service boot not done yet */
	ABOX_SVC_RUNNING,	/* firmware booted, resumed and kept running */
	ABOX_SVC_FAILED,	/* refused, failed, SysMMU fault state, or shut down */
	/*
	 * int10 r1 (Sol R1-S1): system suspend stopped the DSP (no stream was
	 * open). At resume the state goes PENDING and the service boots again
	 * (the same boot path); RUNNING fires started() again.
	 */
	ABOX_SVC_SUSPENDED,
};

struct abox_svc_client {
	/*
	 * Called from the ABOX GIC hard IRQ for every firmware message that
	 * is not an A2 system message (IPC id != IPC_SYSTEM) and for the
	 * system messages ABOX_REPORT_COMPONENT (0xc0) and
	 * ABOX_REPORT_COMPONENT_CONTROL (0xc3). @msg is a CPU copy of the
	 * whole ABOX_SVC_MSG_SIZE bytes. Must not sleep.
	 */
	void (*rx)(struct abox_svc_client *c, const void *msg);
	/*
	 * Optional. Called once when the service leaves PENDING/RUNNING/
	 * SUSPENDED for good (firmware fault, SysMMU hold, failed boot or
	 * resume boot, shutdown), from any
	 * context (also the ABOX or SysMMU IRQ), under the A2 service lock:
	 * must not sleep and must not call back into the svc API. Every svc
	 * call refuses from then on; the client stops its streams.
	 */
	void (*failed)(struct abox_svc_client *c);
	/*
	 * Optional (A5b). Called when the service goes PENDING -> RUNNING
	 * while the client is attached (at the bring-up, and again after every
	 * system resume), under the A2 service lock from the A2 worker: must
	 * not sleep and must not call back into the svc API (queue a work). A
	 * client attached later sees RUNNING in exynos9810_abox_svc_state().
	 */
	void (*started)(struct abox_svc_client *c);
	/*
	 * Optional (int10 r1, system suspend). Called by the ABOX's PM
	 * callbacks while the service runs, in process context with no A2
	 * lock held (it may sleep; it must not call the svc API). @check:
	 * only report. Returns -EBUSY while a PCM stream or a UAIF is open
	 * (4.9: an open PCM holds the ABOX runtime PM and abox_pm_notifier()
	 * aborts the suspend); nothing changes then. With !@check and 0 the
	 * client has committed: opens refused, register writes cached, the
	 * values the firmware loses kept for the replay at the next started().
	 * Without this callback the service is suspended unconditionally.
	 */
	int (*suspend)(struct abox_svc_client *c, bool check);
	/*
	 * Optional (int10 r2). Whether the client can serve streams: 1 yes
	 * (after started(): register cache synced, config and firmware values
	 * replayed); 0 not yet; -ESHUTDOWN never in this boot (service failed,
	 * audio quarantined); another -errno: its last start attempt failed and
	 * is being retried. Any context but hard IRQ, no A2 lock held.
	 */
	int (*ready)(struct abox_svc_client *c);
};

#ifdef CONFIG_EXYNOS9810_ABOX_A2
int exynos9810_abox_a2_guard(struct device *consumer);
void exynos9810_abox_a2_bound_begin(struct exynos9810_a2_bound *b, const char *what,
				    unsigned int ms);
void exynos9810_abox_a2_bound_end(struct exynos9810_a2_bound *b);

/* @abox: the "samsung,exynos9810-abox-boot" device; @why may be NULL */
enum abox_svc_state exynos9810_abox_svc_state(struct device *abox, const char **why);
int exynos9810_abox_svc_attach(struct device *abox, struct abox_svc_client *c);
void exynos9810_abox_svc_detach(struct device *abox, struct abox_svc_client *c);
/* sleeps; sends @len <= ABOX_SVC_MSG_SIZE bytes (zero padded), SGI = ipcid */
int exynos9810_abox_svc_ipc(struct device *abox, const void *msg, size_t len);
/* ABOX SFR (0x17c50000), offsets below 0x3000, 32-bit aligned */
int exynos9810_abox_svc_sfr_read(struct device *abox, u32 off, u32 *val);
int exynos9810_abox_svc_sfr_update(struct device *abox, u32 off, u32 mask, u32 val);
/* PCM windows 0x91000000..0x92ffffff only, page aligned */
int exynos9810_abox_svc_map(struct device *abox, unsigned long iova, phys_addr_t pa,
			    size_t size);
void exynos9810_abox_svc_unmap(struct device *abox, unsigned long iova, size_t size);
/* copy from firmware memory as the DSP sees it: SRAM (< sram size) or DRAM window */
int exynos9810_abox_svc_fw_read(struct device *abox, u32 addr, void *dst, size_t len);
#else
static inline int exynos9810_abox_a2_guard(struct device *consumer)
{
	return -ENODEV;
}
static inline void exynos9810_abox_a2_bound_begin(struct exynos9810_a2_bound *b,
						  const char *what, unsigned int ms)
{
}
static inline void exynos9810_abox_a2_bound_end(struct exynos9810_a2_bound *b)
{
}

static inline enum abox_svc_state exynos9810_abox_svc_state(struct device *abox,
							    const char **why)
{
	if (why)
		*why = "A2 not built";
	return ABOX_SVC_FAILED;
}

static inline int exynos9810_abox_svc_attach(struct device *abox, struct abox_svc_client *c)
{
	return -ENODEV;
}

static inline void exynos9810_abox_svc_detach(struct device *abox, struct abox_svc_client *c)
{
}

static inline int exynos9810_abox_svc_ipc(struct device *abox, const void *msg, size_t len)
{
	return -ENODEV;
}

static inline int exynos9810_abox_svc_sfr_read(struct device *abox, u32 off, u32 *val)
{
	return -ENODEV;
}

static inline int exynos9810_abox_svc_sfr_update(struct device *abox, u32 off, u32 mask,
						 u32 val)
{
	return -ENODEV;
}

static inline int exynos9810_abox_svc_map(struct device *abox, unsigned long iova,
					  phys_addr_t pa, size_t size)
{
	return -ENODEV;
}

static inline void exynos9810_abox_svc_unmap(struct device *abox, unsigned long iova,
					     size_t size)
{
}

static inline int exynos9810_abox_svc_fw_read(struct device *abox, u32 addr, void *dst,
					      size_t len)
{
	return -ENODEV;
}
#endif

#endif /* __SOC_SAMSUNG_EXYNOS9810_ABOX_A2_H */
