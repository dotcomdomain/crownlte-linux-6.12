// SPDX-License-Identifier: GPL-2.0
/* Experimental crownlte headless diagnostic return, never an Android ABI. */
#include <linux/capability.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/i2c.h>
#include <linux/input-event-codes.h>
#include <linux/io.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/panic.h>
#include <linux/panic_notifier.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/random.h>
#include <linux/reboot.h>
#include <linux/rcupdate.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include <soc/samsung/acpm_ipc_ctrl.h>
#include <soc/samsung/cal-if.h>
#include <soc/samsung/exynos9810-diagnostic-restart.h>
#include "cal-if/asv.h"

#define INFORM2 0x808
#define INFORM3 0x80c
#define NORMAL_INFORM2 0x12345678
#define NORMAL_INFORM3 0x12345670
#define SWRESET 0x400
#define DFD 0x500
#define DFD_DISABLE_RESET (BIT(9) | BIT(10) | BIT(11) | (0xfU << 24))
#define DFD_CLEAR_COMMAND 0x00f000e1

/*
 * int16 G-POWEROFF (owner gate, samsung,g-poweroff-armed): 4.9's power-off,
 * drivers/staging/samsung/sec_reboot.c sec_power_off() (pm_power_off) and
 * drivers/soc/samsung/exynos-reboot.c exynos_reboot().
 */
#define PS_HOLD_CONTROL 0x330c
#define PS_HOLD_OUT_HIGH BIT(8)	/* cleared: PS_HOLD low, the PMIC powers off */
#define SEC_POWER_OFF 0x0	/* 4.9 INFORM2 "power off": sboot may boot LPM */
#define POWEROFF_TRIES 5	/* 4.9: PS_HOLD tries before the reset */
#define POWEROFF_KEY_WAIT_S 60	/* 4.9 waits for the key without a bound */
#define POWEROFF_CONFIRM_MS 500	/* sboot's own charger re-check delay */
/* above PSCI (SYS_OFF_PRIO_FIRMWARE): 4.9 replaced pm_power_off outright */
#define POWEROFF_PRIO 255
/* MAX77705 charger (I2C 0x69) status, as drivers/power/supply/max77705-ro-battery.c */
#define MAX77705_CHG_ADDR 0x69
#define MAX77705_CHG_INT_OK 0xb2
#define  MAX77705_INT_OK_WCIN BIT(5)
#define  MAX77705_INT_OK_CHGIN BIT(6)
#define MAX77705_CHG_DTLS_00 0xb3
#define  MAX77705_DTLS00_WCIN(x) (((x) >> 3) & 0x3)
#define  MAX77705_DTLS00_CHGIN(x) (((x) >> 5) & 0x3)
#define  MAX77705_IN_DTLS_VALID 0x3
#define MAX77705_CHG_CNFG_00 0xb7
#define  MAX77705_CNFG00_OTG_BOOST (BIT(1) | BIT(3))

enum diagnostic_poweroff_mode {
	POWEROFF_UNPREPARED,	/* the power-off prepare chain did not run */
	POWEROFF_PS_HOLD,	/* no source: PS_HOLD low (4.9's no-source branch) */
	POWEROFF_LPM,		/* a source: INFORM2 0 + SWRESET (4.9's source branch) */
};

struct diagnostic_restart {
	void __iomem *pmu;
	struct device *supplier;
	struct device_node *framework;
	struct notifier_block command_notifier;
	struct sys_off_handler *prepare_handler;
	unsigned int revision;
	/* Normal restart(2) preparation; reset by every reboot callback run. */
	bool default_requested;
	bool prepared;
	/*
	 * Emergency reset preparation: written only by the emergency worker
	 * (under diagnostic_context_lock), never by a reboot callback, so a
	 * concurrent restart(2) cannot withdraw it.
	 */
	bool emergency_prepared;
	/* int16 G-POWEROFF; the handlers exist only with the gate armed */
	struct sys_off_handler *poweroff_prepare_handler;
	struct sys_off_handler *poweroff_handler;
	struct device_node *charger_bus;
	struct gpio_device *power_key_gdev;
	struct gpio_desc *power_key;
	bool power_key_active_low;
	bool poweroff_reset_ok;
	int poweroff_mode;
};

/* This builtin guard survives probe failure and consumer/supplier unbind. */
static struct diagnostic_restart __rcu *diagnostic_context;
static DEFINE_MUTEX(diagnostic_context_lock);

/*
 * One exclusive claim over every PMU section that can decide the next boot
 * or end the system: INFORM writes, DFD/reset-disable writes, SWRESET and
 * PS_HOLD. FREE -> HELD(cpu, role) -> FREE (put, before any SWRESET write,
 * after the section's last readback) or HELD | ISSUED (terminal: SWRESET
 * written). No takeover: a held claim, even by this CPU, means refuse.
 *
 * route-model: begin. Documentation/crownlte/panic-route-model/ builds the
 * marked regions of this file unchanged against userspace shims.
 */
#define CLAIM_FREE		0
#define CLAIM_ISSUED		BIT(31)
#define CLAIM(cpu, role)	(((role) << 16) | ((cpu) + 1))
enum { ROLE_PREPARE = 1, ROLE_RESTART, ROLE_POWEROFF, ROLE_PANIC };
static atomic_t diag_claim = ATOMIC_INIT(CLAIM_FREE);

/* Caller has IRQs off and cannot migrate. Returns 0 or the current holder. */
static int diag_claim_get(int role)
{
	int cur = CLAIM_FREE;

	BUILD_BUG_ON(NR_CPUS >= 0xffff);
	if (atomic_try_cmpxchg_acquire(&diag_claim, &cur,
				       CLAIM(raw_smp_processor_id(), role)))
		return 0;
	return cur;
}

static void diag_claim_put(int role)
{
	atomic_cmpxchg_release(&diag_claim,
			       CLAIM(raw_smp_processor_id(), role), CLAIM_FREE);
}

/* Holder only, right before writel(SWRESET); never put afterwards. */
static void diag_claim_issue(void)
{
	atomic_or(CLAIM_ISSUED, &diag_claim);
}

/*
 * A panic during an ordinary restart, emergency reset or power-off halts
 * (A2). The reboot CPU runs with IRQs masked, so it can miss the stop IPI
 * of a CPU that elects itself to handle a panic and run on to SWRESET or
 * PS_HOLD. A non-panic claim holder therefore reads panic_cpu after taking
 * the claim and again right before that write. panic() publishes panic_cpu
 * with a fully ordered cmpxchg; this acquire read is ordered before every
 * later access of this CPU, the SWRESET or PS_HOLD write included.
 * Returns the panicking CPU, or -1.
 */
static int diag_panic_elsewhere(void)
{
	int cpu = atomic_read_acquire(&panic_cpu);

	return cpu != PANIC_CPU_INVALID && cpu != raw_smp_processor_id() ? cpu : -1;
}

/* RESTART holder, before SWRESET and after the last readback: put, refuse. */
static bool diag_restart_panic_refused(void)
{
	int cpu = diag_panic_elsewhere();

	if (cpu < 0)
		return false;
	diag_claim_put(ROLE_RESTART);
	pr_emerg("Diagnostic restart: panic in progress on CPU%d; refused\n", cpu);
	return true;
}
/* route-model: end */

/* POWEROFF holder: the claim is never put (A2); no PS_HOLD, no reset. */
static void diag_poweroff_panic_check(void)
{
	int cpu = diag_panic_elsewhere();

	if (cpu < 0)
		return;
	pr_emerg("G-POWEROFF: panic in progress on CPU%d; no PS_HOLD, no reset\n", cpu);
	for (;;)
		cpu_relax();
}

static bool diagnostic_default_cmd(const char *cmd)
{
	return !cmd || !cmd[0];
}

static int diagnostic_command(struct notifier_block *nb,
			      unsigned long event, void *cmd)
{
	struct diagnostic_restart *ctx =
		container_of(nb, struct diagnostic_restart, command_notifier);

	/* Normal state only; emergency_prepared is not this path's to clear. */
	WRITE_ONCE(ctx->prepared, false);
	WRITE_ONCE(ctx->default_requested,
		   event == SYS_RESTART && diagnostic_default_cmd(cmd));
	return NOTIFY_DONE;
}

static bool diagnostic_reasons_valid(struct diagnostic_restart *ctx)
{
	return readl(ctx->pmu + INFORM2) == NORMAL_INFORM2 &&
	       readl(ctx->pmu + INFORM3) == NORMAL_INFORM3;
}

/* Diagnostic-only original reset policy. An unavailable or failed STOP
 * remains visible, but does not veto the independently checked PMU sequence.
 * The supplier reference alone does not own drvdata or devres. device_trylock
 * excludes probe/remove and their resource retirement across this entire call.
 * This function runs in the blocking restart-prepare chain, never final reset.
 */
static void diagnostic_optional_stop(struct diagnostic_restart *ctx)
{
	int ret = -ENODEV;
	bool available;

	if (!ctx->supplier) {
		pr_emerg("Experimental diagnostic STOP unavailable: no supplier device; original-style PMU reset remains permitted\n");
		return;
	}
	/* No dependency wait may prevent this best-effort fallback. */
	if (!device_trylock(ctx->supplier)) {
		pr_emerg("Experimental diagnostic STOP unavailable: supplier busy; original-style PMU reset remains permitted\n");
		return;
	}
	available = device_is_bound(ctx->supplier) &&
		    dev_get_drvdata(ctx->supplier);
	if (available)
		ret = acpm_ipc_prepare_restart(ctx->supplier, ctx->framework);
	device_unlock(ctx->supplier);
	/* Only owned scalar results survive supplier unlock/possible retirement. */
	if (!available)
		pr_emerg("Experimental diagnostic STOP unavailable: supplier unbound or unpublished; original-style PMU reset remains permitted\n");
	else if (ret)
		pr_emerg("Experimental diagnostic STOP failed: %d; original-style PMU reset remains permitted\n", ret);
	else
		pr_emerg("Experimental diagnostic STOP acknowledged\n");
}

/*
 * The ACPM STOP of a reset, per the reset policy: best effort with
 * EXYNOS9810_DIAGNOSTIC_ORIGINAL_RESET (as 4.9), else required. True if
 * SWRESET may follow. Shared by the restart preparation, the emergency
 * reset and the G-POWEROFF preparation.
 */
static bool diagnostic_stop_locked(struct diagnostic_restart *ctx)
{
	int ret;

	lockdep_assert_held(&diagnostic_context_lock);
	if (ctx->revision < 1)
		return true;
	if (IS_ENABLED(CONFIG_EXYNOS9810_DIAGNOSTIC_ORIGINAL_RESET)) {
		diagnostic_optional_stop(ctx);
		return true;
	}
	/* Keep the existing strict policy when the option is disabled. */
	ret = acpm_ipc_prepare_restart(ctx->supplier, ctx->framework);
	if (ret) {
		pr_emerg("Diagnostic restart STOP refused: %d\n", ret);
		return false;
	}
	return true;
}

/*
 * Normal boot reasons and the ACPM STOP, shared by the normal restart
 * preparation and the emergency reset. diagnostic_context_lock serialises
 * the two (a concurrent restart(2) and the emergency worker), so the PMU
 * writes and STOP never interleave. True if SWRESET may follow.
 */
static bool diagnostic_prepare_locked(struct diagnostic_restart *ctx)
{
	unsigned int main_rev, sub_rev;
	unsigned long flags;
	bool ok;

	lockdep_assert_held(&diagnostic_context_lock);
	if (!cal_if_is_initialized())
		return false;
	id_get_rev(&main_rev, &sub_rev);
	if (main_rev != ctx->revision)
		return false;
	/* Claim around the INFORM writes and readbacks only: STOP sleeps. */
	local_irq_save(flags);
	if (diag_claim_get(ROLE_PREPARE)) {
		local_irq_restore(flags);
		return false;
	}
	/* The original SEC wrapper writes INFORM2 then INFORM3 for normal boot. */
	writel(NORMAL_INFORM2, ctx->pmu + INFORM2);
	ok = readl(ctx->pmu + INFORM2) == NORMAL_INFORM2;
	if (ok) {
		writel(NORMAL_INFORM3, ctx->pmu + INFORM3);
		ok = diagnostic_reasons_valid(ctx);
	}
	diag_claim_put(ROLE_PREPARE);
	local_irq_restore(flags);
	if (!ok)
		return false;
	return diagnostic_stop_locked(ctx);
}

/*
 * Restart-prepare chain (process context, after device shutdown). The
 * handler is unregistered before ctx is retired, so ctx stays valid. Only
 * the normal state is written; emergency_prepared is left alone.
 */
static int diagnostic_prepare(struct sys_off_data *data)
{
	struct diagnostic_restart *ctx = data->cb_data;
	bool ok;

	WRITE_ONCE(ctx->prepared, false);
	if (!READ_ONCE(ctx->default_requested))
		return NOTIFY_DONE;
	mutex_lock(&diagnostic_context_lock);
	ok = diagnostic_prepare_locked(ctx);
	mutex_unlock(&diagnostic_context_lock);
	if (ok)
		smp_store_release(&ctx->prepared, true);
	return NOTIFY_DONE;
}

static int diagnostic_clear_mask(struct diagnostic_restart *ctx,
				 u32 offset, u32 mask)
{
	u32 value = readl(ctx->pmu + offset);

	writel(value & ~mask, ctx->pmu + offset);
	return readl(ctx->pmu + offset) & mask ? -EIO : 0;
}

static int diagnostic_dfd_prepare(struct diagnostic_restart *ctx)
{
	unsigned int i;
	int ret;

	if (!(readl(ctx->pmu + DFD) & BIT(0)))
		return 0;
	/* Original Exynos9810 DFD reset preparation, fixed four cores per cluster. */
	if (ctx->revision >= 1)
		for (i = 0; i < 4; i++) {
			ret = diagnostic_clear_mask(ctx, 0x3c4c + i * 0x10, 0x1100);
			if (ret)
				return ret;
		}
	for (i = 0; i < 4; i++) {
		ret = diagnostic_clear_mask(ctx, 0x3c0c + i * 0x10, 0x3300);
		if (ret)
			return ret;
	}
	ret = diagnostic_clear_mask(ctx, 0x3c8c, 0x84040000);
	if (ret)
		return ret;
	/* Original clear strobes may self-clear; verify the reset-disable state. */
	writel(DFD_CLEAR_COMMAND, ctx->pmu + DFD);
	return readl(ctx->pmu + DFD) & DFD_DISABLE_RESET ? -EIO : 0;
}

/*
 * Two independently published preparations, either of which allows
 * SWRESET; neither path clears the other's:
 *  - normal: restart(2) with the default command; reset by the reboot
 *    callbacks of every new restart;
 *  - emergency: published by the emergency worker only. A concurrent
 *    restart(2) whose callbacks run after the worker prepared cannot
 *    withdraw it. If that restart wins the race to machine_restart() with
 *    a non-default command, the emergency preparation still resets, to a
 *    normal boot (INFORM2/INFORM3 are re-checked below either way).
 * CAL, the boot reasons and the DFD preparation are checked for both.
 * Both reach SWRESET only here (emergency_restart() -> machine_restart()
 * -> the guard), so the panic-in-progress checks below cover both.
 *
 * route-model: begin.
 */
static int diagnostic_restart_final(struct sys_off_data *data)
{
	struct diagnostic_restart *ctx = data->cb_data;
	bool emergency = smp_load_acquire(&ctx->emergency_prepared);
	bool normal = diagnostic_default_cmd(data->cmd) &&
		      smp_load_acquire(&ctx->prepared) &&
		      READ_ONCE(ctx->default_requested);
	int holder;

	/* IRQs are off here (machine_restart()). */
	holder = diag_claim_get(ROLE_RESTART);
	if (holder) {
		pr_emerg("Diagnostic restart: reset claim held (%#x); refused\n",
			 holder);
		return NOTIFY_STOP;
	}
	if (diag_restart_panic_refused())
		return NOTIFY_STOP;
	if (emergency && !normal)
		pr_emerg("Diagnostic restart: emergency preparation published; normal boot reasons used\n");
	if (!(emergency || normal) ||
	    !cal_if_is_initialized() || !diagnostic_reasons_valid(ctx) ||
	    diagnostic_dfd_prepare(ctx)) {
		diag_claim_put(ROLE_RESTART);
		pr_emerg("Diagnostic restart prerequisites failed; physical reset required\n");
		return NOTIFY_STOP;
	}
	/* DFD preparation must not have changed either boot-selection reason. */
	if (!diagnostic_reasons_valid(ctx)) {
		diag_claim_put(ROLE_RESTART);
		return NOTIFY_STOP;
	}
	/* After the last readback; a panic elected later finds SWRESET committed. */
	if (diag_restart_panic_refused())
		return NOTIFY_STOP;
	diag_claim_issue();
	writel(1, ctx->pmu + SWRESET);
	/* If hardware did not reset, do not fall through to PSCI/generic handlers. */
	return NOTIFY_STOP;
}
/* route-model: end */

/*
 * ---- int16 G-POWEROFF: 4.9 sec_power_off() ------------------------------
 *
 * Without the gate there is no power-off handler: reboot(POWER_OFF) halts
 * and the CL0 watchdog (still armed across shutdown) resets into a normal
 * boot. With it, as 4.9:
 *  - a charging source: INFORM2 = SEC_POWER_OFF (0) and the exynos_reboot()
 *    SWRESET (ACPM STOP, DFD preparation); sboot re-checks the charger and
 *    boots LPM (BOOT, androidboot.mode=charger), or a normal boot without one;
 *  - none: wait for the power key's release, PS_HOLD_CONTROL bit 8 cleared
 *    (bit 31 kept), 1 s, again; after five failed tries the reset above.
 * Differences, each for a stated reason:
 *  - INFORM3 is written normal (0x12345670) before the LPM reset: sboot then
 *    sets a sticky PARAM REBOOT_MODE 4 (a RECOVERY trial) back to 0, which
 *    would otherwise boot RECOVERY and drop LPM. Without a trial it is what
 *    sboot already has (REBOOT_MODE 0).
 *  - The source is read fresh from the MAX77705 charger in the prepare
 *    chain (4.9 used sec_battery's cached ONLINE, up to a poll old), with
 *    the battery monitor's input rule, the VBUS boost excluded, and
 *    confirmed after 500 ms as sboot does; 4.9's cached "ac"/"usb"/
 *    "wireless" ONLINE is the fallback when the read fails. 4.9's water
 *    detection has no 6.12 counterpart.
 *  - The key wait ends after 60 s (4.9: never; the watchdog ends it at
 *    about 30 s anyway, a normal boot).
 *  - No power key GPIO (or one that can sleep): no wait.
 */

/*
 * A charging source now, from the charger's status registers (read-only,
 * none clear-on-read): CHGIN_OK with CHGIN_DTLS valid or WCIN_OK with
 * WCIN_DTLS valid (max77705-ro-battery.c's input re-check), with the
 * phone's own VBUS boost off (an OTG device is no source; 4.9 does not call
 * an OTG cable online). 1: a source, 0: none, negative: unreadable.
 */
static int diagnostic_poweroff_read_source(struct i2c_adapter *adap)
{
	union i2c_smbus_data ok, d0, c0;
	int ret;

	ret = i2c_smbus_xfer(adap, MAX77705_CHG_ADDR, 0, I2C_SMBUS_READ,
			     MAX77705_CHG_INT_OK, I2C_SMBUS_BYTE_DATA, &ok);
	if (!ret)
		ret = i2c_smbus_xfer(adap, MAX77705_CHG_ADDR, 0, I2C_SMBUS_READ,
				     MAX77705_CHG_DTLS_00, I2C_SMBUS_BYTE_DATA, &d0);
	if (!ret)
		ret = i2c_smbus_xfer(adap, MAX77705_CHG_ADDR, 0, I2C_SMBUS_READ,
				     MAX77705_CHG_CNFG_00, I2C_SMBUS_BYTE_DATA, &c0);
	if (ret)
		return ret < 0 ? ret : -EIO;
	if (c0.byte & MAX77705_CNFG00_OTG_BOOST)
		return 0;
	return ((ok.byte & MAX77705_INT_OK_CHGIN) &&
		MAX77705_DTLS00_CHGIN(d0.byte) == MAX77705_IN_DTLS_VALID) ||
	       ((ok.byte & MAX77705_INT_OK_WCIN) &&
		MAX77705_DTLS00_WCIN(d0.byte) == MAX77705_IN_DTLS_VALID);
}

/* 4.9's own test: "ac", "usb" or "wireless" ONLINE (a missing supply: 0) */
static int diagnostic_poweroff_cached_source(void)
{
	static const char *const names[] = { "ac", "usb", "wireless" };
	union power_supply_propval val;
	struct power_supply *psy;
	unsigned int i;
	int found = 0;

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		psy = power_supply_get_by_name(names[i]);
		if (!psy)
			continue;
		if (!power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &val) &&
		    val.intval)
			found = 1;
		power_supply_put(psy);
	}
	return found;
}

/* Process context (the power-off prepare chain, after device shutdown). */
static bool diagnostic_poweroff_source(struct diagnostic_restart *ctx)
{
	struct i2c_adapter *adap = NULL;
	int ret = -ENODEV;

	if (ctx->charger_bus)
		adap = of_get_i2c_adapter_by_node(ctx->charger_bus);
	if (adap) {
		ret = diagnostic_poweroff_read_source(adap);
		if (ret > 0) {
			/* an unplug, a boost's VBUS still decaying: look again */
			msleep(POWEROFF_CONFIRM_MS);
			ret = diagnostic_poweroff_read_source(adap);
		}
		i2c_put_adapter(adap);
	}
	if (ret >= 0) {
		pr_emerg("G-POWEROFF: charger: %s\n",
			 ret ? "valid input (confirmed after 500 ms)" : "no valid input");
		return ret;
	}
	ret = diagnostic_poweroff_cached_source();
	pr_emerg("G-POWEROFF: charger status unreadable; 4.9's cached ac/usb/wireless ONLINE: %d\n",
		 ret);
	return ret;
}

/*
 * 4.9: the first /gpio_keys child with KEY_POWER. Its GPIO is gpio-keys';
 * it is only read here (raw level, no request), as 4.9 did.
 */
static void diagnostic_poweroff_key(struct diagnostic_restart *ctx)
{
	struct device_node *keys, *child;
	struct of_phandle_args args;
	struct gpio_device *gdev;
	struct gpio_desc *desc;
	u32 code;

	if (ctx->power_key)
		return;
	keys = of_find_node_by_path("/gpio_keys");
	for_each_available_child_of_node(keys, child) {
		if (of_property_read_u32(child, "linux,code", &code) ||
		    code != KEY_POWER)
			continue;
		if (of_parse_phandle_with_args(child, "gpios", "#gpio-cells", 0, &args))
			continue;
		gdev = gpio_device_find_by_fwnode(of_fwnode_handle(args.np));
		of_node_put(args.np);
		if (!gdev)
			continue;
		desc = args.args_count == 2 ? gpio_device_get_desc(gdev, args.args[0]) :
					      ERR_PTR(-EINVAL);
		/* read with IRQs off and the other CPUs stopped */
		if (IS_ERR(desc) || gpiod_cansleep(desc)) {
			gpio_device_put(gdev);
			continue;
		}
		ctx->power_key_gdev = gdev;
		ctx->power_key_active_low = args.args[1] & 1;	/* GPIO_ACTIVE_LOW */
		ctx->power_key = desc;
		of_node_put(child);
		break;
	}
	of_node_put(keys);
	if (!ctx->power_key)
		pr_emerg("G-POWEROFF: no usable power key GPIO (/gpio_keys KEY_POWER): no wait for its release\n");
}

/*
 * Power-off prepare chain: process context, after device shutdown (the
 * charger driver's polls are stopped, the I2C adapter still works). The
 * source check and 4.9's ACPM STOP (exynos_acpm_reboot(), on both
 * branches); the decision is handed to the atomic handler below.
 */
static int diagnostic_poweroff_prepare(struct sys_off_data *data)
{
	struct diagnostic_restart *ctx = data->cb_data;
	unsigned int main_rev, sub_rev;
	bool source, reset_ok;

	WRITE_ONCE(ctx->poweroff_mode, POWEROFF_UNPREPARED);
	diagnostic_poweroff_key(ctx);
	source = diagnostic_poweroff_source(ctx);
	mutex_lock(&diagnostic_context_lock);
	reset_ok = cal_if_is_initialized();
	if (reset_ok) {
		id_get_rev(&main_rev, &sub_rev);
		reset_ok = main_rev == ctx->revision;
	}
	if (!diagnostic_stop_locked(ctx))
		reset_ok = false;
	WRITE_ONCE(ctx->poweroff_reset_ok, reset_ok);
	mutex_unlock(&diagnostic_context_lock);
	if (source && !reset_ok)
		pr_emerg("G-POWEROFF: charger connected, but no reset is permitted (CAL, revision or STOP): PS_HOLD power-off instead\n");
	smp_store_release(&ctx->poweroff_mode,
			  source && reset_ok ? POWEROFF_LPM : POWEROFF_PS_HOLD);
	return NOTIFY_DONE;
}

/*
 * 4.9's reset of sec_power_off() (a source, or five failed PS_HOLD tries):
 * INFORM2 SEC_POWER_OFF, then exynos_reboot(): DFD preparation, SWRESET.
 * INFORM3 normal first (see above). Atomic. Returns only if no reset
 * happened.
 */
static void diagnostic_poweroff_reset(struct diagnostic_restart *ctx)
{
	unsigned int main_rev, sub_rev;

	if (!READ_ONCE(ctx->poweroff_reset_ok) || !cal_if_is_initialized()) {
		pr_emerg("G-POWEROFF: reset not permitted (not prepared, CAL, revision or STOP)\n");
		return;
	}
	id_get_rev(&main_rev, &sub_rev);
	if (main_rev != ctx->revision) {
		pr_emerg("G-POWEROFF: reset not permitted (chip revision changed)\n");
		return;
	}
	writel(NORMAL_INFORM3, ctx->pmu + INFORM3);
	writel(SEC_POWER_OFF, ctx->pmu + INFORM2);
	if (readl(ctx->pmu + INFORM3) != NORMAL_INFORM3 ||
	    readl(ctx->pmu + INFORM2) != SEC_POWER_OFF ||
	    diagnostic_dfd_prepare(ctx) ||
	    readl(ctx->pmu + INFORM3) != NORMAL_INFORM3 ||
	    readl(ctx->pmu + INFORM2) != SEC_POWER_OFF) {
		pr_emerg("G-POWEROFF: INFORM2/INFORM3 or the DFD preparation not confirmed: no reset\n");
		return;
	}
	/* The handler's claim (taken at entry) becomes terminal. */
	diag_poweroff_panic_check();
	diag_claim_issue();
	writel(1, ctx->pmu + SWRESET);
	mdelay(1000);
	pr_emerg("G-POWEROFF: SWRESET did not reset\n");
}

/*
 * Power-off handler: IRQs off, the other CPUs stopped. Does not return: it
 * resets, the PMIC cuts the power, or it ends spinning for the watchdog
 * (4.9: while (1)).
 */
static int diagnostic_poweroff(struct sys_off_data *data)
{
	struct diagnostic_restart *ctx = data->cb_data;
	int mode = smp_load_acquire(&ctx->poweroff_mode);
	unsigned int tries = 0, held = 0;
	int raw, holder;
	u32 v;

	/* Taken at entry and never put: PS_HOLD and the reset are both ours. */
	holder = diag_claim_get(ROLE_POWEROFF);
	if (holder) {
		pr_emerg("G-POWEROFF: reset claim held (%#x); no PS_HOLD, no reset\n",
			 holder);
		for (;;)
			cpu_relax();
	}
	diag_poweroff_panic_check();
	if (mode == POWEROFF_LPM) {
		pr_emerg("G-POWEROFF: charger connected: reset into LPM (INFORM2 %#x)\n",
			 SEC_POWER_OFF);
		diagnostic_poweroff_reset(ctx);
		pr_emerg("G-POWEROFF: the reset into LPM failed: PS_HOLD power-off instead\n");
	} else if (mode == POWEROFF_UNPREPARED) {
		pr_emerg("G-POWEROFF: not prepared (no source check, no ACPM STOP): PS_HOLD power-off\n");
	}
	for (;;) {
		if (tries >= POWEROFF_TRIES || held >= POWEROFF_KEY_WAIT_S) {
			pr_emerg("G-POWEROFF: power off failed (%u tries, key held %u s): reset\n",
				 tries, held);
			diagnostic_poweroff_reset(ctx);
			break;
		}
		raw = ctx->power_key ? gpiod_get_raw_value(ctx->power_key) : -ENODEV;
		if (raw >= 0 && raw != ctx->power_key_active_low) {
			/* held: the PMIC would take it as a power-on */
			if (!held)
				pr_emerg("G-POWEROFF: the power key is not released\n");
			held++;
		} else {
			pr_emerg("G-POWEROFF: PS_HOLD low (try %u)\n", tries + 1);
			v = readl(ctx->pmu + PS_HOLD_CONTROL);
			diag_poweroff_panic_check();
			writel(v & ~PS_HOLD_OUT_HIGH, ctx->pmu + PS_HOLD_CONTROL);
			tries++;
		}
		mdelay(1000);
	}
	for (;;)
		cpu_relax();
	return NOTIFY_STOP;	/* not reached */
}

/* Probe, gate armed. A failure leaves power-off as without the gate. */
static void diagnostic_poweroff_register(struct device *dev,
					 struct diagnostic_restart *ctx)
{
	struct sys_off_handler *h;

	ctx->charger_bus = of_parse_phandle(dev->of_node,
					    "samsung,poweroff-charger-bus", 0);
	if (!ctx->charger_bus)
		dev_warn(dev, "G-POWEROFF: no samsung,poweroff-charger-bus: the source is 4.9's cached ONLINE only\n");
	h = register_sys_off_handler(SYS_OFF_MODE_POWER_OFF_PREPARE, POWEROFF_PRIO,
				     diagnostic_poweroff_prepare, ctx);
	if (IS_ERR(h))
		goto fail;
	ctx->poweroff_prepare_handler = h;
	h = register_sys_off_handler(SYS_OFF_MODE_POWER_OFF, POWEROFF_PRIO,
				     diagnostic_poweroff, ctx);
	if (IS_ERR(h)) {
		unregister_sys_off_handler(ctx->poweroff_prepare_handler);
		ctx->poweroff_prepare_handler = NULL;
		goto fail;
	}
	ctx->poweroff_handler = h;
	dev_warn(dev, "G-POWEROFF armed: 4.9 power-off (a charger: reset into LPM; none: PS_HOLD)\n");
	return;
fail:
	dev_err(dev, "G-POWEROFF: handler registration failed (%ld): power off halts as without the gate\n",
		PTR_ERR(h));
}

#ifdef CONFIG_CROWNLTE_TRIAL_PANIC_RESET
/*
 * ---- Trial panic reset (panic-restart design r8, A3-A4) -------------------
 *
 * Trial images only. Setup ends in standby: every panic halts. Only the
 * root-only arm store (/sys/kernel/crownlte_trial_panic_reset/arm, this
 * boot's token) moves the route to ARMED; the panic CPU's notifier then
 * either latches FIRING (panic_timeout 1 s, the guard resets through
 * diag_panic_reset()) or turns standby OFF. One state word, moved only by
 * cmpxchg, decides between the arm store and a panic.
 */
#define TPR "trial panic reset: "
#define CPU_RESET_DISABLE_FROM_SOFTRESET	0x41c
#define CPU_RESET_DISABLE_FROM_WDTRESET		0x414
#define WDT_PMU_DISABLE				0x408
#define WDT_PMU_MASK_RESET			0x40c

static u64 diag_panic_token;
static void __iomem *diag_pmu;		/* private mapping, kept for life */

static const struct { u32 off, mask; } diag_reset_disable[] = {
	{ DFD, BIT(0) | DFD_DISABLE_RESET },
	{ 0x3c0c, 0x3300 }, { 0x3c1c, 0x3300 }, { 0x3c2c, 0x3300 }, { 0x3c3c, 0x3300 },
	{ 0x3c4c, 0x1100 }, { 0x3c5c, 0x1100 }, { 0x3c6c, 0x1100 }, { 0x3c7c, 0x1100 },
	{ 0x3c8c, 0x84040000 },
	/* PEND_LITTLE | PEND_BIG; 4.9's known-clear value has both clear */
	{ CPU_RESET_DISABLE_FROM_SOFTRESET, 0x3 },
};

/* Read-only. True on the first set reset-disable bit (A4.2). */
static bool diag_reset_blocked(void __iomem *pmu, u32 *off, u32 *val, u32 *mask)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(diag_reset_disable); i++) {
		*off = diag_reset_disable[i].off;
		*mask = diag_reset_disable[i].mask;
		*val = readl(pmu + *off);
		if (*val & *mask)
			return true;
	}
	return false;
}

/* Read-only. INFORM2/INFORM3 hold the normal pair the shim writes. */
static bool diag_boot_selection_normal(void __iomem *pmu, u32 *inform2, u32 *inform3)
{
	*inform2 = readl(pmu + INFORM2);
	*inform3 = readl(pmu + INFORM3);
	return *inform2 == NORMAL_INFORM2 && *inform3 == NORMAL_INFORM3;
}

static const char *diag_role_name(int claim)
{
	static const char *const names[] = {
		"none", "prepare", "restart", "poweroff", "panic",
	};
	unsigned int role = (claim >> 16) & 0x7fff;

	return role < ARRAY_SIZE(names) ? names[role] : "unknown";
}

/*
 * The panic reset (A4.3): on the elected panic CPU, route FIRING, from the
 * guard. No locks, regmap, of_*, allocation or ctx; the private map only.
 * Reads INFORM and the reset-disable state twice, writes only SWRESET.
 * The claim is never put. Always NOTIFY_STOP: a refusal halts.
 */
static int diag_panic_reset(void)
{
	void __iomem *pmu = diag_pmu;
	int cpu = raw_smp_processor_id();
	u32 off, val, mask, inform2, inform3, dis, msk, pend;
	int holder;

	holder = diag_claim_get(ROLE_PANIC);
	if (holder) {
		if ((holder & ~CLAIM_ISSUED) == CLAIM(cpu, ROLE_PANIC))
			pr_emerg(TPR "refused: re-entered\n");
		else
			pr_emerg(TPR "refused: claim held by CPU%d role %s%s\n",
				 (holder & 0xffff) - 1, diag_role_name(holder),
				 holder & CLAIM_ISSUED ? " (SWRESET issued)" : "");
		return NOTIFY_STOP;
	}
	if (diag_reset_blocked(pmu, &off, &val, &mask)) {
		pr_emerg(TPR "refused: reset-disable set (PMU %#x = %#x mask %#x)\n",
			 off, val, mask);
		return NOTIFY_STOP;
	}
	if (!diag_boot_selection_normal(pmu, &inform2, &inform3)) {
		pr_emerg(TPR "refused: boot selection %#x/%#x\n", inform2, inform3);
		return NOTIFY_STOP;
	}
	/* WDT-reset route state: logged, not gating (it governs the WDT reset) */
	dis = readl(pmu + WDT_PMU_DISABLE);
	msk = readl(pmu + WDT_PMU_MASK_RESET);
	pend = readl(pmu + CPU_RESET_DISABLE_FROM_WDTRESET);
	pr_emerg(TPR "commit on CPU%d: INFORM normal, reset-disable clear, WDT-PMU disable %#x mask %#x pend %#x\n",
		 cpu, dis, msk, pend);
	if (diag_reset_blocked(pmu, &off, &val, &mask)) {
		pr_emerg(TPR "refused: changed after commit (reset-disable set (PMU %#x = %#x mask %#x))\n",
			 off, val, mask);
		return NOTIFY_STOP;
	}
	if (!diag_boot_selection_normal(pmu, &inform2, &inform3)) {
		pr_emerg(TPR "refused: changed after commit (boot selection %#x/%#x)\n",
			 inform2, inform3);
		return NOTIFY_STOP;
	}
	diag_claim_issue();
	dsb(sy);
	writel(1, pmu + SWRESET);
	dsb(sy);
	mdelay(1000);
	pr_emerg(TPR "SWRESET returned\n");
	return NOTIFY_STOP;
}

/*
 * trial-route-model: begin. The route word, the notifier, the arm store and
 * the guard's panic branch. Documentation/crownlte/panic-route-model/ builds
 * this region unchanged against userspace shims and enumerates every
 * interleaving; keep it self-contained.
 *
 * NONE -> STANDBY (setup) -> ARMED (arm store) -> FIRING (notifier);
 * STANDBY -> OFF (notifier). FIRING and OFF are terminal.
 */
enum { RT_NONE, RT_STANDBY, RT_ARMED, RT_FIRING, RT_OFF };
static atomic_t diag_route = ATOMIC_INIT(RT_NONE);
static atomic_t diag_arm_consumed = ATOMIC_INIT(0);

/* Panic notifier, priority INT_MAX: one decision, on the panic CPU. */
static int diag_panic_notify(struct notifier_block *nb, unsigned long action,
			     void *data)
{
	if (atomic_read(&panic_cpu) != raw_smp_processor_id())
		return NOTIFY_DONE;
	/* The cutoff: standby becomes OFF; only ARMED goes on. */
	if (atomic_cmpxchg(&diag_route, RT_STANDBY, RT_OFF) != RT_ARMED)
		return NOTIFY_DONE;
	/* Before FIRING is published: FIRING implies the 1 s timeout. */
	WRITE_ONCE(panic_timeout, 1);
	if (atomic_cmpxchg(&diag_route, RT_ARMED, RT_FIRING) == RT_ARMED)
		pr_emerg(TPR "panic on CPU%d token %016llx; restart in 1 s through the guard\n",
			 raw_smp_processor_id(), diag_panic_token);
	return NOTIFY_DONE;
}

static ssize_t diag_arm_refuse(const char *why, int err)
{
	pr_emerg(TPR "arm refused: %s (%d)\n", why, err);
	return err;
}

static int diag_hex_lower(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	return -1;
}

/*
 * Stage 2 of the arming (A3.5): this boot's token, written once by root
 * after the harness's on-phone slot checks. Every refusal line ends in the
 * value returned to the writer.
 */
static ssize_t diag_arm_store(struct kobject *kobj, struct kobj_attribute *attr,
			      const char *buf, size_t count)
{
	u32 off, val, mask, inform2, inform3;
	u64 token = 0;
	ssize_t ret;
	size_t i;
	int d;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;				/* not consumed */
	if (atomic_xchg(&diag_arm_consumed, 1))
		return diag_arm_refuse("duplicate", -EALREADY);
	if (count != 16 && !(count == 17 && buf[16] == '\n'))
		return diag_arm_refuse("malformed", -EINVAL);
	for (i = 0; i < 16; i++) {
		d = diag_hex_lower(buf[i]);
		if (d < 0)
			return diag_arm_refuse("malformed", -EINVAL);
		token = token << 4 | d;
	}
	if (atomic_read_acquire(&diag_route) == RT_NONE)
		return diag_arm_refuse("not set up", -ENODEV);
	if (token != diag_panic_token)
		return diag_arm_refuse("wrong token", -EACCES);
	/* Never publish during a system transition (pm_suspend() trylocks it). */
	if (!mutex_trylock(&system_transition_mutex))
		return diag_arm_refuse("suspend in progress", -EBUSY);
	if (diag_reset_blocked(diag_pmu, &off, &val, &mask)) {
		ret = -EIO;
		pr_emerg(TPR "arm refused: reset-disable set (PMU %#x = %#x mask %#x) (%zd)\n",
			 off, val, mask, ret);
	} else if (!diag_boot_selection_normal(diag_pmu, &inform2, &inform3)) {
		ret = -EIO;
		pr_emerg(TPR "arm refused: boot selection %#x/%#x (%zd)\n",
			 inform2, inform3, ret);
	} else if (atomic_read(&panic_cpu) != PANIC_CPU_INVALID ||
		   atomic_cmpxchg(&diag_route, RT_STANDBY, RT_ARMED) != RT_STANDBY) {
		ret = diag_arm_refuse("panic in progress", -EBUSY);
	} else {
		pr_emerg(TPR "armed token %016llx\n", diag_panic_token);
		ret = count;
	}
	mutex_unlock(&system_transition_mutex);
	return ret;
}

/*
 * First statement of the guard. On the panic CPU only FIRING resets and
 * the ordinary branch is never taken; elsewhere the ordinary-restart
 * witness line, then the ordinary branch (NOTIFY_DONE).
 */
static int diag_guard_panic_branch(void)
{
	if (atomic_read(&panic_cpu) == raw_smp_processor_id()) {
		if (atomic_read(&diag_route) == RT_FIRING)
			return diag_panic_reset();	/* always NOTIFY_STOP */
		pr_emerg(TPR "no panic decision latched; halt\n");
		return NOTIFY_STOP;
	}
	pr_emerg(TPR "ordinary restart token %016llx\n", diag_panic_token);
	return NOTIFY_DONE;
}
/* trial-route-model: end */

/* Route ARMED: the panic-test trigger's precondition. */
bool crownlte_trial_panic_reset_ready(void)
{
	return atomic_read_acquire(&diag_route) == RT_ARMED;
}
EXPORT_SYMBOL_GPL(crownlte_trial_panic_reset_ready);

static struct notifier_block diag_panic_nb = {
	.notifier_call = diag_panic_notify,
	.priority = INT_MAX,
};

static struct kobj_attribute diag_arm_attr = __ATTR(arm, 0200, NULL, diag_arm_store);

static int __init diag_arm_file_create(void)
{
	struct kobject *kobj;
	int ret;

	kobj = kobject_create_and_add("crownlte_trial_panic_reset", kernel_kobj);
	if (!kobj)
		return -ENOMEM;
	ret = sysfs_create_file(kobj, &diag_arm_attr.attr);
	if (ret)
		kobject_put(kobj);
	return ret;
}

/* Every available UFS host is the read-only diagnostic one; at least one. */
static bool __init diag_ufs_read_only(void)
{
	struct device_node *np;
	bool found = false;

	for_each_compatible_node(np, NULL, "samsung,exynos9810-ufs") {
		if (!of_device_is_available(np))
			continue;
		if (!of_property_read_bool(np, "crownlte,read-only-diagnostic")) {
			of_node_put(np);
			return false;
		}
		found = true;
	}
	return found;
}

/*
 * Stage 1 (A3.2), after the guard registered: token, arm file, checks,
 * notifier, then standby. Any failure leaves RT_NONE (the arm store
 * refuses) and the guard untouched. @np is the diagnostic-restart node the
 * guard is gated on (found and tested available by the caller): the marker
 * is its boolean property, and its reg must be exactly one PMU entry.
 */
static void __init diag_panic_setup(struct device_node *np)
{
	struct resource res;
	void __iomem *pmu;
	u32 off, val, mask, inform2, inform3;
	int ret;

	diag_panic_token = get_random_u64();
	ret = diag_arm_file_create();
	if (ret) {
		pr_emerg(TPR "not ready: sysfs %d token %016llx\n", ret, diag_panic_token);
		return;
	}
	if (!of_property_read_bool(np, "samsung,trial-panic-reset")) {
		pr_emerg(TPR "not ready: no gate token %016llx\n", diag_panic_token);
		return;
	}
	if (of_property_count_u32_elems(np, "reg") !=
	    of_n_addr_cells(np) + of_n_size_cells(np) ||
	    of_address_to_resource(np, 0, &res) ||
	    res.start != 0x14060000 || resource_size(&res) != 0x4000) {
		pr_emerg(TPR "not ready: reg token %016llx\n", diag_panic_token);
		return;
	}
	if (!diag_ufs_read_only()) {
		pr_emerg(TPR "not ready: ufs read-only not configured token %016llx\n",
			 diag_panic_token);
		return;
	}
	pmu = ioremap(res.start, resource_size(&res));
	if (!pmu) {
		pr_emerg(TPR "not ready: ioremap token %016llx\n", diag_panic_token);
		return;
	}
	if (!diag_boot_selection_normal(pmu, &inform2, &inform3)) {
		pr_emerg(TPR "not ready: boot selection not normal token %016llx\n",
			 diag_panic_token);
		goto unmap;
	}
	if (diag_reset_blocked(pmu, &off, &val, &mask)) {
		pr_emerg(TPR "not ready: reset-disable set (PMU %#x = %#x mask %#x) token %016llx\n",
			 off, val, mask, diag_panic_token);
		goto unmap;
	}
	diag_pmu = pmu;
	ret = atomic_notifier_chain_register(&panic_notifier_list, &diag_panic_nb);
	if (ret) {
		pr_emerg(TPR "not ready: notifier %d token %016llx\n", ret, diag_panic_token);
		diag_pmu = NULL;
		goto unmap;
	}
	/* Publishes diag_pmu and the token to the arm store and the guard. */
	atomic_set_release(&diag_route, RT_STANDBY);
	pr_emerg(TPR "standby token %016llx\n", diag_panic_token);
	return;
unmap:
	iounmap(pmu);
}
#else
static inline int diag_guard_panic_branch(void)
{
	return NOTIFY_DONE;
}

static inline void diag_panic_setup(struct device_node *np)
{
}
#endif /* CONFIG_CROWNLTE_TRIAL_PANIC_RESET */

static int diagnostic_restart_guard(struct notifier_block *nb,
				    unsigned long mode, void *cmd)
{
	struct diagnostic_restart *ctx;
	struct sys_off_data data = { .mode = mode, .cmd = cmd };
	int ret = NOTIFY_STOP;

	(void)nb;
	/* Trial builds: the panic CPU resets only through a FIRING route. */
	if (diag_guard_panic_branch() == NOTIFY_STOP)
		return NOTIFY_STOP;
	rcu_read_lock();
	ctx = rcu_dereference(diagnostic_context);
	if (ctx) {
		data.cb_data = ctx;
		ret = diagnostic_restart_final(&data);
	} else {
		pr_emerg("Diagnostic restart context unavailable; physical reset required\n");
	}
	rcu_read_unlock();
	return ret;
}

static struct notifier_block diagnostic_guard = {
	.notifier_call = diagnostic_restart_guard,
	.priority = 255,
};

/*
 * Kernel-internal emergency reset (crownlte audio A2: a DSP that could not
 * be stopped while the CL0 watchdog cannot end the boot). It is the PMU
 * sequence of a default restart(2) without device shutdown:
 * diagnostic_prepare_locked() (normal INFORM2/INFORM3, ACPM STOP per the
 * reset policy), emergency_prepared published, then emergency_restart() ->
 * machine_restart() -> the restart guard above (prerequisites and INFORM
 * re-checked, PMU SWRESET).
 * The check below requires the DFD dump to be off, so the guard's DFD
 * preparation is the read-only no-op it is in the default restart.
 */
static const char *diagnostic_check(struct diagnostic_restart *ctx)
{
	unsigned int main_rev, sub_rev;

	if (!ctx)
		return "no published diagnostic restart context";
	if (!cal_if_is_initialized())
		return "CAL not initialised";
	id_get_rev(&main_rev, &sub_rev);
	if (main_rev != ctx->revision)
		return "chip revision differs from the one at probe";
	if (!diagnostic_reasons_valid(ctx))
		return "boot reasons INFORM2/INFORM3 are not the normal ones";
	if (readl(ctx->pmu + DFD) & BIT(0))
		return "DFD dump enabled";
	return NULL;
}

const char *exynos9810_diagnostic_restart_check(void)
{
	const char *why;

	mutex_lock(&diagnostic_context_lock);
	why = diagnostic_check(rcu_dereference_protected(diagnostic_context,
				lockdep_is_held(&diagnostic_context_lock)));
	mutex_unlock(&diagnostic_context_lock);
	return why;
}

static long diagnostic_emergency_on_cpu(void *arg)
{
	struct diagnostic_restart *ctx;
	const char *reason = arg, *why;
	bool transition;
	int i;

	/*
	 * A concurrent restart(2) holds system_transition_mutex. Let it finish
	 * if it can (it ends in the same SWRESET, after device shutdown), but
	 * never block on it: its device shutdown can wait for the caller of
	 * this function (the A2 worker, via its .shutdown). Going on without
	 * it is safe because the guard accepts the emergency preparation,
	 * which that restart's callbacks do not clear.
	 */
	for (i = 0; !(transition = mutex_trylock(&system_transition_mutex)) && i < 100; i++)
		msleep(100);
	if (!transition)
		pr_emerg("Diagnostic emergency restart: a system transition is still running after 10 s; going on without it\n");
	/* The context lock keeps ctx and its PMU mapping published. */
	mutex_lock(&diagnostic_context_lock);
	ctx = rcu_dereference_protected(diagnostic_context,
					lockdep_is_held(&diagnostic_context_lock));
	why = diagnostic_check(ctx);
	if (!why) {
		pr_emerg("Diagnostic emergency restart (%s) on CPU%d: normal boot reasons, STOP, PMU SWRESET; no device shutdown\n",
			 reason, raw_smp_processor_id());
		if (diagnostic_prepare_locked(ctx)) {
			smp_store_release(&ctx->emergency_prepared, true);
			emergency_restart();	/* does not return on arm64 */
			why = "emergency_restart() returned";
			WRITE_ONCE(ctx->emergency_prepared, false);
		} else {
			why = "restart preparation refused (boot reasons or STOP)";
		}
	}
	mutex_unlock(&diagnostic_context_lock);
	if (transition)
		mutex_unlock(&system_transition_mutex);
	pr_emerg("Diagnostic emergency restart (%s) refused: %s\n", reason, why);
	return -EIO;
}

/* arm64 is always SMP; the field only exists with CONFIG_SMP. */
static bool diagnostic_caller_pinned(void)
{
#ifdef CONFIG_SMP
	return current->migration_disabled;
#else
	return false;
#endif
}

/*
 * The CPU is chosen and the work runs on it under the CPU hotplug read lock
 * (the work_on_cpu_safe() pattern, with the selection inside), so the chosen
 * CPU cannot go offline between the online check and the end of the work.
 *
 * Caller contract: process context; not migration-disabled; holding no CPU
 * hotplug lock and no lock that a hotplug operation or its callbacks take.
 * A migration-disabled caller deadlocks against an offline of its own CPU:
 * the offline holds the hotplug write lock and waits in
 * sched_cpu_wait_empty() for every task pinned to that CPU, the caller
 * waits in cpus_read_lock() for the offline, and the work has not started,
 * so none of the bounds below applies (Sol R4; the round 3 analysis missed
 * this). Such a caller is therefore refused (-EDEADLK, with a warning)
 * before any lock is taken. The A2 worker ends its pin before its reset
 * fallback calls this.
 *
 * Deadlock analysis, for a caller that keeps the contract:
 *  - a hotplug operation already in progress: cpus_read_lock() waits for it,
 *    and it does not wait for the caller: an unpinned task is pushed off a
 *    dying CPU (balance_push()), the workqueue offline callback unbinds a
 *    per-CPU kworker caller without waiting for its work, and no hotplug
 *    callback waits for the A2 worker or this driver;
 *  - a hotplug operation started later waits until the work returns (bounded
 *    by the 10 s transition wait and the bounded STOP) or the reset;
 *  - nothing in the work takes cpus_read_lock() again (a recursive read with
 *    a writer queued would deadlock): msleep, trylock, the context lock,
 *    device_trylock, the ACPM spin_trylock IPC, emergency_restart();
 *  - a concurrent restart(2) holds system_transition_mutex, and its device
 *    shutdown waits in the A2 .shutdown for the A2 worker that called this.
 *    It takes no CPU hotplug lock before device shutdown returns
 *    (migrate_to_reboot_cpu() comes later). The work only trylocks the
 *    transition mutex, for at most 10 s, which breaks the cycle; a hotplug
 *    writer between the two (holding cpu_add_remove_lock) is bounded the
 *    same way;
 *  - suspend takes system_transition_mutex and then the hotplug write lock,
 *    the reverse order, but the work only trylocks it, with the same bound
 *    (and A2 refuses suspend after its test anyway).
 */
int exynos9810_diagnostic_emergency_restart(const char *reason)
{
	long ret;
	int cpu;

	might_sleep();
	/* Contract above: a pinned caller could deadlock in cpus_read_lock(). */
	if (WARN_ON_ONCE(diagnostic_caller_pinned())) {
		pr_emerg("Diagnostic emergency restart (%s) refused: caller is migration-disabled (CPU hotplug deadlock risk)\n",
			 reason);
		return -EDEADLK;
	}
	cpus_read_lock();
	/* the reboot CPU, as kernel_restart() -> migrate_to_reboot_cpu() */
	cpu = reboot_cpu;
	if (cpu < 0 || cpu >= nr_cpu_ids || !cpu_online(cpu))
		cpu = cpumask_first(cpu_online_mask);
	ret = work_on_cpu(cpu, diagnostic_emergency_on_cpu, (void *)reason);
	cpus_read_unlock();
	return ret;
}

static bool diagnostic_topology_valid(void)
{
	struct device_node *cpu;
	unsigned long mask = 0;
	u32 reg;
	unsigned int bit;

	for_each_of_cpu_node(cpu) {
		if (of_property_read_u32(cpu, "reg", &reg))
			goto invalid;
		if (reg <= 3 && of_device_is_compatible(cpu, "arm,cortex-a55"))
			bit = reg;
		else if (reg >= 0x100 && reg <= 0x103 &&
			 of_device_is_compatible(cpu, "samsung,mongoose-m3"))
			bit = reg - 0x100 + 4;
		else
			goto invalid;
		if (mask & BIT(bit))
			goto invalid;
		mask |= BIT(bit);
	}
	return mask == 0xff;
invalid:
	of_node_put(cpu);
	return false;
}

static void diagnostic_supplier_put(void *data)
{
	put_device(data);
}

static void diagnostic_framework_put(void *data)
{
	of_node_put(data);
}

static void diagnostic_retire_context(void *data)
{
	struct diagnostic_restart *ctx = data;

	/* Blocking notifier unregistration waits for any preparation callback. */
	unregister_sys_off_handler(ctx->prepare_handler);
	/* G-POWEROFF (NULL without the gate); the atomic one syncs RCU */
	unregister_sys_off_handler(ctx->poweroff_prepare_handler);
	unregister_sys_off_handler(ctx->poweroff_handler);
	if (ctx->power_key_gdev)
		gpio_device_put(ctx->power_key_gdev);
	of_node_put(ctx->charger_bus);
	mutex_lock(&diagnostic_context_lock);
	if (rcu_access_pointer(diagnostic_context) == ctx)
		rcu_assign_pointer(diagnostic_context, NULL);
	/* Final atomic callback's read-side ownership ends before devres release. */
	synchronize_rcu();
	mutex_unlock(&diagnostic_context_lock);
}

static int diagnostic_restart_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct diagnostic_restart *ctx;
	struct platform_device *supplier;
	struct device_node *np;
	struct resource res;
	unsigned int sub_rev;
	int ret;

	if (!of_machine_is_compatible("samsung,crownlte") ||
	    !diagnostic_topology_valid())
		return -EINVAL;
	if (!cal_if_is_initialized())
		return -EPROBE_DEFER;
	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	id_get_rev(&ctx->revision, &sub_rev);
	if (ctx->revision > 15)
		return -EINVAL;
	ret = of_address_to_resource(dev->of_node, 0, &res);
	if (ret || res.start != 0x14060000 || resource_size(&res) != 0x4000)
		return -EINVAL;
	/* CAL already maps this shared PMU; avoid claiming its resource twice. */
	ctx->pmu = devm_ioremap(dev, res.start, resource_size(&res));
	if (!ctx->pmu)
		return -ENOMEM;
	/* Read-only: the boot shim resets these to normal (0x12345678/0x12345670). */
	dev_info(dev, "boot selection at probe: INFORM2=%#x INFORM3=%#x\n",
		 readl(ctx->pmu + INFORM2), readl(ctx->pmu + INFORM3));
	ctx->framework = of_parse_phandle(dev->of_node, "samsung,acpm-framework", 0);
	if (!ctx->framework ||
	    !of_device_is_compatible(ctx->framework, "samsung,exynos-acpm")) {
		of_node_put(ctx->framework);
		return -EINVAL;
	}
	ret = devm_add_action_or_reset(dev, diagnostic_framework_put, ctx->framework);
	if (ret)
		return ret;
	np = of_parse_phandle(dev->of_node, "samsung,acpm-ipc", 0);
	if (!np || !of_device_is_compatible(np, "samsung,exynos-acpm-ipc")) {
		of_node_put(np);
		return -EINVAL;
	}
	supplier = of_find_device_by_node(np);
	of_node_put(np);
	if (IS_ENABLED(CONFIG_EXYNOS9810_DIAGNOSTIC_ORIGINAL_RESET)) {
		/* Optional transport must not control the independent PMU context.
		 * Keep only a device reference here. A dependency link would make
		 * supplier unbind retire this reset context. Each STOP call instead
		 * holds the supplier lock until all owned transport access ends.
		 */
		if (supplier) {
			ctx->supplier = &supplier->dev;
			ret = devm_add_action_or_reset(dev, diagnostic_supplier_put,
						       ctx->supplier);
			if (ret)
				return ret;
		}
	} else {
		if (!supplier)
			return -EPROBE_DEFER;
		ctx->supplier = &supplier->dev;
		ret = devm_add_action_or_reset(dev, diagnostic_supplier_put, ctx->supplier);
		if (ret)
			return ret;
		device_lock(ctx->supplier);
		if (!device_is_bound(ctx->supplier) || !dev_get_drvdata(ctx->supplier))
			ret = -EPROBE_DEFER;
		else if (!device_link_add(dev, ctx->supplier, DL_FLAG_AUTOREMOVE_CONSUMER))
			ret = -EINVAL;
		else
			ret = 0;
		device_unlock(ctx->supplier);
		if (ret)
			return ret;
	}
	/* Devres unregisters callbacks before the optional supplier ref and MMIO disappear. */
	ctx->command_notifier.notifier_call = diagnostic_command;
	ret = devm_register_reboot_notifier(dev, &ctx->command_notifier);
	if (ret)
		return ret;
	ctx->prepare_handler = register_sys_off_handler(SYS_OFF_MODE_RESTART_PREPARE,
						       255, diagnostic_prepare, ctx);
	if (IS_ERR(ctx->prepare_handler))
		return PTR_ERR(ctx->prepare_handler);
	ret = devm_add_action_or_reset(dev, diagnostic_retire_context, ctx);
	if (ret)
		return ret;
	if (of_property_read_bool(dev->of_node, "samsung,g-poweroff-armed"))
		diagnostic_poweroff_register(dev, ctx);
	mutex_lock(&diagnostic_context_lock);
	if (rcu_access_pointer(diagnostic_context))
		ret = -EBUSY;
	else
		rcu_assign_pointer(diagnostic_context, ctx);
	mutex_unlock(&diagnostic_context_lock);
	if (!ret) {
		if (IS_ENABLED(CONFIG_EXYNOS9810_DIAGNOSTIC_ORIGINAL_RESET))
			dev_warn(dev, "Experimental original-style diagnostic reset ready; STOP best-effort, hardware unproven\n");
		else
			dev_info(dev, "Experimental checked diagnostic restart ready; guard installed\n");
	}
	return ret;
}

static const struct of_device_id diagnostic_restart_match[] = {
	{ .compatible = "samsung,exynos9810-crownlte-diagnostic-restart" },
	{}
};

static struct platform_driver diagnostic_restart_driver = {
	.probe = diagnostic_restart_probe,
	.driver = {
		.name = "exynos9810-diagnostic-restart",
		.of_match_table = diagnostic_restart_match,
	},
};

static int __init diagnostic_restart_init(void)
{
	struct device_node *np;
	int ret;
	bool enabled;

	np = of_find_compatible_node(NULL, NULL,
			"samsung,exynos9810-crownlte-diagnostic-restart");
	enabled = np && of_device_is_available(np);
	if (!enabled) {
		of_node_put(np);
		return 0;
	}
	ret = register_restart_handler(&diagnostic_guard);
	if (ret) {
		of_node_put(np);
		return ret;
	}
	/* Trial builds: the panic route's setup on this node, ending in standby. */
	diag_panic_setup(np);
	of_node_put(np);
	/* If driver registration/probe fails, retain the independent refusal guard. */
	return platform_driver_register(&diagnostic_restart_driver);
}
device_initcall(diagnostic_restart_init);
