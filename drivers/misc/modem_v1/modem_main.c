// SPDX-License-Identifier: GPL-2.0
/* linux/drivers/modem/modem.c
 *
 * Copyright (C) 2010 Google, Inc.
 * Copyright (C) 2010 Samsung Electronics.
 *
 * modem_v1 platform driver "mif_sipc5" (device 10000.mif_pdata): crownlte
 * 6.12 forward port of 4.9 K49 drivers/misc/modem_v1/modem_main.c
 * (Documentation/crownlte/modem-1.md).
 *
 * 6.12 differences, all deliberate:
 *  - the owner gate G-CP comes from this node (samsung,crownlte-g-cp,
 *    samsung,crownlte-cp-readonly; modem_gate.c). No daily DTB has the
 *    node, so the daily kernel never probes this driver;
 *  - the mailbox is armed (writes, interrupt) only with G-CP armed; with
 *    the gate closed the probe reads the CP/PMU/mailbox state once and logs
 *    it (M0 read-only discovery, modem_ctrl_ss310ap.c);
 *  - suspend/resume tell the CP the AP state (PDA_ACTIVE, kernel time) only
 *    for a CP this boot powered; 4.9 wrote the mailbox unconditionally;
 *  - no GPIOs (none on crownlte), no LLI, no /proc simslot, no ARGOS;
 *  - probe errors return instead of BUG().
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/shm_ipc.h>
#include <linux/mcu_ipc.h>

#include "modem_prj.h"
#include "modem_variation.h"
#include "modem_utils.h"

#define FMT_WAKE_TIME   (HZ/2)
#define RAW_WAKE_TIME   (HZ*6)
#define NET_WAKE_TIME	(HZ/2)

static struct modem_shared *create_modem_shared_data(
				struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct modem_shared *msd;
	int size = MAX_MIF_BUFF_SIZE;

	msd = devm_kzalloc(dev, sizeof(struct modem_shared), GFP_KERNEL);
	if (!msd)
		return NULL;

	/* initialize link device list */
	INIT_LIST_HEAD(&msd->link_dev_list);
	INIT_LIST_HEAD(&msd->activated_ndev_list);

	/* initialize tree of io devices */
	msd->iodevs_tree_fmt = RB_ROOT;

	msd->storage.cnt = 0;
	msd->storage.addr = devm_kzalloc(dev, MAX_MIF_BUFF_SIZE +
		(MAX_MIF_SEPA_SIZE * 2), GFP_KERNEL);
	if (!msd->storage.addr) {
		mif_err("IPC logger buff alloc failed!!\n");
		return NULL;
	}
	memset(msd->storage.addr, 0, size + (MAX_MIF_SEPA_SIZE * 2));
	memcpy(msd->storage.addr, MIF_SEPARATOR, strlen(MIF_SEPARATOR));
	msd->storage.addr += MAX_MIF_SEPA_SIZE;
	memcpy(msd->storage.addr, &size, sizeof(int));
	msd->storage.addr += MAX_MIF_SEPA_SIZE;
	spin_lock_init(&msd->lock);
	spin_lock_init(&msd->active_list_lock);

	return msd;
}

static struct modem_ctl *create_modemctl_device(struct platform_device *pdev,
		struct modem_shared *msd, bool dt_gcp, bool dt_ro)
{
	struct device *dev = &pdev->dev;
	struct modem_data *pdata = pdev->dev.platform_data;
	struct modem_ctl *modemctl;
	int ret;

	/* create modem control device */
	modemctl = devm_kzalloc(dev, sizeof(struct modem_ctl), GFP_KERNEL);
	if (!modemctl) {
		mif_err("%s: modemctl devm_kzalloc fail\n", pdata->name);
		mif_err("%s: xxx\n", pdata->name);
		return NULL;
	}

	modemctl->dev = dev;
	modemctl->name = pdata->name;
	modemctl->mdm_data = pdata;

	modemctl->msd = msd;

	modemctl->phone_state = STATE_OFFLINE;
	modemctl->airplane_mode = 0;

	INIT_LIST_HEAD(&modemctl->modem_state_notify_list);
	mg_init(&modemctl->gate, dt_gcp, dt_ro);
	mutex_init(&modemctl->boot_lock);
	spin_lock_init(&modemctl->lock);
	init_completion(&modemctl->init_cmpl);
	init_completion(&modemctl->off_cmpl);

	/* init modemctl device for getting modemctl operations */
	ret = call_modem_init_func(modemctl, pdata);
	if (ret) {
		mif_err("%s: call_modem_init_func fail (err %d)\n",
			pdata->name, ret);
		mif_err("%s: xxx\n", pdata->name);
		return NULL;
	}

	mif_info("%s is created!!!\n", pdata->name);

	return modemctl;
}

static struct io_device *create_io_device(struct platform_device *pdev,
		struct modem_io_t *io_t, struct modem_shared *msd,
		struct modem_ctl *modemctl, struct modem_data *pdata)
{
	int ret;
	struct device *dev = &pdev->dev;
	struct io_device *iod;

	iod = devm_kzalloc(dev, sizeof(struct io_device), GFP_KERNEL);
	if (!iod) {
		mif_err("iod == NULL\n");
		return NULL;
	}

	INIT_LIST_HEAD(&iod->list);
	RB_CLEAR_NODE(&iod->node_chan);
	RB_CLEAR_NODE(&iod->node_fmt);

	iod->name = io_t->name;
	iod->id = io_t->id;
	iod->format = io_t->format;
	iod->io_typ = io_t->io_type;
	iod->link_types = io_t->links;
	iod->attrs = io_t->attrs;
	iod->app = io_t->app;
	iod->max_tx_size = io_t->ul_buffer_size;
	iod->net_typ = pdata->modem_net;
	iod->use_handover = pdata->use_handover;
	iod->ipc_version = pdata->ipc_version;
	atomic_set(&iod->opened, 0);
	spin_lock_init(&iod->info_id_lock);

	/* link between io device and modem control */
	iod->mc = modemctl;

	if (iod->format == IPC_FMT && iod->id == SIPC5_CH_ID_FMT_0)
		modemctl->iod = iod;

	if (iod->format == IPC_BOOT) {
		modemctl->bootd = iod;
		mif_err("BOOT device = %s\n", iod->name);
	}

	/* link between io device and modem shared */
	iod->msd = msd;

	/* add iod to rb_tree */
	if (iod->format != IPC_RAW)
		insert_iod_with_format(msd, iod->format, iod);

	if (sipc5_is_not_reserved_channel(iod->id))
		insert_iod_with_channel(msd, iod->id, iod);

	/* register misc device or net device */
	ret = sipc5_init_io_device(iod);
	if (ret) {
		devm_kfree(dev, iod);
		mif_err("sipc5_init_io_device fail (%d)\n", ret);
		return NULL;
	}

	mif_info("%s created\n", iod->name);
	return iod;
}

static int attach_devices(struct io_device *iod, enum modem_link tx_link)
{
	struct modem_shared *msd = iod->msd;
	struct link_device *ld;

	/* find link type for this io device */
	list_for_each_entry(ld, &msd->link_dev_list, list) {
		if (IS_CONNECTED(iod, ld)) {
			/* The count 1 bits of iod->link_types is count
			 * of link devices of this iod.
			 * If use one link device,
			 * or, 2+ link devices and this link is tx_link,
			 * set iod's link device with ld
			 */
			if ((count_bits(iod->link_types) <= 1) ||
					(tx_link == ld->link_type)) {
				mif_debug("set %s->%s\n", iod->name, ld->name);
				set_current_link(iod, ld);
			}
		}
	}

	/* if use rx dynamic switch, set tx_link at modem_io_t of
	 * board-*-modems.c
	 */
	if (!get_current_link(iod)) {
		mif_err("%s->link == NULL\n", iod->name);
		return -ENODEV;
	}

	iod->ws = wakeup_source_register(NULL, iod->name);
	if (!iod->ws)
		return -ENOMEM;

	switch (iod->id) {
	case SIPC5_CH_ID_FMT_0 ... SIPC5_CH_ID_FMT_9:
		iod->waketime = FMT_WAKE_TIME;
		break;

	case SIPC5_CH_ID_BOOT_0 ... SIPC5_CH_ID_DUMP_9:
		iod->waketime = RAW_WAKE_TIME;
		break;

	case SIPC_CH_ID_PDP_0 ... SIPC_CH_ID_LOOPBACK2:
		iod->waketime = NET_WAKE_TIME;
		break;

	default:
		iod->waketime = 0;
		break;
	}

	switch (iod->format) {
	case IPC_FMT:
		iod->waketime = FMT_WAKE_TIME;
		break;

	case IPC_BOOT ... IPC_DUMP:
		iod->waketime = RAW_WAKE_TIME;
		break;

	default:
		break;
	}

	return 0;
}

static int parse_dt_common_pdata(struct device_node *np,
				 struct modem_data *pdata)
{
	mif_dt_read_string(np, "mif,name", pdata->name);

	mif_dt_read_enum(np, "mif,modem_net", pdata->modem_net);
	mif_dt_read_enum(np, "mif,modem_type", pdata->modem_type);
	mif_dt_read_bool(np, "mif,use_handover", pdata->use_handover);
	mif_dt_read_enum(np, "mif,ipc_version", pdata->ipc_version);

	mif_dt_read_u32(np, "mif,link_types", pdata->link_types);
	mif_dt_read_string(np, "mif,link_name", pdata->link_name);
	mif_dt_read_u32(np, "mif,link_attrs", pdata->link_attrs);

	mif_dt_read_u32(np, "mif,num_iodevs", pdata->num_iodevs);

	mif_dt_read_u32(np, "mif,buff_offset", pdata->buff_offset);
	mif_dt_read_u32(np, "mif,buff_size", pdata->buff_size);

	return 0;
}

static int parse_dt_mbox_pdata(struct device *dev, struct device_node *np,
					struct modem_data *pdata)
{
	struct modem_mbox *mbox;
	int ret = 0;

	if (pdata->link_types != LINKTYPE(LINKDEV_SHMEM))
		return ret;

	mbox = devm_kzalloc(dev, sizeof(struct modem_mbox), GFP_KERNEL);
	if (!mbox) {
		mif_err("mbox: failed to alloc memory\n");
		return -ENOMEM;
	}
	pdata->mbx = mbox;

	mif_dt_read_u32 (np, "mif,int_ap2cp_msg", mbox->int_ap2cp_msg);
	mif_dt_read_u32 (np, "mif,int_ap2cp_wakeup", mbox->int_ap2cp_wakeup);
	mif_dt_read_u32 (np, "mif,int_ap2cp_status", mbox->int_ap2cp_status);
	mif_dt_read_u32 (np, "mif,int_ap2cp_active", mbox->int_ap2cp_active);
	mif_dt_read_u32_noerr (np, "mif,int_ap2cp_smapper", mbox->int_ap2cp_smapper);

	mif_dt_read_u32 (np, "mif,irq_cp2ap_msg", mbox->irq_cp2ap_msg);
	mif_dt_read_u32 (np, "mif,irq_cp2ap_status", mbox->irq_cp2ap_status);
	mif_dt_read_u32 (np, "mif,irq_cp2ap_perf_req_cpu",
		mbox->irq_cp2ap_perf_req_cpu);
	mif_dt_read_u32 (np, "mif,irq_cp2ap_perf_req_mif",
		mbox->irq_cp2ap_perf_req_mif);
	mif_dt_read_u32 (np, "mif,irq_cp2ap_perf_req_int",
		mbox->irq_cp2ap_perf_req_int);
	mif_dt_read_u32 (np, "mif,irq_cp2ap_active", mbox->irq_cp2ap_active);
	mif_dt_read_u32 (np, "mif,irq_cp2ap_wakelock", mbox->irq_cp2ap_wakelock);
	mif_dt_read_u32 (np, "mif,irq_cp2ap_ratmode", mbox->irq_cp2ap_rat_mode);
	mif_dt_read_u32 (np, "mif,irq_cp2ap_smapper", mbox->irq_cp2ap_smapper);

	mif_dt_read_u32 (np, "mbx_ap2cp_msg", mbox->mbx_ap2cp_msg);
	mif_dt_read_u32 (np, "mbx_cp2ap_msg", mbox->mbx_cp2ap_msg);
	mif_dt_read_u32 (np, "mbx_cp2ap_united_status", mbox->mbx_cp2ap_status);
	mif_dt_read_u32 (np, "mbx_ap2cp_united_status", mbox->mbx_ap2cp_status);
	mif_dt_read_u32 (np, "mbx_cp2ap_dvfsreq_cpu", mbox->mbx_cp2ap_perf_req_cpu);
	mif_dt_read_u32 (np, "mbx_cp2ap_dvfsreq_mif", mbox->mbx_cp2ap_perf_req_mif);
	mif_dt_read_u32 (np, "mbx_cp2ap_dvfsreq_int", mbox->mbx_cp2ap_perf_req_int);
	mif_dt_read_u32 (np, "mbx_ap2cp_kerneltime", mbox->mbx_ap2cp_kerneltime);

	/* Status Bit Info */
	mif_dt_read_u32 (np, "sbi_lte_active_mask", mbox->sbi_lte_active_mask);
	mif_dt_read_u32 (np, "sbi_lte_active_pos", mbox->sbi_lte_active_pos);
	mif_dt_read_u32 (np, "sbi_cp_status_mask", mbox->sbi_cp_status_mask);
	mif_dt_read_u32 (np, "sbi_cp_status_pos", mbox->sbi_cp_status_pos);
	mif_dt_read_u32_noerr (np, "sbi_cp_smapper_mask", mbox->sbi_cp_smapper_mask);
	mif_dt_read_u32_noerr (np, "sbi_cp_smapper_pos", mbox->sbi_cp_smapper_pos);
	mif_dt_read_u32 (np, "sbi_cp_rat_mode_mask", mbox->sbi_cp2ap_rat_mode_mask);
	mif_dt_read_u32 (np, "sbi_cp_rat_mode_pos", mbox->sbi_cp2ap_rat_mode_pos);
	mif_dt_read_u32 (np, "sbi_cp2ap_wakelock_mask", mbox->sbi_cp2ap_wakelock_mask);
	mif_dt_read_u32 (np, "sbi_cp2ap_wakelock_pos", mbox->sbi_cp2ap_wakelock_pos);
	mif_dt_read_u32 (np, "sbi_pda_active_mask", mbox->sbi_pda_active_mask);
	mif_dt_read_u32 (np, "sbi_pda_active_pos", mbox->sbi_pda_active_pos);
	mif_dt_read_u32 (np, "sbi_ap_status_mask", mbox->sbi_ap_status_mask);
	mif_dt_read_u32 (np, "sbi_ap_status_pos", mbox->sbi_ap_status_pos);
	mif_dt_read_u32_noerr (np, "sbi_ap2cp_wakelock_mask", mbox->sbi_ap2cp_wakelock_mask);
	mif_dt_read_u32_noerr (np, "sbi_ap2cp_wakelock_pos", mbox->sbi_ap2cp_wakelock_pos);
	mif_dt_read_u32 (np, "sbi_crash_type_mask", mbox->sbi_crash_type_mask);
	mif_dt_read_u32 (np, "sbi_crash_type_pos", mbox->sbi_crash_type_pos);

	mif_dt_read_u32 (np, "sbi_ap2cp_kerneltime_sec_mask",
			mbox->sbi_ap2cp_kerneltime_sec_mask);
	mif_dt_read_u32 (np, "sbi_ap2cp_kerneltime_sec_pos",
			mbox->sbi_ap2cp_kerneltime_sec_pos);
	mif_dt_read_u32 (np, "sbi_ap2cp_kerneltime_usec_mask",
			mbox->sbi_ap2cp_kerneltime_usec_mask);
	mif_dt_read_u32 (np, "sbi_ap2cp_kerneltime_usec_pos",
			mbox->sbi_ap2cp_kerneltime_usec_pos);

	return ret;
}

static int parse_dt_iodevs_pdata(struct device *dev, struct device_node *np,
				 struct modem_data *pdata)
{
	struct device_node *child = NULL;
	size_t size = sizeof(struct modem_io_t) * pdata->num_iodevs;
	int i = 0;

	pdata->iodevs = devm_kzalloc(dev, size, GFP_KERNEL);
	if (!pdata->iodevs) {
		mif_err("iodevs: failed to alloc memory\n");
		return -ENOMEM;
	}

	for_each_child_of_node(np, child) {
		struct modem_io_t *iod;

		iod = &pdata->iodevs[i];

		mif_dt_read_string(child, "iod,name", iod->name);
		mif_dt_read_u32(child, "iod,id", iod->id);
		mif_dt_read_enum(child, "iod,format", iod->format);
		mif_dt_read_enum(child, "iod,io_type", iod->io_type);
		mif_dt_read_u32(child, "iod,links", iod->links);
		if (count_bits(iod->links) > 1)
			mif_dt_read_enum(child, "iod,tx_link", iod->tx_link);
		mif_dt_read_u32(child, "iod,attrs", iod->attrs);
		/* mif_dt_read_string(child, "iod,app", iod->app); */
		mif_dt_read_u32_noerr(child, "iod,max_tx_size",
				iod->ul_buffer_size);
		if (iod->attrs & IODEV_ATTR(ATTR_SBD_IPC)) {
			mif_dt_read_u32(child, "iod,ul_num_buffers",
					iod->ul_num_buffers);
			mif_dt_read_u32(child, "iod,ul_buffer_size",
					iod->ul_buffer_size);
			mif_dt_read_u32(child, "iod,dl_num_buffers",
					iod->dl_num_buffers);
			mif_dt_read_u32(child, "iod,dl_buffer_size",
					iod->dl_buffer_size);
		}

		if (iod->attrs & IODEV_ATTR(ATTR_OPTION_REGION))
			mif_dt_read_string(child, "iod,option_region",
					iod->option_region);

		i++;
	}

	return 0;
}

static struct modem_data *modem_if_parse_dt_pdata(struct device *dev)
{
	struct modem_data *pdata;
	struct device_node *iodevs = NULL;

	pdata = devm_kzalloc(dev, sizeof(struct modem_data), GFP_KERNEL);
	if (!pdata) {
		mif_err("modem_data: alloc fail\n");
		return ERR_PTR(-ENOMEM);
	}

	if (parse_dt_common_pdata(dev->of_node, pdata)) {
		mif_err("DT error: failed to parse common\n");
		goto error;
	}

	if (parse_dt_mbox_pdata(dev, dev->of_node, pdata)) {
		mif_err("DT error: failed to parse mbox\n");
		goto error;
	}

	iodevs = of_get_child_by_name(dev->of_node, "iodevs");
	if (!iodevs) {
		mif_err("DT error: failed to get child node\n");
		goto error;
	}

	if (parse_dt_iodevs_pdata(dev, iodevs, pdata)) {
		mif_err("DT error: failed to parse iodevs\n");
		goto error;
	}

	dev->platform_data = pdata;
	mif_info("DT parse complete!\n");
	return pdata;

error:
	if (pdata) {
		if (pdata->iodevs)
			devm_kfree(dev, pdata->iodevs);
		devm_kfree(dev, pdata);
	}
	return ERR_PTR(-EINVAL);
}

static const struct of_device_id sec_modem_match[] = {
	{ .compatible = "sec_modem,modem_pdata", },
	{},
};
MODULE_DEVICE_TABLE(of, sec_modem_match);

enum mif_sim_mode {
	MIF_SIM_NONE = 0,
	MIF_SIM_SINGLE,
	MIF_SIM_DUAL,
	MIF_SIM_TRIPLE,
};


static enum mif_sim_mode get_sim_mode(struct device_node *of_node)
{
	return MIF_SIM_SINGLE;
}

static ssize_t do_cp_crash_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	unsigned long flags;
	struct modem_ctl *mc = dev_get_drvdata(dev);
	spin_lock_irqsave(&mc->lock, flags);
	if (mc->bootd && atomic_read(&mc->bootd->opened) > 0)
		mc->bootd->modem_state_changed(mc->bootd, STATE_CRASH_EXIT);
	spin_unlock_irqrestore(&mc->lock, flags);
	return count;
}

static ssize_t modem_state_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct modem_ctl *mc = dev_get_drvdata(dev);
	return sprintf(buf, "%s\n", cp_state_str(mc->phone_state));
}

static DEVICE_ATTR_WO(do_cp_crash);
static DEVICE_ATTR_RO(modem_state);

static struct attribute *modem_attrs[] = {
	&dev_attr_do_cp_crash.attr,
	&dev_attr_modem_state.attr,
	NULL,
};
ATTRIBUTE_GROUPS(modem);

static int modem_probe(struct platform_device *pdev)
{
	int i;
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct modem_data *pdata;
	struct modem_shared *msd;
	struct modem_ctl *modemctl;
	struct io_device **iod;
	struct link_device *ld;
	enum mif_sim_mode sim_mode;
	bool dt_gcp, dt_ro;
	int err;

	mif_err("%s: +++ (%s)\n", pdev->name, CONFIG_OPTION_REGION);

	if (!np)
		return -ENODEV;

	/* the mailbox and the shared memory probe first */
	if (!mcu_ipc_ready(MCU_CP) || !shm_is_probed()) {
		mif_info("%s: waiting for mcu_ipc/shm_ipc\n", pdev->name);
		return -EPROBE_DEFER;
	}

	dt_gcp = of_property_read_bool(np, "samsung,crownlte-g-cp");
	dt_ro = of_property_read_bool(np, "samsung,crownlte-cp-readonly");

	pdata = modem_if_parse_dt_pdata(dev);
	if (IS_ERR(pdata)) {
		mif_err("MIF DT parse error!\n");
		return PTR_ERR(pdata);
	}

	msd = create_modem_shared_data(pdev);
	if (!msd) {
		mif_err("%s: msd == NULL\n", pdata->name);
		return -ENOMEM;
	}

	/* create_modemctl_device() reads the gate: it is set up first */
	modemctl = create_modemctl_device(pdev, msd, dt_gcp, dt_ro);
	if (!modemctl) {
		mif_err("%s: modemctl == NULL\n", pdata->name);
		return -ENOMEM;
	}

	/* create link device */
	/* support multi-link device */
	for (i = 0; i < LINKDEV_MAX; i++) {
		/* find matching link type */
		if (pdata->link_types & LINKTYPE(i)) {
			ld = call_link_init_func(pdev, i);
			if (!ld)
				return -ENOMEM;

			mif_err("%s: %s link created\n", pdata->name, ld->name);

			ld->link_type = i;
			ld->mc = modemctl;
			ld->msd = msd;

			list_add(&ld->list, &msd->link_dev_list);
		}
	}

	sim_mode = get_sim_mode(np);

	/* create io deivces and connect to modemctl device */
	iod = kcalloc(pdata->num_iodevs, sizeof(*iod), GFP_KERNEL);
	if (!iod)
		return -ENOMEM;
	for (i = 0; i < pdata->num_iodevs; i++) {
		if (sim_mode < MIF_SIM_DUAL &&
			pdata->iodevs[i].attrs & IODEV_ATTR(ATTR_DUALSIM))
			continue;

		if (pdata->iodevs[i].attrs & IODEV_ATTR(ATTR_OPTION_REGION)
			&& strncmp(pdata->iodevs[i].option_region,
					CONFIG_OPTION_REGION,
					strlen(pdata->iodevs[i].option_region)))
			continue;

		iod[i] = create_io_device(pdev, &pdata->iodevs[i], msd,
					  modemctl, pdata);
		if (!iod[i]) {
			mif_err("%s: iod[%d] == NULL\n", pdata->name, i);
			err = -ENOMEM;
			goto free_iod;
		}

		if (iod[i]->format == IPC_FMT || iod[i]->format == IPC_BOOT
			|| iod[i]->id == SIPC_CH_ID_CASS)
			list_add_tail(&iod[i]->list,
					&modemctl->modem_state_notify_list);

		err = attach_devices(iod[i], pdata->iodevs[i].tx_link);
		if (err) {
			mif_err("%s: attach %s failed (%d)\n", pdata->name,
				iod[i]->name, err);
			goto free_iod;
		}
	}

	platform_set_drvdata(pdev, modemctl);

	kfree(iod);

	if (sysfs_create_groups(&dev->kobj, modem_groups))
		mif_err("failed to create modem groups node\n");

	/* read-only snapshot of the CP/PMU/mailbox state (M0, and M1 before arming) */
	if (dt_ro || modemctl->gate.armed)
		ss310ap_readonly_discovery(modemctl);

	if (mg_hw_allowed(&modemctl->gate)) {
		err = mcu_ipc_arm(MCU_CP);
		if (err) {
			/* the CP stays unbootable: refuse everything from now on */
			mif_err("%s: mailbox arm failed (%d): G-CP closed\n",
				pdev->name, err);
			modemctl->gate.armed = false;
		}
	}

	mif_err("%s: --- G-CP %s%s\n", pdev->name,
		modemctl->gate.armed ? "ARMED (trial DTB)" : "closed",
		modemctl->gate.readonly ? ", read-only discovery (M0)" : "");
	return 0;

free_iod:
	for (i = 0; i < pdata->num_iodevs; i++) {
		if (iod[i])
			sipc5_deinit_io_device(iod[i]);
	}
	kfree(iod);

	mif_err("%s: xxx\n", pdev->name);
	return err;
}

/*
 * Reboot and power-off: stop a CP this boot powered, before the G-POWEROFF
 * sys-off handlers run (device shutdown precedes them), so no CP traffic
 * (NV writes through rild included) is cut mid-way by the reset.
 */
static void modem_shutdown(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct modem_ctl *mc = dev_get_drvdata(dev);

	if (!mc)
		return;
	mc->ops.modem_shutdown(mc);
	mc->phone_state = STATE_OFFLINE;

	mif_err("%s\n", mc->name);
}

/* PDA_ACTIVE and the kernel time, as 4.9, for a CP this boot powered */
static void modem_tell_cp_pm(struct modem_ctl *mc, bool active)
{
	struct modem_mbox *mbox = mc->mdm_data->mbx;
	struct utc_time t;

	get_utc_time(&t);
	mif_err("time = %d.%d\n", t.sec + (t.min * 60), t.us);
	mbox_update_value(MCU_CP, mbox->mbx_ap2cp_kerneltime,
			t.sec + (t.min * 60),
			mbox->sbi_ap2cp_kerneltime_sec_mask,
			mbox->sbi_ap2cp_kerneltime_sec_pos);
	mbox_update_value(MCU_CP, mbox->mbx_ap2cp_kerneltime, t.us,
			mbox->sbi_ap2cp_kerneltime_usec_mask,
			mbox->sbi_ap2cp_kerneltime_usec_pos);

	mif_err("%s: pda_active:%d\n", mc->name, active);
	mbox_update_value(MCU_CP, mc->mbx_ap_status, active ? 1 : 0,
			mc->sbi_pda_active_mask, mc->sbi_pda_active_pos);
	mbox_set_interrupt(MCU_CP, mc->int_pda_active);
}

static int modem_suspend(struct device *pdev)
{
	struct modem_ctl *mc = dev_get_drvdata(pdev);

	if (!mc || !mg_cp_stop_needed(&mc->gate))
		return 0;

	modem_tell_cp_pm(mc, false);
	mif_err("%s\n", mc->name);
	set_wakeup_packet_log(true);

	return 0;
}

static int modem_resume(struct device *pdev)
{
	struct modem_ctl *mc = dev_get_drvdata(pdev);

	if (!mc || !mg_cp_stop_needed(&mc->gate))
		return 0;

	set_wakeup_packet_log(false);
	modem_tell_cp_pm(mc, true);
	mif_err("%s\n", mc->name);

	return 0;
}

static const struct dev_pm_ops modem_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(modem_suspend, modem_resume)
};

static struct platform_driver modem_driver = {
	.probe = modem_probe,
	.shutdown = modem_shutdown,
	.driver = {
		.name = "mif_sipc5",
		.pm = &modem_pm_ops,
		.suppress_bind_attrs = true,
		.of_match_table = sec_modem_match,
	},
};

module_platform_driver(modem_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Samsung Modem Interface Driver");
