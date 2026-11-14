/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Exynos9810 SysMMU ("legacy v7") fault sink, crownlte audio A2b
 * (Documentation/crownlte/audio-a2b.md).
 *
 * On a fault the 9810 SysMMU blocks and stalls the faulting transaction.
 * Clearing the interrupt and unblocking it (CTRL 0x5) makes it walk the
 * page table again for the same transaction: with the entry still empty it
 * faults again at once, so an unmapped master access never completes (A2
 * fix4: the same ABOX write faulted every ~30-120 us). There is no abort
 * mode on this SoC (4.9 panics on every SysMMU fault).
 *
 * Only for a SysMMU whose DT node has samsung,abox-a2-guard: its master's
 * fault handler (called from the SysMMU IRQ, SysMMU blocked, the instance
 * lock held) may
 *  - back the faulting IOVA with a sink, exynos_iommu_map_fault_sink(), and
 *    return EXYNOS_SYSMMU_FAULT_SINK: the IRQ handler invalidates the TLB
 *    for that 1 MiB section and unblocks, the stalled access completes into
 *    the sink;
 *  - return EXYNOS_SYSMMU_FAULT_HOLD: the IRQ handler leaves the SysMMU
 *    blocked (nothing of that master reaches memory any more) and masks
 *    its IRQ for the rest of the boot.
 * Any other value: the previous behaviour (clear, unblock, the access is
 * walked again). Other SysMMUs (DPU) ignore both values.
 */
#ifndef __SOC_SAMSUNG_EXYNOS9810_SYSMMU_SINK_H
#define __SOC_SAMSUNG_EXYNOS9810_SYSMMU_SINK_H

#include <linux/errno.h>
#include <linux/types.h>

struct device;
struct iommu_domain;

#define EXYNOS_SYSMMU_FAULT_SINK	1
#define EXYNOS_SYSMMU_FAULT_HOLD	2

#ifdef CONFIG_EXYNOS_IOMMU
/*
 * Map @iova to the 1 MiB-aligned, 1 MiB private buffer @sink: a 1 MiB
 * section if the lv1 entry is empty, else one 4 KiB page (sink + the page
 * offset in the section) if the lv2 entry is empty. Only for use from a
 * fault handler of the SysMMU IRQ: it takes no lock that the IRQ path can
 * wait for (the page-table lock is only tried) and does not flush the TLB
 * (the IRQ handler does, see above).
 * Returns 0 (mapped), -EBUSY (page table being changed: try again on the
 * next fault), -EEXIST (the entry is not empty: not a missing mapping),
 * -EINVAL (not an Exynos domain or @sink not 1 MiB aligned).
 */
int exynos_iommu_map_fault_sink(struct iommu_domain *dom, unsigned long iova,
				phys_addr_t sink);

/*
 * A2c (Documentation/crownlte/audio-a2c.md): the master of the A2 SysMMU
 * power-cycles pd-aud between two DSP boots. Before the power-off:
 * exynos_iommu_a2_pd_off_prepare() masks the SysMMU IRQ and stops all
 * register access (-EBUSY if the SysMMU is held, not translating or has a
 * fault pending; nothing changed then). After the power-on:
 * exynos_iommu_a2_pd_on_restore() programs the reset SysMMU again with the
 * attached domain (the 4.9 enable writes, no bypass write in between) and
 * unmasks the IRQ; -EIO if the readback does not show it translating with
 * that page table (the master must then not start).
 */
int exynos_iommu_a2_pd_off_prepare(struct device *master);
int exynos_iommu_a2_pd_on_restore(struct device *master);
/*
 * crownlte sleep-2: a runtime-active master (DECON-F) powering its domain
 * off and on: every SysMMU of @master disabled synchronously before
 * (-EBUSY: nothing changed) and programmed again after (-EIO: readback
 * not translating). See drivers/iommu/exynos-iommu.c.
 */
int exynos_iommu_master_pd_off_prepare(struct device *master);
int exynos_iommu_master_pd_on_restore(struct device *master);
/* the master could not establish DMA idle: SysMMU suspend refuses (no bypass) */
int exynos_iommu_master_dma_busy(struct device *master, bool busy);
#else
static inline int exynos_iommu_map_fault_sink(struct iommu_domain *dom, unsigned long iova,
					      phys_addr_t sink)
{
	return -ENODEV;
}
static inline int exynos_iommu_a2_pd_off_prepare(struct device *master)
{
	return -ENODEV;
}
static inline int exynos_iommu_a2_pd_on_restore(struct device *master)
{
	return -ENODEV;
}
static inline int exynos_iommu_master_pd_off_prepare(struct device *master)
{
	return -ENODEV;
}
static inline int exynos_iommu_master_pd_on_restore(struct device *master)
{
	return -ENODEV;
}
static inline int exynos_iommu_master_dma_busy(struct device *master, bool busy)
{
	return -ENODEV;
}
#endif

#endif /* __SOC_SAMSUNG_EXYNOS9810_SYSMMU_SINK_H */
