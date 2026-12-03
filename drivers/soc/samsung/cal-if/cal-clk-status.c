// SPDX-License-Identifier: GPL-2.0
/*
 * CAL clock status readback (cal_clk_is_enabled()), the clk is_enabled op
 * of every CAL vclk (clk-exynos9810-composite.c cal_vclk_is_enabled()).
 *
 * crownlte sleep-3 R1 (Sol R1-S1, Documentation/crownlte/sleep-3.md): a
 * user mux (USER_MUX subtype, e.g. MUX_CLKCMU_DPU_BUS_USER, the parent of
 * GATE_DPU) is "enabled" when it selects its user (CMU_TOP) input and is
 * not switching: PLL_CON0 MUX_SEL (the node's offset/shift/width, bit 4)
 * reads 1 and BUSY (the node's status field, bit 7) reads 0. Those are the
 * fields 4.9's ra_set_div_mux() writes and waits on when a user mux is
 * enabled (ra_set_enable() -> MUX_TYPE + IS_USER_MUX). Before this, a mux
 * always read as disabled, and the sleep-3 aclk confirmation failed at
 * probe (hardware: "aclk (GATE_DPU / user mux) not confirmed at probe").
 * Kept free of other kernel dependencies so the host test
 * (tools/testing/crownlte/cal-clk-status-test.sh) compiles this file.
 */
#include <linux/io.h>
#include <linux/types.h>
#include <linux/kernel.h>

#include "cmucal.h"
#include "ra.h"
#include "pwrcal.h"

static unsigned int cal_hw_clock_enabled(unsigned int id)
{
	struct cmucal_clk *clk = cmucal_get_node(id);

	if (!clk)
		return 0;
	if (IS_GATE(id))
		return !!ra_get_value(id);
	if (IS_QCH(id) && clk->offset)
		return !!get_value(clk->offset, clk->shift, clk->width);
	if (IS_PLL(id) && clk->enable)
		return !!get_value(clk->enable, clk->e_shift, clk->e_width);
	if (IS_USER_MUX(id) && clk->offset) {
		if (get_value(clk->offset, clk->shift, clk->width) != 1)
			return 0;	/* OSC selected */
		return !clk->status || !get_value(clk->status, clk->s_shift, clk->s_width);
	}
	return 0;
}

unsigned int cal_clk_is_enabled(unsigned int id)
{
	struct vclk *vclk;
	unsigned int i;

	if (!IS_GATE_VCLK(id))
		return cal_hw_clock_enabled(id);
	vclk = cmucal_get_node(id);
	if (!vclk || !vclk->num_list)
		return 0;
	for (i = 0; i < vclk->num_list; i++)
		if (!cal_hw_clock_enabled(vclk->list[i]))
			return 0;
	return 1;
}
