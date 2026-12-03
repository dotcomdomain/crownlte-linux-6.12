/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Exynos9810 diagnostic MAX77705 USB-C path switch: write accounting, so the
 * read-only battery monitor can report every MAX77705 write since boot.
 */
#ifndef __LINUX_SOC_SAMSUNG_EXYNOS9810_MAX77705_MUIC_H
#define __LINUX_SOC_SAMSUNG_EXYNOS9810_MAX77705_MUIC_H

#include <linux/errno.h>
#include <linux/types.h>

/*
 * int15 hook: a consumer of the MAX77705 USB-C MCU events (for a later
 * charger driver: 4.9 runs AFC/QC/PD negotiation through the MCU command
 * results and the PD messages). No consumer exists in int15.
 *
 * Ownership. The USB-C driver (exynos9810-max77705-muic.c, I2C 0x25) is the
 * only reader of the MCU's event and status registers and the only user of
 * its command channel; a consumer must never access them itself:
 *  - UIC_INT 0x02, CC_INT 0x03, PD_INT 0x04, VDM_INT 0x05: clear-on-read
 *    latches. Read by the USB-C poll (tc_poll(): the poll work or the
 *    threaded G-USBC-IRQ handler) every poll; the path switch reads them
 *    only in its probe, before the USB-C part exists. A second reader would
 *    steal events from the owner (and the owner from it).
 *  - CC_STATUS0 0x0a, CC_STATUS1 0x0b, PD_STATUS0 0x0c, PD_STATUS1 0x0d,
 *    BC_STATUS 0x08: read by the poll (BC_STATUS by the path-switch poll
 *    and the sleep arbiter).
 *  - AP_DATAOUT0 0x21 .. AP_DATAOUT32 0x41 (command) and AP_DATAIN0 0x51 ..
 *    (result): the path switch's CONTROL1 command (opcode 0x06) uses them;
 *    with a consumer registered the poll reads the result window when
 *    UIC_INT APCmdResI is latched. Both run under the owner's command lock
 *    (struct s9p_muic.cmd_lock), so a result is read for the command that
 *    raised it. A later command-submit API (HV/AFC/PDO work) must go
 *    through the owner: the same lock as muic_set_path(), an opcode
 *    allow-list behind a new charger owner gate, the result matched by its
 *    opcode echo; nothing of that exists in int15.
 *  - UIC_INT_M 0x0e, CC_INT_M 0x0f, PD_INT_M 0x10, VDM_INT_M 0x11 and the
 *    top-level INTSRC_MASK (0x66:0x23): written only by the owner (gate
 *    G-USBC-IRQ). A consumer may ask for one bit only: UIC_INT_M APCmdResI
 *    (@cmd_irq below). Everything else it gets by polling latency.
 *
 * Events. One call of @event per USB-C poll whose four latch reads saw
 * anything set (the poll period: 100 ms as a VBUS source, 500 ms
 * otherwise, 2 s backup with G-USBC-IRQ serving; or at once from the
 * interrupt). Process context, no owner lock held: the callback may sleep
 * and may call exynos9810_max77705_usbc_register()/_unregister() itself.
 * Calls are serialised and in poll order. exynos9810_max77705_usbc_unregister()
 * from any other context waits until a running callback has returned; after
 * it returns @event is never called again for that consumer, so the
 * consumer may free it then (from inside its own callback: once the callback
 * has returned). Every event belongs to the registration that was active
 * when its poll began: an event still queued when that consumer unregisters
 * or is replaced (also from inside a callback) is discarded, never handed to
 * the next consumer.
 */
#define EXYNOS9810_MAX77705_UIC_APCMDRESI	0x80	/* UIC_INT bit 7 */
#define EXYNOS9810_MAX77705_PD_PDMSGI		0x80	/* PD_INT bit 7 */
#define EXYNOS9810_MAX77705_CMD_RESULT_LEN	32	/* AP_DATAIN0 0x51 .. 0x70 */

struct exynos9810_max77705_usbc_event {
	/* the four clear-on-read latches as this poll read them */
	u8 uic_int, cc_int, pd_int, vdm_int;
	/* bit 0..3: that latch's read failed (reported 0); bit 4: PD_STATUS0 */
	u8 failed;
	/* PD_STATUS0 (the PDMsg code) when PD_INT PDMsgI was latched, else -1 */
	int pd_msg;
	/*
	 * UIC_INT APCmdResI latched: bytes read into @cmd_result (> 0), or a
	 * negative errno (read failed); 0 when not latched. @cmd_result[0] is
	 * the opcode echo (the owner's CONTROL1 path switch, opcode 0x06,
	 * produces results too: filter on it).
	 */
	int cmd_len;
	u8 cmd_result[EXYNOS9810_MAX77705_CMD_RESULT_LEN];
	/* events dropped (queue overflow) right before this one */
	unsigned int dropped;
};

struct exynos9810_max77705_usbc_consumer {
	void (*event)(const struct exynos9810_max77705_usbc_event *ev,
		      void *data);
	void *data;
	/*
	 * Ask for UIC_INT_M APCmdResI unmasked, so a command result raises the
	 * MCU interrupt. Applied only while G-USBC-IRQ is armed and its
	 * interrupt is serving; the owner saves the mask before its first
	 * write, reads every write back, and restores it exactly at
	 * unregister, remove, shutdown and when the interrupt stops serving
	 * (storm). Without it results arrive at the poll period.
	 */
	bool cmd_irq;
};

#if IS_ENABLED(CONFIG_EXYNOS9810_DIAGNOSTIC_MUIC)
/* Number of I2C write transactions the MUIC driver issued since boot. */
int exynos9810_max77705_muic_write_count(void);
/*
 * int15: the shared CHG_CNFG lock (CNFG_00, CNFG_02): the one lock around
 * every read-modify-write of the charger's CNFG_00 (0x69 reg 0xb7) and
 * CNFG_02 (0x69 reg 0xb9), from the read through the write to the
 * read-back, the byte written computed from the read made under it. The
 * USB-C driver takes it for its boost (CNFG_00 OTG|BOOST, CNFG_02 OTG_ILIM
 * 7:6); every other writer of these registers (the battery monitor's
 * G-CHG-RESTART CNFG_00 CHG bit, a charger driver's CNFG_02 CHG_CC 5:0) must
 * take it too, or two RMWs can interleave and one loses the other's bits.
 * A leaf lock: nothing else is taken while it is held (only the I2C
 * adapter). Process context. The names keep "cnfg00" (a41ef37b3).
 */
void exynos9810_max77705_chg_cnfg00_lock(void);
void exynos9810_max77705_chg_cnfg00_unlock(void);
/*
 * int15 s3: G-OTG as the USB-C part decided it at probe: 1 = armed (the
 * USB-C part owns the VBUS boost), 0 = closed (no samsung,g-otg-armed, or no
 * USB-C part on the probed MUIC node), -EAGAIN = not decided yet (before the
 * MUIC probe decided, or after its remove). For the battery monitor's
 * closed-gate warning. Lock-free, never sleeps.
 */
int exynos9810_max77705_otg_gate_state(void);
/*
 * int15 s4, user space: with G-OTG armed (only then) the MUIC device has a
 * read-only sysfs file otg_boost_state with one line:
 *   state=<off|session|found-on|unknown|off-unconfirmed|given-up>
 *   wakeup=<0|1> sleep_refused=<0|1> deep_veto=<0|1>
 *   failures=<n> since_s=<s> next_retry_ms=<ms>
 * off: no boost; session: the driver's boost on; found-on: a boost the
 * driver did not switch on, being switched off; unknown: CNFG_00 not read
 * yet; off-unconfirmed: the driver's boost, its off not confirmed;
 * given-up: teardown left the state unresolved. wakeup: the max77705-otg
 * wakeup source held; sleep_refused: system sleep refused; deep_veto: the
 * sleep arbiter's otg-host state (also host mode). failures, since_s,
 * next_retry_ms: the backoff (500 ms doubling to 60 s) of the unresolved
 * state, 0 when resolved.
 */
/* int15 hook: one consumer at a time (-EBUSY); -EINVAL without @event */
int exynos9810_max77705_usbc_register(const struct exynos9810_max77705_usbc_consumer *c);
void exynos9810_max77705_usbc_unregister(const struct exynos9810_max77705_usbc_consumer *c);
#else
static inline int exynos9810_max77705_muic_write_count(void)
{
	return -1;	/* driver not built: no writes possible */
}
static inline void exynos9810_max77705_chg_cnfg00_lock(void) { }
static inline void exynos9810_max77705_chg_cnfg00_unlock(void) { }
static inline int exynos9810_max77705_otg_gate_state(void)
{
	return 0;	/* driver not built: nobody switches the boost on */
}
static inline int exynos9810_max77705_usbc_register(const struct exynos9810_max77705_usbc_consumer *c)
{
	return -ENODEV;
}
static inline void exynos9810_max77705_usbc_unregister(const struct exynos9810_max77705_usbc_consumer *c) { }
#endif

/*
 * crownlte r10: host activity for the "max77705-usb-host" hold (4.9 dwc3-otg
 * parity): @connected true for every control request the gadget receives,
 * false when it disconnects. Any context (called from the gadget's setup
 * path with its lock held).
 */
#if IS_ENABLED(CONFIG_EXYNOS9810_DIAGNOSTIC_MUIC)
void exynos9810_max77705_usb_host_activity(bool connected);
#else
static inline void exynos9810_max77705_usb_host_activity(bool connected) { }
#endif

#endif
