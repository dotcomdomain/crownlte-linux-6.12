// SPDX-License-Identifier: GPL-2.0
/*
 * MAX77705 USB-C/MUIC path switch for the Exynos9810 diagnostic board (Note9 wiring checked against live DT).
 *
 * The MAX77705 carries an embedded MCU ("USBC") that owns the Type-C CC
 * logic, BC1.2 charger detection and the D+/D- switches between the
 * connector and the AP. The AP talks to it over I2C at address 0x25 with an
 * opcode protocol: the opcode and its data go into AP_DATAOUT0.. (0x21..),
 * a write to AP_DATAOUT32 (0x41) terminates the command, the MCU answers in
 * AP_DATAIN0.. (0x51..).
 *
 * The switches are not set by the MCU itself. Samsung's MUIC driver sends
 * COMMAND_CONTROL1_WRITE (0x06) with COM_USB (D+ and D- to the AP) whenever
 * a USB host is attached, and its shutdown path resets the MCU
 * (max77705_reset_ic: register 0x80 = 0x0f), so a kernel entered from TWRP
 * finds the switches in their post-reset state and the host sees nothing on
 * D+/D- however well the SoC PHY is configured. This driver does the one
 * thing that is needed: it routes D+/D- to the AP, and repeats that whenever
 * VBUS reappears.
 *
 * crownlte hw4 adds, only with DT samsung,typec-roles, the USB-C role
 * handling (read-only role detection, the dwc3 role switch, the gated OTG
 * VBUS boost and the gated MCU interrupt), see the second half of the file.
 */
#include <linux/atomic.h>
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/export.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/pm_qos.h>
#include <linux/pm_wakeup.h>
#include <linux/soc/samsung/exynos9810-max77705-muic.h>
#include <linux/usb/role.h>
#include <linux/workqueue.h>

#define REG_UIC_HW_REV		0x00
#define REG_UIC_FW_REV		0x01
#define REG_UIC_INT		0x02
#define REG_CC_INT		0x03
#define REG_PD_INT		0x04
#define REG_VDM_INT		0x05
#define REG_USBC_STATUS1	0x06
#define REG_USBC_STATUS2	0x07
#define REG_BC_STATUS		0x08
#define  BC_STATUS_VBUSDET		BIT(7)
#define  BC_STATUS_PRCHGTYP_MASK	(0x7 << 3)
#define  BC_STATUS_DCDTMO		BIT(2)
#define  BC_STATUS_CHGTYP_MASK		(0x3 << 0)
#define REG_CC_STATUS0		0x0a
#define REG_CC_STATUS1		0x0b
#define REG_PD_STATUS0		0x0c
#define REG_PD_STATUS1		0x0d
#define REG_UIC_INT_M		0x0e
#define REG_CC_INT_M		0x0f
#define REG_PD_INT_M		0x10
#define REG_VDM_INT_M		0x11
#define REG_AP_DATAOUT0		0x21	/* OPCODE_WRITE */
#define REG_AP_DATAOUT32	0x41	/* OPCODE_WRITE_END */
#define REG_AP_DATAIN0		0x51	/* OPCODE_READ */

#define OPCODE_BC_CTRL1_READ	0x01
#define OPCODE_BC_CTRL1_WRITE	0x02
#define OPCODE_CONTROL1_READ	0x05
#define OPCODE_CONTROL1_WRITE	0x06

/*
 * CONTROL1: NoBCComp[7] RCPS[6] COMP2SW(D+)[5:3] COMN1SW(D-)[2:0]
 * 001 = USB (AP), 011 = UART, 111 = open.
 */
#define COM_USB			0x09
#define COM_OPEN		0x3f

static int s9p_muic_path = COM_USB;
module_param_named(path, s9p_muic_path, int, 0644);
MODULE_PARM_DESC(path, "CONTROL1 switch value to apply (0x09 USB, 0x3f open, -1 none)");

static int s9p_muic_poll_ms = 2000;
module_param_named(poll_ms, s9p_muic_poll_ms, int, 0644);

/*
 * Every I2C write this driver issues (the CONTROL1 opcode = one block write
 * to AP_DATAOUT0 plus one byte write to AP_DATAOUT32) is counted, so that the
 * read-only battery monitor can report all MAX77705 writes since boot.
 */
static atomic_t s9p_muic_writes = ATOMIC_INIT(0);

int exynos9810_max77705_muic_write_count(void)
{
	return atomic_read(&s9p_muic_writes);
}
EXPORT_SYMBOL_GPL(exynos9810_max77705_muic_write_count);

struct s9p_typec;

struct s9p_muic {
	struct i2c_client *client;
	struct s9p_typec *tc;	/* hw4, NULL without samsung,typec-roles */
	struct delayed_work work;
	u8 last_bc;
	bool applied;
};

static int muic_read(struct s9p_muic *m, u8 reg)
{
	return i2c_smbus_read_byte_data(m->client, reg);
}

static void muic_log_status(struct s9p_muic *m, const char *when)
{
	u8 st[8];
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(st); i++) {
		ret = muic_read(m, REG_USBC_STATUS1 + i);
		st[i] = ret < 0 ? 0xee : ret;
	}
	dev_info(&m->client->dev,
		 "%s: usbc1=%02x usbc2=%02x bc=%02x(vbus=%d chgtyp=%d prchg=%d) cc0=%02x cc1=%02x pd0=%02x pd1=%02x int=%02x/%02x/%02x/%02x\n",
		 when, st[0], st[1], st[2], !!(st[2] & BC_STATUS_VBUSDET),
		 st[2] & BC_STATUS_CHGTYP_MASK,
		 (st[2] & BC_STATUS_PRCHGTYP_MASK) >> 3,
		 st[4], st[5], st[6], st[7],
		 muic_read(m, REG_UIC_INT), muic_read(m, REG_CC_INT),
		 muic_read(m, REG_PD_INT), muic_read(m, REG_VDM_INT));
}

/* max77705_i2c_opcode_write(): opcode + data, then the end marker */
static int muic_opcode_write(struct s9p_muic *m, u8 opcode, const u8 *data,
			     int len)
{
	u8 buf[33];
	int ret;

	if (len > 32)
		return -EMSGSIZE;
	buf[0] = opcode;
	if (len)
		memcpy(buf + 1, data, len);
	atomic_inc(&s9p_muic_writes);
	ret = i2c_smbus_write_i2c_block_data(m->client, REG_AP_DATAOUT0,
					     len + 1, buf);
	if (ret < 0)
		return ret;
	if (len < 32) {
		atomic_inc(&s9p_muic_writes);
		ret = i2c_smbus_write_byte_data(m->client, REG_AP_DATAOUT32, 0);
	}
	return ret < 0 ? ret : 0;
}

static int muic_opcode_result(struct s9p_muic *m, u8 *out, int len)
{
	return i2c_smbus_read_i2c_block_data(m->client, REG_AP_DATAIN0, len,
					     out);
}

static int muic_set_path(struct s9p_muic *m, u8 val)
{
	u8 res[4] = {};
	int ret;

	ret = muic_opcode_write(m, OPCODE_CONTROL1_WRITE, &val, 1);
	if (ret) {
		dev_err(&m->client->dev, "CONTROL1 write failed: %d\n", ret);
		return ret;
	}
	msleep(20);
	muic_opcode_result(m, res, sizeof(res));
	dev_info(&m->client->dev,
		 "CONTROL1 <= %02x, MCU answered %02x %02x %02x %02x\n",
		 val, res[0], res[1], res[2], res[3]);
	m->applied = true;
	return 0;
}

static void muic_poll(struct work_struct *work)
{
	struct s9p_muic *m = container_of(work, struct s9p_muic, work.work);
	int bc = muic_read(m, REG_BC_STATUS);

	if (bc >= 0 && (u8)bc != m->last_bc) {
		dev_info(&m->client->dev, "BC_STATUS %02x -> %02x\n",
			 m->last_bc, bc);
		/* VBUS came back: the MCU may have dropped the switch setting */
		if ((bc & BC_STATUS_VBUSDET) && !(m->last_bc & BC_STATUS_VBUSDET)
		    && s9p_muic_path >= 0)
			muic_set_path(m, s9p_muic_path);
		m->last_bc = bc;
	}
	if (s9p_muic_poll_ms > 0)
		schedule_delayed_work(&m->work, msecs_to_jiffies(s9p_muic_poll_ms));
}

/*
 * ---------------------------------------------------------------------------
 * crownlte hw4: USB-C roles, OTG VBUS and the MCU interrupt
 * (Documentation/crownlte/hardware-4.md). Only with DT samsung,typec-roles on
 * this node; without it the driver is exactly the path switch above.
 *
 * Role detection reads the MCU status (4.9 drivers/ccic/max77705_cc.c and
 * max77705_pd.c), nothing is written to the MCU for it:
 *   CC_STATUS0 (0x0a) CCStat[2:0]: 0 no connection, 1 SINK (we sink, Rd),
 *     2 SOURCE (we source, Rp); 3..7 (audio/debug accessory, error,
 *     disabled, RFU) are not a USB attach.
 *   PD_STATUS1 (0x0d) bit 7 DataRole: 0 UFP, 1 DFP.
 *   PD_STATUS0 (0x0c) PDMsg: the last PD event; 0x1a PRSWAP_SRCTOSWAP and
 *     0x1b PRSWAP_SWAPTOSNK turn VBUS off, 0x1d PRSWAP_SWAPTOSRC on (4.9
 *     max77705_pd.c:534-553), read when PD_INT (0x04) PDMsgI is latched.
 *   UIC/CC/PD/VDM_INT (0x02..0x05) are clear-on-read latches; they are read
 *     every poll so a detach+re-attach between two polls (CC_INT CCStatI
 *     with an unchanged CCStat) is seen, and so the interrupt line is
 *     released when G-USBC-IRQ is open.
 * dwc3 (usb-role-switch phandle): host only while attached with DataRole
 * DFP, device otherwise (4.9 max77705_notify_dr_status(): UFP -> client,
 * DFP -> host; detach -> device); the data role of an unattached port is
 * ignored (4.9 current_pr == 0xFF). Three failed polls in a row count as a
 * detach: device mode, VBUS off.
 * VBUS follows the power role only (4.9 cc_SINK -> SNK + VBUS off,
 * cc_SOURCE -> SRC + VBUS on, edge-triggered, plus the PR_Swap messages).
 */

#define CCSTAT_MASK		0x07
#define CCSTAT_NONE		0
#define CCSTAT_SINK		1
#define CCSTAT_SOURCE		2
#define CCINT_CCSTATI		BIT(0)
#define PDINT_PDMSGI		BIT(7)
#define PDINT_DATAROLEI		BIT(5)
#define PD1_DATAROLE_DFP	BIT(7)
#define PDMSG_SRCTOSWAP		0x1a
#define PDMSG_SWAPTOSNK		0x1b
#define PDMSG_SWAPTOSRC		0x1d
#define BC_CHGTYP_DCP		3

#define TC_POLL_IDLE_MS		500	/* unattached or sink: deferrable */
#define TC_POLL_RETRY_MS	500	/* a role or restore to retry */
#define TC_POLL_SRC_MS		100	/* attached as source: PR_Swap, overcurrent */
#define TC_POLL_IRQ_IDLE_MS	2000	/* with the interrupt: backup only */
#define TC_FAIL_MAX		3

/*
 * MAX77705 charger (I2C 0x69), 4.9 include/linux/mfd/max77705-private.h and
 * drivers/battery_v2/include/charger/max77705_charger.h.
 */
#define CHG_ADDR		0x69
#define CHG_DTLS_00		0xb3
#define  DTLS00_CHGIN(x)	(((x) >> 5) & 0x3)	/* MAX77705_CHGIN_DTLS 0x60 */
#define  DTLS00_WCIN(x)		(((x) >> 3) & 0x3)	/* MAX77705_WCIN_DTLS 0x18 */
#define  DTLS_INPUT_VALID	0x3
#define CHG_DTLS_02		0xb5
#define  DTLS02_BYP_OVC		BIT(0)	/* BYP_DTLS bit 0: bypass overcurrent */
#define CHG_CNFG_00		0xb7
#define  CNFG00_OTG_CTRL	0x0a	/* CHG_CNFG_00_OTG_CTRL = OTG[1] | BOOST[3] */
#define CHG_CNFG_02		0xb9
#define  CNFG02_OTG_ILIM_MASK	0xc0	/* CHG_CNFG_02_OTG_ILIM_MASK */
#define  CNFG02_OTG_ILIM_900	0x40	/* MAX77705_OTG_ILIM_900 << 6 */
#define CHG_CNFG_06		0xbd
#define  CNFG06_CHGPROT_MASK	0x0c	/* 0b11 = unlocked */
#define CHG_CNFG_08		0xbf
#define  CNFG08_FSW_MASK	0x03	/* CHG_CNFG_08_REG_FSW_MASK */
#define  CNFG08_FSW_3MHZ	0x00	/* MAX77705_CHG_FSW_3MHz */
#define CHG_CNFG_12		0xc3
#define  CNFG12_DISKIP		0x01	/* MAX77705_DISABLE_SKIP << 0 */

/* MAX77705 top level (I2C 0x66), for G-USBC-IRQ only */
#define TOP_ADDR		0x66
#define TOP_PMICREV		0x01
#define TOP_INTSRC		0x22
#define TOP_INTSRC_MASK		0x23
#define  INTSRC_CHG_TOP_FG	0x07
#define  INTSRC_USBC		0x08

#define XFER_TRIES		3

struct s9p_typec {
	struct s9p_muic *m;
	struct device *dev;
	struct i2c_adapter *adap;
	struct mutex lock;
	struct delayed_work work;	/* attached or boost on */
	struct delayed_work idle;	/* deferrable, unattached */
	bool stopping;

	/* port state */
	bool attached;
	int cc;
	bool pr_src;
	bool host_wanted;
	int fails;
	bool failsafe_logged;

	/* dwc3 role switch */
	struct usb_role_switch *sw;
	enum usb_role role;
	bool sw_logged;

	/* VBUS boost, gate G-OTG */
	bool otg_armed;
	bool vbus_on;
	bool ovc, lost, fault;		/* latched until detach */
	bool refused_logged;
	u8 sv_ilim, sv_fsw, sv_skip;
	bool wr_ilim, wr_fsw, wr_skip;
	struct wakeup_source *ws;
	u32 cpu, cpu_max_khz;
	struct freq_qos_request qos;
	bool qos_on;
	unsigned long otg_on_count, ovc_count;

	/* MCU interrupt, gate G-USBC-IRQ */
	bool irq_armed;
	int irq;
	bool irq_req, irq_wake;
	bool irq_on;		/* serving the port (not storm-disabled) */
	bool masks_written;
	u8 sv_intsrc_mask, sv_cc_int_m, sv_pd_int_m;
	unsigned long storm_start;
	unsigned int storm_n;
};

static const char *const tc_role_name[] = {
	[USB_ROLE_NONE] = "none", [USB_ROLE_HOST] = "host",
	[USB_ROLE_DEVICE] = "device",
};

static int tc_xread(struct s9p_typec *t, u16 addr, u8 reg)
{
	union i2c_smbus_data d;
	int i, ret = -EIO;

	for (i = 0; i < XFER_TRIES; i++) {
		ret = i2c_smbus_xfer(t->adap, addr, 0, I2C_SMBUS_READ, reg,
				     I2C_SMBUS_BYTE_DATA, &d);
		if (!ret)
			return d.byte;
	}
	return ret;
}

/*
 * The only MAX77705 write path of the hw4 code: one register, the masked
 * field only, the register re-read right before and read back after (the
 * field must read as written, else -EIO). Callers checked their gate.
 */
static int tc_xupdate(struct s9p_typec *t, u16 addr, u8 reg, u8 mask, u8 val,
		      const char *gate)
{
	union i2c_smbus_data d;
	int i, old, rb, ret = -EIO;

	old = tc_xread(t, addr, reg);
	if (old < 0)
		return old;
	d.byte = (old & ~mask) | (val & mask);
	if (d.byte == old)
		return 0;
	for (i = 0; i < XFER_TRIES; i++) {
		atomic_inc(&s9p_muic_writes);
		ret = i2c_smbus_xfer(t->adap, addr, 0, I2C_SMBUS_WRITE, reg,
				     I2C_SMBUS_BYTE_DATA, &d);
		if (!ret)
			break;
	}
	if (ret) {
		dev_err(t->dev, "%s: write %02x:%02x <= %02x failed: %d\n",
			gate, addr, reg, d.byte, ret);
		return ret;
	}
	rb = tc_xread(t, addr, reg);
	if (rb < 0 || (rb & mask) != (val & mask)) {
		dev_err(t->dev, "%s: %02x:%02x read back %02x, wanted %02x/%02x\n",
			gate, addr, reg, rb < 0 ? 0xee : rb, val & mask, mask);
		return rb < 0 ? rb : -EIO;
	}
	dev_info(t->dev, "%s: %02x:%02x %02x -> %02x\n", gate, addr, reg, old,
		 rb);
	return 0;
}

/* ---- VBUS boost (4.9 max77705_set_otg()), gate G-OTG ---- */

static void tc_otg_qos(struct s9p_typec *t, bool on)
{
	struct cpufreq_policy *pol;
	int ret;

	if (!t->cpu_max_khz || on == t->qos_on)
		return;
	if (!on) {
		freq_qos_remove_request(&t->qos);
		t->qos_on = false;
		return;
	}
	pol = cpufreq_cpu_get(t->cpu);
	if (!pol) {
		dev_warn(t->dev, "G-OTG: no cpufreq policy for cpu%u: no %u kHz cap\n",
			 t->cpu, t->cpu_max_khz);
		return;
	}
	ret = freq_qos_add_request(&pol->constraints, &t->qos, FREQ_QOS_MAX,
				   t->cpu_max_khz);
	cpufreq_cpu_put(pol);
	if (ret < 0)
		dev_warn(t->dev, "G-OTG: cpu%u cap failed: %d\n", t->cpu, ret);
	else
		t->qos_on = true;
}

static void tc_otg_restore_fields(struct s9p_typec *t)
{
	if (t->wr_fsw && !tc_xupdate(t, CHG_ADDR, CHG_CNFG_08, CNFG08_FSW_MASK,
				     t->sv_fsw, "G-OTG"))
		t->wr_fsw = false;
	if (t->wr_skip && !tc_xupdate(t, CHG_ADDR, CHG_CNFG_12, CNFG12_DISKIP,
				      t->sv_skip, "G-OTG"))
		t->wr_skip = false;
	if (t->wr_ilim && !tc_xupdate(t, CHG_ADDR, CHG_CNFG_02,
				      CNFG02_OTG_ILIM_MASK, t->sv_ilim, "G-OTG"))
		t->wr_ilim = false;
}

/* boost off; lock held. A failed CNFG_00 write keeps vbus_on: retried. */
static int tc_otg_off(struct s9p_typec *t, const char *why)
{
	int ret;

	if (!t->vbus_on && !t->wr_fsw && !t->wr_skip && !t->wr_ilim)
		return 0;
	if (t->vbus_on) {
		ret = tc_xupdate(t, CHG_ADDR, CHG_CNFG_00, CNFG00_OTG_CTRL, 0,
				 "G-OTG");
		if (ret) {
			dev_err(t->dev, "VBUS off (%s): CNFG_00 write failed, retrying\n",
				why);
			return ret;
		}
		msleep(50);	/* 4.9: 50 ms after the boost off */
	}
	tc_otg_restore_fields(t);
	if (t->vbus_on)
		dev_info(t->dev, "VBUS off (%s)%s\n", why,
			 t->wr_fsw || t->wr_skip || t->wr_ilim ?
			 ", field restore pending" : "");
	t->vbus_on = false;
	tc_otg_qos(t, false);
	if (!t->irq_on)
		__pm_relax(t->ws);
	return 0;
}

static int tc_otg_save(struct s9p_typec *t, u8 reg, u8 mask, u8 *sv)
{
	int v = tc_xread(t, CHG_ADDR, reg);

	if (v < 0)
		return v;
	*sv = v & mask;
	return 0;
}

static int tc_otg_on(struct s9p_typec *t)
{
	int c06, d00, bc, ret;

	if (!t->otg_armed) {
		if (!t->refused_logged) {
			t->refused_logged = true;
			dev_info(t->dev, "VBUS needed (we are source): gate G-OTG closed, not switched on; only a self-powered device or a powered hub works\n");
		}
		return -EPERM;
	}
	/* 4.9 check_charger_unlock_state() would unlock CNFG_06: refused instead */
	c06 = tc_xread(t, CHG_ADDR, CHG_CNFG_06);
	d00 = tc_xread(t, CHG_ADDR, CHG_DTLS_00);
	bc = muic_read(t->m, REG_BC_STATUS);
	if (c06 < 0 || d00 < 0 || bc < 0) {
		ret = c06 < 0 ? c06 : d00 < 0 ? d00 : bc;
		goto refuse;
	}
	if ((c06 & CNFG06_CHGPROT_MASK) != CNFG06_CHGPROT_MASK) {
		ret = -EACCES;
		dev_err(t->dev, "VBUS refused: charger registers locked (CNFG_06 %02x)\n", c06);
		goto latch;
	}
	if (DTLS00_CHGIN(d00) == DTLS_INPUT_VALID) {
		ret = -EBUSY;
		dev_err(t->dev, "VBUS refused: external VBUS present (DTLS_00 %02x)\n", d00);
		goto latch;
	}
	if (DTLS00_WCIN(d00) == DTLS_INPUT_VALID) {
		ret = -EBUSY;
		dev_err(t->dev, "VBUS refused: wireless input present (DTLS_00 %02x; 4.9 first lowers the pad to 5 V)\n", d00);
		goto latch;
	}
	if ((bc & BC_STATUS_CHGTYP_MASK) == BC_CHGTYP_DCP) {
		ret = -EPERM;
		dev_err(t->dev, "VBUS refused: a dedicated charger signature on a sink port (4.9 USB killer guard)\n");
		goto latch;
	}
	ret = tc_otg_save(t, CHG_CNFG_02, CNFG02_OTG_ILIM_MASK, &t->sv_ilim);
	if (!ret)
		ret = tc_otg_save(t, CHG_CNFG_08, CNFG08_FSW_MASK, &t->sv_fsw);
	if (!ret)
		ret = tc_otg_save(t, CHG_CNFG_12, CNFG12_DISKIP, &t->sv_skip);
	if (ret)
		goto refuse;

	tc_otg_qos(t, true);		/* 4.9 OTG_LIMIT step OTG_ON: cpu cap */
	if (!t->irq_on)
		__pm_stay_awake(t->ws);
	t->wr_ilim = true;
	ret = tc_xupdate(t, CHG_ADDR, CHG_CNFG_02, CNFG02_OTG_ILIM_MASK,
			 CNFG02_OTG_ILIM_900, "G-OTG");
	if (!ret) {
		t->wr_fsw = true;
		ret = tc_xupdate(t, CHG_ADDR, CHG_CNFG_08, CNFG08_FSW_MASK,
				 CNFG08_FSW_3MHZ, "G-OTG");
	}
	if (!ret) {
		t->wr_skip = true;
		ret = tc_xupdate(t, CHG_ADDR, CHG_CNFG_12, CNFG12_DISKIP,
				 CNFG12_DISKIP, "G-OTG");
	}
	if (!ret) {
		t->vbus_on = true;	/* from here the off path clears CNFG_00 */
		ret = tc_xupdate(t, CHG_ADDR, CHG_CNFG_00, CNFG00_OTG_CTRL,
				 CNFG00_OTG_CTRL, "G-OTG");
	}
	if (ret) {
		dev_err(t->dev, "VBUS on failed (%d): undoing\n", ret);
		tc_otg_off(t, "on failed");
		t->fault = true;
		return ret;
	}
	t->otg_on_count++;
	dev_info(t->dev, "VBUS on (boost, OTG_ILIM 900 mA, FSW 3 MHz, skip off)\n");
	return 0;

refuse:
	dev_err(t->dev, "VBUS refused: charger/MCU read failed: %d\n", ret);
latch:
	t->fault = true;	/* no retry until detach */
	return ret;
}

/* while the boost is on: 4.9 BYP_I overcurrent (polled) and a lost boost */
static void tc_otg_monitor(struct s9p_typec *t)
{
	int d02, c00;

	if (!t->vbus_on)
		return;
	d02 = tc_xread(t, CHG_ADDR, CHG_DTLS_02);
	c00 = tc_xread(t, CHG_ADDR, CHG_CNFG_00);
	if (d02 >= 0 && (d02 & DTLS02_BYP_OVC)) {
		t->ovc = true;
		t->ovc_count++;
		dev_err(t->dev, "VBUS overcurrent (DTLS_02 %02x): boost off until detach\n", d02);
		tc_otg_off(t, "overcurrent");
		return;
	}
	if (c00 >= 0 && (c00 & CNFG00_OTG_CTRL) != CNFG00_OTG_CTRL) {
		t->lost = true;
		dev_err(t->dev, "VBUS boost found off (CNFG_00 %02x): not re-enabled until detach\n", c00);
		tc_otg_off(t, "lost");
	}
}

/* ---- dwc3 role ---- */

static void tc_set_role(struct s9p_typec *t, enum usb_role role)
{
	int ret;

	if (!t->sw) {
		struct usb_role_switch *sw = usb_role_switch_get(t->dev);

		if (IS_ERR_OR_NULL(sw)) {
			if (!t->sw_logged) {
				t->sw_logged = true;
				dev_warn(t->dev, "dwc3 role switch %s: role %s pending\n",
					 sw ? "not registered yet" : "not described",
					 tc_role_name[role]);
			}
			return;
		}
		t->sw = sw;
		t->sw_logged = false;
	}
	if (role == t->role)
		return;
	ret = usb_role_switch_set_role(t->sw, role);
	if (ret) {
		dev_err_ratelimited(t->dev, "dwc3 role %s failed: %d (retrying)\n",
				    tc_role_name[role], ret);
		return;
	}
	dev_info(t->dev, "dwc3 role %s -> %s\n", tc_role_name[t->role],
		 tc_role_name[role]);
	t->role = role;
}

static void tc_detach(struct s9p_typec *t, const char *why)
{
	if (t->attached)
		dev_info(t->dev, "detach (%s)\n", why);
	t->attached = false;
	t->cc = CCSTAT_NONE;
	t->pr_src = false;
	t->host_wanted = false;
	tc_set_role(t, USB_ROLE_DEVICE);	/* 4.9: host off first */
	tc_otg_off(t, why);
	t->ovc = t->lost = t->fault = false;
	t->refused_logged = false;
}

/*
 * One poll; lock held. Returns the delay of the next one: > 0 on the
 * normal timer (VBUS source, overcurrent watch, a retry pending), 0 = the
 * deferrable idle timer (unattached, or sink: nothing needs the AP awake).
 */
static unsigned int tc_poll_locked(struct s9p_typec *t)
{
	int cc0, pd1, ccint, pdint, msg;
	bool now, reattach, want;

	/* status first, then the latches: see the header (race-free order) */
	cc0 = muic_read(t->m, REG_CC_STATUS0);
	pd1 = muic_read(t->m, REG_PD_STATUS1);
	muic_read(t->m, REG_UIC_INT);
	ccint = muic_read(t->m, REG_CC_INT);
	pdint = muic_read(t->m, REG_PD_INT);
	muic_read(t->m, REG_VDM_INT);

	if (cc0 < 0 || pd1 < 0 || ccint < 0 || pdint < 0) {
		if (++t->fails >= TC_FAIL_MAX) {
			if (!t->failsafe_logged) {
				t->failsafe_logged = true;
				dev_err(t->dev, "MCU status unreadable (%d polls): device mode, VBUS off\n",
					t->fails);
			}
			tc_detach(t, "status unreadable");
		}
		goto next;
	}
	t->fails = 0;
	t->failsafe_logged = false;

	now = (cc0 & CCSTAT_MASK) == CCSTAT_SINK ||
	      (cc0 & CCSTAT_MASK) == CCSTAT_SOURCE;
	reattach = t->attached && now && (ccint & CCINT_CCSTATI) &&
		   (cc0 & CCSTAT_MASK) == t->cc;

	if (!now) {
		if (t->attached)
			tc_detach(t, "cc no connection");
		goto next;
	}
	if (reattach)
		tc_detach(t, "detach and re-attach between polls");
	if (!t->attached || (cc0 & CCSTAT_MASK) != t->cc) {
		t->cc = cc0 & CCSTAT_MASK;
		t->pr_src = t->cc == CCSTAT_SOURCE;
		if (!t->attached)
			dev_info(t->dev, "attach: we are %s (CC_STATUS0 %02x), data role %s\n",
				 t->pr_src ? "source" : "sink", cc0,
				 pd1 & PD1_DATAROLE_DFP ? "DFP" : "UFP");
		else
			dev_info(t->dev, "power role now %s (CC_STATUS0 %02x)\n",
				 t->pr_src ? "source" : "sink", cc0);
		t->attached = true;
	}
	if (pdint & PDINT_PDMSGI) {
		msg = muic_read(t->m, REG_PD_STATUS0);
		if (msg == PDMSG_SRCTOSWAP || msg == PDMSG_SWAPTOSNK) {
			dev_info(t->dev, "PR_Swap %02x: now sink\n", msg);
			t->pr_src = false;
		} else if (msg == PDMSG_SWAPTOSRC) {
			dev_info(t->dev, "PR_Swap %02x: now source\n", msg);
			t->pr_src = true;
			t->ovc = t->lost = t->fault = false;
		}
	}

	/*
	 * VBUS first (4.9: the cc interrupt before the data-role one), then
	 * the role. Wanted only as source and while nothing is latched; the
	 * off path also retries a failed off and pending field restores.
	 */
	want = t->pr_src && !t->ovc && !t->lost && !t->fault;
	if (want && !t->vbus_on)
		tc_otg_on(t);
	else if (!want && (t->vbus_on || t->wr_fsw || t->wr_skip || t->wr_ilim))
		tc_otg_off(t, t->pr_src ? "latched" : "now sink");
	if (t->vbus_on)
		tc_otg_monitor(t);

	t->host_wanted = !!(pd1 & PD1_DATAROLE_DFP);
	tc_set_role(t, t->host_wanted ? USB_ROLE_HOST : USB_ROLE_DEVICE);
next:
	if (t->vbus_on || t->pr_src)
		return TC_POLL_SRC_MS;
	if (t->fails)
		return TC_POLL_RETRY_MS;
	/* a role switch or a field restore that failed: retry on time */
	if ((t->sw && t->role != (t->attached && t->host_wanted ?
				  USB_ROLE_HOST : USB_ROLE_DEVICE)) ||
	    t->wr_fsw || t->wr_skip || t->wr_ilim)
		return TC_POLL_RETRY_MS;
	return 0;
}

static void tc_poll(struct s9p_typec *t)
{
	unsigned int ms;

	mutex_lock(&t->lock);
	if (t->stopping) {
		mutex_unlock(&t->lock);
		return;
	}
	ms = tc_poll_locked(t);
	if (ms) {
		cancel_delayed_work(&t->idle);
		mod_delayed_work(system_freezable_power_efficient_wq, &t->work,
				 msecs_to_jiffies(ms));
	} else {
		cancel_delayed_work(&t->work);
		mod_delayed_work(system_freezable_power_efficient_wq, &t->idle,
				 msecs_to_jiffies(t->irq_on ? TC_POLL_IRQ_IDLE_MS :
						  TC_POLL_IDLE_MS));
	}
	mutex_unlock(&t->lock);
}

static void tc_work(struct work_struct *work)
{
	tc_poll(container_of(to_delayed_work(work), struct s9p_typec, work));
}

static void tc_idle_work(struct work_struct *work)
{
	tc_poll(container_of(to_delayed_work(work), struct s9p_typec, idle));
}

/* ---- MCU interrupt, gate G-USBC-IRQ ---- */

static irqreturn_t tc_irq(int irq, void *data)
{
	struct s9p_typec *t = data;

	if (time_after(jiffies, t->storm_start + HZ)) {
		t->storm_start = jiffies;
		t->storm_n = 0;
	}
	if (++t->storm_n > 100) {
		/* threaded + oneshot: never concurrent with itself */
		disable_irq_nosync(irq);
		mutex_lock(&t->lock);
		t->irq_on = false;
		if (t->vbus_on)
			__pm_stay_awake(t->ws);	/* no wakeup on detach any more */
		mutex_unlock(&t->lock);
		dev_err(t->dev, "G-USBC-IRQ: interrupt storm (INTSRC %02x): disabled, polling\n",
			tc_xread(t, TOP_ADDR, TOP_INTSRC));
		mod_delayed_work(system_freezable_power_efficient_wq, &t->work, 0);
		return IRQ_HANDLED;
	}
	tc_poll(t);	/* reads (and so clears) the four USB-C latches */
	return IRQ_HANDLED;
}

static void tc_irq_restore_masks(struct s9p_typec *t)
{
	if (!t->masks_written)
		return;
	/* exact saved values; the top-level mask first */
	tc_xupdate(t, TOP_ADDR, TOP_INTSRC_MASK, 0xff, t->sv_intsrc_mask, "G-USBC-IRQ");
	tc_xupdate(t, t->m->client->addr, REG_CC_INT_M, 0xff, t->sv_cc_int_m, "G-USBC-IRQ");
	tc_xupdate(t, t->m->client->addr, REG_PD_INT_M, 0xff, t->sv_pd_int_m, "G-USBC-IRQ");
	t->masks_written = false;
}

static int tc_irq_setup(struct s9p_typec *t)
{
	u16 a = t->m->client->addr;
	int rev, im, cm, pm, ret;

	rev = tc_xread(t, TOP_ADDR, TOP_PMICREV);
	if (rev < 0)
		return rev;
	if ((rev & 0x7) < 2) {
		/* PASS1 needs the 4.9 dummy-read interrupt clear, not ported */
		dev_err(t->dev, "G-USBC-IRQ: PMIC revision %02x is PASS1: refused, polling\n", rev);
		return -ENODEV;
	}
	im = tc_xread(t, TOP_ADDR, TOP_INTSRC_MASK);
	cm = tc_xread(t, a, REG_CC_INT_M);
	pm = tc_xread(t, a, REG_PD_INT_M);
	if (im < 0 || cm < 0 || pm < 0)
		return im < 0 ? im : cm < 0 ? cm : pm;
	t->sv_intsrc_mask = im;
	t->sv_cc_int_m = cm;
	t->sv_pd_int_m = pm;
	t->masks_written = true;
	/* USB-C sources: CCStatI, PDMsgI and DataRoleI unmasked (1 = masked) */
	ret = tc_xupdate(t, a, REG_CC_INT_M, CCINT_CCSTATI, 0, "G-USBC-IRQ");
	if (!ret)
		ret = tc_xupdate(t, a, REG_PD_INT_M, PDINT_PDMSGI | PDINT_DATAROLEI,
				 0, "G-USBC-IRQ");
	/* top level: only USBC (charger, top and fuel gauge masked, as nobody here serves them) */
	if (!ret)
		ret = tc_xupdate(t, TOP_ADDR, TOP_INTSRC_MASK,
				 INTSRC_CHG_TOP_FG | INTSRC_USBC, INTSRC_CHG_TOP_FG,
				 "G-USBC-IRQ");
	if (ret)
		goto restore;
	ret = request_threaded_irq(t->irq, NULL, tc_irq,
				   IRQF_TRIGGER_LOW | IRQF_ONESHOT,
				   "max77705-usbc", t);
	if (ret)
		goto restore;
	t->irq_req = true;
	t->irq_on = true;
	t->irq_wake = !enable_irq_wake(t->irq);
	return 0;
restore:
	dev_err(t->dev, "G-USBC-IRQ: setup failed: %d: masks restored, polling\n", ret);
	tc_irq_restore_masks(t);
	return ret;
}

/* ---- lifetime ---- */

static void tc_stop(struct s9p_typec *t, const char *why)
{
	if (!t)
		return;
	mutex_lock(&t->lock);
	t->stopping = true;
	mutex_unlock(&t->lock);
	if (t->irq_req) {
		if (t->irq_wake)
			disable_irq_wake(t->irq);
		free_irq(t->irq, t);
		t->irq_req = t->irq_wake = false;
		t->irq_on = false;
	}
	cancel_delayed_work_sync(&t->work);
	cancel_delayed_work_sync(&t->idle);
	mutex_lock(&t->lock);
	tc_set_role(t, USB_ROLE_DEVICE);
	if (tc_otg_off(t, why))
		tc_otg_off(t, why);	/* one retry; shutdown cannot wait */
	tc_otg_qos(t, false);
	tc_irq_restore_masks(t);
	mutex_unlock(&t->lock);
	if (t->sw) {
		usb_role_switch_put(t->sw);
		t->sw = NULL;
	}
}

static struct s9p_typec *tc_probe(struct s9p_muic *m)
{
	struct device *dev = &m->client->dev;
	struct device_node *np = dev->of_node;
	struct s9p_typec *t;
	int cc0, pd1;

	if (!of_property_read_bool(np, "samsung,typec-roles"))
		return NULL;
	t = devm_kzalloc(dev, sizeof(*t), GFP_KERNEL);
	if (!t)
		return ERR_PTR(-ENOMEM);
	t->m = m;
	t->dev = dev;
	t->adap = m->client->adapter;
	t->role = USB_ROLE_DEVICE;	/* dwc3 role-switch-default-mode */
	mutex_init(&t->lock);
	INIT_DELAYED_WORK(&t->work, tc_work);
	INIT_DEFERRABLE_WORK(&t->idle, tc_idle_work);
	t->otg_armed = of_property_read_bool(np, "samsung,g-otg-armed");
	t->irq_armed = of_property_read_bool(np, "samsung,g-usbc-irq-armed");
	t->cpu = 4;
	of_property_read_u32(np, "samsung,otg-cpu", &t->cpu);
	of_property_read_u32(np, "samsung,otg-cpu-max-khz", &t->cpu_max_khz);
	t->ws = wakeup_source_register(dev, "max77705-otg");
	if (!t->ws)
		return ERR_PTR(-ENOMEM);

	if (t->irq_armed) {
		t->irq = of_irq_get(np, 0);
		if (t->irq > 0)
			tc_irq_setup(t);
		else
			dev_err(dev, "G-USBC-IRQ: no interrupt in DT (%d): polling\n", t->irq);
	}

	cc0 = muic_read(m, REG_CC_STATUS0);
	pd1 = muic_read(m, REG_PD_STATUS1);
	if (cc0 < 0 || pd1 < 0)
		dev_err(dev, "hw4 selftest: typec FAIL unavailable: CC_STATUS0 %d PD_STATUS1 %d, gates G-OTG %s G-USBC-IRQ %s\n",
			cc0, pd1, t->otg_armed ? "OPEN" : "closed",
			t->irq_on ? "OPEN" : "closed");
	else
		dev_info(dev, "hw4 selftest: typec PASS CC_STATUS0=%02x PD_STATUS1=%02x, G-OTG %s, G-USBC-IRQ %s (%s), cpu%u cap %u kHz while VBUS on\n",
			 cc0, pd1, t->otg_armed ? "OPEN" : "closed (read only)",
			 t->irq_on ? "OPEN" : "closed",
			 t->irq_on ? "interrupt" : "polling 500/100 ms",
			 t->cpu, t->cpu_max_khz);
	mod_delayed_work(system_freezable_power_efficient_wq, &t->work, 0);
	return t;
}

/* ---- the driver ---- */

static int s9p_muic_probe(struct i2c_client *client)
{
	struct s9p_muic *m;
	int hw, fw, bc, ret;

	m = devm_kzalloc(&client->dev, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	m->client = client;
	i2c_set_clientdata(client, m);

	hw = muic_read(m, REG_UIC_HW_REV);
	fw = muic_read(m, REG_UIC_FW_REV);
	if (hw < 0 || fw < 0)
		return dev_err_probe(&client->dev, hw < 0 ? hw : fw,
				     "MAX77705 USBC does not answer\n");
	dev_info(&client->dev, "MAX77705 USBC: HW rev %02x, FW rev %02x\n",
		 hw, fw);
	muic_log_status(m, "at probe");

	bc = muic_read(m, REG_BC_STATUS);
	m->last_bc = bc < 0 ? 0 : bc;

	if (s9p_muic_path >= 0) {
		ret = muic_set_path(m, s9p_muic_path);
		if (ret)
			return ret;
		muic_log_status(m, "after switch");
	}

	INIT_DELAYED_WORK(&m->work, muic_poll);
	if (s9p_muic_poll_ms > 0)
		schedule_delayed_work(&m->work, msecs_to_jiffies(s9p_muic_poll_ms));

	/* hw4: a failure here never takes the path switch (adb) down */
	m->tc = tc_probe(m);
	if (IS_ERR(m->tc)) {
		dev_err(&client->dev, "hw4 selftest: typec FAIL setup: %ld (device mode only)\n",
			PTR_ERR(m->tc));
		m->tc = NULL;
	}
	return 0;
}

static void s9p_muic_remove(struct i2c_client *client)
{
	struct s9p_muic *m = i2c_get_clientdata(client);

	tc_stop(m->tc, "remove");
	if (m->tc)
		wakeup_source_unregister(m->tc->ws);
	cancel_delayed_work_sync(&m->work);
}

/* reboot/power off: dwc3 back to device, the boost off, the masks restored */
static void s9p_muic_shutdown(struct i2c_client *client)
{
	struct s9p_muic *m = i2c_get_clientdata(client);

	tc_stop(m->tc, "shutdown");
	cancel_delayed_work_sync(&m->work);
}

static int s9p_muic_resume(struct device *dev)
{
	struct s9p_muic *m = dev_get_drvdata(dev);

	/* no interrupt while suspended with G-USBC-IRQ closed: look now */
	if (m->tc)
		mod_delayed_work(system_freezable_power_efficient_wq,
				 &m->tc->work, 0);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(s9p_muic_pm, NULL, s9p_muic_resume);

static const struct of_device_id s9p_muic_of_match[] = {
	{ .compatible = "samsung,exynos9810-max77705-muic" },
	{ }
};
MODULE_DEVICE_TABLE(of, s9p_muic_of_match);

static struct i2c_driver s9p_muic_driver = {
	.driver = {
		.name		= "exynos9810-max77705-muic",
		.of_match_table	= s9p_muic_of_match,
		.pm		= pm_sleep_ptr(&s9p_muic_pm),
	},
	.probe	= s9p_muic_probe,
	.remove	= s9p_muic_remove,
	.shutdown = s9p_muic_shutdown,
};
module_i2c_driver(s9p_muic_driver);

MODULE_DESCRIPTION("MAX77705 USB-C D+/D- path switch (Exynos9810 diagnostic)");
MODULE_LICENSE("GPL");
