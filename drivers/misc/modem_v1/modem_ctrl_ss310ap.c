// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2010 Samsung Electronics.
 *
 * SS310AP (Exynos 9810 on-SoC Shannon CP) modem control: crownlte 6.12
 * forward port of 4.9 K49 drivers/misc/modem_v1/modem_ctrl_ss310ap.c
 * (Documentation/crownlte/modem-1.md). The file keeps its 4.9 name: init
 * writes /sys/module/modem_ctrl_ss310ap/parameters/ds_detect.
 *
 * 6.12 differences, all deliberate:
 *  - owner gate G-CP (modem_gate.c): nothing here powers, resets or
 *    signals the CP unless the DT arms it; CP_FAIL/CP_WDT are requested
 *    only then, disabled until the boot handshake enables them;
 *  - PMU CP_CTRL_NS/S only through the CAL SMC path (cal_cp_*); every CAL
 *    CP call is serialised (4.9 had no lock; the CP_FAIL/CP_WDT handlers
 *    run in hard IRQ context, so a spinlock);
 *  - shutdown/off stop the CP only if this boot powered it (4.9 asserted
 *    the CP reset unconditionally);
 *  - the board revision comes from the DT (model_info-system_rev) when the
 *    cmdline has no androidboot.revision (6.12 trials have none);
 *  - no 0xDEB "CP debug" reset escape, no CP_RST_N GPIO (none on crownlte).
 */

#include <linux/delay.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/kstrtox.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/mcu_ipc.h>
#include <linux/shm_ipc.h>
#include <linux/modem_notifier.h>

#include <linux/mfd/syscon.h>
#include <linux/regmap.h>
#include <soc/samsung/cal-if.h>

#include "modem_prj.h"
#include "modem_utils.h"
#include "link_device_memory.h"
#include "modem_variation.h"

#define MIF_INIT_TIMEOUT	(15 * HZ)

static struct modem_ctl *g_mc;
static DEFINE_SPINLOCK(cp_cal_lock);

/* -1: not given on the cmdline (6.12 trials); then the DT value is used */
static int sys_rev = -1;

#define CP_CAL_CALL(expr)						\
	({								\
		unsigned long __f;					\
		int __r;						\
		spin_lock_irqsave(&cp_cal_lock, __f);			\
		__r = (int)(expr);					\
		spin_unlock_irqrestore(&cp_cal_lock, __f);		\
		__r;							\
	})

#define CP_CAL_VOID(expr)						\
	do {								\
		unsigned long __f;					\
		spin_lock_irqsave(&cp_cal_lock, __f);			\
		expr;							\
		spin_unlock_irqrestore(&cp_cal_lock, __f);		\
	} while (0)

int ss310ap_cp_status(void)
{
	return CP_CAL_CALL(cal_cp_status());
}

int ss310ap_cp_init(void)
{
	return CP_CAL_CALL(cal_cp_init());
}

static irqreturn_t cp_wdt_handler(int irq, void *arg)
{
	struct modem_ctl *mc = (struct modem_ctl *)arg;
	struct io_device *iod;
	enum modem_state new_state;

	mif_disable_irq(&mc->irq_cp_wdt);
	mif_err("%s: ERR! CP_WDOG occurred\n", mc->name);

	if (mc->phone_state == STATE_ONLINE)
		modem_notify_event(MODEM_EVENT_WATCHDOG);

	CP_CAL_VOID(cal_cp_reset_req_clear());
	new_state = STATE_CRASH_WATCHDOG;

	mif_err("new_state = %s\n", cp_state_str(new_state));

	list_for_each_entry(iod, &mc->modem_state_notify_list, list)
		iod->modem_state_changed(iod, new_state);

	return IRQ_HANDLED;
}

static irqreturn_t cp_fail_handler(int irq, void *arg)
{
	struct modem_ctl *mc = (struct modem_ctl *)arg;
	struct io_device *iod;
	enum modem_state new_state;

	mif_disable_irq(&mc->irq_cp_fail);
	mif_err("%s: ERR! CP_FAIL occurred\n", mc->name);

	CP_CAL_VOID(cal_cp_active_clear());
	new_state = STATE_CRASH_RESET;

	mif_err("new_state = %s\n", cp_state_str(new_state));

	list_for_each_entry(iod, &mc->modem_state_notify_list, list)
		iod->modem_state_changed(iod, new_state);

	return IRQ_HANDLED;
}

static void cp_active_handler(void *arg)
{
	struct modem_ctl *mc = (struct modem_ctl *)arg;
	struct io_device *iod;
	int cp_on = ss310ap_cp_status();
	int cp_active = mbox_extract_value(MCU_CP, mc->mbx_cp_status,
					mc->sbi_lte_active_mask, mc->sbi_lte_active_pos);
	enum modem_state old_state = mc->phone_state;
	enum modem_state new_state = mc->phone_state;

	mif_err("old_state:%s cp_on:%d cp_active:%d\n",
		cp_state_str(old_state), cp_on, cp_active);

	if (!cp_active) {
		if (cp_on > 0) {
			new_state = STATE_OFFLINE;
			complete_all(&mc->off_cmpl);
		} else {
			mif_err("don't care!!!\n");
		}
	}

	if (old_state != new_state) {
		mif_err("new_state = %s\n", cp_state_str(new_state));

		if (old_state == STATE_ONLINE)
			modem_notify_event(MODEM_EVENT_EXIT);

		list_for_each_entry(iod, &mc->modem_state_notify_list, list)
			iod->modem_state_changed(iod, new_state);
	}
}

static int __init console_setup(char *str)
{
	if (get_option(&str, &sys_rev))
		pr_info("mif: board_rev : %d\n", sys_rev);
	return 0;
}
__setup("androidboot.revision=", console_setup);

static int ds_detect = 1;
module_param(ds_detect, int, 0664);
MODULE_PARM_DESC(ds_detect, "Dual SIM detect");

static int get_ds_detect(struct device_node *np)
{
	mif_info("Dual SIM detect = %d\n", ds_detect);
	return ds_detect - 1;
}

/* 4.9 CONFIG_HW_REV_DETECT read androidboot.revision; 6.12 trials have none */
static int ss310ap_sys_rev(void)
{
	struct device_node *root;
	const char *s;
	int rev = -1;

	if (sys_rev >= 0)
		return sys_rev;

	root = of_find_node_by_path("/");
	if (root && !of_property_read_string(root, "model_info-system_rev", &s) &&
	    !kstrtoint(s, 10, &rev) && rev >= 0) {
		mif_info("board_rev : %d (DT model_info-system_rev)\n", rev);
		sys_rev = rev;
	}
	of_node_put(root);
	return sys_rev;
}

static int init_mailbox_regs(struct modem_ctl *mc)
{
	struct platform_device *pdev = to_platform_device(mc->dev);
	struct device_node *np = pdev->dev.of_node;
	unsigned int mbx_ap_status;
	unsigned int sbi_ds_det_mask, sbi_ds_det_pos;
	unsigned int sbi_sys_rev_mask, sbi_sys_rev_pos;
	int ds_det, rev, i;

	for (i = 0; i < MAX_MBOX_NUM; i++)
		mbox_set_value(MCU_CP, i, 0);

	if (!np) {
		mif_info("non-DT project, can't set system_rev\n");
		return 0;
	}

	mif_dt_read_u32(np, "mbx_ap2cp_united_status", mbx_ap_status);
	mif_dt_read_u32(np, "sbi_sys_rev_mask", sbi_sys_rev_mask);
	mif_dt_read_u32(np, "sbi_sys_rev_pos", sbi_sys_rev_pos);
	mif_dt_read_u32(np, "sbi_ds_det_mask", sbi_ds_det_mask);
	mif_dt_read_u32(np, "sbi_ds_det_pos", sbi_ds_det_pos);

	rev = ss310ap_sys_rev();
	ds_det = get_ds_detect(np);
	if (rev < 0 || ds_det < 0) {
		mif_info("sys_rev:%d ds_det:%d\n", rev, ds_det);
		return -EINVAL;
	}

	mbox_update_value(MCU_CP, mbx_ap_status, rev,
		sbi_sys_rev_mask, sbi_sys_rev_pos);
	mbox_update_value(MCU_CP, mbx_ap_status, ds_det,
		sbi_ds_det_mask, sbi_ds_det_pos);

	mif_info("sys_rev:%d, ds_det:%u (0x%x)\n",
			rev, ds_det, mbox_get_value(MCU_CP, mbx_ap_status));
	return 0;
}

#define AP2CP_CFG_DONE		BIT(0)
#define AP2CP_CFG_ADDR		0x14820000

/* 4.9 ss310ap_on(): "If AP2CP_CFG is set, then CP_CPU will work" */
static int ss310ap_set_ap2cp_cfg(struct modem_ctl *mc)
{
	void __iomem *ap2cp_cfg = ioremap(AP2CP_CFG_ADDR, SZ_64);

	if (!ap2cp_cfg) {
		mif_err("AP2CP_CFG ioremap failed.\n");
		return -EACCES;
	}
	mif_err("__raw_readl(AP2CP_CFG): 0x%08x\n", __raw_readl(ap2cp_cfg));
	__raw_writel(AP2CP_CFG_DONE, ap2cp_cfg);
	mif_err("__raw_readl(AP2CP_CFG): 0x%08x\n", __raw_readl(ap2cp_cfg));
	mif_err("CP_CPU will work right now!!!\n");
	iounmap(ap2cp_cfg);
	return 0;
}

static int ss310ap_on(struct modem_ctl *mc)
{
	int ret;
	int cp_active = mbox_extract_value(MCU_CP, mc->mbx_cp_status,
						mc->sbi_lte_active_mask, mc->sbi_lte_active_pos);
	int cp_status = mbox_extract_value(MCU_CP, mc->mbx_cp_status,
						mc->sbi_cp_status_mask, mc->sbi_cp_status_pos);

	mif_err("+++\n");
	mif_err("cp_active:%d cp_status:%d\n", cp_active, cp_status);

	mc->receive_first_ipc = 0;

	mc->phone_state = STATE_OFFLINE;

	if (init_mailbox_regs(mc))
		mif_err("Failed to initialize mbox regs\n");

	mbox_update_value(MCU_CP, mc->mbx_ap_status, 1,
			mc->sbi_pda_active_mask, mc->sbi_pda_active_pos);

	/*
	 * CP_INIT and the AP BAAW are set up by EL3 at the secure-boot SMC;
	 * cal_cp_init() ran at the first SECURITY_REQ (gate: cp_powered).
	 */
	ret = ss310ap_set_ap2cp_cfg(mc);
	if (ret)
		return ret;

	msleep(300);

	mif_info("---\n");
	return 0;
}

/*
 * Stop the CP: 0 only when the reset was asserted and confirmed (the
 * cp_reset_assert sequence ends with a PMUCAL wait for the CP sequencer's
 * reset state, CENTRAL_SEQ_CP_STATUS = 0x80). Any error (a wait timeout, an
 * EL3 CP_CTRL refusal) leaves the CP "possibly powered" in the gate.
 */
static int ss310ap_stop_cp(struct modem_ctl *mc)
{
	int ret;

	mbox_set_interrupt(MCU_CP, mc->int_cp_wakeup);
	msleep(5);
	CP_CAL_VOID(cal_cp_enable_dump_pc_no_pg());
	ret = CP_CAL_CALL(cal_cp_reset_assert());
	if (ret) {
		mg_cp_stop_failed(&mc->gate);
		mif_err("CP stop FAILED (%d): reset not confirmed, CP possibly powered\n", ret);
		return ret < 0 ? ret : -EIO;
	}
	mg_cp_stopped(&mc->gate);
	mif_err("CP stopped: reset asserted and confirmed\n");
	return 0;
}

static int ss310ap_off(struct modem_ctl *mc)
{
	int ret;

	mif_err("+++\n");

	if (!mg_cp_stop_needed(&mc->gate)) {
		mif_err("CP not powered in this boot: nothing to stop\n");
		return 0;
	}
	ret = ss310ap_stop_cp(mc);
	if (ret)
		mif_err("--- CP stop FAILED (%d)\n", ret);
	else
		mif_err("--- CP stopped\n");
	return ret;
}

static int ss310ap_shutdown(struct modem_ctl *mc)
{
	struct io_device *iod;
	unsigned long timeout = msecs_to_jiffies(3000);
	unsigned long remain;

	mif_err("+++\n");

	if (!mg_cp_stop_needed(&mc->gate)) {
		mif_err("CP not powered in this boot: nothing to stop\n");
		return 0;
	}

	if (mc->phone_state == STATE_OFFLINE || ss310ap_cp_status() == 0)
		goto exit;

	reinit_completion(&mc->off_cmpl);
	remain = wait_for_completion_timeout(&mc->off_cmpl, timeout);
	if (remain == 0) {
		mif_err("T-I-M-E-O-U-T\n");
		mc->phone_state = STATE_OFFLINE;
		list_for_each_entry(iod, &mc->modem_state_notify_list, list)
			iod->modem_state_changed(iod, STATE_OFFLINE);
	}

exit:
	if (ss310ap_stop_cp(mc)) {
		mif_err("--- CP stop FAILED: CP possibly powered at reboot\n");
		return -EIO;
	}
	mif_err("--- CP stopped\n");
	return 0;
}

static int ss310ap_reset(struct modem_ctl *mc)
{
	int ret;

	mif_err("+++\n");

	mc->receive_first_ipc = 0;

	if (mc->phone_state == STATE_OFFLINE)
		return 0;

	if (mc->phone_state == STATE_ONLINE)
		modem_notify_event(MODEM_EVENT_RESET);

	/* Change phone state to OFFLINE */
	mc->phone_state = STATE_OFFLINE;

	if (mg_cp_stop_needed(&mc->gate) && ss310ap_cp_status()) {
		mif_err("CP aleady Init, try reset\n");
		mbox_set_interrupt(MCU_CP, mc->int_cp_wakeup);
		msleep(5);
		CP_CAL_VOID(cal_cp_enable_dump_pc_no_pg());
		ret = CP_CAL_CALL(cal_cp_reset_assert());
		if (!ret)
			ret = CP_CAL_CALL(cal_cp_reset_release());
		if (ret) {
			/* CP left in an unknown power state: stop it at shutdown */
			mg_cp_stop_failed(&mc->gate);
			mif_err("CP reset FAILED (%d): CP possibly powered, boot refused until reboot\n",
				ret);
			return ret < 0 ? ret : -EIO;
		}
		mbox_sw_reset(MCU_CP);
	}

	mif_err("---\n");
	return 0;
}

static int ss310ap_boot_on(struct modem_ctl *mc)
{
	struct link_device *ld = get_current_link(mc->iod);
	struct io_device *iod;
	int cnt = 100;

	mif_info("+++\n");

	if (ld->boot_on)
		ld->boot_on(ld, mc->bootd);

	list_for_each_entry(iod, &mc->modem_state_notify_list, list)
		iod->modem_state_changed(iod, STATE_BOOTING);

	while (mbox_extract_value(MCU_CP, mc->mbx_cp_status,
				mc->sbi_cp_status_mask, mc->sbi_cp_status_pos) == 0) {
		if (--cnt > 0)
			usleep_range(10000, 20000);
		else
			return -EACCES;
	}

	mif_disable_irq(&mc->irq_cp_wdt);
	mif_enable_irq(&mc->irq_cp_fail);

	mif_info("cp_status=%u\n",
			mbox_extract_value(MCU_CP, mc->mbx_cp_status,
					mc->sbi_cp_status_mask, mc->sbi_cp_status_pos));

	mif_info("---\n");
	return 0;
}

static int ss310ap_boot_off(struct modem_ctl *mc)
{
	struct io_device *iod;
	unsigned long remain;
	int err = 0;

	mif_info("+++\n");

	CP_CAL_VOID(cal_cp_disable_dump_pc_no_pg());
	reinit_completion(&mc->init_cmpl);
	remain = wait_for_completion_timeout(&mc->init_cmpl, MIF_INIT_TIMEOUT);
	if (remain == 0) {
		mif_err("T-I-M-E-O-U-T\n");
		err = -EAGAIN;
		goto exit;
	}

	mif_enable_irq(&mc->irq_cp_wdt);

	list_for_each_entry(iod, &mc->modem_state_notify_list, list)
		iod->modem_state_changed(iod, STATE_ONLINE);

	mif_info("---\n");

exit:
	mif_disable_irq(&mc->irq_cp_fail);
	return err;
}

static int ss310ap_boot_done(struct modem_ctl *mc)
{
	mif_info("+++\n");
	mif_info("---\n");
	return 0;
}

static int ss310ap_force_crash_exit(struct modem_ctl *mc)
{
	struct link_device *ld = get_current_link(mc->bootd);

	mif_err("+++\n");

	/* Make DUMP start */
	ld->force_dump(ld, mc->bootd);

	mif_err("---\n");
	return 0;
}

static void ss310ap_modem_boot_confirm(struct modem_ctl *mc)
{
	mbox_update_value(MCU_CP, mc->mbx_ap_status, 1,
			mc->sbi_ap_status_mask, mc->sbi_ap_status_pos);
	mif_info("ap_status=%u\n",
			mbox_extract_value(MCU_CP, mc->mbx_ap_status,
					mc->sbi_ap_status_mask, mc->sbi_ap_status_pos));
}

static void ss310ap_get_ops(struct modem_ctl *mc)
{
	mc->ops.modem_on = ss310ap_on;
	mc->ops.modem_off = ss310ap_off;
	mc->ops.modem_shutdown = ss310ap_shutdown;
	mc->ops.modem_reset = ss310ap_reset;
	mc->ops.modem_boot_on = ss310ap_boot_on;
	mc->ops.modem_boot_off = ss310ap_boot_off;
	mc->ops.modem_boot_done = ss310ap_boot_done;
	mc->ops.modem_force_crash_exit = ss310ap_force_crash_exit;
	mc->ops.modem_dump_start = NULL;	/* CP dumps refused (D5) */
	mc->ops.modem_boot_confirm = ss310ap_modem_boot_confirm;
}

static void ss310ap_get_pdata(struct modem_ctl *mc, struct modem_data *modem)
{
	struct modem_mbox *mbx = modem->mbx;

	mc->int_pda_active = mbx->int_ap2cp_active;

	mc->int_cp_wakeup = mbx->int_ap2cp_wakeup;

	mc->irq_phone_active = mbx->irq_cp2ap_active;

	mc->mbx_ap_status = mbx->mbx_ap2cp_status;
	mc->mbx_cp_status = mbx->mbx_cp2ap_status;

	mc->mbx_perf_req = mbx->mbx_cp2ap_perf_req;
	mc->irq_perf_req = mbx->irq_cp2ap_perf_req;

	mc->int_uart_noti = mbx->int_ap2cp_uart_noti;

	mc->sbi_lte_active_mask = mbx->sbi_lte_active_mask;
	mc->sbi_lte_active_pos = mbx->sbi_lte_active_pos;
	mc->sbi_cp_status_mask = mbx->sbi_cp_status_mask;
	mc->sbi_cp_status_pos = mbx->sbi_cp_status_pos;

	mc->sbi_pda_active_mask = mbx->sbi_pda_active_mask;
	mc->sbi_pda_active_pos = mbx->sbi_pda_active_pos;
	mc->sbi_ap_status_mask = mbx->sbi_ap_status_mask;
	mc->sbi_ap_status_pos = mbx->sbi_ap_status_pos;

	mc->sbi_uart_noti_mask = mbx->sbi_uart_noti_mask;
	mc->sbi_uart_noti_pos = mbx->sbi_uart_noti_pos;

	mc->sbi_crash_type_mask = mbx->sbi_crash_type_mask;
	mc->sbi_crash_type_pos = mbx->sbi_crash_type_pos;
}

/*
 * G-CP armed only: CP_FAIL (index 0) and CP_WDT (index 1), both disabled.
 * Device-managed, requested after mc was allocated: a probe failure frees
 * them (free_irq synchronises) before devres frees mc.
 */
static int ss310ap_request_cp_irqs(struct modem_ctl *mc,
				   struct platform_device *pdev)
{
	unsigned long flags = IRQF_NO_SUSPEND | IRQF_NO_THREAD | IRQF_NO_AUTOEN;
	int irq, ret;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	mif_init_irq(&mc->irq_cp_fail, irq, "cp_fail", flags);
	ret = mif_request_irq(mc->dev, &mc->irq_cp_fail, cp_fail_handler, mc);
	if (ret)
		return ret;
	/* CP_FAIL interrupt must be enabled only during CP booting */
	mc->irq_cp_fail.active = false;

	irq = platform_get_irq(pdev, 1);
	if (irq < 0)
		return irq;
	mif_init_irq(&mc->irq_cp_wdt, irq, "cp_wdt", flags);
	ret = mif_request_irq(mc->dev, &mc->irq_cp_wdt, cp_wdt_handler, mc);
	if (ret)
		return ret;
	/* CP_WDT interrupt must be enabled only after CP booting */
	mc->irq_cp_wdt.active = false;
	return 0;
}

/* devres, on probe failure before mc is freed: no mailbox callback reaches mc */
static void ss310ap_release_mbox(void *data)
{
	struct modem_ctl *mc = data;

	mcu_ipc_unregister_handler(MCU_CP, mc->irq_phone_active, cp_active_handler);
}

int ss310ap_init_modemctl_device(struct modem_ctl *mc, struct modem_data *pdata)
{
	struct platform_device *pdev = to_platform_device(mc->dev);
	int ret;

	mif_err("+++\n");

	g_mc = mc;

	ss310ap_get_ops(mc);
	ss310ap_get_pdata(mc, pdata);
	dev_set_drvdata(mc->dev, mc);

	init_completion(&mc->init_cmpl);
	init_completion(&mc->off_cmpl);

	if (!mg_hw_allowed(&mc->gate)) {
		mif_err("G-CP closed: CP_FAIL/CP_WDT and the mailbox stay unrequested%s\n",
			mc->gate.readonly ? " (M0 read-only discovery)" : "");
		mif_err("---\n");
		return 0;
	}

	ret = ss310ap_request_cp_irqs(mc, pdev);
	if (ret) {
		mif_err("Failed to request the CP interrupts (%d)\n", ret);
		return ret;
	}

	/* Register LTE_ACTIVE MBOX interrupt handler */
	ret = mbox_request_irq(MCU_CP, mc->irq_phone_active, cp_active_handler, mc);
	if (ret) {
		mif_err("Failed to mbox_request_irq %u with(%d)",
				mc->irq_phone_active, ret);
		return ret;
	}
	ret = devm_add_action_or_reset(mc->dev, ss310ap_release_mbox, mc);
	if (ret)
		return ret;

	mif_err("---\n");
	return 0;
}

/*
 * Read-only discovery (M0 trial, and M1 before the mailbox is armed): one
 * snapshot of what 4.9 reads before CP init, logged once. Plain reads of
 * non-secure PMU registers through the PMU syscon, CP_CTRL_NS/S through
 * the EL3 SMC (never MMIO), the GIC pending bit the CP init sequence waits
 * on, the mailbox registers (clock held by mcu_ipc). Nothing is written.
 * Not read: AP2CP_CFG (0x14820000; 4.9 first touches it after CP init).
 */
static const struct {
	u32 off;
	const char *name;
} ss310ap_pmu_regs[] = {
	{ 0x0038, "CP_STAT" },
	{ 0x0280, "CENTRAL_SEQ_CP_CONFIGURATION" },
	{ 0x0284, "CENTRAL_SEQ_CP_STATUS" },
	{ 0x0504, "RESET_SEQUENCER_STATUS" },
	{ 0x1320, "RESET_AHEAD_CP_SYS_PWR_REG" },
	{ 0x1324, "CLEANY_BUS_CP_SYS_PWR_REG" },
	{ 0x1328, "LOGIC_RESET_CP_SYS_PWR_REG" },
	{ 0x132c, "TCXO_GATE_CP_SYS_PWR_REG" },
	{ 0x1330, "CP_DISABLE_ISO_SYS_PWR_REG" },
	{ 0x1334, "CP_RESET_ISO_SYS_PWR_REG" },
	{ 0x1338, "CP_DUMP_PC_SYS_PWR_REG" },
};

#define SS310AP_GICD_CP_PEND	0x10101238	/* PMUCAL "INTERRUPT_SET_PENDING" */

void ss310ap_readonly_discovery(struct modem_ctl *mc)
{
	struct device_node *np = mc->dev->of_node;
	struct regmap *pmu;
	void __iomem *gicd;
	u32 v;
	int i, ret;

	mif_err("discovery (read only): G-CP %s%s, ds_detect %d, board_rev %d, CP memory map table %s\n",
		mc->gate.armed ? "armed" : "closed",
		mc->gate.readonly ? " (M0)" : "", ds_detect, ss310ap_sys_rev(),
		shm_get_use_cp_memory_map_flag() ? "found (warm)" : "absent (DT sizes)");

	pmu = syscon_regmap_lookup_by_phandle(np, "samsung,pmu-syscon");
	if (IS_ERR(pmu)) {
		mif_err("discovery: no samsung,pmu-syscon (%ld): PMU not read\n",
			PTR_ERR(pmu));
	} else {
		for (i = 0; i < ARRAY_SIZE(ss310ap_pmu_regs); i++) {
			ret = regmap_read(pmu, ss310ap_pmu_regs[i].off, &v);
			if (ret)
				mif_err("discovery: PMU+%#06x %s read error %d\n",
					ss310ap_pmu_regs[i].off,
					ss310ap_pmu_regs[i].name, ret);
			else
				mif_err("discovery: PMU+%#06x %s = 0x%08x\n",
					ss310ap_pmu_regs[i].off,
					ss310ap_pmu_regs[i].name, v);
		}
	}

	ret = CP_CAL_CALL(cal_cp_ctrl_read(true, &v));
	if (ret)
		mif_err("discovery: CP_CTRL_NS (SMC READ_CTRL) status %d\n", ret);
	else
		mif_err("discovery: CP_CTRL_NS (SMC READ_CTRL) = 0x%08x status 0\n", v);
	ret = CP_CAL_CALL(cal_cp_ctrl_read(false, &v));
	if (ret)
		mif_err("discovery: CP_CTRL_S (SMC READ_CTRL) status %d\n", ret);
	else
		mif_err("discovery: CP_CTRL_S (SMC READ_CTRL) = 0x%08x status 0\n", v);

	mif_err("discovery: cal_cp_status (RESET_SEQUENCER_STATUS[2:0]) = %d\n",
		ss310ap_cp_status());

	gicd = ioremap(SS310AP_GICD_CP_PEND, 4);
	if (gicd) {
		v = readl(gicd);
		mif_err("discovery: GICD 0x%08x = 0x%08x (bit 28 %u)\n",
			SS310AP_GICD_CP_PEND, v, (v >> 28) & 1);
		iounmap(gicd);
	}

	mcu_ipc_snapshot(MCU_CP);
	mif_err("discovery: mailbox writes refused so far: %u\n",
		mcu_ipc_refused_writes(MCU_CP));
}
