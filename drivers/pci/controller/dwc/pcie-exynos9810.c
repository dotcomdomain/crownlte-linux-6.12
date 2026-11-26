// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos 9810 PCIe root complex, channel 0 (BCM4361 Wi-Fi on crownlte).
 *
 * Port of the Samsung 4.9 driver that runs on the phone today
 * (crownlte 4.9: drivers/pci/host/pci-exynos.c, pci-exynos9810_cal.c,
 * pci-exynos.h) onto the 6.12 DesignWare host core. The ELBI, PHY and PCS
 * sequences and values are the 4.9 CAL ones; only the plumbing is new.
 * Documentation/crownlte/wifi-port.md lists every deviation from 4.9.
 *
 * Model (same as 4.9): the RC driver prepares the PHY at probe and leaves
 * the link down. The Wi-Fi platform code raises WLAN_REG_ON and calls
 * exynos_pcie_pm_resume(0), which trains the link. On 6.12 the host bridge
 * is registered (and the endpoint enumerated) on the first successful
 * link-up instead of the 4.9 pci_rescan_bus(). Later power cycles restore
 * the root port state like 4.9 does.
 *
 * Not ported in stage 1 (see the doc): MSI, L1 substates/ASPM, the PCIe
 * SysMMU, cache-coherent DMA, CPU idle-IP voting, the pcie_sysfs test node
 * and channel 1.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/exynos-pci-ctrl.h>
#include <linux/exynos-pci-noti.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_pci.h>
#include <linux/pci.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#include <soc/samsung/exynos9810-sleep.h>

#include "../../pci.h"
#include "pcie-designware.h"

#define EX_MAX_CH			2
#define EX_TRAIN_POLLS			2000	/* x 10 us, 4.9 MAX_TIMEOUT */
#define EX_TRAIN_TRIES			10	/* 4.9 retry count */
#define EX_READY_DELAY_MS		100
#define EX_READY_TIMEOUT_MS		1000
#define EX_RRS_TIMEOUT_MS		5000

/* ELBI (4.9 pci-exynos.h) */
#define ELBI_IRQ_PULSE			0x000
#define  IRQ_INTA_ASSERT		BIT(0)
#define  IRQ_INTB_ASSERT		BIT(2)
#define  IRQ_INTC_ASSERT		BIT(4)
#define  IRQ_INTD_ASSERT		BIT(6)
#define  IRQ_RADM_PM_TO_ACK		BIT(18)
#define  IRQ_LINK_DOWN			BIT(30)
#define ELBI_IRQ_LEVEL			0x004
#define ELBI_IRQ_SPECIAL		0x008
#define ELBI_IRQ_EN_PULSE		0x00c
#define  IRQ_LINKDOWN_ENABLE		BIT(30)
#define ELBI_IRQ_EN_LEVEL		0x010
#define ELBI_IRQ_EN_SPECIAL		0x014
#define ELBI_SW_WAKE			0x018
#define ELBI_APP_LTSSM_ENABLE		0x02c
#define ELBI_IRQ_TOE_EN_PULSE2		0x034
#define ELBI_IRQ_TOE_EN_LEVEL		0x038
#define ELBI_SUB_CON			0x034	/* 4.9 "PCIE_SUB_CON ... Enable TOE" */
#define ELBI_APP_REQ_EXIT_L1		0x040
#define ELBI_XMIT_PME_TURNOFF		0x04c
#define ELBI_RDLH_LINKUP		0x074
#define ELBI_PM_DSTATE			0x088
#define ELBI_HISTORY_REG(x)		(0x138 + ((x) * 4))
#define  HIST_LTSSM(x)			(((x) >> 16) & 0x3f)
#define  HIST_DSTATE(x)			(((x) >> 8) & 0x7)
#define  HIST_L1SUB(x)			((x) & 0x7)
#define ELBI_LINKDOWN_RST_CTRL_SEL	0x1b8
#define  LINKDOWN_RST_MANUAL		BIT(1)
#define ELBI_SOFT_CORE_RESET		0x1d0
#define ELBI_STATE_HISTORY_CHECK	0x274
#define  HISTORY_BUFFER_ENABLE		0x3
#define ELBI_PCS_G_RST			0x288
#define ELBI_PCS_PMA_RST		0x28c
#define ELBI_MAC_RST			0x290
#define ELBI_STATE_POWER_S		0x2bc
#define ELBI_STATE_POWER_M		0x2c0
#define ELBI_QCH_SEL			0x2c8
#define  CLOCK_GATING_PMU_MASK		(0xf << 8)
#define  CLOCK_GATING_APB_MASK		(0xf << 4)
#define  CLOCK_GATING_AXI_MASK		(0xf << 0)
#define ELBI_L12ERR_CTRL		0x2f0
#define  NCLK_OFF			BIT(2)
#define ELBI_APP_REQ_EXIT_L1_MODE	0x0f4
#define  APP_REQ_EXIT_L1_MODE		BIT(0)
#define  L1_REQ_NAK_CONTROL_MASTER	BIT(4)

#define LTSSM_MASK			0x1f
#define LTSSM_L0_FIRST			0x0d
#define LTSSM_L0_LAST			0x14	/* establish_link window */
#define LTSSM_L23_READY			0x15

/* PCS (4.9 cal) */
#define PCS_RX_ELECIDLE_CH0		0x0ec	/* bit 3: 1 = ignore elecidle */
#define PCS_REFCLK_CTRL0		0x100
#define PCS_REFCLK_CTRL1		0x104
#define PCS_TX_LATENCY			0x0f8
#define PCS_L1SS_TIMEOUT		0x00c
#define PCS_CDR			0x0d0

/* PMU (4.9 pci-exynos.h) */
#define PMU_WAKEUP_MASK			0x610
#define  WAKEUP_MASK_PCIE_WIFI		5
#define PMU_PCIE_PHY_CONTROL		0x71c

/* DBI, 4.9 offsets (PCIe cap at 0x70, PM cap at 0x40) */
#define DBI_PM_CAP			0x40
#define DBI_EXP_CAP			0x70
#define DBI_AUX_CLK_FREQ		0xb40
#define  AUX_CLK_FREQ_26MHZ		0x1a
#define DBI_L1_SUBSTATES		0xb44
#define  L1_SUB_VAL			0xea
#define EX_RC_VENDOR			0x144d	/* PCI_VENDOR_ID_SAMSUNG */
#define EX_RC_DEVICE			0xecec	/* 4.9 PCI_DEVICE_ID_EXYNOS */

/* 4.9 I/A sequencer, absolute addresses of the blocks it touches */
#define IA_ELBI_PA			0x116a0000
#define IA_PMA_PA			0x116d0000
#define IA_PCS_PA			0x116c0000
#define IA_SELF_PA			0x11680000

enum ex_state {
	EX_LINK_DOWN = 0,
	EX_LINK_UP_TRY,
	EX_LINK_DOWN_TRY,
	EX_LINK_RESTORE,
	EX_LINK_UP,
};

struct exynos9810_pcie {
	struct dw_pcie pci;
	struct device *dev;
	void __iomem *elbi;
	void __iomem *phy;
	void __iomem *pcs;
	void __iomem *phy_sysreg;
	void __iomem *ia;
	struct regmap *pmu;
	struct gpio_desc *perst;
	struct pinctrl *pinctrl;
	struct pinctrl_state *pin_default;
	struct pinctrl_state *pin_idle;
	int irq;
	bool irq_enabled;
	u32 ch;
	bool use_ia;

	struct mutex lock;		/* power on/off, host registration */
	raw_spinlock_t cfg_lock;	/* external config transactions and state */
	raw_spinlock_t reg_lock;	/* DBI access and clock gating */
	enum ex_state state;
	bool cfg_refused;
	bool host_registered;
	bool suspend_requested;
	bool cut_held;			/* exynos_pcie_hold_cut(): no power-off */
	bool resume_poweron;
	int resume_error;
	ktime_t reset_released;
	struct dev_pm_domain root_pm;
	struct pci_dev *root_port;
	struct pci_saved_state *rp_saved;

	struct exynos_pcie_register_event *event_reg;
	struct work_struct linkdown_work;
	u32 link_generation, linkdown_generation;

	u32 poweron_ok, poweron_fail, poweroff_cnt, train_retries;
	u32 linkdown_irqs, l1ss_requests;
};

#define to_ex(x) container_of(x, struct exynos9810_pcie, pci)

static struct exynos9810_pcie *g_ex[EX_MAX_CH];
static DEFINE_SPINLOCK(g_ex_lock);

static inline u32 ex_elbi_rd(struct exynos9810_pcie *ex, u32 reg)
{
	return readl(ex->elbi + reg);
}

static inline void ex_elbi_wr(struct exynos9810_pcie *ex, u32 val, u32 reg)
{
	writel(val, ex->elbi + reg);
}

static inline u32 ex_ltssm(struct exynos9810_pcie *ex)
{
	return ex_elbi_rd(ex, ELBI_RDLH_LINKUP) & LTSSM_MASK;
}

/* ---- PHY CAL (4.9 pci-exynos9810_cal.c, channel 0 only) ---- */

/* 4.9 exynos_phy_check_rx_elecidle(): 1 = IGNORE_ELECIDLE, 0 = ENABLE */
static bool ex_phy_rx_elecidle(struct exynos9810_pcie *ex, bool ignore)
{
	u32 v = readl(ex->pcs + PCS_RX_ELECIDLE_CH0);

	writel((v & ~BIT(3)) | (ignore ? BIT(3) : 0),
	       ex->pcs + PCS_RX_ELECIDLE_CH0);
	return v & BIT(3);
}

/* 4.9 exynos_phy_all_pwrdn() for ch0 (SOCPLL_GATING not defined on 4.9) */
static void ex_phy_all_pwrdn(struct exynos9810_pcie *ex)
{
	u32 v;

	writel(0xfe, ex->phy + 0x57 * 4);	/* Trsv */
	writel(0xc1, ex->phy + 0x20 * 4);	/* Common */
	v = readl(ex->pcs + PCS_REFCLK_CTRL0);
	writel(v | BIT(6), ex->pcs + PCS_REFCLK_CTRL0);
	v = readl(ex->pcs + PCS_REFCLK_CTRL1);
	writel(v | BIT(7), ex->pcs + PCS_REFCLK_CTRL1);
}

/* 4.9 exynos_phy_all_pwrdn_clear() for ch0 */
static void ex_phy_all_pwrdn_clear(struct exynos9810_pcie *ex)
{
	u32 v;

	v = readl(ex->pcs + PCS_REFCLK_CTRL0);
	writel(v & ~BIT(6), ex->pcs + PCS_REFCLK_CTRL0);
	v = readl(ex->pcs + PCS_REFCLK_CTRL1);
	writel(v & ~BIT(7), ex->pcs + PCS_REFCLK_CTRL1);
	writel(0xc0, ex->phy + 0x20 * 4);	/* Common */
	writel(0x7e, ex->phy + 0x57 * 4);	/* Trsv */
}

/* 26 MHz, Gen2, ch0 (4.9 cmn_config_val / trsv_config_val) */
static const u8 ex_cmn_cfg[48] = {
	0x01, 0xE1, 0x05, 0x00, 0x88, 0x88, 0x88, 0x0C,
	0x61, 0x45, 0x65, 0x24, 0x33, 0x18, 0xE3, 0xFC,
	0xD8, 0x05, 0xE6, 0x80, 0x00, 0x00, 0x00, 0x00,
	0x60, 0x11, 0x00, 0xA0, 0x05, 0x04, 0x18, 0x88,
	0xC0, 0xFF, 0x9B, 0x52, 0x22, 0x30, 0x4F, 0xDC,
	0x40, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x80,
};

static const u8 ex_trsv_cfg[80] = {
	0x31, 0x40, 0x37, 0x99, 0x85, 0x00, 0xC0, 0xFF,
	0xFF, 0x3F, 0x8C, 0xC8, 0x02, 0x01, 0x88, 0x80,
	0x06, 0x90, 0x6C, 0x66, 0x09, 0x61, 0x42, 0x44,
	0xC6, 0x50, 0x0A, 0x33, 0x58, 0xE7, 0x20, 0x22,
	0x80, 0x38, 0x05, 0x85, 0x00, 0x00, 0x00, 0x7E,
	0x00, 0x00, 0x55, 0x15, 0xAC, 0xAA, 0x3E, 0x00,
	0x00, 0x00, 0x20, 0x3F, 0x00, 0x03, 0x01, 0x00,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40,
	0x05, 0x85, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static void ex_pulse_rst(struct exynos9810_pcie *ex, u32 reg, unsigned int last_us)
{
	ex_elbi_wr(ex, 1, reg);
	udelay(10);
	ex_elbi_wr(ex, 0, reg);
	udelay(10);
	ex_elbi_wr(ex, 1, reg);
	udelay(last_us);
}

/* 4.9 exynos_pcie_phy_config() for ch0. CONFIG_EXYNOS_OTP was off on 4.9. */
static void ex_phy_config(struct exynos9810_pcie *ex)
{
	void __iomem *sr = ex->phy_sysreg;
	u32 v;
	int i;

	/* Set PCS_HIGH_SPEED, lane 0 enable */
	writel(readl(sr) | BIT(1), sr);
	writel((((readl(sr + 0xc) & ~(0xf << 4)) & ~(0xf << 2)) | (0x3 << 2)) &
	       ~BIT(1), sr + 0xc);
	writel(readl(sr + 0xc) | BIT(12), sr + 0xc);

	ex_pulse_rst(ex, ELBI_PCS_G_RST, 10);

	for (i = 0; i < ARRAY_SIZE(ex_cmn_cfg); i++)
		writel(ex_cmn_cfg[i], ex->phy + i * 4);
	for (i = 0; i < ARRAY_SIZE(ex_trsv_cfg); i++)
		writel(ex_trsv_cfg[i], ex->phy + (0x30 + i) * 4);

	writel(0x70, ex->pcs + PCS_TX_LATENCY);
	writel(0x87, ex->pcs + PCS_REFCLK_CTRL0);
	writel(0x50, ex->pcs + PCS_REFCLK_CTRL1);
	v = readl(ex->pcs + PCS_L1SS_TIMEOUT);
	v &= ~BIT(1);
	v |= BIT(4);
	writel(v, ex->pcs + PCS_L1SS_TIMEOUT);

	ex_pulse_rst(ex, ELBI_MAC_RST, 10);
	ex_pulse_rst(ex, ELBI_PCS_PMA_RST, 100);

	/* CDR reset */
	v = readl(ex->pcs + PCS_CDR);
	v |= 0x3 << 6;
	writel(v, ex->pcs + PCS_CDR);
	udelay(20);
	v = readl(ex->pcs + PCS_CDR);
	v &= ~(0x3 << 6);
	v |= 0x2 << 6;
	writel(v, ex->pcs + PCS_CDR);
	v &= ~(0x3 << 6);
	writel(v, ex->pcs + PCS_CDR);
}

/* 4.9 exynos_pcie_assert_phy_reset() (phy clocks: none on crownlte) */
static void ex_assert_phy_reset(struct exynos9810_pcie *ex)
{
	void __iomem *ia = ex->ia;
	u32 v;

	ex_phy_config(ex);

	if (ex->use_ia) {
		/* L1.2-exit CDR reset sequencer, verbatim from 4.9 */
		ex_elbi_wr(ex, 0x10, ELBI_SUB_CON);
		writel(IA_ELBI_PA, ia + 0x30);
		writel(IA_PMA_PA, ia + 0x34);
		writel(IA_PCS_PA, ia + 0x38);
		writel(IA_SELF_PA, ia + 0x3c);
		writel(0xb, ia + 0x10);
		writel(0x2ffff, ia + 0x40);
		writel(0x50000004, ia + 0x100);
		writel(0xffff, ia + 0x104);
		writel(0x20930014, ia + 0x108);
		writel(0xa, ia + 0x10c);
		writel(0x40030044, ia + 0x110);
		writel(0x1, ia + 0x114);
		writel(0x50000004, ia + 0x118);
		writel(0x20, ia + 0x11c);
		writel(0x209101ec, ia + 0x120);
		writel(0x20, ia + 0x124);
		writel(0x400200d0, ia + 0x128);
		writel(0xc0, ia + 0x12c);
		writel(0x400200d0, ia + 0x130);
		writel(0x80, ia + 0x134);
		writel(0x400200d0, ia + 0x138);
		writel(0x0, ia + 0x13c);
		writel(0x100101ec, ia + 0x140);
		writel(0x20, ia + 0x144);
		writel(0x70000004, ia + 0x148);
		writel(0x10, ia + 0x14c);
		writel(0x40030010, ia + 0x150);
		writel(0x1000b, ia + 0x154);
		writel(0x80000000, ia + 0x158);
		writel(0x0, ia + 0x15c);
		writel(0x1, ia + 0x0);
	}

	/* Bus number enable */
	v = ex_elbi_rd(ex, ELBI_SW_WAKE);
	v &= ~BIT(1);
	ex_elbi_wr(ex, v, ELBI_SW_WAKE);
}

/* ---- DBI access: 4.9 rd/wr_own_conf wrapping while the link is not up ---- */

static int ex_dbi_access(struct dw_pcie *pci, void __iomem *base, u32 reg,
			 size_t size, u32 *val, bool write)
{
	struct exynos9810_pcie *ex = to_ex(pci);
	unsigned long flags;
	bool wrap, idle = false;
	u32 l12err = 0;
	int ret;

	raw_spin_lock_irqsave(&ex->reg_lock, flags);
	wrap = READ_ONCE(ex->state) != EX_LINK_UP;
	if (wrap) {
		l12err = ex_elbi_rd(ex, ELBI_L12ERR_CTRL);
		ex_elbi_wr(ex, l12err & ~NCLK_OFF, ELBI_L12ERR_CTRL);
		idle = ex_phy_rx_elecidle(ex, true);
	}

	if (write)
		ret = dw_pcie_write(base + reg, size, *val);
	else
		ret = dw_pcie_read(base + reg, size, val);

	if (wrap) {
		ex_phy_rx_elecidle(ex, idle);
		ex_elbi_wr(ex, l12err, ELBI_L12ERR_CTRL);
	}
	raw_spin_unlock_irqrestore(&ex->reg_lock, flags);
	return ret;
}

static u32 ex_read_dbi(struct dw_pcie *pci, void __iomem *base, u32 reg,
		       size_t size)
{
	u32 val;

	ex_dbi_access(pci, base, reg, size, &val, false);
	return val;
}

static void ex_write_dbi(struct dw_pcie *pci, void __iomem *base, u32 reg,
			 size_t size, u32 val)
{
	ex_dbi_access(pci, base, reg, size, &val, true);
}

static bool ex_link_active(struct exynos9810_pcie *ex)
{
	u32 ltssm = ex_ltssm(ex);

	return ltssm >= LTSSM_L0_FIRST && ltssm <= LTSSM_L0_LAST;
}

static bool ex_link_ready(struct exynos9810_pcie *ex)
{
	return READ_ONCE(ex->state) == EX_LINK_UP && ex_link_active(ex);
}

static int ex_config(struct pci_bus *bus, unsigned int devfn, int where,
		     int size, u32 *val, bool write)
{
	struct dw_pcie_rp *pp = bus->sysdata;
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);
	struct exynos9810_pcie *ex = to_ex(pci);
	bool root = pci_is_root_bus(bus);
	int ret = PCIBIOS_DEVICE_NOT_FOUND;
	unsigned long flags;

	if (!write)
		PCI_SET_ERROR_RESPONSE(val);

	/* This RC has one directly attached function and a fixed CFG0 window. */
	if (devfn || (!root && !pci_is_root_bus(bus->parent)))
		return ret;
	if ((size != 1 && size != 2 && size != 4) ||
	    where < 0 || where > PCI_CFG_SPACE_EXP_SIZE - size ||
	    !IS_ALIGNED(where, size))
		return PCIBIOS_BAD_REGISTER_NUMBER;

	raw_spin_lock_irqsave(&ex->cfg_lock, flags);
	if (root && (ex->state == EX_LINK_UP || ex->state == EX_LINK_RESTORE))
		ret = ex_dbi_access(pci, pci->dbi_base, where, size, val, write);
	else if (!root && ex_link_ready(ex))
		ret = write ? dw_pcie_write(pp->va_cfg0_base + where, size, *val) :
			      dw_pcie_read(pp->va_cfg0_base + where, size, val);
	else if (!ex->cfg_refused) {
		ex->cfg_refused = true;
		printk_deferred(KERN_INFO "%s: RC%u refused %s config access (state %d)\n",
				dev_name(ex->dev), ex->ch,
				root ? "root port" : "downstream", ex->state);
	}
	raw_spin_unlock_irqrestore(&ex->cfg_lock, flags);

	return ret;
}

static int ex_config_read(struct pci_bus *bus, unsigned int devfn, int where,
			  int size, u32 *val)
{
	return ex_config(bus, devfn, where, size, val, false);
}

static int ex_config_write(struct pci_bus *bus, unsigned int devfn, int where,
			   int size, u32 val)
{
	return ex_config(bus, devfn, where, size, &val, true);
}

/*
 * The unbound port still gets PCI bus PM callbacks when Wi-Fi has
 * already powered off the RC. Keep the PCI PM methods for the powered
 * port, and exclude runtime shutdown across any root state save/restore.
 */
static int ex_root_pm_if_powered(struct device *dev, int (*cb)(struct device *))
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(to_pci_dev(dev)->bus->sysdata);
	struct exynos9810_pcie *ex = to_ex(pci);
	int ret = 0;

	mutex_lock(&ex->lock);
	if (READ_ONCE(ex->state) == EX_LINK_UP)
		ret = cb(dev);
	mutex_unlock(&ex->lock);
	return ret;
}

static int ex_root_suspend_noirq(struct device *dev)
{
	return ex_root_pm_if_powered(dev, dev->bus->pm->suspend_noirq);
}

static int ex_verify_root(struct exynos9810_pcie *ex, struct pci_dev *rp)
{
	const u16 mask = PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
	u16 cmd = dw_pcie_readw_dbi(&ex->pci, PCI_COMMAND);
	u16 want = rp->saved_config_space[PCI_COMMAND / 4] & mask;

	/* PCI core skips pci_set_master() on the port while is_busmaster is set. */
	if (rp->is_busmaster)
		want |= PCI_COMMAND_MASTER;
	if (dw_pcie_readl_dbi(&ex->pci, PCI_PRIMARY_BUS) !=
	    rp->saved_config_space[PCI_PRIMARY_BUS / 4] ||
	    dw_pcie_readl_dbi(&ex->pci, PCI_MEMORY_BASE) !=
	    rp->saved_config_space[PCI_MEMORY_BASE / 4] ||
	    (cmd & mask) != want) {
		dev_err(ex->dev, "root port restore check failed (PCI_COMMAND %#x, want %#x)\n",
			cmd, want);
		return -EIO;
	}
	return 0;
}

static void ex_poweroff_locked(struct exynos9810_pcie *ex);

static int ex_root_resume_noirq(struct device *dev)
{
	struct pci_dev *rp = to_pci_dev(dev);
	struct exynos9810_pcie *ex = to_ex(to_dw_pcie_from_pp(rp->bus->sysdata));
	int ret = 0;

	mutex_lock(&ex->lock);
	if (READ_ONCE(ex->state) != EX_LINK_UP)
		goto out;

	ret = dev->bus->pm->resume_noirq(dev);
	if (!ex->resume_poweron)
		goto out;

	/* Verify PCI core's restore before any endpoint resume callbacks. */
	if (!ret)
		ret = ex_verify_root(ex, rp);
	if (ret) {
		dev_err(ex->dev, "root port system restore failed: %d\n", ret);
		ex->resume_error = ret;
		ex_poweroff_locked(ex);
	}

out:
	ex->resume_poweron = false;
	mutex_unlock(&ex->lock);
	return ret;
}

static int ex_root_resume(struct device *dev)
{
	return ex_root_pm_if_powered(dev, dev->bus->pm->resume);
}

static int ex_root_runtime_suspend(struct device *dev)
{
	return ex_root_pm_if_powered(dev, dev->bus->pm->runtime_suspend);
}

static int ex_root_runtime_resume(struct device *dev)
{
	return ex_root_pm_if_powered(dev, dev->bus->pm->runtime_resume);
}

static int ex_child_add_bus(struct pci_bus *bus)
{
	struct exynos9810_pcie *ex = to_ex(to_dw_pcie_from_pp(bus->sysdata));
	struct device *dev;

	/* Attach before PCI makes the port available to drivers. */
	if (!bus->self || !pci_is_root_bus(bus->parent))
		return 0;

	dev = &bus->self->dev;
	device_lock(dev);
	if (!dev->bus->pm || dev->pm_domain)
		goto unlock;

	ex->root_pm.ops = *dev->bus->pm;
	ex->root_pm.ops.suspend_noirq = pm_sleep_ptr(ex_root_suspend_noirq);
	ex->root_pm.ops.resume_noirq = pm_sleep_ptr(ex_root_resume_noirq);
	ex->root_pm.ops.resume = pm_sleep_ptr(ex_root_resume);
	ex->root_pm.ops.runtime_suspend = pm_ptr(ex_root_runtime_suspend);
	ex->root_pm.ops.runtime_resume = pm_ptr(ex_root_runtime_resume);
	dev_pm_domain_set(dev, &ex->root_pm);
unlock:
	device_unlock(dev);
	return 0;
}

static struct pci_ops ex_config_ops = {
	.read = ex_config_read,
	.write = ex_config_write,
	.add_bus = ex_child_add_bus,
};

static int ex_link_up(struct dw_pcie *pci)
{
	return ex_link_ready(to_ex(pci));
}

/* Use the DWC range setup and reserve outbound region 0 for fixed CFG0. */
static int ex_start_link(struct dw_pcie *pci)
{
	struct exynos9810_pcie *ex = to_ex(pci);
	struct dw_pcie_rp *pp = &pci->pp;
	struct dw_pcie_ob_atu_cfg atu = {
		.type = PCIE_ATU_TYPE_CFG0,
		.cpu_addr = pp->cfg0_base,
		.pci_addr = PCIE_ATU_BUS(dw_pcie_readb_dbi(pci, PCI_SECONDARY_BUS)),
		.size = pp->cfg0_size,
	};
	ktime_t deadline = ktime_add_ms(ex->reset_released, EX_READY_TIMEOUT_MS);
	ktime_t start = ktime_get();
	unsigned long flags;
	bool rrs = false;
	u16 ctl, mask;
	int ret;

	ret = dw_pcie_iatu_setup(pp);
	if (ret)
		return ret;
	ret = dw_pcie_prog_outbound_atu(pci, &atu);
	if (ret)
		return ret;

	if (dw_pcie_readw_dbi(pci, DBI_EXP_CAP + PCI_EXP_RTCAP) &
	    PCI_EXP_RTCAP_RRS_SV) {
		ctl = dw_pcie_readw_dbi(pci, DBI_EXP_CAP + PCI_EXP_RTCTL);
		dw_pcie_writew_dbi(pci, DBI_EXP_CAP + PCI_EXP_RTCTL,
				  ctl | PCI_EXP_RTCTL_RRS_SVE);
		rrs = dw_pcie_readw_dbi(pci, DBI_EXP_CAP + PCI_EXP_RTCTL) &
		      PCI_EXP_RTCTL_RRS_SVE;
	}

	/*
	 * Without RRS visibility the requester retries in hardware. Keep
	 * Completion Timeout enabled. The deadline bounds repeat reads only;
	 * software cannot time out an individual CPU MMIO load.
	 */
	mask = PCI_EXP_DEVCTL2_COMP_TMOUT_DIS;
	if (!rrs)
		mask |= PCI_EXP_DEVCTL2_COMP_TIMEOUT; /* Default timeout range */
	ctl = dw_pcie_readw_dbi(pci, DBI_EXP_CAP + PCI_EXP_DEVCTL2);
	if (ctl & mask) {
		dw_pcie_writew_dbi(pci, DBI_EXP_CAP + PCI_EXP_DEVCTL2, ctl & ~mask);
		ctl = dw_pcie_readw_dbi(pci, DBI_EXP_CAP + PCI_EXP_DEVCTL2);
		if (ctl & mask)
			return -EIO;
	}

	/* PCIe 6.6.1: at least 100 ms from link-up to the first request. */
	msleep(EX_READY_DELAY_MS);
	for (;;) {
		u16 vendor;

		if (!ex_link_active(ex)) {
			ret = -ENOLINK;
			break;
		}

		if (ktime_compare(ktime_get(), deadline) >= 0) {
			ret = -ETIMEDOUT;
			break;
		}
		vendor = lower_16_bits(readl(pp->va_cfg0_base + PCI_VENDOR_ID));
		if (ktime_compare(ktime_get(), deadline) >= 0) {
			ret = -ETIMEDOUT;
			break;
		}
		if (vendor && vendor != U16_MAX && vendor != 1)
			break;
		if (rrs && vendor == 1) {
			deadline = ktime_add_ms(ex->reset_released, EX_RRS_TIMEOUT_MS);
			rrs = false;
		}
		msleep(20);
	}

	raw_spin_lock_irqsave(&ex->cfg_lock, flags);
	if (!ret) {
		if (ex_link_active(ex))
			WRITE_ONCE(ex->state, EX_LINK_UP);
		else
			ret = -ENOLINK;
	}
	raw_spin_unlock_irqrestore(&ex->cfg_lock, flags);
	dev_info(ex->dev, "RC%u endpoint readiness %lld ms: %d (LTSSM %#x, RRS visibility %d)\n",
		 ex->ch, ktime_ms_delta(ktime_get(), start), ret, ex_ltssm(ex), rrs);
	return ret;
}

static const struct dw_pcie_ops ex_dw_ops = {
	.read_dbi = ex_read_dbi,
	.write_dbi = ex_write_dbi,
	.link_up = ex_link_up,
	.start_link = ex_start_link,
};

static int ex_host_init(struct dw_pcie_rp *pp)
{
	/* CFG0 is exclusively owned by this driver and cannot share I/O. */
	if (pp->io_size)
		return -EINVAL;

	pp->bridge->ops = &ex_config_ops;
	pp->bridge->child_ops = &ex_config_ops;
	return 0;
}

static int ex_msi_init(struct dw_pcie_rp *pp)
{
	return 0;
}

static const struct dw_pcie_host_ops ex_host_ops = {
	.init = ex_host_init,
	.msi_init = ex_msi_init,
};

/* ---- RC setup (4.9 exynos_pcie_setup_rc) ---- */

static void ex_setup_rc(struct exynos9810_pcie *ex)
{
	struct dw_pcie *pci = &ex->pci;
	u32 v;

	dw_pcie_dbi_ro_wr_en(pci);

	dw_pcie_writew_dbi(pci, PCI_VENDOR_ID, EX_RC_VENDOR);
	dw_pcie_writew_dbi(pci, PCI_DEVICE_ID, EX_RC_DEVICE + ex->ch);

	/* Gen2, x1, L1 exit latency 64 us */
	v = dw_pcie_readl_dbi(pci, DBI_EXP_CAP + PCI_EXP_LNKCAP);
	v &= ~(PCI_EXP_LNKCAP_L1EL | PCI_EXP_LNKCAP_MLW | PCI_EXP_LNKCAP_SLS);
	v |= (0x7 << 15) | (0x1 << 4) | PCI_EXP_LNKCAP_SLS_5_0GB;
	dw_pcie_writel_dbi(pci, DBI_EXP_CAP + PCI_EXP_LNKCAP, v);

	dw_pcie_writel_dbi(pci, DBI_AUX_CLK_FREQ, AUX_CLK_FREQ_26MHZ);
	dw_pcie_writel_dbi(pci, DBI_L1_SUBSTATES, L1_SUB_VAL);
	dw_pcie_writel_dbi(pci, DBI_PM_CAP + PCI_PM_CTRL, 0);

	v = dw_pcie_readl_dbi(pci, DBI_EXP_CAP + PCI_EXP_LNKCTL);
	v |= PCI_EXP_LNKCTL_RL;
	dw_pcie_writel_dbi(pci, DBI_EXP_CAP + PCI_EXP_LNKCTL, v);

	v = dw_pcie_readl_dbi(pci, DBI_EXP_CAP + PCI_EXP_LNKCTL2);
	v &= ~PCI_EXP_LNKCTL2_TLS;
	v |= pci->max_link_speed;
	dw_pcie_writel_dbi(pci, DBI_EXP_CAP + PCI_EXP_LNKCTL2, v);

	dw_pcie_dbi_ro_wr_dis(pci);
}

static void ex_enable_interrupts(struct exynos9810_pcie *ex)
{
	ex_elbi_wr(ex, IRQ_INTA_ASSERT | IRQ_INTB_ASSERT | IRQ_INTC_ASSERT |
		   IRQ_INTD_ASSERT, ELBI_IRQ_EN_PULSE);
	ex_elbi_wr(ex, 0, ELBI_IRQ_TOE_EN_PULSE2);
	ex_elbi_wr(ex, 0, ELBI_IRQ_TOE_EN_LEVEL);
	ex_elbi_wr(ex, 0, ELBI_IRQ_EN_LEVEL);
	ex_elbi_wr(ex, 0, ELBI_IRQ_EN_SPECIAL);
}

static void ex_print_history(struct exynos9810_pcie *ex)
{
	int i;

	for (i = 31; i >= 0; i--) {
		u32 h = ex_elbi_rd(ex, ELBI_HISTORY_REG(i));

		dev_info(ex->dev, "LTSSM: 0x%02x, L1sub: 0x%x, D state: 0x%x\n",
			 HIST_LTSSM(h), HIST_L1SUB(h), HIST_DSTATE(h));
	}
}

static void ex_irq_enable(struct exynos9810_pcie *ex, bool on)
{
	if (on && !ex->irq_enabled) {
		enable_irq(ex->irq);
		ex->irq_enabled = true;
	} else if (!on && ex->irq_enabled) {
		disable_irq(ex->irq);
		ex->irq_enabled = false;
	}
}

/* 4.9 exynos_pcie_establish_link() */
static int ex_establish_link(struct exynos9810_pcie *ex)
{
	struct dw_pcie *pci = &ex->pci;
	int tries = 0, i;
	u32 v;

retry:
	ex_phy_rx_elecidle(ex, true);

	ex_elbi_wr(ex, 0, ELBI_SOFT_CORE_RESET);
	udelay(20);
	ex_elbi_wr(ex, 1, ELBI_SOFT_CORE_RESET);

	/* PERST# released (pin high), then 18-20 ms as on 4.9 */
	gpiod_set_value_cansleep(ex->perst, 1);
	ex->reset_released = ktime_get();
	usleep_range(18000, 20000);

	v = ex_elbi_rd(ex, ELBI_APP_REQ_EXIT_L1_MODE);
	v |= APP_REQ_EXIT_L1_MODE | L1_REQ_NAK_CONTROL_MASTER;
	ex_elbi_wr(ex, v, ELBI_APP_REQ_EXIT_L1_MODE);
	ex_elbi_wr(ex, LINKDOWN_RST_MANUAL, ELBI_LINKDOWN_RST_CTRL_SEL);

	v = ex_elbi_rd(ex, ELBI_QCH_SEL);
	v &= ~(CLOCK_GATING_PMU_MASK | CLOCK_GATING_APB_MASK |
	       CLOCK_GATING_AXI_MASK);
	ex_elbi_wr(ex, v, ELBI_QCH_SEL);

	ex_assert_phy_reset(ex);

	/*
	 * 4.9: dw_pcie_setup_rc() + exynos_pcie_setup_rc() before LTSSM.
	 * Before the host bridge exists only the link part of the DesignWare
	 * setup can run; dw_pcie_host_init() does the rest right after.
	 */
	if (ex->host_registered) {
		int err = dw_pcie_setup_rc(&pci->pp);

		if (err) {
			/* e.g. outbound iATU programming: never train with half a setup */
			dev_err(ex->dev, "dw_pcie_setup_rc failed: %d\n", err);
			return err;
		}
	} else {
		dw_pcie_dbi_ro_wr_en(pci);
		dw_pcie_setup(pci);
		v = dw_pcie_readl_dbi(pci, PCIE_LINK_WIDTH_SPEED_CONTROL);
		v |= PORT_LOGIC_SPEED_CHANGE;
		dw_pcie_writel_dbi(pci, PCIE_LINK_WIDTH_SPEED_CONTROL, v);
		dw_pcie_dbi_ro_wr_dis(pci);
	}
	ex_setup_rc(ex);

	ex_phy_rx_elecidle(ex, false);

	dev_info(ex->dev, "D state: %x, %x\n",
		 ex_elbi_rd(ex, ELBI_PM_DSTATE) & 0x7,
		 ex_elbi_rd(ex, ELBI_RDLH_LINKUP));

	ex_elbi_wr(ex, 1, ELBI_APP_LTSSM_ENABLE);
	for (i = 0; i < EX_TRAIN_POLLS; i++) {
		v = ex_ltssm(ex);
		if (v >= LTSSM_L0_FIRST && v <= LTSSM_L0_LAST)
			break;
		udelay(10);
	}

	if (i >= EX_TRAIN_POLLS) {
		tries++;
		ex->train_retries++;
		dev_err(ex->dev, "link is not up, try count: %d, %x\n", tries,
			ex_elbi_rd(ex, ELBI_RDLH_LINKUP));
		if (tries < EX_TRAIN_TRIES) {
			gpiod_set_value_cansleep(ex->perst, 0);
			ex_elbi_wr(ex, 0, ELBI_APP_LTSSM_ENABLE);
			goto retry;
		}
		ex_print_history(ex);
		return -EPIPE;
	}

	v = dw_pcie_readw_dbi(pci, DBI_EXP_CAP + PCI_EXP_LNKSTA);
	dev_info(ex->dev, "link up: ltssm 0x%x, GEN%u x%u (max GEN%u)\n",
		 ex_elbi_rd(ex, ELBI_RDLH_LINKUP),
		 (u32)FIELD_GET(PCI_EXP_LNKSTA_CLS, v),
		 (u32)FIELD_GET(PCI_EXP_LNKSTA_NLW, v), pci->max_link_speed);

	v = ex_elbi_rd(ex, ELBI_IRQ_PULSE);
	ex_elbi_wr(ex, v, ELBI_IRQ_PULSE);
	v = ex_elbi_rd(ex, ELBI_IRQ_EN_PULSE);
	v |= IRQ_LINKDOWN_ENABLE;
	ex_elbi_wr(ex, v, ELBI_IRQ_EN_PULSE);

	return 0;
}

/* 4.9 exynos_pcie_send_pme_turn_off(), sleeping instead of IRQs-off polls */
static void ex_send_pme_turn_off(struct exynos9810_pcie *ex)
{
	int retry = 0;
	u32 v;

	v = ex_ltssm(ex);
	if (!(v >= LTSSM_L0_FIRST && v <= LTSSM_L0_LAST)) {
		dev_info(ex->dev, "pme turn off: link not up (0x%x)\n", v);
		return;
	}

	ex_elbi_wr(ex, 1, ELBI_APP_REQ_EXIT_L1);
	v = ex_elbi_rd(ex, ELBI_APP_REQ_EXIT_L1_MODE);
	v &= ~APP_REQ_EXIT_L1_MODE;
	v |= L1_REQ_NAK_CONTROL_MASTER;
	ex_elbi_wr(ex, v, ELBI_APP_REQ_EXIT_L1_MODE);

	do {
		ex_elbi_wr(ex, 1, ELBI_XMIT_PME_TURNOFF);
		if (readl_poll_timeout(ex->elbi + ELBI_IRQ_PULSE, v,
				       v & IRQ_RADM_PM_TO_ACK, 10, 20000))
			dev_err(ex->dev, "no PME_TO_Ack from the endpoint\n");
		ex_elbi_wr(ex, 0, ELBI_XMIT_PME_TURNOFF);
		if (!readl_poll_timeout(ex->elbi + ELBI_RDLH_LINKUP, v,
					(v & LTSSM_MASK) == LTSSM_L23_READY,
					10, 20000))
			return;
	} while (++retry < EX_TRAIN_TRIES);

	dev_err(ex->dev, "no L23_READY (0x%x)\n", v);
}

static void ex_notify(struct exynos9810_pcie *ex, enum exynos_pcie_event ev)
{
	struct exynos_pcie_register_event *reg = smp_load_acquire(&ex->event_reg);

	if (reg && reg->callback && (reg->events & ev)) {
		reg->notify.event = ev;
		reg->notify.user = reg->user;
		dev_info(ex->dev, "callback for event %d\n", ev);
		reg->callback(&reg->notify);
	} else {
		/* 4.9 power-cycled the link here; stage 1 only reports. */
		dev_info(ex->dev, "no client for event %d\n", ev);
	}
}

static bool ex_link_loss_confirmed(struct exynos9810_pcie *ex)
{
	if (ex_link_active(ex))
		return false;
	usleep_range(1000, 2000);
	return !ex_link_active(ex);
}

static void ex_linkdown_work(struct work_struct *work)
{
	struct exynos9810_pcie *ex =
		container_of(work, struct exynos9810_pcie, linkdown_work);
	unsigned long flags;

	mutex_lock(&ex->lock);
	if (READ_ONCE(ex->state) == EX_LINK_UP &&
	    READ_ONCE(ex->linkdown_generation) == ex->link_generation &&
	    ex_link_loss_confirmed(ex)) {
		raw_spin_lock_irqsave(&ex->cfg_lock, flags);
		WRITE_ONCE(ex->state, EX_LINK_DOWN_TRY);
		raw_spin_unlock_irqrestore(&ex->cfg_lock, flags);
		ex_print_history(ex);
		ex_notify(ex, EXYNOS_PCIE_EVENT_LINKDOWN);
	}
	mutex_unlock(&ex->lock);
}

static irqreturn_t ex_irq(int irq, void *arg)
{
	struct exynos9810_pcie *ex = arg;
	u32 v;

	v = ex_elbi_rd(ex, ELBI_IRQ_PULSE);
	ex_elbi_wr(ex, v, ELBI_IRQ_PULSE);
	if (v & IRQ_LINK_DOWN) {
		unsigned long flags;
		bool notify = false;

		raw_spin_lock_irqsave(&ex->cfg_lock, flags);
		if (ex->state == EX_LINK_UP) {
			WRITE_ONCE(ex->linkdown_generation, ex->link_generation);
			ex->linkdown_irqs++;
			notify = true;
		}
		raw_spin_unlock_irqrestore(&ex->cfg_lock, flags);
		if (notify) {
			dev_info(ex->dev, "!!!PCIE LINK DOWN (state : 0x%x)!!!\n", v);
			schedule_work(&ex->linkdown_work);
		}
	}

	v = ex_elbi_rd(ex, ELBI_IRQ_LEVEL);
	ex_elbi_wr(ex, v, ELBI_IRQ_LEVEL);
	v = ex_elbi_rd(ex, ELBI_IRQ_SPECIAL);
	ex_elbi_wr(ex, v, ELBI_IRQ_SPECIAL);

	return IRQ_HANDLED;
}

static void ex_set_state(struct exynos9810_pcie *ex, enum ex_state s)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&ex->cfg_lock, flags);
	WRITE_ONCE(ex->state, s);
	if (s == EX_LINK_DOWN_TRY) {
		ex->link_generation++;
		ex->cfg_refused = false;
	}
	raw_spin_unlock_irqrestore(&ex->cfg_lock, flags);
}

/* 4.9 exynos_pcie_poweroff(), caller holds ex->lock */
static void ex_poweroff_locked(struct exynos9810_pcie *ex)
{
	unsigned long flags;
	u32 v;

	if (READ_ONCE(ex->state) != EX_LINK_DOWN) {
		/* Drain both root DBI and downstream config before shutdown. */
		ex_set_state(ex, EX_LINK_DOWN_TRY);
		ex_irq_enable(ex, false);

		v = ex_elbi_rd(ex, ELBI_IRQ_EN_PULSE);
		v &= ~IRQ_LINKDOWN_ENABLE;
		ex_elbi_wr(ex, v, ELBI_IRQ_EN_PULSE);

		ex_send_pme_turn_off(ex);

		v = ex_elbi_rd(ex, ELBI_STATE_HISTORY_CHECK);
		v &= ~HISTORY_BUFFER_ENABLE;
		ex_elbi_wr(ex, v, ELBI_STATE_HISTORY_CHECK);

		gpiod_set_value_cansleep(ex->perst, 0);

		raw_spin_lock_irqsave(&ex->reg_lock, flags);
		ex_elbi_wr(ex, 0, ELBI_APP_LTSSM_ENABLE);
		ex_phy_all_pwrdn(ex);
		ex_elbi_wr(ex, NCLK_OFF, ELBI_L12ERR_CTRL);
		raw_spin_unlock_irqrestore(&ex->reg_lock, flags);
		ex_set_state(ex, EX_LINK_DOWN);

		if (!IS_ERR_OR_NULL(ex->pin_idle))
			pinctrl_select_state(ex->pinctrl, ex->pin_idle);
		ex->poweroff_cnt++;
	}

	regmap_update_bits(ex->pmu, PMU_WAKEUP_MASK,
			   BIT(WAKEUP_MASK_PCIE_WIFI + ex->ch),
			   BIT(WAKEUP_MASK_PCIE_WIFI + ex->ch));
	dev_info(ex->dev, "poweroff done, state %d\n", ex->state);
}

static int ex_register_host(struct exynos9810_pcie *ex)
{
	struct dw_pcie_rp *pp = &ex->pci.pp;
	int ret;

	/*
	 * 4.9 programmed the iATU through the viewport at DBI 0x900. An
	 * unrolled iATU would live outside the 4 KiB DBI mapping, so refuse
	 * instead of letting dw_pcie_iatu_detect() touch unmapped space.
	 */
	if (dw_pcie_readl_dbi(&ex->pci, PCIE_ATU_VIEWPORT) == 0xffffffff) {
		dev_err(ex->dev, "iATU viewport reads all ones (unrolled iATU?)\n");
		return -ENODEV;
	}

	ret = dw_pcie_host_init(pp);
	if (ret) {
		dev_err(ex->dev, "host init failed: %d\n", ret);
		return ret;
	}

	ex->host_registered = true;
	return 0;
}

static int ex_check_root_snapshot_reg(struct pci_dev *rp, int reg, u32 mask,
				      u32 expected)
{
	u32 val, saved = rp->saved_config_space[reg / 4];

	if (pci_read_config_dword(rp, reg, &val) || PCI_POSSIBLE_ERROR(val) ||
	    (val & mask) != expected || (saved & mask) != expected) {
		pci_err(rp, "root config %#x read %#x, saved %#x, expected %#x (mask %#x)\n",
			reg, val, saved, expected, mask);
		return -EIO;
	}
	return 0;
}

static int ex_check_root_windows(struct pci_dev *rp)
{
	struct pci_bus_region region;
	struct resource *res;
	u32 mask, expected;
	int ret;

	res = &rp->resource[PCI_BRIDGE_MEM_WINDOW];
	pcibios_resource_to_bus(rp->bus, &region, res);
	expected = res->flags & IORESOURCE_MEM ?
		((region.start >> 16) & 0xfff0) | (region.end & 0xfff00000) : 0xfff0;
	ret = ex_check_root_snapshot_reg(rp, PCI_MEMORY_BASE, 0xfff0fff0, expected);
	if (ret)
		return ret;
	if (res->flags & IORESOURCE_MEM) {
		ret = ex_check_root_snapshot_reg(rp, PCI_COMMAND, PCI_COMMAND_MEMORY,
						 PCI_COMMAND_MEMORY);
		if (ret)
			return ret;
	}

	if (rp->io_window) {
		res = &rp->resource[PCI_BRIDGE_IO_WINDOW];
		pcibios_resource_to_bus(rp->bus, &region, res);
		mask = rp->io_window_1k ? 0xfc : 0xf0;
		expected = res->flags & IORESOURCE_IO ?
			((region.start >> 8) & mask) | (region.end & (mask << 8)) : 0xf0;
		ret = ex_check_root_snapshot_reg(rp, PCI_IO_BASE, mask | (mask << 8),
						 expected);
		if (ret)
			return ret;

		expected = res->flags & IORESOURCE_IO ?
			(region.start >> 16) | (region.end & 0xffff0000) : 0;
		ret = ex_check_root_snapshot_reg(rp, PCI_IO_BASE_UPPER16, U32_MAX, expected);
		if (ret)
			return ret;
	}

	if (!rp->pref_window)
		return 0;

	res = &rp->resource[PCI_BRIDGE_PREF_MEM_WINDOW];
	pcibios_resource_to_bus(rp->bus, &region, res);
	expected = res->flags & IORESOURCE_PREFETCH ?
		((region.start >> 16) & 0xfff0) | (region.end & 0xfff00000) : 0xfff0;
	ret = ex_check_root_snapshot_reg(rp, PCI_PREF_MEMORY_BASE, 0xfff0fff0, expected);
	if (ret || !rp->pref_64_window)
		return ret;

	expected = res->flags & IORESOURCE_MEM_64 ? upper_32_bits(region.start) : 0;
	ret = ex_check_root_snapshot_reg(rp, PCI_PREF_BASE_UPPER32, U32_MAX, expected);
	if (ret)
		return ret;

	expected = res->flags & IORESOURCE_MEM_64 ? upper_32_bits(region.end) : 0;
	return ex_check_root_snapshot_reg(rp, PCI_PREF_LIMIT_UPPER32, U32_MAX, expected);
}

static int ex_save_root(struct exynos9810_pcie *ex, bool rebuild)
{
	struct pci_dev *rp = ex->root_port;
	int ret;

	if (!rp) {
		rp = pci_get_slot(ex->pci.pp.bridge->bus, PCI_DEVFN(0, 0));
		if (!rp)
			return -ENODEV;
		ex->root_port = rp;
	}

	if (rebuild) {
		struct pci_bus *bus = rp->subordinate;

		if (!bus)
			return -ENODEV;
		/* Recover the enumerated windows before retrying the snapshot. */
		ex_set_state(ex, EX_LINK_RESTORE);
		ret = pci_write_config_byte(rp, PCI_SUBORDINATE_BUS, bus->busn_res.end);
		if (ret)
			return pcibios_err_to_errno(ret);
		pci_setup_bridge(bus);
	}

	ret = pci_save_state(rp);
	if (!ret && rebuild) {
		struct pci_bus *bus = rp->subordinate;
		u32 buses = rp->bus->number | (bus->busn_res.start << 8) |
			    (bus->busn_res.end << 16);

		/* Validate the hardware and the header PCI core just captured. */
		ret = ex_check_root_snapshot_reg(rp, PCI_PRIMARY_BUS, 0xffffff, buses);
		if (!ret)
			ret = ex_check_root_windows(rp);
	}
	if (!ret) {
		ex->rp_saved = pci_store_saved_state(rp);
		if (!ex->rp_saved)
			ret = -ENOMEM;
	}
	rp->state_saved = false;
	return ret;
}

static int ex_restore_root(struct exynos9810_pcie *ex)
{
	struct pci_dev *rp = ex->root_port;
	int ret;

	if (!ex->rp_saved)
		return -ENODATA;

	/* Only root DBI cycles are legal during PCI's bridge restore. */
	ex_set_state(ex, EX_LINK_RESTORE);
	ret = pci_load_saved_state(rp, ex->rp_saved);
	if (ret)
		return ret;
	pci_restore_state(rp);
	return ex_verify_root(ex, rp);
}

/* 4.9 exynos_pcie_poweron(), caller holds ex->lock */
static int ex_poweron_locked(struct exynos9810_pcie *ex, bool system_resume)
{
	int ret;

	dev_info(ex->dev, "poweron start, state %d\n", READ_ONCE(ex->state));
	if ((ex->state == EX_LINK_UP || ex->state == EX_LINK_DOWN_TRY) &&
	    !ex_link_loss_confirmed(ex)) {
		ex_set_state(ex, EX_LINK_UP);
		return 0;
	}
	if (READ_ONCE(ex->state) != EX_LINK_DOWN) {
		if (ex->cut_held) {
			dev_err(ex->dev, "power-on needs a power cycle, held by Wi-Fi\n");
			return -EBUSY;
		}
		ex_poweroff_locked(ex);
	}

	ex_set_state(ex, EX_LINK_UP_TRY);
	regmap_update_bits(ex->pmu, PMU_WAKEUP_MASK,
			   BIT(WAKEUP_MASK_PCIE_WIFI + ex->ch), 0);
	if (!IS_ERR_OR_NULL(ex->pin_default))
		pinctrl_select_state(ex->pinctrl, ex->pin_default);
	regmap_update_bits(ex->pmu, PMU_PCIE_PHY_CONTROL + ex->ch * 4, 1, 1);
	ex_phy_all_pwrdn_clear(ex);

	ex_elbi_wr(ex, 0, ELBI_STATE_HISTORY_CHECK);
	ex_elbi_wr(ex, HISTORY_BUFFER_ENABLE, ELBI_STATE_HISTORY_CHECK);
	ex_elbi_wr(ex, 0x200000, ELBI_STATE_POWER_S);
	ex_elbi_wr(ex, 0xffffffff, ELBI_STATE_POWER_M);

	/* Deep sleep can lose the ELBI INTx enable bits. */
	ex_enable_interrupts(ex);
	ex_irq_enable(ex, true);
	ret = ex_establish_link(ex);
	if (ret)
		goto fail;

	ex_elbi_wr(ex, 0, ELBI_L12ERR_CTRL);
	if (!ex->host_registered) {
		ret = ex_register_host(ex);
		if (!ret) {
			ret = ex_save_root(ex, false);
			if (ret == -ENOMEM) {
				dev_warn(ex->dev, "retrying boot root port snapshot\n");
				ret = ex_save_root(ex, false);
			}
		}
		if (ret)
			goto fail;
	} else {
		if (!system_resume) {
			if (!ex->rp_saved)
				ret = ex_save_root(ex, true);
			else
				ret = ex_restore_root(ex);
			if (ret) {
				dev_err(ex->dev, "root port state setup failed: %d\n", ret);
				goto fail;
			}
		}
		ret = ex_start_link(&ex->pci);
		if (ret)
			goto fail;
	}

	if (!ex_link_ready(ex)) {
		ret = -ENOLINK;
		goto fail;
	}

	ex->poweron_ok++;
	dev_info(ex->dev, "poweron done, state %d\n", READ_ONCE(ex->state));
	return 0;

fail:
	ex->poweron_fail++;
	dev_err(ex->dev, "poweron failed: %d\n", ret);
	ex_poweroff_locked(ex);
	return ret;
}

static struct exynos9810_pcie *ex_get(int ch)
{
	struct exynos9810_pcie *ex = NULL;
	unsigned long flags;

	if (ch < 0 || ch >= EX_MAX_CH)
		return NULL;
	spin_lock_irqsave(&g_ex_lock, flags);
	ex = g_ex[ch];
	spin_unlock_irqrestore(&g_ex_lock, flags);
	return ex;
}

/*
 * For the Wi-Fi driver, before it touches endpoint config space. Power
 * changes happen under ex->lock; a link loss after the answer only makes
 * ex_config() refuse the access.
 */
int exynos_pcie_rc_power(int ch_num)
{
	struct exynos9810_pcie *ex = ex_get(ch_num);
	int ret;

	if (!ex)
		return -ENODEV;
	mutex_lock(&ex->lock);
	if (READ_ONCE(ex->state) == EX_LINK_DOWN)
		ret = EXYNOS_PCIE_RC_OFF;
	else if (ex_link_ready(ex))
		ret = EXYNOS_PCIE_RC_UP;
	else
		ret = EXYNOS_PCIE_RC_PARTIAL;
	mutex_unlock(&ex->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(exynos_pcie_rc_power);

int exynos_pcie_pm_resume(int ch_num)
{
	struct exynos9810_pcie *ex = ex_get(ch_num);
	int ret;

	if (!ex)
		return -ENODEV;
	mutex_lock(&ex->lock);
	ret = ex_poweron_locked(ex, false);
	mutex_unlock(&ex->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(exynos_pcie_pm_resume);

void exynos_pcie_pm_suspend(int ch_num)
{
	struct exynos9810_pcie *ex = ex_get(ch_num);

	if (!ex)
		return;
	mutex_lock(&ex->lock);
	if (ex->cut_held && READ_ONCE(ex->state) != EX_LINK_DOWN)
		dev_err(ex->dev, "power-off held by Wi-Fi, RC kept on\n");
	else
		ex_poweroff_locked(ex);
	mutex_unlock(&ex->lock);
}
EXPORT_SYMBOL_GPL(exynos_pcie_pm_suspend);

/*
 * Wi-Fi holds RC power-offs while one of its contexts may still be inside
 * the endpoint BARs (a drain timed out): powering the RC off under it aborts
 * the CPU. While held, an explicit power-off is skipped, a power-on that
 * would cycle the RC fails, and system suspend is refused while the RC is
 * powered (its suspend_noirq would power it off).
 */
void exynos_pcie_hold_cut(int ch_num, bool hold)
{
	struct exynos9810_pcie *ex = ex_get(ch_num);

	if (!ex)
		return;
	mutex_lock(&ex->lock);
	if (ex->cut_held != hold)
		dev_info(ex->dev, "RC%u power-off %s\n", ex->ch,
			 hold ? "held by Wi-Fi" : "allowed again");
	ex->cut_held = hold;
	mutex_unlock(&ex->lock);
}
EXPORT_SYMBOL_GPL(exynos_pcie_hold_cut);

void exynos_pcie_request_suspend(int ch_num)
{
	struct exynos9810_pcie *ex = ex_get(ch_num);

	if (!ex)
		return;

	mutex_lock(&ex->lock);
	ex->suspend_requested = true;
	ex->resume_error = 0;
	mutex_unlock(&ex->lock);
}
EXPORT_SYMBOL_GPL(exynos_pcie_request_suspend);

int exynos_pcie_system_resume(int ch_num)
{
	struct exynos9810_pcie *ex = ex_get(ch_num);
	int ret;

	if (!ex)
		return -ENODEV;

	mutex_lock(&ex->lock);
	ret = ex->resume_error;
	if (!ret && !ex_link_ready(ex))
		ret = -ENOLINK;
	ex->resume_error = 0;
	ex->suspend_requested = false;
	mutex_unlock(&ex->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(exynos_pcie_system_resume);

/* L1 substates are not enabled in stage 1; keep the 4.9 API for DHD. */
int exynos_pcie_l1ss_ctrl(int enable, int id)
{
	struct exynos9810_pcie *ex = ex_get(0);

	if (ex)
		ex->l1ss_requests++;
	return 0;
}
EXPORT_SYMBOL_GPL(exynos_pcie_l1ss_ctrl);

/*
 * 4.9 forced the link out of L1 before DHD touched the dongle, but only
 * while L1 substates were enabled (l1ss_ctrl_id_state == 0). ASPM/L1SS are
 * never enabled in stage 1, the link stays in L0, so this is the 4.9
 * "L1.2 already disabled" branch.
 */
int exynos_pcie_l1_exit(int ch_num)
{
	return 0;
}
EXPORT_SYMBOL_GPL(exynos_pcie_l1_exit);

static struct exynos9810_pcie *ex_from_user(void *user)
{
	struct pci_dev *pdev = user;
	int i;

	if (!pdev)
		return NULL;
	for (i = 0; i < EX_MAX_CH; i++) {
		struct exynos9810_pcie *ex = ex_get(i);

		if (ex && ex->host_registered &&
		    pci_find_host_bridge(pdev->bus) == ex->pci.pp.bridge)
			return ex;
	}
	return NULL;
}

int exynos_pcie_register_event(struct exynos_pcie_register_event *reg)
{
	struct exynos9810_pcie *ex;

	if (!reg || !reg->user)
		return -ENODEV;
	ex = ex_from_user(reg->user);
	if (!ex) {
		pr_err("PCIe: did not find RC for pci endpoint device\n");
		return -ENODEV;
	}
	smp_store_release(&ex->event_reg, reg);
	dev_info(ex->dev, "event 0x%x registered for RC %u\n", reg->events,
		 ex->ch);
	return 0;
}
EXPORT_SYMBOL_GPL(exynos_pcie_register_event);

int exynos_pcie_deregister_event(struct exynos_pcie_register_event *reg)
{
	struct exynos9810_pcie *ex;

	if (!reg || !reg->user)
		return -ENODEV;
	ex = ex_from_user(reg->user);
	if (!ex)
		return -ENODEV;
	WRITE_ONCE(ex->event_reg, NULL);
	cancel_work_sync(&ex->linkdown_work);
	return 0;
}
EXPORT_SYMBOL_GPL(exynos_pcie_deregister_event);

int exynos_pcie_get_status(int ch_num, struct exynos_pcie_status *st)
{
	struct exynos9810_pcie *ex = ex_get(ch_num);
	u16 lnksta = 0;

	memset(st, 0, sizeof(*st));
	if (!ex)
		return -ENODEV;

	mutex_lock(&ex->lock);
	st->probed = true;
	st->host_registered = ex->host_registered;
	st->state = ex->state;
	st->ltssm = ex_ltssm(ex);
	if (ex->state == EX_LINK_UP) {
		lnksta = dw_pcie_readw_dbi(&ex->pci, DBI_EXP_CAP + PCI_EXP_LNKSTA);
		st->rc_vendor_device = dw_pcie_readl_dbi(&ex->pci, PCI_VENDOR_ID);
	}
	st->speed = FIELD_GET(PCI_EXP_LNKSTA_CLS, lnksta);
	st->width = FIELD_GET(PCI_EXP_LNKSTA_NLW, lnksta);
	st->poweron_ok = ex->poweron_ok;
	st->poweron_fail = ex->poweron_fail;
	st->poweroff = ex->poweroff_cnt;
	st->train_retries = ex->train_retries;
	st->linkdown_irqs = ex->linkdown_irqs;
	st->l1ss_requests = ex->l1ss_requests;
	mutex_unlock(&ex->lock);
	return 0;
}
EXPORT_SYMBOL_GPL(exynos_pcie_get_status);

/* 4.9 exynos_pcie_resumed_phydown(): PHY configured, then powered down */
static void ex_phydown_at_probe(struct exynos9810_pcie *ex)
{
	ex_enable_interrupts(ex);
	regmap_update_bits(ex->pmu, PMU_PCIE_PHY_CONTROL + ex->ch * 4, 1, 1);
	ex_assert_phy_reset(ex);
	ex_phy_all_pwrdn(ex);
	ex_elbi_wr(ex, NCLK_OFF, ELBI_L12ERR_CTRL);
}

static int ex_check_ia(struct exynos9810_pcie *ex, struct platform_device *pdev)
{
	static const struct { const char *name; resource_size_t pa; } want[] = {
		{ "elbi", IA_ELBI_PA }, { "phy", IA_PMA_PA },
		{ "pcs", IA_PCS_PA }, { "ia", IA_SELF_PA },
	};
	struct resource *r;
	int i;

	for (i = 0; i < ARRAY_SIZE(want); i++) {
		r = platform_get_resource_byname(pdev, IORESOURCE_MEM, want[i].name);
		if (!r || r->start != want[i].pa) {
			dev_warn(ex->dev, "I/A disabled: %s not at %pa\n",
				 want[i].name, &want[i].pa);
			return -EINVAL;
		}
	}
	return 0;
}

static int exynos9810_pcie_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct exynos9810_pcie *ex;
	struct dw_pcie *pci;
	struct resource *res;
	unsigned long flags;
	int ret;

	ex = devm_kzalloc(dev, sizeof(*ex), GFP_KERNEL);
	if (!ex)
		return -ENOMEM;

	ex->dev = dev;
	pci = &ex->pci;
	pci->dev = dev;
	pci->ops = &ex_dw_ops;
	pci->pp.ops = &ex_host_ops;
	/* No eDMA on this RC: make dw_pcie_edma_detect() bail out early. */
	pci->edma.mf = EDMA_MF_EDMA_UNROLL;

	if (of_property_read_u32(np, "samsung,channel", &ex->ch) || ex->ch != 0)
		return dev_err_probe(dev, -EINVAL, "only channel 0 is supported\n");

	mutex_init(&ex->lock);
	raw_spin_lock_init(&ex->cfg_lock);
	raw_spin_lock_init(&ex->reg_lock);
	INIT_WORK(&ex->linkdown_work, ex_linkdown_work);
	ex->state = EX_LINK_DOWN;
	ex->linkdown_generation = U32_MAX;

	ex->elbi = devm_platform_ioremap_resource_byname(pdev, "elbi");
	if (IS_ERR(ex->elbi))
		return PTR_ERR(ex->elbi);
	ex->phy = devm_platform_ioremap_resource_byname(pdev, "phy");
	if (IS_ERR(ex->phy))
		return PTR_ERR(ex->phy);
	ex->phy_sysreg = devm_platform_ioremap_resource_byname(pdev, "sysreg");
	if (IS_ERR(ex->phy_sysreg))
		return PTR_ERR(ex->phy_sysreg);
	ex->pcs = devm_platform_ioremap_resource_byname(pdev, "pcs");
	if (IS_ERR(ex->pcs))
		return PTR_ERR(ex->pcs);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "dbi");
	pci->dbi_base = devm_pci_remap_cfg_resource(dev, res);
	if (IS_ERR(pci->dbi_base))
		return PTR_ERR(pci->dbi_base);
	pci->dbi_phys_addr = res->start;

	ex->use_ia = of_property_read_bool(np, "samsung,use-ia") &&
		     !ex_check_ia(ex, pdev);
	if (ex->use_ia) {
		ex->ia = devm_platform_ioremap_resource_byname(pdev, "ia");
		if (IS_ERR(ex->ia))
			return PTR_ERR(ex->ia);
	}

	ex->pmu = syscon_regmap_lookup_by_phandle(np, "samsung,pmu-syscon");
	if (IS_ERR(ex->pmu))
		return dev_err_probe(dev, PTR_ERR(ex->pmu), "no PMU syscon\n");

	/* Logical 1 = PERST# released (pin high), as 4.9 gpio_set_value(1). */
	ex->perst = devm_gpiod_get(dev, "perst", GPIOD_OUT_LOW);
	if (IS_ERR(ex->perst))
		return dev_err_probe(dev, PTR_ERR(ex->perst), "no perst gpio\n");

	ex->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(ex->pinctrl))
		return dev_err_probe(dev, PTR_ERR(ex->pinctrl), "no pinctrl\n");
	ex->pin_default = pinctrl_lookup_state(ex->pinctrl, "default");
	if (IS_ERR(ex->pin_default))
		return dev_err_probe(dev, PTR_ERR(ex->pin_default),
				     "no default pin state\n");
	ex->pin_idle = pinctrl_lookup_state(ex->pinctrl, "idle");

	pci->num_lanes = 1;
	of_property_read_u32(np, "num-lanes", &pci->num_lanes);
	pci->max_link_speed = of_pci_get_max_link_speed(np);
	if (pci->max_link_speed < 1 || pci->max_link_speed > 2)
		pci->max_link_speed = 2;

	ex->irq = platform_get_irq(pdev, 0);
	if (ex->irq < 0)
		return ex->irq;
	/*
	 * Mask and clear every ELBI source before the shared line is
	 * requested, so a source left armed by the bootloader cannot storm
	 * before disable_irq(). ex_phydown_at_probe() re-arms INTx as 4.9.
	 */
	ex_elbi_wr(ex, 0, ELBI_IRQ_EN_PULSE);
	ex_elbi_wr(ex, 0, ELBI_IRQ_EN_LEVEL);
	ex_elbi_wr(ex, 0, ELBI_IRQ_EN_SPECIAL);
	ex_elbi_wr(ex, ex_elbi_rd(ex, ELBI_IRQ_PULSE), ELBI_IRQ_PULSE);
	ex_elbi_wr(ex, ex_elbi_rd(ex, ELBI_IRQ_LEVEL), ELBI_IRQ_LEVEL);
	ex_elbi_wr(ex, ex_elbi_rd(ex, ELBI_IRQ_SPECIAL), ELBI_IRQ_SPECIAL);
	/* Shared with the endpoint INTx (interrupt-map -> same SPI). */
	ret = devm_request_irq(dev, ex->irq, ex_irq, IRQF_SHARED,
			       "exynos9810-pcie", ex);
	if (ret)
		return dev_err_probe(dev, ret, "irq %d\n", ex->irq);
	disable_irq(ex->irq);
	ex->irq_enabled = false;

	platform_set_drvdata(pdev, ex);

	ex_phydown_at_probe(ex);
	if (!IS_ERR(ex->pin_idle))
		pinctrl_select_state(ex->pinctrl, ex->pin_idle);

	spin_lock_irqsave(&g_ex_lock, flags);
	g_ex[ex->ch] = ex;
	spin_unlock_irqrestore(&g_ex_lock, flags);

	dev_info(dev, "RC%u ready (link down), I/A %s, max GEN%u x%u\n",
		 ex->ch, ex->use_ia ? "on" : "off", pci->max_link_speed,
		 pci->num_lanes);
	return 0;
}

static int ex_suspend_noirq(struct device *dev)
{
	struct exynos9810_pcie *ex = dev_get_drvdata(dev);

	mutex_lock(&ex->lock);
	if (ex->cut_held && READ_ONCE(ex->state) != EX_LINK_DOWN) {
		dev_err(dev, "RC%u power-off held by Wi-Fi, refusing sleep\n", ex->ch);
		ex->resume_poweron = false;
		ex->suspend_requested = false;
		mutex_unlock(&ex->lock);
		return -EBUSY;
	}
	ex->resume_poweron = READ_ONCE(ex->state) != EX_LINK_DOWN;
	if (ex->resume_poweron) {
		dev_info(dev, "RC%u suspend-noirq power-off (DHD request %d)\n",
			 ex->ch, ex->suspend_requested);
		ex_poweroff_locked(ex);
	} else {
		dev_info(dev, "RC%u already off at suspend-noirq\n", ex->ch);
	}
	ex->suspend_requested = false;
	mutex_unlock(&ex->lock);
	return 0;
}

/*
 * uart-a fix2 (Sol R1-4, sleep-1.md 20.6), a read-only diagnostic for r19:
 * the pins RC0's link training depends on, as this resume_noirq finds them
 * (before this driver touches them). crownlte DT: WL_REG_ON = gpg0-5
 * (wlan-reg-on-gpios), PERST# = gpf2-2 (perst-gpios). Pin names and
 * register fields only. fix3 (Sol R2-3, 20.7): no longer once per boot (an
 * early PSCI return or a cycle with RC0 down used it up). The caller calls
 * it only before the resume_noirq power-on, the deep resume's first link
 * training; it prints only in a cycle that went through SYS_SLEEP
 * (exynos9810_sleep_deep_slept()) with its pad restore run (-ENODATA
 * otherwise): once per such cycle. Caller holds ex->lock.
 */
static void ex_deep_pins(struct exynos9810_pcie *ex)
{
	static const struct {
		const char *name, *bank;
		unsigned int pin;
	} pins[] = {
		{ "WL_REG_ON", "gpg0", 5 },
		{ "PERST#", "gpf2", 2 },
	};
	u32 con = 0, dat = 0, pud = 0;
	unsigned int i;
	char buf[160];
	int n = 0, ret;

	if (ex->ch || !exynos9810_sleep_deep_slept())
		return;
	for (i = 0; i < ARRAY_SIZE(pins); i++) {
		ret = samsung_pinctrl_sys_sleep_pin(pins[i].bank, pins[i].pin,
						    &con, &dat, &pud);
		if (ret == -ENODATA)
			return;		/* no deep cycle with a pad restore */
		if (ret)
			n += scnprintf(buf + n, sizeof(buf) - n,
				       "%s%s %s-%u not read (%d)", i ? ", " : "",
				       pins[i].name, pins[i].bank, pins[i].pin,
				       ret);
		else
			n += scnprintf(buf + n, sizeof(buf) - n,
				       "%s%s %s-%u CON %#x DAT %u PUD %#x",
				       i ? ", " : "", pins[i].name,
				       pins[i].bank, pins[i].pin, con, dat, pud);
	}
	dev_info(ex->dev, "RC0 deep resume pins: %s\n", buf);
}

static int ex_resume_noirq(struct device *dev)
{
	struct exynos9810_pcie *ex = dev_get_drvdata(dev);
	int ret = 0;

	mutex_lock(&ex->lock);
	if (ex->resume_poweron)
		ex_deep_pins(ex);	/* link training follows */
	/* Deep sleep can reset the clock gate, including when Wi-Fi is off. */
	if (READ_ONCE(ex->state) == EX_LINK_DOWN)
		ex_elbi_wr(ex, NCLK_OFF, ELBI_L12ERR_CTRL);
	if (ex->resume_poweron) {
		dev_info(dev, "RC%u resume-noirq power-on\n", ex->ch);
		ret = ex_poweron_locked(ex, true);
		/* DHD handles the failure in its ordinary PCI resume callback. */
		ex->resume_error = ret;
		if (!ret)
			dev_info(dev, "RC%u resume-noirq link up (LTSSM %#x)\n",
				 ex->ch, ex_ltssm(ex));
	} else {
		regmap_update_bits(ex->pmu, PMU_PCIE_PHY_CONTROL + ex->ch * 4, 1, 1);
	}
	mutex_unlock(&ex->lock);
	return ret;
}

static const struct dev_pm_ops ex_pm_ops = {
	.suspend_noirq = pm_sleep_ptr(ex_suspend_noirq),
	.resume_noirq = pm_sleep_ptr(ex_resume_noirq),
};

/*
 * 4.9 exynos9810_pcie_quirks(): no async suspend, and DMA went through the
 * PCIe SysMMU (32-bit IOVAs). The SysMMU is not used here, so endpoint DMA
 * is capped at 32 bits (swiotlb bounces anything higher): 36-bit bus
 * mastering by this RC was never exercised on 4.9. A bus limit is used
 * instead of DT dma-ranges because 6.12 turns dma-ranges into inbound iATU
 * windows, which 4.9 never programmed.
 */
static void ex_pci_fixup(struct pci_dev *pdev)
{
	struct pci_host_bridge *bridge = pci_find_host_bridge(pdev->bus);
	int i;

	for (i = 0; i < EX_MAX_CH; i++) {
		struct exynos9810_pcie *ex = ex_get(i);

		if (ex && bridge && bridge->dev.parent == ex->dev) {
			device_disable_async_suspend(&pdev->dev);
			pdev->dev.bus_dma_limit = DMA_BIT_MASK(32);
			pci_info(pdev, "exynos9810: async suspend off, DMA limit 32 bit\n");
			return;
		}
	}
}
DECLARE_PCI_FIXUP_FINAL(PCI_ANY_ID, PCI_ANY_ID, ex_pci_fixup);

static const struct of_device_id exynos9810_pcie_of_match[] = {
	{ .compatible = "samsung,exynos9810-pcie" },
	{ }
};

static struct platform_driver exynos9810_pcie_driver = {
	.probe = exynos9810_pcie_probe,
	.driver = {
		.name = "exynos9810-pcie",
		.of_match_table = exynos9810_pcie_of_match,
		.pm = pm_sleep_ptr(&ex_pm_ops),
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(exynos9810_pcie_driver);
