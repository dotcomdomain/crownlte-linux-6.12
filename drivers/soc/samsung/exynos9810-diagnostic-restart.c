// SPDX-License-Identifier: GPL-2.0
/* Experimental crownlte headless diagnostic return, never an Android ABI. */
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/i2c.h>
#include <linux/input-event-codes.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/panic.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/reboot.h>
#include <linux/rcupdate.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>
#include <soc/samsung/acpm_ipc_ctrl.h>
#include <soc/samsung/cal-if.h>
#include <soc/samsung/exynos9810-diagnostic-restart.h>
#include <soc/samsung/exynos9810-sleep-watch.h>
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
 * 4.9 exynos-reboot.c CPU_RESET_DISABLE_FROM_SOFTRESET, PEND_LITTLE bit 0 and
 * PEND_BIG bit 1 (panic-restart design r8 A4.2): read, never written; a set
 * bit refuses the sleep watch's SWRESET and (uart-a fix3) the checked
 * restart route (diagnostic_check()).
 */
#define CPU_RESET_DISABLE_FROM_SOFTRESET 0x41c
#define CPU_RESET_DISABLE_PEND 0x3
/*
 * The separate trial panic-restart route (branch panic-a-opus, design r8):
 * its DT marker on this node and its Kconfig switch. The sleep watch's
 * SWRESET exception is never set up next to it.
 */
#define TRIAL_PANIC_RESET_MARKER "samsung,trial-panic-reset"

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
	/*
	 * TRIAL ONLY (DT samsung,sleep-watch-panic-reset, original reset
	 * policy): the restart of the trial sleep watch's own panic may reset.
	 */
	bool sleep_watch_panic_reset;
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

	lockdep_assert_held(&diagnostic_context_lock);
	if (!cal_if_is_initialized())
		return false;
	id_get_rev(&main_rev, &sub_rev);
	if (main_rev != ctx->revision)
		return false;
	/* The original SEC wrapper writes INFORM2 then INFORM3 for normal boot. */
	writel(NORMAL_INFORM2, ctx->pmu + INFORM2);
	if (readl(ctx->pmu + INFORM2) != NORMAL_INFORM2)
		return false;
	writel(NORMAL_INFORM3, ctx->pmu + INFORM3);
	if (!diagnostic_reasons_valid(ctx))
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
 */
static int diagnostic_restart_final(struct sys_off_data *data)
{
	struct diagnostic_restart *ctx = data->cb_data;
	bool emergency = smp_load_acquire(&ctx->emergency_prepared);
	bool normal = diagnostic_default_cmd(data->cmd) &&
		      smp_load_acquire(&ctx->prepared) &&
		      READ_ONCE(ctx->default_requested);

	if (emergency && !normal)
		pr_emerg("Diagnostic restart: emergency preparation published; normal boot reasons used\n");
	if (!(emergency || normal) ||
	    !cal_if_is_initialized() || !diagnostic_reasons_valid(ctx) ||
	    diagnostic_dfd_prepare(ctx)) {
		pr_emerg("Diagnostic restart prerequisites failed; physical reset required\n");
		return NOTIFY_STOP;
	}
	/* DFD preparation must not have changed either boot-selection reason. */
	if (!diagnostic_reasons_valid(ctx))
		return NOTIFY_STOP;
	writel(1, ctx->pmu + SWRESET);
	/* If hardware did not reset, do not fall through to PSCI/generic handlers. */
	return NOTIFY_STOP;
}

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
	int raw;
	u32 v;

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

/*
 * TRIAL ONLY: the panic=30 restart of the trial sleep watch's own stall
 * panic (drivers/soc/samsung/exynos9810-sleep-watch.c; resume-b 4aee75cdd's
 * deep-resume exception, narrowed to that one panic) and, since fix4, of
 * the soft lockup panic inside a watched sleep cycle (the watch binds it
 * exactly: e9sw_panic_kind()). Without it the guard
 * refuses every panic restart and only the CL0 watchdog can reset; this is
 * the route that does not depend on the watchdog surviving SYS_SLEEP.
 *
 * Atomic (IRQs off, the other CPUs stopped, after kmsg_dump), so there is
 * no ACPM STOP (it can sleep): only with the original reset policy, under
 * which STOP is best effort anyway. Checked as the ordinary final restart
 * (CAL initialised, the chip revision of probe, normal INFORM2/INFORM3, the
 * DFD preparation, INFORM re-checked after it); INFORM2/INFORM3 are only
 * read, never written: the shim published the normal pair at boot, and a
 * SWRESET with it boots normally, the shim returning to Lineage as after a
 * watchdog reset. 0x41c (CPU reset disable from SWRESET, PEND_LITTLE and
 * PEND_BIG) must read clear before and after the DFD preparation (as
 * panic-restart design r8 A4.2 checks it), else no SWRESET: a CPU kept out
 * of the reset would not make it a plain full reset. If a check fails or
 * the SoC does not reset, returns: the restart spins and the CL0 watchdog,
 * given its backstop timeout by the watch's final stop, resets.
 */
static void diagnostic_sleep_watch_panic_reset(struct diagnostic_restart *ctx)
{
	unsigned int main_rev, sub_rev;
	const char *why = NULL;
	u32 rdis = 0;

	id_get_rev(&main_rev, &sub_rev);
	if (!cal_if_is_initialized())
		why = "CAL not initialised";
	else if (main_rev != ctx->revision)
		why = "chip revision differs from the one at probe";
	else if (!diagnostic_reasons_valid(ctx))
		why = "INFORM2/INFORM3 are not the normal ones";
	else if ((rdis = readl(ctx->pmu + CPU_RESET_DISABLE_FROM_SOFTRESET)) &
		 CPU_RESET_DISABLE_PEND)
		why = "0x41c CPU reset disable from SWRESET set";
	else if (diagnostic_dfd_prepare(ctx))
		why = "DFD preparation not confirmed";
	else if (!diagnostic_reasons_valid(ctx))
		why = "INFORM2/INFORM3 changed by the DFD preparation";
	else if ((rdis = readl(ctx->pmu + CPU_RESET_DISABLE_FROM_SOFTRESET)) &
		 CPU_RESET_DISABLE_PEND)
		why = "0x41c CPU reset disable from SWRESET set after the DFD preparation";
	if (why) {
		pr_emerg("Sleep watch panic: no SWRESET (%s; 0x41c %#x); the CL0 watchdog is the backstop\n",
			 why, rdis);
		return;
	}
	pr_emerg("Sleep watch panic: checked PMU SWRESET on CPU%d (INFORM2 %#x INFORM3 %#x: normal boot, the shim returns to Lineage; 0x41c %#x clear; ACPM STOP skipped)\n",
		 raw_smp_processor_id(), readl(ctx->pmu + INFORM2),
		 readl(ctx->pmu + INFORM3), rdis);
	writel(1, ctx->pmu + SWRESET);
	mdelay(1000);
	pr_emerg("Sleep watch panic: SWRESET did not reset; the CL0 watchdog is the backstop\n");
}

/*
 * Why the sleep watch's SWRESET exception is not set up although
 * samsung,sleep-watch-panic-reset is present, or NULL. It needs the
 * original reset policy, and it never coexists with the separate trial
 * panic-restart route (branch panic-a-opus, design r8): neither with that
 * route's DT marker on this node nor with its Kconfig switch built in. The
 * two trial routes are mutually exclusive; that series' setup refuses in
 * turn when samsung,sleep-watch-panic-reset is on the node.
 */
static const char *diagnostic_sleep_watch_refusal(struct device_node *np)
{
	if (!IS_ENABLED(CONFIG_EXYNOS9810_DIAGNOSTIC_ORIGINAL_RESET))
		return "needs the original reset policy";
	if (of_property_read_bool(np, TRIAL_PANIC_RESET_MARKER))
		return "the trial panic-restart route's " TRIAL_PANIC_RESET_MARKER " is on this node";
	if (IS_ENABLED(CONFIG_CROWNLTE_TRIAL_PANIC_RESET))
		return "the trial panic-restart route (CONFIG_CROWNLTE_TRIAL_PANIC_RESET) is built in";
	return NULL;
}

static int diagnostic_restart_guard(struct notifier_block *nb,
				    unsigned long mode, void *cmd)
{
	struct diagnostic_restart *ctx;
	struct sys_off_data data = { .mode = mode, .cmd = cmd };
	unsigned int cpu = raw_smp_processor_id();
	int ret = NOTIFY_STOP;

	(void)nb;
	rcu_read_lock();
	ctx = rcu_dereference(diagnostic_context);
	/*
	 * Only the trial sleep watch's own panic, or the soft lockup panic of
	 * a watched sleep cycle (both bound by the watch's panic notifier),
	 * restarted by panic() itself (emergency_restart(): no command) on the
	 * CPU that panicked; every other restart takes the ordinary path below.
	 */
	if (ctx && ctx->sleep_watch_panic_reset && !cmd &&
	    atomic_read(&panic_cpu) == (int)cpu &&
	    exynos9810_sleep_watch_panicked(cpu)) {
		diagnostic_sleep_watch_panic_reset(ctx);
	} else if (ctx) {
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
	/*
	 * uart-a fix3 (Sol R2-2, sleep-1.md 20.7): with a CPU reset disable
	 * from SWRESET pending, the SWRESET resets no CPU and
	 * machine_restart() halts ("Reboot failed"): no route.
	 */
	if (readl(ctx->pmu + CPU_RESET_DISABLE_FROM_SOFTRESET) &
	    CPU_RESET_DISABLE_PEND)
		return "0x41c CPU reset disable from SWRESET pending";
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
	ctx->sleep_watch_panic_reset =
		of_property_read_bool(dev->of_node, "samsung,sleep-watch-panic-reset") &&
		!diagnostic_sleep_watch_refusal(dev->of_node);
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
		if (ctx->sleep_watch_panic_reset)
			dev_warn(dev, "TRIAL ONLY: the trial sleep watch's own panic restarts with a checked SWRESET\n");
		else if (of_property_read_bool(dev->of_node, "samsung,sleep-watch-panic-reset"))
			dev_warn(dev, "samsung,sleep-watch-panic-reset refused: %s\n",
				 diagnostic_sleep_watch_refusal(dev->of_node));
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
	of_node_put(np);
	if (!enabled)
		return 0;
	ret = register_restart_handler(&diagnostic_guard);
	if (ret)
		return ret;
	/* If driver registration/probe fails, retain the independent refusal guard. */
	return platform_driver_register(&diagnostic_restart_driver);
}
device_initcall(diagnostic_restart_init);
