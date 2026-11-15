// SPDX-License-Identifier: GPL-2.0-only
/*
 * crownlte sleep-3: display power breadcrumbs (Documentation/crownlte/
 * sleep-3.md section 4).
 *
 * Before each register step of the screen on/off (dpu_power.c), one record
 * {step, arg, cpu, local_clock() ns} goes into a 64-entry ring in a 4 KB
 * no-map reserved page (DT samsung,dpu-breadcrumb on decon_f; 0xff606000,
 * next to the C2 quarantine page in the last pages of the 4.9
 * exynos-snapshot carve-out, where 4.9 places nothing). The page is mapped
 * write-combining and every record is followed by a store barrier (dsb st),
 * so the record is in DRAM before the step's first register access: a bus
 * hang there, the watchdog panic and the shim's SWRESET leave it in place.
 * The next boot of this kernel prints the previous boot's records (the last
 * one is the step that never finished when the sequence did not end with
 * on-done/off-done/on-FAIL/off-FAIL) and starts a new ring.
 */
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/sched/clock.h>
#include <linux/smp.h>
#include <soc/samsung/exynos9810-display-model.h>

#include "dpu9810.h"

#define DBC_MAGIC	0x44504243	/* "DPBC" */
#define DBC_VERSION	1
#define DBC_N		64
#define DBC_SHOW	16

struct dbc_rec {
	u32 magic;
	u32 boot;
	u16 step;
	u8 cpu;
	u8 seq;		/* low byte of the record number */
	u32 arg;
	u64 ns;		/* local_clock(), as the printk timestamps */
};

struct dbc_page {
	u32 magic;
	u32 version;
	u32 boot;
	u32 head;	/* records written this boot */
	u32 check;	/* magic ^ version ^ boot ^ DBC_N */
	u32 pad[3];
	struct dbc_rec rec[DBC_N];
};

static struct dbc_page *dbc;
static DEFINE_SPINLOCK(dbc_lock);

static u32 dbc_check(const struct dbc_page *b)
{
	return b->magic ^ b->version ^ b->boot ^ DBC_N;
}

void dpu_bc_mark(unsigned int step, u32 arg)
{
	struct dbc_rec *r;
	unsigned long flags;
	u32 n;

	if (!dbc)
		return;
	spin_lock_irqsave(&dbc_lock, flags);
	n = READ_ONCE(dbc->head);
	r = &dbc->rec[n % DBC_N];
	r->boot = dbc->boot;
	r->step = step;
	r->cpu = raw_smp_processor_id();
	r->seq = n;
	r->arg = arg;
	r->ns = local_clock();
	wmb();
	r->magic = DBC_MAGIC;
	WRITE_ONCE(dbc->head, n + 1);
	/* in DRAM before the step's first register access (WC + dsb st) */
	wmb();
	spin_unlock_irqrestore(&dbc_lock, flags);
}

/* the previous boot's records, oldest first; then a new ring */
static void dbc_report(struct device *dev)
{
	u32 head = dbc->head, first, i, n = 0, last = 0;
	const struct dbc_rec *r, *lr = NULL;

	if (dbc->magic != DBC_MAGIC || dbc->version != DBC_VERSION ||
	    dbc->check != dbc_check(dbc)) {
		dev_info(dev, "display breadcrumbs: no record of a previous boot in the page (first use, or overwritten)\n");
		return;
	}
	first = head > DBC_N ? head - DBC_N : 0;
	for (i = first; i < head; i++) {
		r = &dbc->rec[i % DBC_N];
		if (r->magic == DBC_MAGIC && r->boot == dbc->boot && r->seq == (u8)i) {
			lr = r;
			last = i;
			n++;
		}
	}
	if (!lr) {
		dev_info(dev, "display breadcrumbs: previous boot (id %u) wrote no step\n", dbc->boot);
		return;
	}
	dev_warn(dev, "display breadcrumbs: previous boot (id %u): %u steps (%u kept), the last %s (arg %#x) at %llu.%06llu s on cpu %u: %s\n",
		 dbc->boot, head, n, e9810_dp_step_name(lr->step), lr->arg,
		 lr->ns / NSEC_PER_SEC, (lr->ns % NSEC_PER_SEC) / NSEC_PER_USEC, lr->cpu,
		 e9810_dp_step_final(lr->step) ? "the sequence had ended" :
		 "the boot ENDED INSIDE THIS STEP (hang or reset during its register access)");
	/* the last DBC_SHOW records still in the ring, oldest first */
	first = last + 1 > DBC_SHOW ? last + 1 - DBC_SHOW : 0;
	if (head > DBC_N && first < head - DBC_N)
		first = head - DBC_N;
	for (i = first; i <= last; i++) {
		r = &dbc->rec[i % DBC_N];
		if (r->magic != DBC_MAGIC || r->boot != dbc->boot || r->seq != (u8)i)
			continue;
		dev_info(dev, "display breadcrumb #%u: %llu.%06llu s cpu %u %s arg %#x\n", i,
			 r->ns / NSEC_PER_SEC, (r->ns % NSEC_PER_SEC) / NSEC_PER_USEC, r->cpu,
			 e9810_dp_step_name(r->step), r->arg);
	}
}

int dpu_bc_init(struct device *dev)
{
	struct device_node *rn = of_parse_phandle(dev->of_node, "samsung,dpu-breadcrumb", 0);
	struct reserved_mem *rmem;
	struct dbc_page *b;
	u32 boot;

	if (!rn)
		return -ENODEV;
	rmem = of_reserved_mem_lookup(rn);
	of_node_put(rn);
	if (!rmem || rmem->size < sizeof(*b)) {
		dev_err(dev, "display breadcrumbs: samsung,dpu-breadcrumb is not a reserved region of %zu bytes\n",
			sizeof(*b));
		return -EINVAL;
	}
	b = memremap(rmem->base, sizeof(*b), MEMREMAP_WC);
	if (!b)
		return -ENOMEM;
	dbc = b;
	dbc_report(dev);
	boot = (b->magic == DBC_MAGIC && b->check == dbc_check(b)) ? b->boot + 1 : 1;
	memset(b->rec, 0, sizeof(b->rec));
	b->magic = DBC_MAGIC;
	b->version = DBC_VERSION;
	b->boot = boot;
	b->head = 0;
	b->check = dbc_check(b);
	wmb();
	dev_info(dev, "display breadcrumbs: %d-step ring at %pa (boot id %u), each step written before its register access\n",
		 DBC_N, &rmem->base, boot);
	return 0;
}
