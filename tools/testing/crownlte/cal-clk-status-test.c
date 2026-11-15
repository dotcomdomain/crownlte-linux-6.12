// SPDX-License-Identifier: GPL-2.0
/*
 * Host unit test of drivers/soc/samsung/cal-if/cal-clk-status.c (sleep-3
 * R1, Sol R1-S1), compiled in here unchanged: cal_clk_is_enabled() on the
 * CMU_DPU user mux MUX_CLKCMU_DPU_BUS_USER (the parent of the display aclk
 * GATE_DPU), with the field positions of the real SFR tables
 * (cal-clk-status-test.sh passes them), against the writes 4.9's
 * ra_set_div_mux() makes for an enable/disable (ra.h macros), plus the gate,
 * QCH, PLL and gate-vclk paths it had before.
 */
#include <stdio.h>
#include <stdlib.h>
#include <linux/io.h>
#include "exynos9810/cmucal-node.h"
#include "ra.h"

static int checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; if (fails < 30) { \
	printf("FAIL: " __VA_ARGS__); printf("\n"); } } } while (0)

static u32 cmu_dpu[0x8000 / 4];		/* SFR_BLOCK(DPU, 0x16000000, 0x8000) */
static u32 other[4];			/* QCH / PLL registers */
#define CON0	(&cmu_dpu[(CON0_OFF) / 4])

static struct cmucal_clk umux, pmux, gate, qch, pll;
static struct vclk gvclk;
static unsigned int gvlist[2];
static unsigned int gate_val;

void *cmucal_get_node(unsigned int id)
{
	struct cmucal_clk *n[] = { &umux, &pmux, &gate, &qch, &pll };
	unsigned int i;

	for (i = 0; i < sizeof(n) / sizeof(n[0]); i++)
		if (n[i]->id == id)
			return n[i];
	return id == gvclk.id ? &gvclk : NULL;
}

unsigned int ra_get_value(unsigned int id)
{
	return id == gate.id ? gate_val : 0;
}

#include "cal-clk-status.c"

/* 4.9 ra_set_div_mux(): the select written, the switch then completes */
static void mux_write(struct cmucal_clk *clk, unsigned int params)
{
	u32 reg = clear_value(clk->offset, clk->width, clk->shift);

	writel(reg | (params << clk->shift), clk->offset);
}

static void set_busy(int on)
{
	if (on)
		*CON0 |= 1u << BUSY_SHIFT;
	else
		*CON0 &= ~(1u << BUSY_SHIFT);
}

int main(void)
{
	unsigned int k, v, want;

	/* the real id and fields */
	CHECK(IS_USER_MUX(MUX_CLKCMU_DPU_BUS_USER) && IS_MUX(MUX_CLKCMU_DPU_BUS_USER) &&
	      !IS_GATE_VCLK(MUX_CLKCMU_DPU_BUS_USER) && !IS_GATE(MUX_CLKCMU_DPU_BUS_USER),
	      "MUX_CLKCMU_DPU_BUS_USER %#x is not a user mux", MUX_CLKCMU_DPU_BUS_USER);
	CHECK(CON0_OFF == 0x100 && SEL_SHIFT == PLL_MUX_SEL_SHIFT && SEL_WIDTH == 1 &&
	      BUSY_SHIFT == PLL_MUX_BUSY_SHIFT && BUSY_WIDTH == 1,
	      "PLL_CON0 %#x MUX_SEL %d/%d BUSY %d/%d (ra.h: %d, %d)", CON0_OFF, SEL_SHIFT,
	      SEL_WIDTH, BUSY_SHIFT, BUSY_WIDTH, PLL_MUX_SEL_SHIFT, PLL_MUX_BUSY_SHIFT);

	/* the node as ra_init() fills it (ra_get_sfr_address()) */
	umux.id = MUX_CLKCMU_DPU_BUS_USER;
	umux.offset = CON0;
	umux.shift = SEL_SHIFT;
	umux.width = SEL_WIDTH;
	umux.status = CON0;
	umux.s_shift = BUSY_SHIFT;
	umux.s_width = BUSY_WIDTH;

	/* reset value: OSC selected */
	CHECK(cal_clk_is_enabled(umux.id) == 0, "OSC reads enabled");
	/* 4.9 enable: select written, switch in progress, then done */
	mux_write(&umux, 1);
	set_busy(1);
	CHECK(cal_clk_is_enabled(umux.id) == 0, "switching (BUSY) reads enabled");
	set_busy(0);
	CHECK(cal_clk_is_enabled(umux.id) == 1, "user input selected reads disabled (the R1-S1 bug)");
	/* the other PLL_CON0 bits do not matter */
	*CON0 |= 0xa000000f | (1u << 29);
	CHECK(cal_clk_is_enabled(umux.id) == 1, "other PLL_CON0 bits change the result");
	/* 4.9 disable: back to OSC */
	mux_write(&umux, 0);
	CHECK(cal_clk_is_enabled(umux.id) == 0, "OSC after the disable reads enabled");
	/* every register value: enabled iff MUX_SEL == 1 and BUSY == 0 */
	srand(9810);
	for (k = 0; k < 200000; k++) {
		v = ((unsigned int)rand() << 16) ^ (unsigned int)rand();
		*CON0 = v;
		want = ((v >> SEL_SHIFT) & 1) && !((v >> BUSY_SHIFT) & 1);
		CHECK(cal_clk_is_enabled(umux.id) == want, "PLL_CON0 %#x", v);
	}
	/* no status field: the select alone; no select field: never enabled */
	umux.status = NULL;
	*CON0 = (1u << SEL_SHIFT) | (1u << BUSY_SHIFT);
	CHECK(cal_clk_is_enabled(umux.id) == 1, "no status field");
	umux.offset = NULL;
	CHECK(cal_clk_is_enabled(umux.id) == 0, "no select field");
	umux.offset = CON0;
	umux.status = CON0;

	/* a mux that is not a user mux: unchanged (0, as before R1) */
	pmux = umux;
	pmux.id = MUX_TYPE | 2;
	*CON0 = 1u << SEL_SHIFT;
	CHECK(!IS_USER_MUX(pmux.id) && cal_clk_is_enabled(pmux.id) == 0, "plain mux reads enabled");

	/* gate (ra_get_value), QCH (offset field), PLL (enable field): as before */
	gate.id = GATE_TYPE | 1;
	gate_val = 1;
	CHECK(cal_clk_is_enabled(gate.id) == 1, "gate on");
	gate_val = 5;
	CHECK(cal_clk_is_enabled(gate.id) == 1, "gate value 5");
	gate_val = 0;
	CHECK(cal_clk_is_enabled(gate.id) == 0, "gate off");
	qch.id = QCH_TYPE | 1;
	qch.offset = &other[0];
	qch.shift = 2;
	qch.width = 1;
	other[0] = 1u << 2;
	CHECK(cal_clk_is_enabled(qch.id) == 1, "QCH on");
	other[0] = ~(1u << 2);
	CHECK(cal_clk_is_enabled(qch.id) == 0, "QCH off");
	pll.id = PLL_TYPE | 1;
	pll.enable = &other[1];
	pll.e_shift = 31;
	pll.e_width = 1;
	other[1] = 1u << 31;
	CHECK(cal_clk_is_enabled(pll.id) == 1, "PLL on");
	other[1] = 0;
	CHECK(cal_clk_is_enabled(pll.id) == 0, "PLL off");

	/* gate vclk: every member on (now including a user mux) */
	gvclk.id = GATE_VCLK_TYPE | 1;
	gvlist[0] = umux.id;
	gvlist[1] = gate.id;
	gvclk.list = gvlist;
	gvclk.num_list = 2;
	*CON0 = 1u << SEL_SHIFT;
	gate_val = 1;
	CHECK(cal_clk_is_enabled(gvclk.id) == 1, "gate vclk, all on");
	*CON0 = 0;
	CHECK(cal_clk_is_enabled(gvclk.id) == 0, "gate vclk, user mux on OSC");
	*CON0 = 1u << SEL_SHIFT;
	gate_val = 0;
	CHECK(cal_clk_is_enabled(gvclk.id) == 0, "gate vclk, gate off");
	gvclk.num_list = 0;
	CHECK(cal_clk_is_enabled(gvclk.id) == 0, "gate vclk, empty list");

	/* unknown node */
	CHECK(cal_clk_is_enabled(MUX_TYPE | USER_MUX_TYPE | 0x777) == 0, "unknown node");

	printf("cal-clk-status-test: %d checks, %d failures\n", checks, fails);
	return fails != 0;
}
