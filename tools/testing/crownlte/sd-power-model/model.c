// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte int15 s1: host model of the G-SD rails and the microSD power-up.
 *
 * Runs the real code of a source tree (sd-power-model.sh picks the working
 * tree, a git revision or a mutant): drivers/regulator/crownlte-acpm-sd.c
 * whole (probe, self-test, regulator ops), and, copied by extract.py, the
 * dw_mmc.c request / set_ios / signal-voltage functions, the mmc core power
 * up / off / cycle / initial signal voltage / CMD11 switch and the mmc
 * regulator helpers. Simulated around them: the S2MPS18 L31CTRL/L2CTRL1
 * registers behind the ACPM transport (the exact-request policy from
 * acpm_mfd_rail.h, with fault injection), a regulator core with the 6.12
 * consumer semantics, the dw_mmc register file and an SD card.
 *
 * Invariants (checked at every PMIC write, card request and step):
 *  I1 LDO2 on at 1.8 V (vsel 0x00) only after the powered card accepted
 *     CMD11 (never a 1.8 V power-up, Sol S1);
 *  I2 a command reaches a powered card only with vqmmc on at the signal
 *     voltage the card expects;
 *  I3 at the end of a step, vqmmc is not on while vmmc is off;
 *  I4 a failed trial self-test registers no rail and leaves the PMIC
 *     unwritten for the rest of the boot (Sol S4);
 *  I5 G-SD closed: no rail registered, no PMIC write (int14 r6 daily).
 */
#include "kshim.h"
#include <soc/samsung/acpm_mfd.h>
#include "dw_mmc.h"

long long model_time_us;
static int verbose;
static unsigned long checks, fails;
static const char *scen = "";
static char failed_list[4096];

#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; model_fail(__VA_ARGS__); } } while (0)

static void model_fail(const char *fmt, ...)
{
	va_list ap;

	printf("FAIL %s: ", scen);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
	if (!strstr(failed_list, scen) && strlen(failed_list) + strlen(scen) + 2 < sizeof(failed_list)) {
		strcat(failed_list, " ");
		strcat(failed_list, scen);
	}
}

/* ---------------- log ---------------- */
static int log_st_pass, log_st_fail, log_closed, log_blocked, log_off_ok, log_off_bad;
static int log_found_on, log_vmmc_refused, log_vqmmc_refused, log_clk_kept;
static int log_susp_refused, log_forced, log_retry_failed;
static bool forced_now;

void model_log(int level, const struct device *dev, const char *fmt, ...)
{
	char f[512], line[1024], *p;
	va_list ap;

	snprintf(f, sizeof(f), "%s", fmt);
	while ((p = strstr(f, "%pV")) || (p = strstr(f, "%pe")) ||
	       (p = strstr(f, "%pS")))
		memmove(p + 2, p + 3, strlen(p + 3) + 1);
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), f, ap);
	va_end(ap);
	if (strstr(line, "int15 selftest: sd-rail PASS"))
		log_st_pass++;
	if (strstr(line, "int15 selftest: sd-rail FAIL"))
		log_st_fail++;
	if (strstr(line, "G-SD closed: rails not registered"))
		log_closed++;
	if (strstr(line, "rails not registered this boot"))
		log_blocked++;
	if (strstr(line, "sd-rail FAIL: rails confirmed off"))
		log_off_ok++;
	if (strstr(line, "G-SD closed: SD rails found powered at boot") &&
	    strstr(line, "left unchanged: gate closed"))
		log_found_on++;
	if (strstr(line, "vmmc: off refused"))
		log_vmmc_refused++;
	if (strstr(line, "vqmmc: on refused"))
		log_vqmmc_refused++;
	if (strstr(line, "card clock stop not confirmed: rails left on"))
		log_clk_kept++;
	if (strstr(line, "system suspend refused: SD power off pending"))
		log_susp_refused++;
	if (strstr(line, "rails off in the safe order anyway")) {
		log_forced++;
		forced_now = true;
	}
	if (strstr(line, "SD power off retry") && strstr(line, "failed, next in"))
		log_retry_failed++;
	if (strstr(line, "sd-rail FAIL: rails NOT confirmed off"))
		log_off_bad++;
	if (verbose)
		printf("  [%d] %s%s", level, line, line[strlen(line) - 1] == '\n' ? "" : "\n");
}

/* ---------------- SD card ---------------- */
static struct {
	bool present, cmd11, v18, busy;
	unsigned long reached;		/* commands that reached the card */
} card;

/* ---------------- S2MPS18 behind ACPM ---------------- */
static u8 pmic[256];
static int gate;			/* sealed policy: samsung,sd-rail-update */
static int read_fail_reg = -1;
struct upd_fault { int reg, val, mask, left; };	/* left: 0 = every time, else that many */
static struct upd_fault upd_fail[4];
static int n_upd_fail;
static unsigned long pmic_writes;
static bool ciu_clk_on, dat0_stuck;	/* controller: latched card clock, DAT0 held */
static bool clk_on_latched;		/* a clock enable taken while a power off was pending */
static bool latched(void);
static int cmd_timeout;			/* CIU command timeouts to inject */
static struct upd_fault wlog[64];	/* successful writes, in order */
static int n_wlog;
static int attempts[256][2];		/* update requests sent: [reg][off request] */

/* index in the write log of the first enable-field "off" write of @reg, or -1 */
static int off_at(int reg)
{
	int i;

	for (i = 0; i < n_wlog; i++)
		if (wlog[i].reg == reg && wlog[i].mask == 0xc0 && wlog[i].val == 0)
			return i;
	return -1;
}

static bool l31_on(void) { return (pmic[0x68] & 0xc0) == 0xc0; }
static bool l2_on(void) { return (pmic[0x4a] & 0xc0) == 0xc0; }
static u8 l2_vsel(void) { return pmic[0x4a] & 0x3f; }

static void card_rails_changed(u8 reg, u8 before)
{
	/* I6 (int15 s4, Sol R4 S11): a rail goes off only with the card clock stopped */
	if (((reg == 0x4a && !l2_on()) || (reg == 0x68 && !l31_on())) && (before & 0xc0))
		CHECK(!ciu_clk_on || forced_now, "I6 %s off with the card clock not confirmed stopped",
		      reg == 0x4a ? "vqmmc" : "vmmc");
	/* I3 at every PMIC write (int15 s3, Sol R3 S10): never vqmmc on, vmmc off */
	CHECK(!(l2_on() && !l31_on()), "I3 write %#04x: vqmmc on with vmmc off (0x68=%#04x 0x4a=%#04x)",
	      reg, pmic[0x68], pmic[0x4a]);
	if (reg == 0x68 && !l31_on()) {
		card.cmd11 = card.v18 = card.busy = false;	/* the card resets */
		return;
	}
	if (reg != 0x4a || !l31_on())
		return;
	/* I1: LDO2 newly on at 1.8 V, or moved to 1.8 V while on */
	if (l2_on() && l2_vsel() == 0x00 &&
	    (!(before & 0xc0) || (before & 0x3f) != 0x00)) {
		CHECK(card.cmd11, "I1 LDO2 on at 1.8 V (0x4a %#04x -> %#04x) without CMD11", before, pmic[0x4a]);
		if (card.cmd11)
			card.v18 = true;
	}
}

int exynos_acpm_read_reg(u16 type, u8 reg, u8 *dest)
{
	if (type != ACPM_MFD_TYPE_PMIC || reg == read_fail_reg)
		return -EREMOTEIO;
	*dest = pmic[reg];
	return 0;
}

int exynos_acpm_mfd_sd_rails_policy(void)
{
	return gate;
}

/* the transport: the acpm_mfd.c SD path on the acpm_mfd_rail.h helpers */
int exynos_acpm_mfd_rail_update(u16 type, u8 reg, u8 value, u8 mask,
				enum acpm_mfd_rail_outcome *out)
{
	enum acpm_mfd_rail_outcome o = ACPM_MFD_RAIL_REFUSED;
	int i, ret = -EPERM;
	u8 before;

	if (gate == 1 && type == ACPM_MFD_TYPE_PMIC && acpm_mfd_sd_rail_exact(reg, value, mask)) {
		if (reg == read_fail_reg) {
			o = ACPM_MFD_RAIL_FAILED;
			ret = -EREMOTEIO;
		} else if (acpm_mfd_sd_decode(reg, pmic[reg]) < 0) {
			ret = -EPERM;		/* precheck: unknown state */
		} else {
			o = ACPM_MFD_RAIL_FAILED;
			ret = -EREMOTEIO;
			for (i = 0; i < n_upd_fail; i++)
				if (upd_fail[i].reg == reg && upd_fail[i].val == value &&
				    upd_fail[i].mask == mask && upd_fail[i].left >= 0) {
					attempts[reg][value == 0]++;
					if (upd_fail[i].left && !--upd_fail[i].left)
						upd_fail[i].left = -1;	/* used up */
					goto out;
				}
			attempts[reg][value == 0]++;
			before = pmic[reg];
			pmic[reg] = acpm_mfd_sd_merge(before, value, mask);
			pmic_writes++;
			if (n_wlog < 64)
				wlog[n_wlog++] = (struct upd_fault){ reg, value, mask, 0 };
			card_rails_changed(reg, before);
			o = ACPM_MFD_RAIL_OK;
			ret = 0;
		}
	}
out:
	if (verbose)
		printf("    acpm %#04x val %#04x mask %#04x -> %d (0x68=%#04x 0x4a=%#04x)\n",
		       reg, value, mask, ret, pmic[0x68], pmic[0x4a]);
	if (out)
		*out = o;
	return ret;
}

/* ---------------- devices, DT ---------------- */
static struct device_node np_vmmc = { "vmmc" }, np_vqmmc = { "vqmmc" };
static struct device_node np_regs = { "regulators", { &np_vmmc, &np_vqmmc }, 2 };
static struct device_node np_rails = { "sd-rails", { &np_regs }, 1 };
static struct platform_device pdev = { { &np_rails, NULL, "sd-rails" } };

void *devm_kzalloc(struct device *dev, size_t n, gfp_t f)
{
	return calloc(1, n);
}

bool of_property_read_bool(const struct device_node *np, const char *name)
{
	return np == &np_rails && !strcmp(name, "samsung,sd-rail-selftest") && np->selftest;
}

struct device_node *of_get_child_by_name(const struct device_node *np, const char *name)
{
	int i;

	for (i = 0; np && i < np->nchild; i++)
		if (!strcmp(np->child[i]->name, name))
			return np->child[i];
	return NULL;
}

static int attr_groups;
int devm_device_add_group(struct device *dev, const struct attribute_group *g)
{
	attr_groups++;
	return 0;
}

/* exynos9810-crownlte-hw3-sd.dtsi constraints */
struct regulator_init_data *of_get_regulator_init_data(struct device *dev,
		struct device_node *node, const struct regulator_desc *desc)
{
	struct regulator_init_data *d = calloc(1, sizeof(*d));

	d->constraints.min_uV = node == &np_vmmc ? 2800000 : 1800000;
	d->constraints.max_uV = node == &np_vmmc ? 2800000 : 3300000;
	d->constraints.valid_ops_mask = REGULATOR_CHANGE_STATUS |
		(d->constraints.min_uV != d->constraints.max_uV ? REGULATOR_CHANGE_VOLTAGE : 0);
	d->constraints.apply_uV = true;
	return d;
}

/* ---------------- regulator core (6.12 consumer semantics) ---------------- */
static struct regulator_dev *rdevs[2], *reg_order[2];
static int registrations;

struct regulator_dev *devm_regulator_register(struct device *dev,
		const struct regulator_desc *desc, const struct regulator_config *cfg)
{
	struct regulator_dev *r = calloc(1, sizeof(*r));

	r->desc = desc;
	r->constraints = calloc(1, sizeof(*r->constraints));
	*r->constraints = cfg->init_data->constraints;
	r->reg_data = cfg->driver_data;
	r->of_node = cfg->of_node;
	/* 6.12 machine_constraints_voltage(): apply_uV reads the voltage */
	if (r->constraints->apply_uV) {
		int sel = desc->ops->get_voltage_sel(r);

		if (sel < 0)
			return ERR_PTR(sel);
	}
	rdevs[desc->id] = r;
	if (registrations < 2)
		reg_order[registrations] = r;
	registrations++;
	return r;
}

/*
 * 6.12 regulator_late_cleanup() (core.c:6355), 30 s after late init, in
 * registration order: an unused rail that is on is switched off.
 */
static void late_cleanup(void)
{
	int i;

	for (i = 0; i < registrations; i++) {
		struct regulator_dev *r = reg_order[i];

		if (r->constraints->always_on ||
		    !(r->constraints->valid_ops_mask & REGULATOR_CHANGE_STATUS) || r->use_count)
			continue;
		if (r->desc->ops->is_enabled(r) <= 0)
			continue;
		r->desc->ops->disable(r);
	}
}

int regulator_list_voltage_table(struct regulator_dev *rdev, unsigned int sel)
{
	if (sel >= rdev->desc->n_voltages)
		return -EINVAL;
	return rdev->desc->volt_table[sel];
}

int regulator_map_voltage_iterate(struct regulator_dev *rdev, int min_uV, int max_uV)
{
	int best = -EINVAL, best_val = 0x7fffffff;
	unsigned int i;

	for (i = 0; i < rdev->desc->n_voltages; i++) {
		int v = rdev->desc->ops->list_voltage(rdev, i);

		if (v >= min_uV && v <= max_uV && v < best_val) {
			best = i;
			best_val = v;
		}
	}
	return best;
}

int regulator_enable(struct regulator *r)
{
	struct regulator_dev *rdev = r->rdev;
	int ret;

	if (!rdev->use_count) {
		ret = rdev->desc->ops->is_enabled(rdev);
		if (ret == -EINVAL || ret == 0) {
			ret = rdev->desc->ops->enable(rdev);
			if (ret < 0)
				return ret;
			model_time_us += rdev->desc->enable_time;
		} else if (ret < 0) {
			return ret;
		}
	}
	rdev->use_count++;
	return 0;
}

int regulator_disable(struct regulator *r)
{
	struct regulator_dev *rdev = r->rdev;
	int ret;

	if (rdev->use_count == 1) {
		ret = rdev->desc->ops->disable(rdev);
		if (ret < 0)
			return ret;	/* _regulator_disable(): reference kept */
	}
	if (rdev->use_count)
		rdev->use_count--;
	return 0;
}

int regulator_count_voltages(struct regulator *r)
{
	return r->rdev->desc->n_voltages;
}

int regulator_list_voltage(struct regulator *r, unsigned int sel)
{
	struct regulator_dev *rdev = r->rdev;
	int v = rdev->desc->ops->list_voltage(rdev, sel);

	if (v > 0 && (v < rdev->constraints->min_uV || v > rdev->constraints->max_uV))
		v = 0;
	return v;
}

int regulator_get_voltage(struct regulator *r)
{
	struct regulator_dev *rdev = r->rdev;
	int sel = rdev->desc->ops->get_voltage_sel(rdev);

	return sel < 0 ? sel : rdev->desc->ops->list_voltage(rdev, sel);
}

int regulator_is_supported_voltage(struct regulator *r, int min_uV, int max_uV)
{
	int i, v;

	if (!(r->rdev->constraints->valid_ops_mask & REGULATOR_CHANGE_VOLTAGE)) {
		v = regulator_get_voltage(r);
		return v >= 0 ? (min_uV <= v && v <= max_uV) : v;
	}
	for (i = 0; i < regulator_count_voltages(r); i++) {
		v = regulator_list_voltage(r, i);
		if (v >= min_uV && v <= max_uV)
			return 1;
	}
	return 0;
}

/* regulator_set_voltage_unlocked() + _regulator_do_set_voltage() */
int regulator_set_voltage(struct regulator *r, int min_uV, int max_uV)
{
	struct regulator_dev *rdev = r->rdev;
	const struct regulator_ops *ops = rdev->desc->ops;
	int old_sel = -1, sel, ret, old_min = r->min_uV, old_max = r->max_uV;

	if (r->min_uV == min_uV && r->max_uV == max_uV)
		return 0;
	if (!(rdev->constraints->valid_ops_mask & REGULATOR_CHANGE_VOLTAGE)) {
		int cur = regulator_get_voltage(r);

		if (min_uV <= cur && cur <= max_uV) {
			r->min_uV = min_uV;
			r->max_uV = max_uV;
			return 0;
		}
		return -EPERM;
	}
	if (max_uV > rdev->constraints->max_uV)
		max_uV = rdev->constraints->max_uV;
	if (min_uV < rdev->constraints->min_uV)
		min_uV = rdev->constraints->min_uV;
	if (min_uV > max_uV)
		return -EINVAL;
	r->min_uV = min_uV;
	r->max_uV = max_uV;
	if (ops->is_enabled(rdev) > 0 && ops->set_voltage_time_sel) {
		old_sel = ops->get_voltage_sel(rdev);
		if (old_sel < 0) {
			ret = old_sel;
			goto err;
		}
	}
	sel = ops->map_voltage(rdev, min_uV, max_uV);
	if (sel < 0) {
		ret = sel;
		goto err;
	}
	if (old_sel == sel)
		return 0;
	ret = ops->set_voltage_sel(rdev, sel);
	if (ret)
		goto err;
	if (old_sel >= 0 && ops->set_voltage_time_sel) {
		int d = ops->set_voltage_time_sel(rdev, old_sel, sel);

		if (d > 0)
			model_time_us += d;
	}
	return 0;
err:
	r->min_uV = old_min;
	r->max_uV = old_max;
	return ret;
}

/* the real provider: probe, self-test, regulator ops */
#include PROVIDER_C

/* ---------------- dw_mmc host around the copied functions ---------------- */
static u32 sfr[0x400 / 4];
static struct dw_mci host;
static struct dw_mci_slot slot;
static struct mmc_host mmc;
static struct device hostdev = { NULL, NULL, "11500000.dwmmc2" };
static struct platform_device hostpdev;
static struct regulator c_vmmc, c_vqmmc;
static bool queued, done;
static struct dw_mci_drv_data drv = {
	.vswitch_49 = true,
};

/*
 * The controller (int15 s4): the CIU takes a command written with CMD_START
 * and clears CMD_START, unless the model times it out (cmd_timeout: > 0 that
 * many commands, < 0 every command) or the command waits for the data path
 * (PRV_DAT_WAIT without VOLT_SWITCH) while DAT0 is busy. A taken update-clock
 * command latches CLKENA: the card clock runs while the latched CLKENA has a
 * slot enable bit. A controller reset (CTRL bit 0) self-clears and drops a
 * pending command; it does not stop the clock.
 */
u32 model_readl(const volatile void *addr)
{
	long off = (const volatile char *)addr - (volatile char *)sfr;

	if (off == SDMMC_CTRL)
		return sfr[0] & ~(u32)SDMMC_CTRL_ALL_RESET_FLAGS;	/* resets self-clear */
	if (off == SDMMC_STATUS)
		return (card.busy || dat0_stuck) ? SDMMC_STATUS_BUSY : 0;
	return sfr[off / 4];
}

void model_writel(u32 v, volatile void *addr)
{
	long off = (volatile char *)addr - (volatile char *)sfr;

	if (off == SDMMC_CTRL && (v & SDMMC_CTRL_RESET))
		sfr[SDMMC_CMD / 4] &= ~SDMMC_CMD_START;
	if (off == SDMMC_CMD && (v & SDMMC_CMD_START)) {
		bool taken = true;

		if (cmd_timeout) {
			taken = false;
			if (cmd_timeout > 0)
				cmd_timeout--;
		}
		if ((v & SDMMC_CMD_PRV_DAT_WAIT) && !(v & SDMMC_CMD_VOLT_SWITCH) &&
		    (card.busy || dat0_stuck))
			taken = false;
		if (!taken) {
			sfr[off / 4] = v;		/* CMD_START stays set */
			return;
		}
		v &= ~SDMMC_CMD_START;
		if (v & SDMMC_CMD_UPD_CLK) {
			ciu_clk_on = sfr[SDMMC_CLKENA / 4] & SDMMC_CLKEN_ENABLE;
			if (ciu_clk_on && latched())
				clk_on_latched = true;
			/* the clock is back after a 1.8 V switch: the card releases DAT0 */
			if (ciu_clk_on && card.v18)
				card.busy = false;
		}
	}
	sfr[off / 4] = v;
}

static int dw_mci_get_cd(struct mmc_host *m)
{
	return card.present;
}

static void dw_mci_queue_request(struct dw_mci *h, struct dw_mci_slot *s,
				 struct mmc_request *mrq)
{
	queued = true;
}

/* int15 s5 glue: the core's detect change, runtime PM counters, the host's clocks */
struct workqueue_struct model_wq, *system_wq = &model_wq;
int model_rpm_gets, model_rpm_puts;
static int detect_changes;
static bool clocks_gated;

void mmc_detect_change(struct mmc_host *h, unsigned long delay)
{
	detect_changes++;
}

void model_mutex_fail(void)
{
	CHECK(0, "mutex taken twice (deadlock)");
}

/* the upstream dw_mci_runtime_suspend(): gates the controller clocks */
int dw_mci_runtime_suspend(struct device *dev)
{
	clocks_gated = true;
	return 0;
}

#ifdef MODEL_HAS_PWROFF
static bool dw_mci_9810_latched(struct dw_mci *host);
static void __dw_mci_set_ios(struct mmc_host *mmc, struct mmc_ios *ios);
#endif

void mmc_request_done(struct mmc_host *h, struct mmc_request *mrq)
{
	done = true;
}

#include GEN_C

static const struct mmc_host_ops ops = {
	.request = dw_mci_request,
	.set_ios = dw_mci_set_ios,
	.start_signal_voltage_switch = dw_mci_switch_voltage,
	.card_busy = dw_mci_card_busy,
};

/* a command through the host: blocked/refused by dw_mci_request, or to the card */
int mmc_wait_for_cmd(struct mmc_host *h, struct mmc_command *cmd, int retries)
{
	struct mmc_request mrq = { .cmd = cmd };

	queued = done = false;
	cmd->error = 0;
	h->ops->request(h, &mrq);
	if (!queued)
		return cmd->error;
	card.reached++;
	if (!card.present || !l31_on()) {
		cmd->error = -ETIMEDOUT;	/* nothing answers */
		host.state = STATE_IDLE;
		return cmd->error;
	}
	/* I2 */
	CHECK(l2_on() && (l2_vsel() == 0x00) == card.v18,
	      "I2 command %u reached the card at 0x4a=%#04x (card at %s V)", cmd->opcode,
	      pmic[0x4a], card.v18 ? "1.8" : "3.3");
	if (!l2_on() || (l2_vsel() == 0x00) != card.v18) {
		cmd->error = -EILSEQ;
		host.state = STATE_IDLE;
		return cmd->error;
	}
	if (cmd->opcode == SD_SWITCH_VOLTAGE) {
		card.cmd11 = true;
		card.busy = true;		/* the card holds CMD/DAT low */
		host.state = STATE_WAITING_CMD11_DONE;	/* dw_mci_request_end() */
	} else {
		host.state = STATE_IDLE;
	}
	cmd->resp[0] = 0;
	return 0;
}

static int send_cmd(u32 opcode)
{
	struct mmc_command cmd = { .opcode = opcode };

	return mmc_wait_for_cmd(&mmc, &cmd, 0);
}

static bool latched(void)
{
#ifdef MODEL_HAS_PWROFF
	return host.pwroff_pending;
#else
	return false;
#endif
}

/* the pending power off retry work, once (time passes by its delay) */
static bool run_work(void)
{
#ifdef MODEL_HAS_PWROFF
	if (!host.pwroff_work.pending)
		return false;
	host.pwroff_work.pending = 0;
	model_time_us += host.pwroff_work.delay * 1000;
	host.pwroff_work.fn(&host.pwroff_work.work);
	return true;
#else
	return false;
#endif
}

/* the host's system suspend: dw_mmc-exynos .suspend (new) */
static int host_system_suspend(void)
{
#ifdef MODEL_HAS_PWROFF
	return dw_mci_exynos_suspend(&hostdev);
#else
	return 0;			/* no .suspend before s5 */
#endif
}

static int host_runtime_suspend(void)
{
#ifdef MODEL_HAS_PWROFF
	return dw_mci_exynos_runtime_suspend(&hostdev);
#else
	return dw_mci_runtime_suspend(&hostdev);
#endif
}

static void host_shutdown(void)
{
#ifdef MODEL_HAS_PWROFF
	dw_mci_exynos_shutdown(&hostpdev);
#endif
}

static void end_step(const char *what)
{
	/* s5: before a confirmed power off no card clock and no rail goes on */
	CHECK(!clk_on_latched, "S5 after %s: card clock enabled while a power off was pending", what);
	forced_now = false;
	CHECK(!(l2_on() && !l31_on()), "I3 after %s: vqmmc on with vmmc off (0x68=%#04x 0x4a=%#04x)",
	      what, pmic[0x68], pmic[0x4a]);
	CHECK(!(l2_on() && l31_on() && l2_vsel() == 0x00 && !card.v18),
	      "I1 after %s: LDO2 on at 1.8 V, card at 3.3 V", what);
}

/* ---------------- boot: provider probe, then the host (if it can probe) ---------------- */
static bool host_up;

static void boot(int g, bool selftest, u8 l31, u8 l2)
{
	memset(&card, 0, sizeof(card));
	memset(pmic, 0, sizeof(pmic));
	memset(sfr, 0, sizeof(sfr));
	memset(&host, 0, sizeof(host));
	memset(&slot, 0, sizeof(slot));
	memset(&mmc, 0, sizeof(mmc));
	memset(rdevs, 0, sizeof(rdevs));
	memset(&c_vmmc, 0, sizeof(c_vmmc));
	memset(&c_vqmmc, 0, sizeof(c_vqmmc));
	pmic[0x68] = l31;
	pmic[0x4a] = l2;
	gate = g;
	np_rails.selftest = selftest;
	registrations = attr_groups = 0;
	log_st_pass = log_st_fail = log_closed = log_blocked = log_off_ok = log_off_bad = 0;
	log_found_on = log_vmmc_refused = log_vqmmc_refused = log_clk_kept = 0;
	log_susp_refused = log_forced = log_retry_failed = 0;
	ciu_clk_on = dat0_stuck = clk_on_latched = forced_now = false;
	cmd_timeout = 0;
#ifdef MODEL_RESET_ONCE
	sd_found_on_warned = false;	/* a new boot */
#endif
	pmic_writes = 0;
	n_wlog = 0;
	memset(attempts, 0, sizeof(attempts));
	model_time_us = 1000000;
	host_up = false;

	CHECK(sd_driver.probe(&pdev) == 0, "provider probe failed");
	if (!rdevs[0] || !rdevs[1])
		return;		/* vmmc-supply/vqmmc-supply missing: dw_mmc defers */
	c_vmmc.rdev = rdevs[0];
	c_vqmmc.rdev = rdevs[1];
	host.regs = sfr;
	host.drv_data = &drv;
	host.slot = &slot;
	host.dev = &hostdev;
	hostdev.driver_data = &host;
	hostpdev.dev.driver_data = &host;
#ifdef MODEL_HAS_PWROFF
	mutex_init(&host.pwroff_lock);
	INIT_DELAYED_WORK(&host.pwroff_work, dw_mci_pwroff_work);
#endif
	detect_changes = 0;
	clocks_gated = false;
	host.state = STATE_IDLE;
	slot.mmc = &mmc;
	slot.host = &host;
	mmc.private = &slot;
	mmc.parent = &hostdev;
	mmc.ops = &ops;
	mmc.supply.vmmc = &c_vmmc;
	mmc.supply.vqmmc = &c_vqmmc;
	mmc.ocr_avail = mmc_regulator_get_ocrmask(&c_vmmc);
	mmc.f_init = 400000;
	host.bus_hz = 200000000;
	mmc.ios.power_delay_ms = 10;
	mmc.ios.power_mode = MMC_POWER_UNDEFINED;
	host_up = true;
}

static void scenario(const char *name)
{
	scen = name;
	read_fail_reg = -1;
	n_upd_fail = 0;
	if (verbose)
		printf("== %s\n", name);
}

/* a card power-up as mmc_rescan/mmc_sd_init_card does it, then UHS */
static bool need_host(void)
{
	CHECK(host_up, "card host did not come up (rails not registered)");
	return host_up;
}

static void insert_uhs(void)
{
	card.present = true;
	mmc_power_up(&mmc, mmc.ocr_avail);
	end_step("power up");
	CHECK(send_cmd(MMC_GO_IDLE_STATE) == 0, "CMD0 after a good power up");
	CHECK(pmic[0x68] == 0xe8 && pmic[0x4a] == 0xe8, "power up: 0x68=%#04x 0x4a=%#04x, want 0xe8/0xe8",
	      pmic[0x68], pmic[0x4a]);
	mmc.ios.clock = 400000;
	CHECK(mmc_set_uhs_voltage(&mmc, mmc.ocr_avail) == 0, "UHS switch");
	end_step("UHS switch");
	CHECK(pmic[0x4a] == 0xc0 && card.v18, "UHS: 0x4a=%#04x, want 0xc0", pmic[0x4a]);
	CHECK(send_cmd(MMC_SEND_STATUS) == 0, "CMD13 at 1.8 V");
}

int main(int argc, char **argv)
{
	unsigned long reached;
	int ret;

	verbose = getenv("MODEL_VERBOSE") != NULL;

	scenario("A-selftest-open");
	boot(1, true, 0x28, 0x28);
	CHECK(log_st_pass == 1 && !log_st_fail, "self-test PASS line (pass %d fail %d)", log_st_pass, log_st_fail);
	CHECK(registrations == 2 && host_up, "rails registered after PASS");
	CHECK(pmic[0x68] == 0x28 && pmic[0x4a] == 0x28, "self-test left 0x68=%#04x 0x4a=%#04x", pmic[0x68], pmic[0x4a]);
	CHECK(pmic_writes == 3, "self-test same-value writes %lu, want 3", pmic_writes);

	scenario("B-power-up-uhs-remove");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
	insert_uhs();
	mmc_power_off(&mmc);
	end_step("power off");
	CHECK(pmic[0x68] == 0x28 && pmic[0x4a] == 0x00, "power off: 0x68=%#04x 0x4a=%#04x, want 0x28/0x00",
	      pmic[0x68], pmic[0x4a]);
	}
	/* re-insert: the 2.8 V restore works */
	mmc_power_up(&mmc, mmc.ocr_avail);
	end_step("power up after UHS");
	CHECK(pmic[0x4a] == 0xe8 && send_cmd(MMC_GO_IDLE_STATE) == 0, "power up after UHS: 0x4a=%#04x", pmic[0x4a]);

	/* Sol S1: UHS leaves 0x00, both 2.8 V restores fail */
	scenario("S1-failed-restore-after-uhs");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
	insert_uhs();
	mmc_power_off(&mmc);
	upd_fail[n_upd_fail++] = (struct upd_fault){ 0x4a, 0x28, 0x3f };
	mmc_power_up(&mmc, mmc.ocr_avail);
	end_step("power up with the restore failing");
	CHECK(!l2_on(), "vqmmc enabled after a failed 2.8 V restore (0x4a=%#04x)", pmic[0x4a]);
	reached = card.reached;
	ret = send_cmd(MMC_GO_IDLE_STATE);
	CHECK(ret != 0 && card.reached == reached, "card I/O after a failed 2.8 V restore (ret %d)", ret);
	}
	/* the next power up with a working transport recovers */
	n_upd_fail = 0;
	mmc_power_cycle(&mmc, mmc.ocr_avail);
	end_step("power cycle after the fault");
	CHECK(pmic[0x4a] == 0xe8 && send_cmd(MMC_GO_IDLE_STATE) == 0, "recovery: 0x4a=%#04x", pmic[0x4a]);

	/* 1.8 V without CMD11 while the card is up */
	scenario("S1-no-1v8-without-cmd11");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
	card.present = true;
	mmc_power_up(&mmc, mmc.ocr_avail);
	ret = mmc_set_signal_voltage(&mmc, MMC_SIGNAL_VOLTAGE_180);
	end_step("1.8 V request without CMD11");
	CHECK(ret != 0 && pmic[0x4a] == 0xe8, "1.8 V without CMD11: ret %d 0x4a=%#04x", ret, pmic[0x4a]);

	}
	/* P6: vmmc refused -> vqmmc stays off */
	scenario("P6-vmmc-refused");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
	card.present = true;
	upd_fail[n_upd_fail++] = (struct upd_fault){ 0x68, 0xc0, 0xc0 };
	mmc_power_up(&mmc, mmc.ocr_avail);
	end_step("power up with vmmc refused");
	CHECK(!l2_on() && !l31_on(), "vmmc refused: 0x68=%#04x 0x4a=%#04x", pmic[0x68], pmic[0x4a]);
	/* the host's own guard (P6), not only the provider's (s3), keeps vqmmc off */
	CHECK(log_vqmmc_refused == 0, "dw_mmc asked for vqmmc with vmmc off (provider refused %d)",
	      log_vqmmc_refused);

	}
	/* Sol S4: a failed self-test blocks the rails for the boot */
	scenario("S4-selftest-fail-blocks");
	upd_fail[n_upd_fail++] = (struct upd_fault){ 0x68, 0x00, 0xc0 };	/* exact "off" not confirmed */
	boot(1, true, 0x28, 0x28);
	CHECK(log_st_fail >= 1, "self-test did not FAIL under the fault");
	CHECK(registrations == 0 && !host_up, "rails registered after a self-test FAIL (%d)", registrations);
	CHECK(log_blocked == 1, "no 'rails not registered this boot' line");

	scenario("S4-selftest-unavailable-blocks");
	read_fail_reg = 0x4a;
	boot(1, true, 0x28, 0x28);
	CHECK(log_st_fail >= 1 && registrations == 0 && !host_up && pmic_writes == 0,
	      "unreadable L2CTRL1: fail %d registrations %d writes %lu", log_st_fail, registrations, pmic_writes);

	/* daily: G-SD closed keeps int14 r6 (no rails, no host, no write) */
	scenario("I5-gate-closed");
	boot(0, false, 0xe8, 0xe8);
	CHECK(registrations == 0 && !host_up && pmic_writes == 0 && log_closed == 1,
	      "closed: registrations %d writes %lu closed-line %d", registrations, pmic_writes, log_closed);
	scenario("I5-gate-closed-selftest");
	boot(0, true, 0x28, 0x28);
	CHECK(log_st_pass == 1 && registrations == 0 && pmic_writes == 0,
	      "closed self-test: pass %d registrations %d writes %lu", log_st_pass, registrations, pmic_writes);

	/* regulator ops under faults */
	scenario("K-ops-faults");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
	CHECK(regulator_set_voltage(&c_vqmmc, 3300000, 3300000) < 0 && pmic_writes == 0,
	      "3.3 V on vqmmc accepted");
	CHECK(regulator_set_voltage(&c_vqmmc, 2700000, 2700000) < 0 && pmic_writes == 0,
	      "2.7 V on vqmmc accepted");
	read_fail_reg = 0x68;
	CHECK(regulator_enable(&c_vmmc) < 0 && rdevs[0]->use_count == 0, "enable with a failed read");
	read_fail_reg = -1;
	CHECK(regulator_enable(&c_vmmc) == 0 && pmic[0x68] == 0xe8, "vmmc enable");
	upd_fail[n_upd_fail++] = (struct upd_fault){ 0x68, 0x00, 0xc0 };
	CHECK(regulator_disable(&c_vmmc) == -ECANCELED && rdevs[0]->use_count == 1 && pmic[0x68] == 0xe8,
	      "failed disable: -ECANCELED, reference kept");
	n_upd_fail = 0;
	CHECK(regulator_disable(&c_vmmc) == 0 && pmic[0x68] == 0x28, "disable retried");
	pmic[0x4a] = 0x3c;		/* a state 4.9 never set */
	pmic_writes = 0;
	CHECK(regulator_enable(&c_vqmmc) < 0 && regulator_get_voltage(&c_vqmmc) < 0 && pmic_writes == 0,
	      "unknown LDO2 state used");

	}
	/* int15 s2 (Sol R2): rails found on + self-test FAIL, gate open: both off */
	scenario("S6-found-on-fail-cleared");
	upd_fail[n_upd_fail++] = (struct upd_fault){ 0x4a, 0x28, 0x3f };	/* exact vsel fails */
	boot(1, true, 0xe8, 0xe8);
	CHECK(log_st_fail >= 1 && registrations == 0 && !host_up, "FAIL blocks: fail %d registrations %d",
	      log_st_fail, registrations);
	CHECK(pmic[0x68] == 0x28 && pmic[0x4a] == 0x28 && log_off_ok == 1,
	      "found-on rails not switched off: 0x68=%#04x 0x4a=%#04x (confirmed line %d)",
	      pmic[0x68], pmic[0x4a], log_off_ok);
	CHECK(off_at(0x4a) >= 0 && off_at(0x68) > off_at(0x4a), "order: vqmmc off at %d, vmmc off at %d",
	      off_at(0x4a), off_at(0x68));
	end_step("found-on cleanup");

	scenario("S6-off-retried");
	upd_fail[n_upd_fail++] = (struct upd_fault){ 0x4a, 0x28, 0x3f };
	upd_fail[n_upd_fail++] = (struct upd_fault){ 0x68, 0x00, 0xc0, 2 };	/* vmmc off fails twice */
	boot(1, true, 0xe8, 0xe8);
	CHECK(pmic[0x68] == 0x28 && pmic[0x4a] == 0x28 && attempts[0x68][1] == 3 && log_off_ok == 1,
	      "vmmc off not retried: 0x68=%#04x attempts %d", pmic[0x68], attempts[0x68][1]);
	CHECK(registrations == 0, "registered after FAIL");

	scenario("S6-off-fails-bounded");
	upd_fail[n_upd_fail++] = (struct upd_fault){ 0x4a, 0x28, 0x3f };
	upd_fail[n_upd_fail++] = (struct upd_fault){ 0x4a, 0x00, 0xc0 };	/* vqmmc off never works */
	boot(1, true, 0xe8, 0xe8);
	CHECK(attempts[0x4a][1] == 3 && attempts[0x68][1] == 0 && pmic[0x68] == 0xe8 && log_off_bad == 1,
	      "bounded off: vqmmc tries %d, vmmc tries %d (want 3/0), 0x68=%#04x", attempts[0x4a][1],
	      attempts[0x68][1], pmic[0x68]);
	CHECK(registrations == 0, "registered after FAIL");
	end_step("failed vqmmc off");

	scenario("S6-gate-closed-no-write");
	boot(0, true, 0xe8, 0xe8);
	CHECK(pmic_writes == 0 && pmic[0x68] == 0xe8 && pmic[0x4a] == 0xe8 && registrations == 0,
	      "closed + self-test: writes %lu", pmic_writes);
	read_fail_reg = 0x4a;	/* closed + a FAIL: still nothing written */
	boot(0, true, 0xe8, 0xe8);
	CHECK(log_st_fail >= 1 && pmic_writes == 0 && registrations == 0,
	      "closed + FAIL: fail %d writes %lu", log_st_fail, pmic_writes);

	/* gate open + PASS, rails found on: no card -> the core's cleanup, I/O rail first */
	scenario("L-late-cleanup-no-card");
	boot(1, true, 0xe8, 0xe8);
	if (need_host()) {
		mmc_power_off(&mmc);	/* mmc_rescan() with the slot empty */
		CHECK(pmic_writes == 3, "no-card rescan wrote: %lu (self-test 3)", pmic_writes);
		late_cleanup();
		CHECK(pmic[0x68] == 0x28 && pmic[0x4a] == 0x28, "late cleanup: 0x68=%#04x 0x4a=%#04x",
		      pmic[0x68], pmic[0x4a]);
		CHECK(off_at(0x4a) >= 0 && off_at(0x68) > off_at(0x4a),
		      "late cleanup order: vqmmc off at %d, vmmc off at %d", off_at(0x4a), off_at(0x68));
	}
	scenario("L-late-cleanup-card");
	boot(1, false, 0xe8, 0xe8);
	if (need_host()) {
		card.present = true;
		mmc_power_up(&mmc, mmc.ocr_avail);
		late_cleanup();
		CHECK(pmic[0x68] == 0xe8 && pmic[0x4a] == 0xe8, "cleanup touched a card in use");
	}

	/* int15 s3 (Sol R3 S10): the dependency in every disable path */
	scenario("S10-cleanup-vqmmc-off-fails");
	boot(1, true, 0xe8, 0xe8);
	if (need_host()) {
		upd_fail[n_upd_fail++] = (struct upd_fault){ 0x4a, 0x00, 0xc0 };
		late_cleanup();
		end_step("late cleanup, vqmmc off failing");
		CHECK(pmic[0x4a] == 0xe8 && pmic[0x68] == 0xe8 && log_vmmc_refused >= 1,
		      "vqmmc off failed: 0x68=%#04x 0x4a=%#04x (want both on), refused %d",
		      pmic[0x68], pmic[0x4a], log_vmmc_refused);
		/* the same op through any other caller (regulator_force_disable()) */
		CHECK(rdevs[0]->desc->ops->disable(rdevs[0]) == -ECANCELED && pmic[0x68] == 0xe8,
		      "vmmc ops->disable with vqmmc on: not -ECANCELED or vmmc off");
	}

	scenario("S10-cleanup-vqmmc-unreadable");
	boot(1, true, 0xe8, 0xe8);
	if (need_host()) {
		read_fail_reg = 0x4a;
		late_cleanup();
		end_step("late cleanup, vqmmc unreadable");
		CHECK(pmic[0x68] == 0xe8, "vmmc switched off with vqmmc unreadable (0x68=%#04x)", pmic[0x68]);
	}

	scenario("S10-vqmmc-enable-needs-vmmc");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
		CHECK(regulator_enable(&c_vqmmc) < 0 && !l2_on(), "vqmmc enabled with vmmc off (0x4a=%#04x)",
		      pmic[0x4a]);
		end_step("vqmmc enable with vmmc off");
	}

	scenario("S10-power-off-order");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
		insert_uhs();
		mmc_power_off(&mmc);
		end_step("power off");
		CHECK(off_at(0x4a) >= 0 && off_at(0x68) > off_at(0x4a) && log_vmmc_refused == 0,
		      "power off order: vqmmc off at %d, vmmc off at %d, refusals %d", off_at(0x4a),
		      off_at(0x68), log_vmmc_refused);
		CHECK(pmic[0x68] == 0x28 && !l2_on() && !mmc.regulator_enabled && !host.vqmmc_enabled,
		      "power off: 0x68=%#04x 0x4a=%#04x", pmic[0x68], pmic[0x4a]);
	}

	scenario("S10-power-off-vqmmc-refused");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
		insert_uhs();
		upd_fail[n_upd_fail++] = (struct upd_fault){ 0x4a, 0x00, 0xc0, 1 };	/* once */
		mmc_power_off(&mmc);	/* card removal / suspend / shutdown / remove */
		end_step("power off, vqmmc off refused");
		CHECK(l2_on() && pmic[0x68] == 0xe8 && mmc.regulator_enabled && host.vqmmc_enabled &&
		      rdevs[0]->use_count == 1 && rdevs[1]->use_count == 1,
		      "refused vqmmc off: 0x68=%#04x 0x4a=%#04x refs %d/%d", pmic[0x68], pmic[0x4a],
		      rdevs[0]->use_count, rdevs[1]->use_count);
		mmc_power_up(&mmc, mmc.ocr_avail);
		end_step("power up after a refused power off");
		mmc_power_off(&mmc);	/* the next power off retries both */
		end_step("retried power off");
		CHECK(pmic[0x68] == 0x28 && !l2_on() && rdevs[0]->use_count == 0 && rdevs[1]->use_count == 0,
		      "retried power off: 0x68=%#04x 0x4a=%#04x", pmic[0x68], pmic[0x4a]);
	}

	scenario("S10-power-cycle-vqmmc-refused");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
		insert_uhs();
		upd_fail[n_upd_fail++] = (struct upd_fault){ 0x4a, 0x00, 0xc0 };
		mmc_power_cycle(&mmc, mmc.ocr_avail);	/* error recovery / CMD11 failure */
		end_step("power cycle, vqmmc off refused");
		CHECK(pmic[0x68] == 0xe8, "vmmc off during a power cycle with vqmmc on");
	}

	/* the owner's closed-gate leftover warning (log only) */
	scenario("S10-closed-found-on");
	boot(0, false, 0xe8, 0xe8);
	CHECK(log_found_on == 1 && pmic_writes == 0 && registrations == 0 && !host_up,
	      "closed, rails on: warning %d writes %lu registrations %d", log_found_on, pmic_writes,
	      registrations);
	boot(0, false, 0x28, 0xe8);
	CHECK(log_found_on == 1 && pmic_writes == 0 && registrations == 0,
	      "closed, vqmmc on: warning %d writes %lu", log_found_on, pmic_writes);
	boot(0, false, 0x28, 0x28);
	CHECK(log_found_on == 0 && pmic_writes == 0, "closed, rails off: warning %d", log_found_on);
	boot(1, false, 0xe8, 0xe8);
	CHECK(log_found_on == 0, "gate open: closed-gate warning printed");

	/* int15 s4 (Sol R4 S11): the real dw_mci_setup_bus()/mci_send_cmd() */
	scenario("S11-clock-stop-timeout");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
		insert_uhs();
		card.present = false;		/* removal; the clock stop times out */
		cmd_timeout = -1;
		mmc_power_off(&mmc);
		end_step("power off, clock stop timing out");
		CHECK(l2_on() && l31_on() && log_clk_kept == 1, "clock not stopped: 0x68=%#04x 0x4a=%#04x kept %d",
		      pmic[0x68], pmic[0x4a], log_clk_kept);
		CHECK(host.vqmmc_enabled && host.vqmmc_off_failed && mmc.regulator_enabled &&
		      rdevs[0]->use_count == 1 && rdevs[1]->use_count == 1,
		      "references after a kept power: vq %d/%d vmmc %d uses %d/%d", host.vqmmc_enabled,
		      host.vqmmc_off_failed, mmc.regulator_enabled, rdevs[0]->use_count, rdevs[1]->use_count);
		cmd_timeout = 0;
		card.present = true;
		mmc_power_up(&mmc, mmc.ocr_avail);
		end_step("power up after a kept power");
		mmc_power_off(&mmc);		/* the next power off */
		end_step("next power off");
		CHECK(!l2_on() && !l31_on() && rdevs[0]->use_count == 0 && rdevs[1]->use_count == 0,
		      "next power off: 0x68=%#04x 0x4a=%#04x", pmic[0x68], pmic[0x4a]);
	}

	scenario("S11-clock-stop-busy");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
		insert_uhs();
		dat0_stuck = true;		/* busy wait and update-clock command time out */
		mmc_power_off(&mmc);
		end_step("power off, DAT0 busy");
		CHECK(l2_on() && l31_on(), "DAT0 busy: 0x68=%#04x 0x4a=%#04x", pmic[0x68], pmic[0x4a]);
		dat0_stuck = false;
		mmc_power_up(&mmc, mmc.ocr_avail);
		mmc_power_off(&mmc);
		end_step("power off, DAT0 released");
		CHECK(!l2_on() && !l31_on(), "DAT0 released: 0x68=%#04x 0x4a=%#04x", pmic[0x68], pmic[0x4a]);
	}

	scenario("S11-clock-stop-retry");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
		insert_uhs();
		cmd_timeout = 1;		/* the first clock stop times out once */
		mmc_power_off(&mmc);
		end_step("power off, one clock-stop timeout");
		CHECK(!l2_on() && !l31_on() && log_clk_kept == 0 && !ciu_clk_on,
		      "reset + retry: 0x68=%#04x 0x4a=%#04x kept %d", pmic[0x68], pmic[0x4a], log_clk_kept);
	}

	/* ---- int15 s5 (Sol R5 S14/S15): the pending power off ---- */
	scenario("S14-cmd0-after-recovery");	/* Sol's reproduction */
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
		insert_uhs();
		dat0_stuck = true;
		mmc_power_off(&mmc);
		end_step("power off, DAT0 busy");
		dat0_stuck = false;
		mmc_power_up(&mmc, mmc.ocr_avail);	/* the core's next power up */
		end_step("power up while the power off is pending");
		ret = send_cmd(MMC_GO_IDLE_STATE);
		CHECK(ret == -ENOMEDIUM, "CMD0 while the power off is pending: %d (want -ENOMEDIUM)", ret);
		end_step("CMD0 while pending");
	}

	scenario("S15-second-power-off");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
		insert_uhs();
		dat0_stuck = true;
		mmc_power_off(&mmc);
		dat0_stuck = false;
		mmc_power_off(&mmc);		/* the core's power_mode shortcut */
		run_work();
		end_step("pending power off retried");
		CHECK(!l2_on() && !l31_on() && !latched(), "second power off: 0x68=%#04x 0x4a=%#04x latched %d",
		      pmic[0x68], pmic[0x4a], latched());
	}

	scenario("S15-fresh-init");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
		insert_uhs();
		dat0_stuck = true;
		mmc_power_off(&mmc);
		dat0_stuck = false;
		run_work();
		CHECK(!l2_on() && !l31_on() && !card.v18 && detect_changes == 1,
		      "recovery: 0x68=%#04x 0x4a=%#04x card v18 %d rescans %d", pmic[0x68], pmic[0x4a],
		      card.v18, detect_changes);
		/* the rescan: a new insertion */
		mmc_power_off(&mmc);
		mmc_power_up(&mmc, mmc.ocr_avail);
		end_step("fresh power up");
		ret = send_cmd(MMC_GO_IDLE_STATE);
		CHECK(ret == 0 && pmic[0x4a] == 0xe8 && pmic[0x68] == 0xe8,
		      "fresh init: CMD0 %d 0x68=%#04x 0x4a=%#04x", ret, pmic[0x68], pmic[0x4a]);
	}

	scenario("S15-suspend-latched");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
		insert_uhs();
		dat0_stuck = true;
		mmc_power_off(&mmc);		/* the card's suspend */
		ret = host_system_suspend();
		end_step("system suspend with a pending power off");
		CHECK(ret == -EBUSY && l2_on() && l31_on() && log_susp_refused == 1,
		      "suspend with a pending power off: %d (want -EBUSY, refused line %d)", ret,
		      log_susp_refused);
		model_time_us += 31000000;	/* past the bound */
		ret = host_system_suspend();
		end_step("system suspend past the bound");
		CHECK(ret == 0 && !l2_on() && !l31_on() && !latched() && log_forced == 1 &&
		      off_at(0x4a) >= 0 && off_at(0x68) > off_at(0x4a),
		      "bounded suspend: %d 0x68=%#04x 0x4a=%#04x forced %d order %d/%d", ret, pmic[0x68],
		      pmic[0x4a], log_forced, off_at(0x4a), off_at(0x68));
	}

	scenario("S15-shutdown-suspended-latched");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
		insert_uhs();
		dat0_stuck = true;
		mmc_power_off(&mmc);		/* suspended card: the core skips it */
		host_shutdown();
		end_step("shutdown with a pending power off");
		CHECK(!l2_on() && !l31_on() && off_at(0x4a) >= 0 && off_at(0x68) > off_at(0x4a),
		      "shutdown: 0x68=%#04x 0x4a=%#04x order %d/%d", pmic[0x68], pmic[0x4a],
		      off_at(0x4a), off_at(0x68));
		CHECK(!run_work(), "work still scheduled after shutdown");
	}

	scenario("S15-runtime-suspend-latched");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
		insert_uhs();
		dat0_stuck = true;
		mmc_power_off(&mmc);
		ret = host_runtime_suspend();
		CHECK(ret == -EBUSY && !clocks_gated, "runtime suspend with a pending power off: %d gated %d",
		      ret, clocks_gated);
	}

	scenario("S15-cd-removal-latched");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
		insert_uhs();
		dat0_stuck = true;
		mmc_power_off(&mmc);
		card.present = false;		/* removal: the core's CMD13, then power off */
		ret = send_cmd(MMC_SEND_STATUS);
		CHECK(ret == -ENOMEDIUM, "CMD13 after removal while pending: %d", ret);
		mmc_power_off(&mmc);
		CHECK(latched() && l2_on() && l31_on(), "removal cleared the pending power off");
		dat0_stuck = false;
		run_work();
		end_step("pending power off after removal");
		CHECK(!l2_on() && !l31_on() && !latched(), "after removal: 0x68=%#04x 0x4a=%#04x",
		      pmic[0x68], pmic[0x4a]);
	}

	scenario("S15-backoff-bound");
	boot(1, false, 0x28, 0x28);
	if (need_host()) {
		int i, n = 0;
		unsigned long last = 0;

		insert_uhs();
		dat0_stuck = true;		/* never clears */
		mmc_power_off(&mmc);
		for (i = 0; i < 30; i++) {
#ifdef MODEL_HAS_PWROFF
			last = host.pwroff_work.delay;
#endif
			n += run_work();
		}
		end_step("30 retries");
		CHECK(n == 30 && last == 5000 && latched() && l2_on() && l31_on(),
		      "backoff: %d runs, last delay %lu ms (want 30, 5000), latched %d", n, last, latched());
		CHECK(log_retry_failed == 5, "retry failure lines %d over 30 retries (want 5: 1,2,4,8,16)",
		      log_retry_failed);
	}

	/* Sol R4 S13: strictly once per boot, also over a repeated probe */
	scenario("S13-warning-once");
	boot(0, false, 0xe8, 0xe8);
	CHECK(sd_driver.probe(&pdev) == 0, "second probe");
	CHECK(log_found_on == 1 && pmic_writes == 0, "closed-gate warning %d times over two probes",
	      log_found_on);

	printf("%s sd-power-model: %lu checks, %lu failures%s%s\n", fails ? "FAIL" : "PASS",
	       checks, fails, fails ? ", failed:" : "", failed_list);
	return fails ? 1 : 0;
}
