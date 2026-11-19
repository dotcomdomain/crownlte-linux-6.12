// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2014 Samsung Electronics Co.Ltd
 * http://www.samsung.com
 *
 * Shared memory driver (crownlte 6.12 forward port of the 4.9 K49
 * drivers/misc/mcu_ipc/shm_ipc.c, Documentation/crownlte/modem-1.md).
 *
 * 6.12 differences, all deliberate:
 *  - the modem_if reserved memory is "no-map" on 6.12, so every window is
 *    mapped with memremap(): BOOT, IPC and VSS write-combining (4.9 vmap
 *    with pgprot_writecombine), ZMB write-combining too (4.9 used the
 *    cacheable linear map plus dma_map_single(); the port copies every
 *    frame out of ZMB instead, so no cache maintenance is needed);
 *  - the BOOT window (CP memory 0 .. ipc_offset: boot loader, MAIN, NV,
 *    VSS image) is mapped only while the AP may write it: the link device
 *    maps it for XMIT_BOOT and unmaps it before the secure-boot SMC, after
 *    which EL3 protects that range with the TZASC. After CP boot the AP
 *    touches only the IPC, ZMB (data) and VSS (voice) windows;
 *  - the ACPM dump window is not mapped (CP crash dumps are not supported
 *    at debug level LOW, decision D5);
 *  - no "deliver_cp" or CP RAM logging (decision D10): the cp_ram_logging
 *    reservation is only recorded (base, size, no-map) so that the LOG bin
 *    of the CP memory map table can be checked against it; it is never
 *    mapped, freed or handed to anyone;
 *  - the CP memory map table is checked for where each bin lies, and the
 *    effective windows (table or DT) for where they lie and for an IPC
 *    window that holds the fixed 4 MiB IPC layout (shm_ipc_map.h); both
 *    reservations must be single, no-map in DT and absent from the linear
 *    map.
 */

#define pr_fmt(fmt) "shm_ipc: " fmt

#include <linux/io.h>
#include <linux/mm.h>
#include <linux/pfn.h>
#include <linux/platform_device.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_fdt.h>
#include <linux/of_reserved_mem.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/shm_ipc.h>

#include "shm_ipc_map.h"

struct shm_plat_data {
	unsigned long p_addr;
	void __iomem *v_boot;
	void __iomem *v_ipc;
	void __iomem *v_zmb;
	void __iomem *v_vss;
	bool nomap;			/* modem_if is no-map (DT) */
	bool modem_if_seen, cplog_seen;	/* R7 S15: the duplicate sentinels */
	bool modem_if_dup;		/* a second modem_if node: refused */
	bool cplog_dup;			/* a second cp_ram_logging node: unused */
	phys_addr_t cplog_base;		/* cp_ram_logging, never mapped (D10) */
	phys_addr_t cplog_size;		/* 0: no such reservation */
	bool cplog_nomap;
	unsigned int t_size;
	unsigned int cp_size;
	unsigned int vss_size;
	unsigned int vparam_size;
	unsigned int ipc_off;
	unsigned int ipc_size;
	unsigned int zmb_off;
	unsigned int zmb_size;
	int use_cp_memory_map;
	bool probed;
};

static struct shm_plat_data pdata;
static DEFINE_MUTEX(shm_map_lock);

unsigned long shm_get_phys_base(void)
{
	return pdata.p_addr;
}

unsigned int shm_get_phys_size(void)
{
	return pdata.t_size;
}

unsigned int shm_get_boot_size(void)
{
	return pdata.ipc_off;
}

unsigned int shm_get_ipc_rgn_offset(void)
{
	return pdata.ipc_off;
}

unsigned int shm_get_ipc_rgn_size(void)
{
	return pdata.ipc_size;
}

unsigned int shm_get_zmb_size(void)
{
	return pdata.zmb_size;
}

unsigned int shm_get_cp_size(void)
{
	return pdata.cp_size;
}

unsigned int shm_get_vss_base(void)
{
	return shm_get_phys_base() + shm_get_cp_size();
}

unsigned int shm_get_vss_size(void)
{
	return pdata.vss_size;
}

unsigned int shm_get_vparam_base(void)
{
	return shm_get_phys_base() + shm_get_cp_size() + shm_get_vss_size() +
		shm_get_ipc_rgn_size() + shm_get_zmb_size();
}

unsigned int shm_get_vparam_size(void)
{
	return pdata.vparam_size;
}

int shm_get_use_cp_memory_map_flag(void)
{
	return pdata.use_cp_memory_map;
}

bool shm_is_probed(void)
{
	return READ_ONCE(pdata.probed);
}

int shm_get_security_param3(unsigned long mode, u32 main_size, unsigned long *param)
{
	switch (mode) {
	case 0: /* CP_BOOT_MODE_NORMAL */
		*param = main_size;
		return 0;
	case 1: /* CP_BOOT_MODE_DUMP */
		*param = pdata.p_addr + pdata.ipc_off;
		return 0;
	case 2: /* CP_BOOT_RE_INIT */
		*param = 0;
		return 0;
	default:
		pr_info("%s: Invalid sec_mode(%lu)\n", __func__, mode);
		return -EINVAL;
	}
}

int shm_get_security_param2(unsigned long mode, u32 bl_size, unsigned long *param)
{
	switch (mode) {
	case 0: /* CP_BOOT_MODE_NORMAL */
	case 1: /* CP_BOOT_MODE_DUMP */
		*param = bl_size;
		return 0;
	case 2: /* CP_BOOT_RE_INIT */
		*param = 0;
		return 0;
	default:
		pr_info("%s: Invalid sec_mode(%lu)\n", __func__, mode);
		return -EINVAL;
	}
}

/* @off/@size inside the reserved modem_if range, never past its end */
static void __iomem *shm_map(unsigned int off, unsigned int size)
{
	void *v;

	if (!pdata.p_addr || !size || off > pdata.t_size ||
	    size > pdata.t_size - off) {
		pr_err("refused map off %#x size %#x (total %#x)\n",
		       off, size, pdata.t_size);
		return NULL;
	}
	v = memremap(pdata.p_addr + off, size, MEMREMAP_WC);
	if (!v)
		pr_err("memremap off %#x size %#x failed\n", off, size);
	return (void __force __iomem *)v;
}

static void shm_unmap(void __iomem *v)
{
	if (v)
		memunmap((void __force *)v);
}

void __iomem *shm_get_boot_region(void)
{
	void __iomem *v;

	mutex_lock(&shm_map_lock);
	if (!pdata.v_boot)
		pdata.v_boot = shm_map(0, pdata.ipc_off);
	v = pdata.v_boot;
	mutex_unlock(&shm_map_lock);
	return v;
}

/* Unmapped before the secure-boot SMC: from then on EL3 owns the range. */
void shm_release_boot_region(void)
{
	mutex_lock(&shm_map_lock);
	shm_unmap(pdata.v_boot);
	pdata.v_boot = NULL;
	mutex_unlock(&shm_map_lock);
}

bool shm_boot_region_mapped(void)
{
	return READ_ONCE(pdata.v_boot) != NULL;
}

void __iomem *shm_get_ipc_region(void)
{
	void __iomem *v;

	mutex_lock(&shm_map_lock);
	if (!pdata.v_ipc)
		pdata.v_ipc = shm_map(pdata.ipc_off, pdata.ipc_size);
	v = pdata.v_ipc;
	mutex_unlock(&shm_map_lock);
	return v;
}

void __iomem *shm_get_zmb_region(void)
{
	void __iomem *v;

	mutex_lock(&shm_map_lock);
	if (!pdata.v_zmb)
		pdata.v_zmb = shm_map(pdata.zmb_off, pdata.zmb_size);
	v = pdata.v_zmb;
	mutex_unlock(&shm_map_lock);
	return v;
}

/* Lock-free reader for the RX path; valid once shm_get_zmb_region() ran. */
void __iomem *shm_zmb_base(void)
{
	return READ_ONCE(pdata.v_zmb);
}

void __iomem *shm_get_vss_region(void)
{
	void __iomem *v;

	mutex_lock(&shm_map_lock);
	if (!pdata.v_vss)
		pdata.v_vss = shm_map(pdata.cp_size, pdata.vss_size);
	v = pdata.v_vss;
	mutex_unlock(&shm_map_lock);
	return v;
}

void shm_release_regions(void)
{
	mutex_lock(&shm_map_lock);
	shm_unmap(pdata.v_boot);
	shm_unmap(pdata.v_ipc);
	shm_unmap(pdata.v_vss);
	shm_unmap(pdata.v_zmb);
	pdata.v_boot = pdata.v_ipc = pdata.v_vss = pdata.v_zmb = NULL;
	mutex_unlock(&shm_map_lock);
}

static int __init modem_if_reserved_mem_setup(struct reserved_mem *remem)
{
	/*
	 * R6 (Sol R1 S5): a second node must not silently replace the first.
	 * R7 (Sol R2 S15): an explicit flag, not p_addr (a node at 0 is still seen).
	 */
	if (pdata.modem_if_seen) {
		pdata.modem_if_dup = true;
		pr_err("second exynos,modem_if reservation at %pa: shm_ipc refuses to probe\n",
		       &remem->base);
		return 0;
	}
	pdata.modem_if_seen = true;
	pdata.p_addr = remem->base;
	pdata.t_size = remem->size;
	pdata.nomap = of_get_flat_dt_prop(remem->fdt_node, "no-map", NULL) != NULL;
	pr_info("modem_if reserved: paddr=%#lx size=%#x %s\n",
		pdata.p_addr, pdata.t_size, pdata.nomap ? "no-map" : "MAPPED");
	return 0;
}
RESERVEDMEM_OF_DECLARE(modem_if, "exynos,modem_if", modem_if_reserved_mem_setup);

/*
 * 4.9 modem_if_reserved_cplog_setup() (same compatible). Only recorded: the
 * CP memory map's LOG bin must lie inside it. Never mapped (D10); 4.9 freed
 * it to the page allocator when CP RAM logging was off, the port keeps it
 * reserved (no-map), so a CP that still logs there touches nothing of Linux.
 */
static int __init modem_if_reserved_cplog_setup(struct reserved_mem *remem)
{
	if (pdata.cplog_seen) {
		pdata.cplog_dup = true;
		pr_err("second exynos,cp_ram_logging reservation at %pa: neither is used for the LOG bin\n",
		       &remem->base);
		return 0;
	}
	pdata.cplog_seen = true;
	pdata.cplog_base = remem->base;
	pdata.cplog_size = remem->size;
	pdata.cplog_nomap = of_get_flat_dt_prop(remem->fdt_node, "no-map", NULL) != NULL;
	pr_info("cp_ram_logging reserved: paddr=%pa size=%pa %s, never mapped (D10)\n",
		&pdata.cplog_base, &pdata.cplog_size,
		pdata.cplog_nomap ? "no-map" : "MAPPED");
	return 0;
}
RESERVEDMEM_OF_DECLARE(cp_ram_logging, "exynos,cp_ram_logging",
		       modem_if_reserved_cplog_setup);

/*
 * R6 (Sol R1 S5): the effective state, not only the DT flag: no page of the
 * range may be in the kernel's linear map (memblock, kept on arm64).
 */
static bool shm_range_unmapped(phys_addr_t base, phys_addr_t size)
{
	unsigned long pfn, last;

	/*
	 * R7 (Sol R2 S14): whole pages only, and an end that does not wrap,
	 * before the scan (a partial page would share a linear-map page).
	 */
	if (!size || !PAGE_ALIGNED(base) || !PAGE_ALIGNED(size) ||
	    base + size - 1 < base)
		return false;
	last = PHYS_PFN(base + size - 1);
	for (pfn = PHYS_PFN(base); pfn <= last; pfn++)
		if (pfn_is_map_memory(pfn))
			return false;
	return true;
}

static struct cp_reserved_map_table cp_mem_map;

/*
 * 4.9 verify_cp_memory_map() (count and contiguity, unchanged) plus where
 * each bin may lie (shm_ipc_map.h). A failure names the bin and the check;
 * the tag is never printed (CP memory bytes), only its kind. @log_usable:
 * one cp_ram_logging reservation, no-map in DT and not in the linear map.
 */
static int verify_cp_memory_map(struct device *dev,
				const struct cp_reserved_map_table *tab,
				bool log_usable)
{
	static const char * const names[] = {
		[SHM_BIN_IPC] = "IPC", [SHM_BIN_VSS] = "VSS",
		[SHM_BIN_VPA] = "VPA", [SHM_BIN_ZMC] = "ZMC",
		[SHM_BIN_LOG] = "LOG", [SHM_BIN_OTHER] = "unknown tag",
	};
	const struct shm_map_limits lim = {
		.modem_base = pdata.p_addr,
		.modem_size = pdata.t_size,
		.log_base = pdata.cplog_base,
		.log_size = pdata.cplog_dup ? 0 : pdata.cplog_size,
		.log_nomap = log_usable,
	};
	struct shm_map_verdict v;
	unsigned int addr, size, i;

	if (shm_verify_map(tab, &lim, &v))
		return 1;

	i = v.kind;
	addr = v.bin < EXTERN_BIN_MAX_COUNT ? tab->sExtBin[v.bin].ext_bin_addr : 0;
	size = v.bin < EXTERN_BIN_MAX_COUNT ? tab->sExtBin[v.bin].ext_bin_size : 0;
	switch (v.check) {
	case SHM_MAP_COUNT:
		dev_err(dev, "CP memory map: bin count %u, allowed 1..%d (4.9 check)\n",
			tab->ext_bin_count, EXTERN_BIN_MAX_COUNT);
		break;
	case SHM_MAP_CONTIG:
		dev_err(dev, "CP memory map: bin %u at 0x%08X does not start where bin %u ends (0x%08X + 0x%08X) (4.9 check)\n",
			v.bin, addr, v.bin - 1,
			tab->sExtBin[v.bin - 1].ext_bin_addr,
			tab->sExtBin[v.bin - 1].ext_bin_size);
		break;
	case SHM_MAP_OUTSIDE_MODEM:
		dev_err(dev, "CP memory map: bin %u (%s) 0x%08X + 0x%08X is not inside the modem_if reservation (size 0x%08X)\n",
			v.bin, names[i], addr, size, pdata.t_size);
		break;
	case SHM_MAP_LOG_NO_RESERVATION:
		dev_err(dev, "CP memory map: bin %u (LOG) 0x%08X + 0x%08X: no (single) exynos,cp_ram_logging reservation\n",
			v.bin, addr, size);
		break;
	case SHM_MAP_LOG_NOT_NOMAP:
		dev_err(dev, "CP memory map: bin %u (LOG) 0x%08X + 0x%08X: the cp_ram_logging reservation is not no-map or is in the linear map\n",
			v.bin, addr, size);
		break;
	case SHM_MAP_LOG_OUTSIDE:
		dev_err(dev, "CP memory map: bin %u (LOG) 0x%08X + 0x%08X is not inside the cp_ram_logging reservation (%pa + %pa)\n",
			v.bin, addr, size, &pdata.cplog_base, &pdata.cplog_size);
		break;
	case SHM_MAP_OTHER_OUTSIDE:
		dev_err(dev, "CP memory map: bin %u (unknown tag) 0x%08X + 0x%08X is outside both no-map reservations\n",
			v.bin, addr, size);
		break;
	default:
		dev_err(dev, "CP memory map: bin %u check %d failed\n",
			v.bin, (int)v.check);
		break;
	}
	return 0;
}

static int shm_read_dt(struct device *dev, struct shm_windows *w)
{
	struct device_node *np = dev->of_node;

	if (of_property_read_u32(np, "shmem,ipc_offset", &w->ipc_off) ||
	    of_property_read_u32(np, "shmem,ipc_size", &w->ipc_size) ||
	    of_property_read_u32(np, "shmem,zmb_offset", &w->zmb_off) ||
	    of_property_read_u32(np, "shmem,zmb_size", &w->zmb_size)) {
		dev_err(dev, "failed to get the ipc/zmb properties\n");
		return -EINVAL;
	}
	if (of_property_read_u32(np, "shmem,cp_size", &w->cp_size))
		dev_err(dev, "failed to get property, cp_size\n");
	if (of_property_read_u32(np, "shmem,vss_size", &w->vss_size))
		dev_err(dev, "failed to get property, vss_size\n");
	return 0;
}

static int shm_probe(struct platform_device *pdev)
{
	static const char * const names[] = {
		[SHM_WIN_OK] = "ok",
		[SHM_WIN_IPC_EMPTY] = "no IPC window",
		[SHM_WIN_IPC_SMALL] = "IPC window smaller than the 4 MiB IPC layout",
		[SHM_WIN_IPC_OUTSIDE] = "IPC window outside modem_if",
		[SHM_WIN_ZMB_EMPTY] = "no ZMB window",
		[SHM_WIN_ZMB_OUTSIDE] = "ZMB window outside modem_if",
		[SHM_WIN_ZMB_NOT_AFTER_IPC] = "ZMB window does not start where IPC ends",
		[SHM_WIN_CP_OUTSIDE] = "CP DRAM size past modem_if",
		[SHM_WIN_VSS_OUTSIDE] = "VSS window outside modem_if",
		[SHM_WIN_VPARAM_OUTSIDE] = "VSS parameter window outside modem_if",
	};
	struct device *dev = &pdev->dev;
	struct shm_windows w = { 0 };
	enum shm_win_check why;
	void *cp_mem_base;
	unsigned int version;
	bool log_usable;
	int verify, i, ret;

	BUILD_BUG_ON(SHM_MAP_IPC_MIN_SIZE != SHM_IPC_LEGACY_MAP_SIZE);
	dev_info(dev, "shmem driver init\n");

	if (!pdata.p_addr || pdata.t_size < SZ_64K) {
		dev_err(dev, "no exynos,modem_if reserved memory\n");
		return -ENODEV;
	}
	if (pdata.modem_if_dup) {
		dev_err(dev, "more than one exynos,modem_if reservation: refused\n");
		return -EINVAL;
	}
	/* R7 (Sol R2 S14): whole pages, no wrapping end */
	if (!PAGE_ALIGNED(pdata.p_addr) || !PAGE_ALIGNED(pdata.t_size) ||
	    pdata.p_addr + pdata.t_size - 1 < pdata.p_addr) {
		dev_err(dev, "the modem_if reservation is not whole pages: refused\n");
		return -EINVAL;
	}
	/* every window lies inside it: it must not be in the linear map */
	if (!pdata.nomap || !shm_range_unmapped(pdata.p_addr, pdata.t_size)) {
		dev_err(dev, "the modem_if reservation is not no-map: refused\n");
		return -EINVAL;
	}
	log_usable = !pdata.cplog_dup && pdata.cplog_nomap &&
		     shm_range_unmapped(pdata.cplog_base, pdata.cplog_size);

	/*
	 * 4.9 reads the CP memory map table from the TOC copy in the first
	 * page at every boot, before any SMC (0x200: TOC, 0xa0: map offset).
	 */
	cp_mem_base = memremap(pdata.p_addr, PAGE_SIZE, MEMREMAP_WC);
	if (!cp_mem_base) {
		dev_err(dev, "cannot map the first CP memory page\n");
		return -ENOMEM;
	}
	memcpy_fromio(&cp_mem_map, (void __iomem __force *)cp_mem_base + 0x200 + 0xa0,
		      sizeof(cp_mem_map));
	memunmap(cp_mem_base);

	if (shm_mem_table_id(cp_mem_map.table_id_ver, &version)) {
		verify = verify_cp_memory_map(dev, &cp_mem_map, log_usable);
		dev_info(dev, "CP memory map verification: %s\n",
			 verify == 1 ? "PASS!" : "FAIL!");
		if (!verify) {
			dev_err(dev, "cp memory map verification fail\n");
			return -EINVAL;
		}
		shm_map_windows(&cp_mem_map, &w);
		pdata.use_cp_memory_map = 1;
		/* CP memory bytes are never printed as text: the version as a number */
		dev_info(dev, "table_id_ver: MEM, version byte 0x%02x\n", version);
		dev_info(dev, "bin_count: %u\n", cp_mem_map.ext_bin_count);
		dev_info(dev, "cp dram_size: 0x%08X\n", w.cp_size);
		dev_info(dev, "ext_mem_size: 0x%08X\n", cp_mem_map.ext_mem_size);
		for (i = 0; i < cp_mem_map.ext_bin_count; i++) {
			const struct extern_mem_bin_info_tag *b = &cp_mem_map.sExtBin[i];

			switch (shm_bin_kind(b->ext_bin_tag)) {
			case SHM_BIN_IPC:
				dev_info(dev, "IPC: 0x%08x: 0x%08X\n",
					 b->ext_bin_addr, b->ext_bin_size);
				break;
			case SHM_BIN_VSS:
				dev_info(dev, "VSS: 0x%08X: 0x%08X\n",
					 b->ext_bin_addr, b->ext_bin_size);
				break;
			case SHM_BIN_VPA:
				dev_info(dev, "VSS PARAM: 0x%08X: 0x%08X\n",
					 b->ext_bin_addr, b->ext_bin_size);
				break;
			case SHM_BIN_ZMC:
				dev_info(dev, "ZMC: 0x%08X: 0x%08X\n",
					 b->ext_bin_addr, b->ext_bin_size);
				break;
			case SHM_BIN_LOG:
				dev_info(dev, "LOG: 0x%08X: 0x%08X (in the cp_ram_logging reservation, not mapped: D10)\n",
					 b->ext_bin_addr, b->ext_bin_size);
				break;
			default:
				/* 4.9 ignored it; verified inside a no-map reservation */
				dev_info(dev, "bin %d: unknown tag, 0x%08X: 0x%08X, ignored (not mapped)\n",
					 i, b->ext_bin_addr, b->ext_bin_size);
				break;
			}
		}
	} else {
		dev_info(dev, "CP memory map: no MEM table (cold boot), DT sizes\n");
		ret = shm_read_dt(dev, &w);
		if (ret)
			return ret;
	}

	/*
	 * Every window must lie inside the reservation and the IPC window must
	 * hold the fixed IPC layout (4.9 trusted the DT and the table):
	 * shm_check_windows() (shm_ipc_map.h, host-tested).
	 */
	why = shm_check_windows(&w, pdata.t_size);
	if (why != SHM_WIN_OK) {
		i = why;
		dev_err(dev, "windows outside the reservation (%s): ipc %#x+%#x zmb %#x+%#x cp %#x vss %#x vparam %#x total %#x\n",
			names[i],
			w.ipc_off, w.ipc_size, w.zmb_off, w.zmb_size, w.cp_size,
			w.vss_size, w.vparam_size, pdata.t_size);
		pdata.use_cp_memory_map = 0;
		return -EINVAL;
	}
	pdata.cp_size = w.cp_size;
	pdata.vss_size = w.vss_size;
	pdata.vparam_size = w.vparam_size;
	pdata.ipc_off = w.ipc_off;
	pdata.ipc_size = w.ipc_size;
	pdata.zmb_off = w.zmb_off;
	pdata.zmb_size = w.zmb_size;

	dev_info(dev, "paddr=0x%lX, total_size=0x%08X, ipc_off=0x%08X, ipc_size=0x%08X, cp_size=0x%08X, vss_size=0x%08X\n",
		 pdata.p_addr, pdata.t_size, pdata.ipc_off, pdata.ipc_size,
		 pdata.cp_size, pdata.vss_size);
	dev_info(dev, "zmb_off=0x%08X, zmb_size=0x%08X\n", pdata.zmb_off,
		 pdata.zmb_size);

	smp_store_release(&pdata.probed, true);
	return 0;
}

static const struct of_device_id exynos_shm_dt_match[] = {
	{ .compatible = "samsung,exynos-shm_ipc", },
	{},
};
MODULE_DEVICE_TABLE(of, exynos_shm_dt_match);

static struct platform_driver shmem_driver = {
	.probe		= shm_probe,
	.driver		= {
		.name = "shm_ipc",
		.of_match_table = exynos_shm_dt_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(shmem_driver);

MODULE_DESCRIPTION("Exynos CP shared memory");
MODULE_LICENSE("GPL");
