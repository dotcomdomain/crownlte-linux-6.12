// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte sleep-1 (Documentation/crownlte/sleep-1.md 20, 20.6): the real
 * GPIO pad save/restore of drivers/pinctrl/samsung/pinctrl-samsung.c
 * (between its crownlte-sys-sleep markers) and its suspend_late /
 * resume_early PM ops (crownlte-pm-ops markers), extracted by
 * e9810-pad-restore-test.sh, run against mock MMIO and clocks with the
 * Exynos9810 FSYS0/FSYS1/PERIC0/PERIC1 bank tables taken from
 * pinctrl-exynos-arm64.c.
 *
 * uart-a fix2 (Sol R1): a controller whose clock does not come up is
 * retried and then left out alone (the others are still saved and
 * restored); a register that does not read back is rewritten, bounded; an
 * incomplete snapshot (a controller not bound, a clock) is visible per
 * controller; only a complete restore marks the controllers fresh, so
 * that their resume_early leaves the pad registers alone (s2idle, the
 * other controllers and an incomplete restore unchanged); the one-pin read
 * answers only after a restore in this cycle. Every register access is
 * checked to happen with that controller's clock on.
 * fix4 (Sol R3, 20.8): an output's DAT that did not read back while the
 * pads were latched is retried after the release (those bits alone);
 * resume_early writes no pad register of a fresh controller, mismatch or
 * not, and logs what is still different.
 */
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "pure.h"

typedef uint32_t u32;
typedef uint8_t u8;

#define __iomem
#define __maybe_unused __attribute__((unused))
#define BIT(n) (1U << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define EXPORT_SYMBOL_GPL(x) extern int e9810_test_export_##x
#define DEFINE_MUTEX(m) int m
#define mutex_lock(m) ((void)(m))
#define mutex_unlock(m) ((void)(m))
#define pr_debug(...) ((void)0)

#include "pincfg.h"	/* enum pincfg_type of pinctrl-samsung.h */

struct samsung_pin_bank_type {
	u8 fld_width[PINCFG_TYPE_NUM];
	u8 reg_offset[PINCFG_TYPE_NUM];
};

#include "banktype.h"	/* exynos850_bank_type_off of pinctrl-exynos-arm64.c */
#include "banks.h"	/* exynos9810 pin banks 4-7 of pinctrl-exynos-arm64.c */

struct samsung_pin_bank {
	const struct samsung_pin_bank_type *type;
	void __iomem *pctl_base;
	u32 pctl_offset;
	u8 nr_pins;
	const char *name;
	u32 pm_save[PINCFG_TYPE_NUM + 1];
	u32 sys_sleep_save[PINCFG_TYPE_NUM + 1];
	u32 sys_sleep_dat_bad;
};

struct clk {
	unsigned int fail;	/* enables that fail before one works */
	unsigned int on, enables, failed;
};

struct samsung_pinctrl_drv_data;

struct samsung_retention_ctrl {
	void (*enable)(struct samsung_pinctrl_drv_data *d);
	void (*disable)(struct samsung_pinctrl_drv_data *d);
};

struct device {
	void *drvdata;
	const char *name;
};

struct samsung_pinctrl_drv_data {
	struct device *dev;
	struct clk *pclk;
	struct samsung_pin_bank *pin_banks;
	unsigned int nr_banks;
	struct samsung_retention_ctrl *retention_ctrl;
	void (*suspend)(struct samsung_pin_bank *bank);
	void (*resume)(struct samsung_pin_bank *bank);
	bool sys_sleep_fresh;
};

#define dev_get_drvdata(d) ((struct samsung_pinctrl_drv_data *)(d)->drvdata)

static unsigned int errs;
#define dev_err(dev, ...) ((void)(dev), errs++)
/* fix3: the resume_early line for outputs whose DAT did not read back */
static char warn[8][128];
static unsigned int warns;
#define dev_warn(dev, ...) ((void)(dev), assert(warns < 8), \
	snprintf(warn[warns++], sizeof(warn[0]), __VA_ARGS__))

/* ---- mock MMIO: four controllers, 0x100 bytes each -------------------- */

#define NCTRL E9810_NR_PADS
static u32 regs[NCTRL][0x40];
static struct clk clks[NCTRL];
static unsigned int writes[NCTRL];
/* a register whose bits in stuck_mask never take a write; drops: writes ignored */
static struct {
	u32 *reg;
	u32 stuck_mask;
	unsigned int drops;
	bool latched;		/* fix4: every write lost until released */
	unsigned int lost;
} quirk;
/* the offsets written to one register block, in order (the write order check) */
static unsigned int trace_ctrl = NCTRL, trace_base, trace[64], ntrace;

static unsigned int ctrl_of(const volatile void *a)
{
	unsigned int c;

	for (c = 0; c < NCTRL; c++)
		if ((const volatile char *)a >= (const volatile char *)regs[c] &&
		    (const volatile char *)a < (const volatile char *)regs[c] + sizeof(regs[c]))
			return c;
	assert(false);
	return 0;
}

static u32 readl(const volatile void *a)
{
	assert(clks[ctrl_of(a)].on);	/* never an access without the clock */
	return *(const volatile u32 *)a;
}

static void writel(u32 v, volatile void *a)
{
	unsigned int c = ctrl_of(a);
	u32 *r = (u32 *)a;

	assert(clks[c].on);
	writes[c]++;
	if (c == trace_ctrl && ntrace < ARRAY_SIZE(trace))
		trace[ntrace++] = (unsigned int)((char *)r - (char *)regs[c]) - trace_base;
	if (r == quirk.reg && quirk.latched) {
		quirk.lost++;
		return;
	}
	if (r == quirk.reg && quirk.drops) {
		quirk.drops--;
		return;
	}
	if (r == quirk.reg)
		v = (v & ~quirk.stuck_mask) | (*r & quirk.stuck_mask);
	*r = v;
}

static int clk_enable(struct clk *c)
{
	if (c->fail) {
		c->fail--;
		c->failed++;
		return -EIO;
	}
	c->on++;
	c->enables++;
	return 0;
}

static void clk_disable(struct clk *c)
{
	assert(c->on);
	c->on--;
}

#include "sys-sleep.h"	/* the crownlte-sys-sleep block */
#include "pm-ops.h"	/* samsung_pinctrl_suspend(), samsung_pinctrl_resume() */

/* ---- fixture ------------------------------------------------------------ */

static struct samsung_pin_bank banks[NCTRL][8];
static struct samsung_pinctrl_drv_data drv[NCTRL];
static struct device devs[NCTRL];
static unsigned int eint_resumes[NCTRL];

static void eint_resume(struct samsung_pin_bank *b)
{
	unsigned int c;

	for (c = 0; c < NCTRL; c++)
		if (b >= banks[c] && b < banks[c] + 8)
			eint_resumes[c]++;
}

static void eint_suspend(struct samsung_pin_bank *b)
{
	(void)b;
}

static const struct tbank *const tables[NCTRL] = { banks4, banks5, banks6, banks7 };
static const unsigned int ntables[NCTRL] = {
	ARRAY_SIZE(banks4), ARRAY_SIZE(banks5), ARRAY_SIZE(banks6), ARRAY_SIZE(banks7),
};

/* the controllers as probed; @bound: bit per slot that probed */
static void setup(unsigned int bound)
{
	unsigned int c, i;

	memset(regs, 0, sizeof(regs));
	memset(clks, 0, sizeof(clks));
	memset(writes, 0, sizeof(writes));
	memset(eint_resumes, 0, sizeof(eint_resumes));
	memset(&quirk, 0, sizeof(quirk));
	warns = 0;
	memset(samsung_pinctrl_sys_sleep_ctrl, 0, sizeof(samsung_pinctrl_sys_sleep_ctrl));
	samsung_pinctrl_sys_sleep_valid = false;
	samsung_pinctrl_sys_sleep_ran = false;
	trace_ctrl = NCTRL;
	ntrace = 0;
	errs = 0;
	for (c = 0; c < NCTRL; c++) {
		drv[c] = (struct samsung_pinctrl_drv_data){
			.dev = &devs[c], .pclk = &clks[c], .pin_banks = banks[c],
			.nr_banks = ntables[c], .resume = eint_resume,
			.suspend = eint_suspend,
		};
		devs[c].drvdata = &drv[c];
		for (i = 0; i < ntables[c]; i++)
			banks[c][i] = (struct samsung_pin_bank){
				.type = &exynos850_bank_type_off,
				.pctl_base = regs[c], .pctl_offset = tables[c][i].offset,
				.nr_pins = tables[c][i].pins, .name = tables[c][i].name,
			};
		if (bound & BIT(c))
			samsung_pinctrl_sys_sleep_add(&drv[c], 1 + c);
	}
	assert(!errs);
}

/* a running configuration: every register of every bank set */
static void configure(void)
{
	unsigned int c, i;

	for (c = 0; c < NCTRL; c++)
		for (i = 0; i < 0x40; i++)
			regs[c][i] = 0x11111111U * (c + 1) + i;
}

static u32 *reg_of(unsigned int c, unsigned int bank, enum pincfg_type t)
{
	return &regs[c][(tables[c][bank].offset + exynos850_bank_type_off.reg_offset[t]) / 4];
}

static unsigned int bank_index(unsigned int c, const char *name)
{
	unsigned int i;

	for (i = 0; i < ntables[c]; i++)
		if (!strcmp(tables[c][i].name, name))
			return i;
	assert(false);
	return 0;
}

static bool clocks_balanced(void)
{
	unsigned int c;

	for (c = 0; c < NCTRL; c++)
		if (clks[c].on)
			return false;
	return true;
}

/* the pad registers of every bank of @c equal @snap (DAT included) */
static bool ctrl_equal(unsigned int c, u32 (*snap)[0x40])
{
	unsigned int i;
	enum pincfg_type t;

	for (i = 0; i < ntables[c]; i++)
		for (t = 0; t < PINCFG_TYPE_NUM; t++)
			if (*reg_of(c, i, t) != snap[c][(tables[c][i].offset +
					exynos850_bank_type_off.reg_offset[t]) / 4])
				return false;
	return true;
}

static int sum(const struct e9810_pad_stat *s)
{
	unsigned int i;
	int n = 0;

	for (i = 0; i < NCTRL; i++)
		n += s->banks[i];
	return n;
}

static u32 snap[NCTRL][0x40];

/* save, then SYS_SLEEP: every pad register back at its reset value (0) */
static void save_and_sleep(struct e9810_pad_stat *s)
{
	assert(samsung_pinctrl_sys_sleep_save(s) == sum(s));
	memcpy(snap, regs, sizeof(regs));
	memset(regs, 0, sizeof(regs));
	assert(clocks_balanced());
}

int main(void)
{
	struct e9810_pad_stat s, r, l;
	unsigned int c, scenarios = 0;
	u32 con, dat, pud;

	/* the tables: 17 banks, as the sleep driver expects, all with CON_PDN */
	for (c = 0; c < NCTRL; c++)
		assert(ntables[c] == e9810_pad_banks(c));
	assert(exynos850_bank_type_off.fld_width[PINCFG_TYPE_CON_PDN]);

	/* probe: a slot taken twice or out of range is refused, logged */
	setup(0xf);
	samsung_pinctrl_sys_sleep_add(&drv[0], 1);
	samsung_pinctrl_sys_sleep_add(&drv[1], 0);
	samsung_pinctrl_sys_sleep_add(&drv[1], NCTRL + 1);
	assert(errs == 3 && samsung_pinctrl_sys_sleep_ctrl[0] == &drv[0]);
	scenarios++;

	/* complete snapshot: 17 banks, the split, every clock back off */
	setup(0xf);
	configure();
	assert(samsung_pinctrl_sys_sleep_save(&s) == 17);
	assert(e9810_pads_snapshot_ok(&s) && !s.retries && !s.clk_failed);
	assert(clocks_balanced() && !writes[0] && !writes[3]);
	scenarios++;

	/* fix2 item 2: one controller not bound (failed probe): incomplete */
	for (c = 0; c < NCTRL; c++) {
		setup(0xf & ~BIT(c));
		configure();
		assert(samsung_pinctrl_sys_sleep_save(&s) == 17 - (int)e9810_pad_banks(c));
		assert(!s.banks[c] && !e9810_pads_snapshot_ok(&s));
		scenarios++;
	}

	/*
	 * fix2 item 1: a clock that never comes up at the save: that
	 * controller alone left out (also the last one, also the first)
	 */
	for (c = 0; c < NCTRL; c++) {
		unsigned int o;

		setup(0xf);
		configure();
		clks[c].fail = 100;
		assert(samsung_pinctrl_sys_sleep_save(&s) == 17 - (int)e9810_pad_banks(c));
		assert(s.clk_failed == BIT(c) && !s.banks[c]);
		assert(clks[c].failed == E9810_PAD_TRIES && s.retries == E9810_PAD_TRIES - 1);
		for (o = 0; o < NCTRL; o++)
			assert(o == c || s.banks[o] == e9810_pad_banks(o));
		assert(!e9810_pads_snapshot_ok(&s) && clocks_balanced());
		scenarios++;
	}

	/* a clock that comes up on its last try: complete, retries counted */
	setup(0xf);
	configure();
	clks[1].fail = E9810_PAD_TRIES - 1;
	assert(samsung_pinctrl_sys_sleep_save(&s) == 17);
	assert(e9810_pads_snapshot_ok(&s) && s.retries == E9810_PAD_TRIES - 1);
	scenarios++;

	/* complete restore after SYS_SLEEP: every register back, DAT first, CON last */
	setup(0xf);
	configure();
	save_and_sleep(&s);
	trace_ctrl = 2;
	trace_base = tables[2][0].offset;
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17);
	assert(e9810_pads_restore_ok(&s, 17, &r) && !r.retries && !r.mismatch);
	for (c = 0; c < NCTRL; c++)
		assert(ctrl_equal(c, snap) && drv[c].sys_sleep_fresh);
	assert(ntrace >= 6 && trace[0] == 0x04 && trace[5] == 0x00);	/* gpp0: DAT ... CON */
	assert(samsung_pinctrl_sys_sleep_ran && clocks_balanced());
	/* used once */
	assert(samsung_pinctrl_sys_sleep_restore(&r) == -ENODATA && !sum(&r));
	scenarios++;

	/* no snapshot at all */
	setup(0xf);
	assert(samsung_pinctrl_sys_sleep_restore(&r) == -ENODATA);
	assert(!samsung_pinctrl_sys_sleep_ran && !drv[0].sys_sleep_fresh);
	scenarios++;

	/*
	 * fix2 item 1: a clock that never comes up at the restore: the other
	 * controllers are restored all the same (before and after it), that
	 * one is left alone; not complete, nobody fresh
	 */
	for (c = 0; c < NCTRL; c++) {
		unsigned int o;

		setup(0xf);
		configure();
		save_and_sleep(&s);
		clks[c].fail = 100;
		assert(samsung_pinctrl_sys_sleep_restore(&r) == 17 - (int)e9810_pad_banks(c));
		assert(r.clk_failed == BIT(c) && !r.banks[c] && !writes[c]);
		assert(r.retries == E9810_PAD_TRIES - 1);
		for (o = 0; o < NCTRL; o++) {
			assert(o == c || (ctrl_equal(o, snap) && r.banks[o] == e9810_pad_banks(o)));
			assert(!drv[o].sys_sleep_fresh);
		}
		assert(!e9810_pads_restore_ok(&s, 17 - (int)e9810_pad_banks(c), &r));
		assert(clocks_balanced());
		scenarios++;
	}

	/* a clock that comes up on a retry: complete */
	setup(0xf);
	configure();
	save_and_sleep(&s);
	clks[0].fail = 1;
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17);
	assert(e9810_pads_restore_ok(&s, 17, &r) && r.retries == 1);
	assert(ctrl_equal(0, snap) && drv[0].sys_sleep_fresh);
	scenarios++;

	/* a register write that is lost once (CON of gpg0): rewritten, complete */
	setup(0xf);
	configure();
	save_and_sleep(&s);
	quirk.reg = reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_FUNC);
	quirk.drops = 1;
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17);
	assert(!r.mismatch && r.retries == 1 && e9810_pads_restore_ok(&s, 17, &r));
	assert(ctrl_equal(2, snap) && drv[2].sys_sleep_fresh);
	scenarios++;

	/* lost E9810_PAD_TRIES times (PUD of gpf2): a mismatch, bounded, not complete */
	setup(0xf);
	configure();
	save_and_sleep(&s);
	quirk.reg = reg_of(1, bank_index(1, "gpf2"), PINCFG_TYPE_PUD);
	quirk.drops = 100;
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17);
	assert(r.mismatch == 1 && r.retries == E9810_PAD_TRIES - 1);
	assert(quirk.drops == 100 - E9810_PAD_TRIES);
	assert(!e9810_pads_restore_ok(&s, 17, &r));
	for (c = 0; c < NCTRL; c++) {
		assert(!drv[c].sys_sleep_fresh);
		assert(c == 1 || ctrl_equal(c, snap));
	}
	scenarios++;

	/* a stuck bit inside the pins' fields (CON_PDN of gpg3, pin 6): mismatch */
	setup(0xf);
	configure();
	{
		u32 *p = reg_of(3, bank_index(3, "gpg3"), PINCFG_TYPE_CON_PDN);

		*p = 0x2000;	/* pin 6's CON_PDN = 2 */
		save_and_sleep(&s);
		quirk.reg = p;
		quirk.stuck_mask = 0x2000;	/* reads 0 after the reset */
		assert(samsung_pinctrl_sys_sleep_restore(&r) == 17);
		assert(r.mismatch == 1 && !e9810_pads_restore_ok(&s, 17, &r));
	}
	scenarios++;

	/*
	 * bits beyond the pins' fields (PUD of the 7-pin gpg3: bits 28-31) and
	 * DAT (an input reads the pad) are not compared
	 */
	setup(0xf);
	configure();
	save_and_sleep(&s);
	quirk.reg = reg_of(3, bank_index(3, "gpg3"), PINCFG_TYPE_PUD);
	quirk.stuck_mask = 0xf0000000U;
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17);
	assert(!r.mismatch && !r.retries && e9810_pads_restore_ok(&s, 17, &r));
	/* fix3: DAT of input pins (CON 0) is not compared, not rewritten */
	setup(0xf);
	configure();
	*reg_of(0, 0, PINCFG_TYPE_FUNC) = 0;
	save_and_sleep(&s);
	quirk.reg = reg_of(0, 0, PINCFG_TYPE_DAT);
	quirk.stuck_mask = ~0U;
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17);
	assert(!r.mismatch && e9810_pads_restore_ok(&s, 17, &r));
	assert(!r.retries && !r.dat_mismatch && !banks[0][0].sys_sleep_dat_bad);
	scenarios += 2;

	/*
	 * fix3 (Sol R2-1): gpg0 with pin 5 a GPIO output (WL_REG_ON), pin 0
	 * a special function (2), pin 1 an EINT (0xf), the rest inputs
	 */
#define GPG0_CON 0x001000f2U
#define GPG0_DAT 0x3fU
	/* a lost DAT write: the output is rewritten, complete, no line */
	setup(0xf);
	configure();
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_FUNC) = GPG0_CON;
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT) = GPG0_DAT;
	save_and_sleep(&s);
	quirk.reg = reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT);
	quirk.drops = 1;
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17);
	assert(!r.mismatch && !r.dat_mismatch && r.retries == 1);
	assert(e9810_pads_restore_ok(&s, 17, &r) && ctrl_equal(2, snap));
	assert(!banks[2][bank_index(2, "gpg0")].sys_sleep_dat_bad);
	for (c = 0; c < NCTRL; c++)
		assert(drv[c].sys_sleep_fresh);
	assert(!samsung_pinctrl_resume(&devs[2]) && !warns);
	scenarios++;

	/* the same write lost E9810_PAD_DAT_REWRITES times: still restored */
	setup(0xf);
	configure();
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_FUNC) = GPG0_CON;
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT) = GPG0_DAT;
	save_and_sleep(&s);
	quirk.reg = reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT);
	quirk.drops = E9810_PAD_DAT_REWRITES;
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17);
	assert(!r.dat_mismatch && r.retries == E9810_PAD_DAT_REWRITES);
	assert(ctrl_equal(2, snap) && !quirk.drops);
	scenarios++;

	/* inputs, the special function and the EINT differ: not compared */
	setup(0xf);
	configure();
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_FUNC) = GPG0_CON;
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT) = GPG0_DAT;
	save_and_sleep(&s);
	quirk.reg = reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT);
	quirk.stuck_mask = ~0x20U;	/* every pin but the output reads 0 */
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17);
	assert(!r.retries && !r.dat_mismatch && !r.mismatch);
	assert(!banks[2][bank_index(2, "gpg0")].sys_sleep_dat_bad);
	scenarios++;

	/*
	 * fix4 (Sol R3-1, sleep-1.md 20.8): every DAT write lost while the
	 * pads are latched (the restore's write and all its rewrites), taken
	 * once the retention is released: the restore counts the bank and
	 * marks the pin, the retry after the release rewrites that pin's bit
	 * alone (the inputs', special function's and EINT's DAT stay as they
	 * read), compares again, clears the mark; resume_early writes no pad
	 * register and logs nothing
	 */
	setup(0xf);
	configure();
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_FUNC) = GPG0_CON;
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT) = GPG0_DAT;
	for (c = 0; c < NCTRL; c++)
		assert(!samsung_pinctrl_suspend(&devs[c]));	/* suspend_late */
	save_and_sleep(&s);
	quirk.reg = reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT);
	quirk.latched = true;
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17);
	assert(quirk.lost == 1 + E9810_PAD_DAT_REWRITES && !*quirk.reg);
	assert(!r.mismatch && r.dat_mismatch == 1 && r.retries == E9810_PAD_DAT_REWRITES);
	assert(e9810_pads_restore_ok(&s, 17, &r));
	assert(banks[2][bank_index(2, "gpg0")].sys_sleep_dat_bad == 0x20);
	for (c = 0; c < NCTRL; c++)
		assert(drv[c].sys_sleep_fresh);
	quirk.latched = false;	/* the CAL exit releases the retention */
	{
		unsigned int w[NCTRL], en[NCTRL];

		for (c = 0; c < NCTRL; c++)
			w[c] = writes[c], en[c] = clks[c].enables;
		assert(samsung_pinctrl_sys_sleep_dat_retry(&l) == 0);
		assert(!l.dat_mismatch && l.retries == 1 && !l.clk_failed);
		assert(l.banks[2] == 1 && !l.banks[0] && !l.banks[1] && !l.banks[3]);
		assert(*quirk.reg == 0x20);	/* the output's bit alone */
		for (c = 0; c < NCTRL; c++) {
			assert(writes[c] == w[c] + (c == 2));
			assert(clks[c].enables == en[c] + (c == 2));
		}
	}
	assert(!banks[2][bank_index(2, "gpg0")].sys_sleep_dat_bad);
	assert(clocks_balanced());
	memcpy(snap, regs, sizeof(regs));
	for (c = 0; c < NCTRL; c++) {
		unsigned int w = writes[c];

		assert(!samsung_pinctrl_resume(&devs[c]));
		assert(writes[c] == w && ctrl_equal(c, snap));
		assert(!drv[c].sys_sleep_fresh && eint_resumes[c] == ntables[c]);
	}
	assert(!warns && clocks_balanced());
	scenarios++;

	/*
	 * a persistent output mismatch (the board holds WL_REG_ON low, or a
	 * write lost even after the release): bounded rewrites before and
	 * after the release, counted, not a fault (restore complete, everyone
	 * fresh, no restart); resume_early writes no pad register of any of the
	 * four controllers (resume_noirq's later changes to gpg0 and gpg1
	 * stay), logs bank and pins once; the mark is consumed
	 */
	setup(0xf);
	configure();
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_FUNC) = GPG0_CON;
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT) = GPG0_DAT;
	for (c = 0; c < NCTRL; c++)
		assert(!samsung_pinctrl_suspend(&devs[c]));	/* suspend_late */
	save_and_sleep(&s);
	quirk.reg = reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT);
	quirk.stuck_mask = 0x20U;	/* reads 0 */
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17);
	assert(!r.mismatch && r.dat_mismatch == 1);
	assert(r.retries == E9810_PAD_DAT_REWRITES);
	assert(e9810_pads_restore_ok(&s, 17, &r));
	assert(banks[2][bank_index(2, "gpg0")].sys_sleep_dat_bad == 0x20);
	for (c = 0; c < NCTRL; c++)
		assert(drv[c].sys_sleep_fresh);
	{
		unsigned int w = writes[2];

		assert(samsung_pinctrl_sys_sleep_dat_retry(&l) == 1);
		assert(l.dat_mismatch == 1 && l.banks[2] == 1 && !l.clk_failed);
		assert(l.retries == E9810_PAD_DAT_REWRITES);
		assert(writes[2] == w + E9810_PAD_DAT_REWRITES);
	}
	assert(banks[2][bank_index(2, "gpg0")].sys_sleep_dat_bad == 0x20);
	/* resume_noirq drives gpg1's DAT and gpg0's PUD after the restore */
	*reg_of(2, bank_index(2, "gpg1"), PINCFG_TYPE_DAT) ^= 0x1;
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_PUD) ^= 0x3;
	memcpy(snap, regs, sizeof(regs));
	for (c = 0; c < NCTRL; c++) {
		unsigned int w = writes[c];

		assert(!samsung_pinctrl_resume(&devs[c]));
		assert(!drv[c].sys_sleep_fresh && eint_resumes[c] == ntables[c]);
		assert(writes[c] == w && ctrl_equal(c, snap));
	}
	assert(warns == 1);
	assert(!strcmp(warn[0], "gpg0: output DAT still not read back after the pad retention release, pins 0x20\n"));
	assert(!banks[2][bank_index(2, "gpg0")].sys_sleep_dat_bad);
	assert(!samsung_pinctrl_resume(&devs[2]) && warns == 1);	/* consumed */
	assert(clocks_balanced());
	scenarios++;

	/*
	 * fix4 (Sol R3-2): a DAT mismatch in gpf2 (pin 0 an output the board
	 * holds, or one whose write takes only after the release) and RC0's
	 * failed power-on asserting PERST# (gpf2-2) in resume_noirq: PERST#
	 * stays asserted through resume_early, which no longer replays the
	 * older suspend_late snapshot (PERST# deasserted there)
	 */
	for (c = 0; c < 2; c++) {
		u32 *gpf2_dat = reg_of(1, bank_index(1, "gpf2"), PINCFG_TYPE_DAT);
		unsigned int o, w[NCTRL];

		setup(0xf);
		configure();
		*reg_of(1, bank_index(1, "gpf2"), PINCFG_TYPE_FUNC) = 0x00000101;	/* pins 0, 2 out */
		*gpf2_dat = 0x5;
		for (o = 0; o < NCTRL; o++)
			assert(!samsung_pinctrl_suspend(&devs[o]));
		assert(banks[1][bank_index(1, "gpf2")].pm_save[PINCFG_TYPE_DAT] == 0x5);
		save_and_sleep(&s);
		quirk.reg = gpf2_dat;
		if (c)
			quirk.stuck_mask = 0x1;	/* pin 0 reads 0 for good */
		else
			quirk.latched = true;
		assert(samsung_pinctrl_sys_sleep_restore(&r) == 17 && r.dat_mismatch == 1);
		assert(e9810_pads_restore_ok(&s, 17, &r));
		quirk.latched = false;
		assert(samsung_pinctrl_sys_sleep_dat_retry(&l) == (int)c);
		assert(*gpf2_dat == (c ? 0x4U : 0x5U));
		/* RC0's resume_noirq: link training fails, rollback asserts PERST# */
		*gpf2_dat &= ~0x4U;
		memcpy(snap, regs, sizeof(regs));
		for (o = 0; o < NCTRL; o++) {
			w[o] = writes[o];
			assert(!samsung_pinctrl_resume(&devs[o]));
			assert(writes[o] == w[o] && ctrl_equal(o, snap));
		}
		assert(!(*gpf2_dat & 0x4));	/* PERST# still asserted */
		assert(warns == c);
		assert(!c || !strcmp(warn[0], "gpf2: output DAT still not read back after the pad retention release, pins 0x1\n"));
		assert(clocks_balanced());
		scenarios++;
	}

	/*
	 * the retry's clock never comes up: nothing written, the mark kept
	 * and counted with the slot; resume_early logs it and writes nothing
	 */
	setup(0xf);
	configure();
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_FUNC) = GPG0_CON;
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT) = GPG0_DAT;
	save_and_sleep(&s);
	quirk.reg = reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT);
	quirk.latched = true;
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17 && r.dat_mismatch == 1);
	quirk.latched = false;
	clks[2].fail = 100;
	{
		unsigned int w = writes[2];

		assert(samsung_pinctrl_sys_sleep_dat_retry(&l) == 1);
		assert(l.clk_failed == BIT(2) && l.dat_mismatch == 1 && !l.banks[2]);
		assert(l.retries == E9810_PAD_TRIES - 1 && writes[2] == w);
	}
	clks[2].fail = 0;
	assert(banks[2][bank_index(2, "gpg0")].sys_sleep_dat_bad == 0x20);
	memcpy(snap, regs, sizeof(regs));
	assert(!samsung_pinctrl_resume(&devs[2]) && ctrl_equal(2, snap));
	assert(warns == 1 && !strcmp(warn[0], "gpg0: output DAT still not read back after the pad retention release, pins 0x20\n"));
	assert(clocks_balanced());
	scenarios++;

	/*
	 * r19 round (Sol R4 LOW): resume_early's own pclk fails too: the
	 * line still comes (it needs no clock), the mark is consumed, no
	 * register written, the error returned
	 */
	setup(0xf);
	configure();
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_FUNC) = GPG0_CON;
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT) = GPG0_DAT;
	save_and_sleep(&s);
	quirk.reg = reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT);
	quirk.latched = true;
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17 && r.dat_mismatch == 1);
	quirk.latched = false;
	clks[2].fail = 100;
	assert(samsung_pinctrl_sys_sleep_dat_retry(&l) == 1 && l.clk_failed == BIT(2));
	assert(banks[2][bank_index(2, "gpg0")].sys_sleep_dat_bad == 0x20);
	{
		unsigned int w = writes[2];

		memcpy(snap, regs, sizeof(regs));
		assert(samsung_pinctrl_resume(&devs[2]) == -EIO);
		assert(writes[2] == w && ctrl_equal(2, snap));
	}
	clks[2].fail = 0;
	assert(warns == 1 && !strcmp(warn[0], "gpg0: output DAT still not read back after the pad retention release, pins 0x20\n"));
	assert(!banks[2][bank_index(2, "gpg0")].sys_sleep_dat_bad);
	assert(!samsung_pinctrl_resume(&devs[2]) && warns == 1);	/* consumed */
	assert(clocks_balanced());
	scenarios++;

	/* two marked banks in two controllers: both retried, one clock each */
	setup(0xf);
	configure();
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_FUNC) = GPG0_CON;
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT) = GPG0_DAT;
	*reg_of(3, bank_index(3, "gpg3"), PINCFG_TYPE_FUNC) = 0x01000000;	/* pin 6 out */
	*reg_of(3, bank_index(3, "gpg3"), PINCFG_TYPE_DAT) = 0x40;
	save_and_sleep(&s);
	quirk.reg = reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT);
	quirk.latched = true;
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17 && r.dat_mismatch == 1);
	*reg_of(3, bank_index(3, "gpg3"), PINCFG_TYPE_DAT) = 0;	/* lost too */
	banks[3][bank_index(3, "gpg3")].sys_sleep_dat_bad = BIT(6);
	quirk.latched = false;
	assert(samsung_pinctrl_sys_sleep_dat_retry(&l) == 0);
	assert(l.banks[2] == 1 && l.banks[3] == 1 && l.retries == 2);
	assert(*reg_of(3, bank_index(3, "gpg3"), PINCFG_TYPE_DAT) == 0x40);
	assert(clks[2].enables == 3 && clks[3].enables == 3 && clks[0].enables == 2);
	assert(clocks_balanced());
	scenarios++;

	/* a mark never survives into the next cycle (suspend_late, save) */
	setup(0xf);
	configure();
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_FUNC) = GPG0_CON;
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT) = GPG0_DAT;
	save_and_sleep(&s);
	quirk.reg = reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT);
	quirk.stuck_mask = 0x20U;
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17 && r.dat_mismatch == 1);
	assert(!samsung_pinctrl_suspend(&devs[2]));
	assert(!banks[2][bank_index(2, "gpg0")].sys_sleep_dat_bad);
	assert(samsung_pinctrl_sys_sleep_restore(&r) == -ENODATA);
	banks[2][bank_index(2, "gpg0")].sys_sleep_dat_bad = 0x20;
	assert(samsung_pinctrl_sys_sleep_save(&s) == 17);
	assert(!banks[2][bank_index(2, "gpg0")].sys_sleep_dat_bad);
	assert(!samsung_pinctrl_resume(&devs[2]) && !warns);
	scenarios++;

	/* fix2 item 4: the pin read, only after a restore in this cycle */
	setup(0xf);
	configure();
	assert(samsung_pinctrl_sys_sleep_pin("gpg0", 5, &con, &dat, &pud) == -ENODATA);
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_FUNC) = 0x00100000;	/* pin 5: 1 */
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_DAT) = 0x20;
	*reg_of(2, bank_index(2, "gpg0"), PINCFG_TYPE_PUD) = 0x00300000;	/* pin 5: 3 */
	*reg_of(1, bank_index(1, "gpf2"), PINCFG_TYPE_FUNC) = 0x00000100;	/* pin 2: 1 */
	*reg_of(1, bank_index(1, "gpf2"), PINCFG_TYPE_DAT) = 0;
	*reg_of(1, bank_index(1, "gpf2"), PINCFG_TYPE_PUD) = 0;
	save_and_sleep(&s);
	assert(samsung_pinctrl_sys_sleep_pin("gpg0", 5, &con, &dat, &pud) == -ENODATA);
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17);
	assert(samsung_pinctrl_sys_sleep_pin("gpg0", 5, &con, &dat, &pud) == 0);
	assert(con == 1 && dat == 1 && pud == 3);
	assert(samsung_pinctrl_sys_sleep_pin("gpf2", 2, &con, &dat, &pud) == 0);
	assert(con == 1 && dat == 0 && pud == 0);
	assert(samsung_pinctrl_sys_sleep_pin("gpa0", 0, &con, &dat, &pud) == -ENODEV);
	assert(samsung_pinctrl_sys_sleep_pin("gpg3", 7, &con, &dat, &pud) == -ENODEV);
	assert(clocks_balanced());
	/* the next cycle's suspend_late forgets it */
	assert(!samsung_pinctrl_suspend(&devs[0]));
	assert(samsung_pinctrl_sys_sleep_pin("gpg0", 5, &con, &dat, &pud) == -ENODATA);
	scenarios++;

	/*
	 * fix2 item 3: resume_early after a complete restore (deep) leaves the
	 * pad registers of those controllers alone and still restores the
	 * EINT side; the suspend_late snapshot is written again otherwise
	 * (s2idle, an incomplete restore)
	 */
	setup(0xf);
	configure();
	for (c = 0; c < NCTRL; c++)
		assert(!samsung_pinctrl_suspend(&devs[c]));	/* suspend_late */
	save_and_sleep(&s);
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17 && !r.dat_mismatch);
	/* fix4: the retry after the release has nothing to do: no clock, no write */
	{
		unsigned int w[NCTRL], en[NCTRL];

		for (c = 0; c < NCTRL; c++)
			w[c] = writes[c], en[c] = clks[c].enables;
		l.retries = 7;
		assert(samsung_pinctrl_sys_sleep_dat_retry(&l) == 0);
		assert(!l.retries && !l.dat_mismatch && !l.clk_failed && !sum(&l));
		for (c = 0; c < NCTRL; c++)
			assert(writes[c] == w[c] && clks[c].enables == en[c]);
	}
	/* a resume_noirq callback drives PERST# (gpf2-2) low after the restore */
	*reg_of(1, bank_index(1, "gpf2"), PINCFG_TYPE_DAT) = 0x0;
	memcpy(snap, regs, sizeof(regs));
	for (c = 0; c < NCTRL; c++) {
		unsigned int w = writes[c];

		assert(!samsung_pinctrl_resume(&devs[c]));
		assert(writes[c] == w && ctrl_equal(c, snap));
		assert(eint_resumes[c] == ntables[c] && !drv[c].sys_sleep_fresh);
	}
	assert(clocks_balanced());
	scenarios++;

	/* s2idle: no save, no restore: resume_early restores its own snapshot */
	setup(0xf);
	configure();
	memcpy(snap, regs, sizeof(regs));
	for (c = 0; c < NCTRL; c++)
		assert(!samsung_pinctrl_suspend(&devs[c]));
	memset(regs, 0, sizeof(regs));
	for (c = 0; c < NCTRL; c++) {
		assert(!samsung_pinctrl_resume(&devs[c]));
		assert(ctrl_equal(c, snap) && eint_resumes[c] == ntables[c]);
	}
	scenarios++;

	/* a fresh mark from an older deep cycle never survives into s2idle */
	setup(0xf);
	configure();
	save_and_sleep(&s);
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 17 && drv[3].sys_sleep_fresh);
	configure();
	memcpy(snap, regs, sizeof(regs));
	assert(!samsung_pinctrl_suspend(&devs[3]));
	assert(!drv[3].sys_sleep_fresh);
	memset(regs[3], 0, sizeof(regs[3]));
	assert(!samsung_pinctrl_resume(&devs[3]) && ctrl_equal(3, snap));
	scenarios++;

	/* an incomplete restore: resume_early writes its snapshot as before */
	setup(0xf);
	configure();
	for (c = 0; c < NCTRL; c++)
		assert(!samsung_pinctrl_suspend(&devs[c]));
	memcpy(snap, regs, sizeof(regs));
	assert(samsung_pinctrl_sys_sleep_save(&s) == 17);
	memset(regs, 0, sizeof(regs));
	clks[2].fail = 100;
	assert(samsung_pinctrl_sys_sleep_restore(&r) == 10);
	clks[2].fail = 0;
	for (c = 0; c < NCTRL; c++) {
		assert(!drv[c].sys_sleep_fresh);
		assert(!samsung_pinctrl_resume(&devs[c]) && ctrl_equal(c, snap));
	}
	scenarios++;

	printf("e9810-pad-restore-test: %u scenarios OK\n", scenarios);
	return 0;
}
