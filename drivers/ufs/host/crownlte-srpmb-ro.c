// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte TEE R1: read-only RPMB relay for the Trustonic secure world.
 *
 * The Note9 secure world reaches the UFS RPMB well-known LU only through
 * the normal world: Samsung LDFW srpmb_fw (behind the Kinibi sec driver)
 * writes a request into a shared buffer (WSM), raises SPI 460, and polls
 * the buffer's status word. 4.9 served this in drivers/scsi/scsi_srpmb.c
 * (WSM registered with SMC 0x82003811 at UFS LUN 1 probe) and the SCSI
 * SECURITY PROTOCOL path of drivers/scsi/scsi_ioctl.c. Without the relay the
 * secure world cannot read its anti-rollback records and refuses every
 * versioned blob with MCP 32 DOWNGRADE_NOT_AUTHORIZED
 * (Documentation/crownlte/tee-r1.md).
 *
 * This port serves READS ONLY, and the read-only property is structural:
 *  - The request policy is crownlte-srpmb-ro-policy.h: only WSM type 3
 *    (READ_DATA) whose first frame is an Authenticated Data Read (0x0004)
 *    and whose answer length is 512..16384 in whole frames is served.
 *    Everything else gets the 4.9 error status for that request and no
 *    SCSI command at all.
 *  - There is no write path to switch on. The driver has exactly two SCSI
 *    data commands: srpmb_ro_send_read_request() sends SECURITY PROTOCOL
 *    OUT of the driver's private 512-byte copy of the frame, fixed length,
 *    after re-checking that the copy is 0x0004; srpmb_ro_receive() sends
 *    SECURITY PROTOCOL IN. Unlike 4.9 there is no WRITE_DATA or
 *    GET_WRITE_COUNTER handler, no result-read (0x0005) frame builder, and
 *    the shared buffer is never handed to the SCSI layer.
 *  - Independently, the UFS read-only guard (ufshcd-readonly.h,
 *    ufshcd_rpmb_read_command()) passes SECURITY PROTOCOL only to the RPMB
 *    W-LUN, only for commands this driver tagged (SCMD_CROWNLTE_RPMB_RO),
 *    and for OUT only when the payload in the scatterlist about to be DMAed
 *    is a 0x0004 frame.
 *
 * Every request is logged (sequence number, decision, frame type, address,
 * block count, length; never nonce, MAC or data) and counted; sysfs "stats"
 * shows the counters, "ready" becomes 1 after the WSM registration. Counter
 * levels (Sol R1-S2): out_sent/in_sent count logical commands (one
 * scsi_execute_cmd() each); the guard's *_checked count validated queue
 * attempts (requeues and retries are validated again) and *_submitted the
 * commands actually handed to the controller.
 * DT: "samsung,ufs-srpmb-ro", disabled except in the TEE R1 trial DTBs.
 */

#include <linux/arm-smccc.h>
#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/iommu.h>
#include <linux/irq.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <scsi/scsi.h>
#include <scsi/scsi_cmnd.h>
#include <scsi/scsi_device.h>
#include <scsi/scsi_host.h>
#include <scsi/scsi_proto.h>
#include <ufs/ufs.h>
#include <ufs/ufshcd.h>
#include <linux/crownlte-tee-r1.h>

#include "crownlte-srpmb-ro-policy.h"

/* 4.9 include/linux/smc.h SMC_SRPMB_WSM: (WSM physical address, GIC hwirq) */
#define SRPMB_RO_SMC_WSM	0x82003811
/* SCSI LUN of the UFS RPMB W-LUN (0xC4): 0xC144 */
#define SRPMB_RO_SCSI_WLUN	(SCSI_W_LUN_BASE | \
				 (UFS_UPIU_RPMB_WLUN & UFS_UPIU_MAX_UNIT_NUM_ID))
/* 4.9 scsi_srpmb.c/scsi_ioctl.c: START_STOP_TIMEOUT, NORMAL_RETRIES */
#define SRPMB_RO_TIMEOUT	(60 * HZ)
#define SRPMB_RO_RETRIES	5
#define SRPMB_RO_ATTACH_POLL_MS	500

/* 4.9 Rpmb_Req (include/scsi/scsi_ioctl.h); layout shared with the SWd */
struct srpmb_ro_wsm {
	u32 cmd;
	u32 status_flag;
	u32 type;
	u32 data_len;
	u32 inlen;
	u32 outlen;
	u8 rpmb_data[];
};

#define SRPMB_RO_WSM_SIZE	(sizeof(struct srpmb_ro_wsm) + SRPMB_RO_WSM_DATA_SIZE)
/* 4.9 SCSI_IOCTL_SECURITY_PROTOCOL_IN/OUT, mirrored into wsm->cmd as 4.9 did */
#define SRPMB_RO_WSM_CMD_IN	7
#define SRPMB_RO_WSM_CMD_OUT	8

enum srpmb_ro_state {
	SRPMB_RO_WAITING,	/* for the UFS RPMB W-LUN */
	SRPMB_RO_READY,		/* WSM registered, serving reads */
	SRPMB_RO_FAILED,
};

struct srpmb_ro {
	struct device *dev;
	struct platform_device *ufs_pdev;
	struct scsi_device *sdev;	/* RPMB W-LUN; reference held */
	struct srpmb_ro_wsm *wsm;	/* shared with the SWd */
	dma_addr_t wsm_pa;
	u8 *out_frame;			/* private copy of the request frame */
	u8 *in_buf;			/* private answer buffer */
	int irq;
	unsigned long hwirq;
	struct workqueue_struct *wq;
	struct work_struct work;
	struct delayed_work attach_work;
	struct notifier_block pm_nb;
	struct wakeup_source *ws;
	spinlock_t lock;		/* status_flag writes (4.9) */
	enum srpmb_ro_state state;
	const char *fail_reason;
	unsigned long smc_ret;
	bool suspended;
	bool wait_logged;
	unsigned int seq;
	atomic_t irqs;
	atomic_t reads_ok;
	atomic_t reads_failed;
	atomic_t out_sent;		/* logical SECURITY PROTOCOL OUT (0x0004 frames) */
	atomic_t in_sent;		/* logical SECURITY PROTOCOL IN */
	atomic_t suspended_busy;	/* requests answered FAIL_SUSPEND */
	atomic_t decisions[SRPMB_RO_NR_DECISIONS];
};

static void srpmb_ro_set_status(struct srpmb_ro *s, u32 status)
{
	unsigned long flags;

	/* frame data and header fields reach memory before the status */
	wmb();
	spin_lock_irqsave(&s->lock, flags);
	WRITE_ONCE(s->wsm->status_flag, status);
	spin_unlock_irqrestore(&s->lock, flags);
}

/*
 * The one SCSI executor. @out selects which of the two fixed buffers is
 * used: OUT is always the private 512-byte frame copy, IN the private answer
 * buffer. Commands are tagged for the UFS guard's RPMB read exception.
 */
static int srpmb_ro_exec(struct srpmb_ro *s, bool out, u32 len)
{
	struct scsi_sense_hdr sshdr = {};
	struct scsi_failure failure_defs[] = {
		{
			.sense = UNIT_ATTENTION,
			.asc = SCMD_FAILURE_ASC_ANY,
			.ascq = SCMD_FAILURE_ASCQ_ANY,
			.allowed = 3,
			.result = SAM_STAT_CHECK_CONDITION,
		},
		{}
	};
	struct scsi_failures failures = {
		.failure_definitions = failure_defs,
	};
	int resid = 0;
	const struct scsi_exec_args args = {
		.sshdr = &sshdr,
		.failures = &failures,
		.resid = &resid,
		.scmd_flags = SCMD_CROWNLTE_RPMB_RO,
	};
	u8 cdb[12];
	int ret;

	srpmb_ro_cdb(cdb, out, len);
	ret = scsi_autopm_get_device(s->sdev);
	if (ret)
		return ret < 0 ? ret : -EIO;
	ret = scsi_execute_cmd(s->sdev, cdb, out ? REQ_OP_DRV_OUT : REQ_OP_DRV_IN,
			       out ? s->out_frame : s->in_buf, len,
			       SRPMB_RO_TIMEOUT, SRPMB_RO_RETRIES, &args);
	scsi_autopm_put_device(s->sdev);
	if (ret)
		dev_warn(s->dev, "SECURITY PROTOCOL %s %u: result %d (sense %x/%02x/%02x)\n",
			 out ? "OUT" : "IN", len, ret, sshdr.sense_key,
			 sshdr.asc, sshdr.ascq);
	else if (resid)
		dev_info(s->dev, "SECURITY PROTOCOL IN %u: residual %d\n", len, resid);
	return ret ? (ret < 0 ? ret : -EIO) : 0;
}

/* SECURITY PROTOCOL OUT of the private request frame: an RPMB read request. */
static int srpmb_ro_send_read_request(struct srpmb_ro *s)
{
	/* the copy the caller classified, re-checked here: never anything else */
	if (WARN_ON_ONCE(srpmb_ro_frame(s->out_frame).req != SRPMB_RO_REQ_AUTH_READ))
		return -EPERM;
	atomic_inc(&s->out_sent);
	return srpmb_ro_exec(s, true, SRPMB_RO_FRAME_SIZE);
}

/* SECURITY PROTOCOL IN of @len bytes into the private answer buffer. */
static int srpmb_ro_receive(struct srpmb_ro *s, u32 len)
{
	if (WARN_ON_ONCE(len < SRPMB_RO_FRAME_SIZE || len > SRPMB_RO_MAX_READ_LEN ||
			 len % SRPMB_RO_FRAME_SIZE))
		return -EINVAL;
	memset(s->in_buf, 0, len);
	atomic_inc(&s->in_sent);
	return srpmb_ro_exec(s, false, len);
}

/* 4.9 READ_DATA, with the WSM side effects 4.9 had (cmd/outlen/inlen). */
static u32 srpmb_ro_serve_read(struct srpmb_ro *s, u32 len)
{
	struct srpmb_ro_wsm *wsm = s->wsm;

	WRITE_ONCE(wsm->cmd, SRPMB_RO_WSM_CMD_OUT);
	WRITE_ONCE(wsm->outlen, SRPMB_RO_FRAME_SIZE);
	if (srpmb_ro_send_read_request(s))
		return SRPMB_RO_ST_READ_OUT_ERROR;

	memset(wsm->rpmb_data, 0, len);
	WRITE_ONCE(wsm->cmd, SRPMB_RO_WSM_CMD_IN);
	WRITE_ONCE(wsm->inlen, len);
	if (srpmb_ro_receive(s, len))
		return SRPMB_RO_ST_READ_IN_ERROR;

	memcpy(wsm->rpmb_data, s->in_buf, len);
	return SRPMB_RO_ST_PASSED;
}

static void srpmb_ro_work(struct work_struct *work)
{
	struct srpmb_ro *s = container_of(work, struct srpmb_ro, work);
	struct srpmb_ro_wsm *wsm = s->wsm;
	struct srpmb_ro_frame_info fi;
	enum srpmb_ro_decision d;
	unsigned int seq;
	u32 type, len, st;

	__pm_stay_awake(s->ws);
	seq = ++s->seq;

	/* one snapshot of the header, one private copy of the first frame */
	type = READ_ONCE(wsm->type);
	len = READ_ONCE(wsm->data_len);
	/* the SWd wrote the frame before the header it raised SPI 460 for */
	rmb();
	memcpy(s->out_frame, wsm->rpmb_data, SRPMB_RO_FRAME_SIZE);
	fi = srpmb_ro_frame(s->out_frame);

	if (READ_ONCE(s->suspended)) {
		atomic_inc(&s->suspended_busy);
		dev_warn(s->dev, "#%u suspended: wsm type %u frame 0x%04x addr 0x%04x not served\n",
			 seq, type, fi.req, fi.addr);
		srpmb_ro_set_status(s, SRPMB_RO_ST_FAIL_SUSPEND);
		crownlte_tee_r1_stop("rpmb relay", "request during system suspend");
		goto out;
	}

	d = srpmb_ro_classify(type, len, s->out_frame);
	atomic_inc(&s->decisions[d]);
	if (d != SRPMB_RO_SERVE_READ) {
		st = srpmb_ro_refusal_status(d);
		dev_warn(s->dev,
			 "#%u REFUSED %s: wsm type %u frame 0x%04x addr 0x%04x blocks %u len %u -> status 0x%x\n",
			 seq, srpmb_ro_decision_name(d), type, fi.req, fi.addr,
			 fi.count, len, st);
		srpmb_ro_set_status(s, st);
		/* TEE R1 sticky STOP: nothing new opens after a refusal */
		crownlte_tee_r1_stop("rpmb relay refused", srpmb_ro_decision_name(d));
		goto out;
	}

	st = srpmb_ro_serve_read(s, len);
	if (st == SRPMB_RO_ST_PASSED)
		atomic_inc(&s->reads_ok);
	else
		atomic_inc(&s->reads_failed);
	dev_info(s->dev, "#%u read addr 0x%04x blocks %u len %u: %s (status 0x%x)\n",
		 seq, fi.addr, fi.count, len,
		 st == SRPMB_RO_ST_PASSED ? "ok" : "FAILED", st);
	srpmb_ro_set_status(s, st);
	if (st != SRPMB_RO_ST_PASSED)
		crownlte_tee_r1_stop("rpmb relay", "read failed");
out:
	__pm_relax(s->ws);
}

static irqreturn_t srpmb_ro_irq(int irq, void *arg)
{
	struct srpmb_ro *s = arg;

	atomic_inc(&s->irqs);
	srpmb_ro_set_status(s, SRPMB_RO_ST_IN_PROGRESS);
	queue_work(s->wq, &s->work);
	return IRQ_HANDLED;
}

/* 4.9 srpmb_suspend_notifier semantics */
static int srpmb_ro_pm_notifier(struct notifier_block *nb, unsigned long event,
				void *unused)
{
	struct srpmb_ro *s = container_of(nb, struct srpmb_ro, pm_nb);

	switch (event) {
	case PM_HIBERNATION_PREPARE:
	case PM_SUSPEND_PREPARE:
	case PM_RESTORE_PREPARE:
		WRITE_ONCE(s->suspended, true);
		flush_workqueue(s->wq);
		srpmb_ro_set_status(s, SRPMB_RO_ST_FAIL_SUSPEND);
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
		WRITE_ONCE(s->suspended, false);
		srpmb_ro_set_status(s, 0);
		break;
	default:
		break;
	}
	return NOTIFY_DONE;
}

/* 4.9 wlun_clr_uac: one REQUEST SENSE on the RPMB W-LUN (guard: allowed) */
static void srpmb_ro_clear_ua(struct srpmb_ro *s)
{
	static const u8 cdb[6] = { REQUEST_SENSE, 0, 0, 0, 18, 0 };
	int ret;

	ret = scsi_autopm_get_device(s->sdev);
	if (ret) {
		dev_warn(s->dev, "REQUEST SENSE: runtime resume %d\n", ret);
		return;
	}
	ret = scsi_execute_cmd(s->sdev, cdb, REQ_OP_DRV_IN, s->in_buf, 18,
			       SRPMB_RO_TIMEOUT, SRPMB_RO_RETRIES, NULL);
	scsi_autopm_put_device(s->sdev);
	dev_info(s->dev, "REQUEST SENSE on the RPMB W-LUN: %d\n", ret);
}

static void srpmb_ro_fail(struct srpmb_ro *s, const char *why)
{
	s->fail_reason = why;
	WRITE_ONCE(s->state, SRPMB_RO_FAILED);
	dev_err(s->dev, "not serving: %s\n", why);
}

static void srpmb_ro_go_live(struct srpmb_ro *s)
{
	struct arm_smccc_res res;
	int ret;

	srpmb_ro_clear_ua(s);

	ret = request_irq(s->irq, srpmb_ro_irq, IRQF_TRIGGER_RISING,
			  dev_name(s->dev), s);
	if (ret) {
		dev_err(s->dev, "request_irq %d: %d\n", s->irq, ret);
		srpmb_ro_fail(s, "irq");
		return;
	}
	s->pm_nb.notifier_call = srpmb_ro_pm_notifier;
	ret = register_pm_notifier(&s->pm_nb);
	if (ret) {
		free_irq(s->irq, s);
		srpmb_ro_fail(s, "pm notifier");
		return;
	}

	/* runtime registration, redone every boot (4.9 at UFS LUN 1 probe) */
	arm_smccc_smc(SRPMB_RO_SMC_WSM, s->wsm_pa, s->hwirq, 0, 0, 0, 0, 0, &res);
	s->smc_ret = res.a0;
	if (res.a0) {
		dev_err(s->dev, "WSM registration SMC 0x%x returned 0x%lx\n",
			SRPMB_RO_SMC_WSM, res.a0);
		unregister_pm_notifier(&s->pm_nb);
		free_irq(s->irq, s);
		/* the WSM stays allocated: never free memory offered to the SWd */
		srpmb_ro_fail(s, "smc");
		return;
	}
	WRITE_ONCE(s->state, SRPMB_RO_READY);
	dev_info(s->dev, "ready: WSM %pad (%zu bytes) hwirq %lu registered, reads only (Authenticated Data Read 0x0004)\n",
		 &s->wsm_pa, SRPMB_RO_WSM_SIZE, s->hwirq);
}

static void srpmb_ro_attach_work(struct work_struct *work)
{
	struct srpmb_ro *s = container_of(to_delayed_work(work), struct srpmb_ro,
					  attach_work);
	struct device *udev = &s->ufs_pdev->dev;
	struct scsi_device *sdev = NULL;
	struct ufs_hba *hba;

	if (device_trylock(udev)) {
		hba = device_is_bound(udev) ? dev_get_drvdata(udev) : NULL;
		if (hba && hba->dev == udev && hba->host)
			sdev = scsi_device_lookup(hba->host, 0, 0, SRPMB_RO_SCSI_WLUN);
		device_unlock(udev);
	}
	if (sdev && sdev->sdev_state != SDEV_RUNNING) {
		scsi_device_put(sdev);
		sdev = NULL;
	}
	if (!sdev) {
		if (!s->wait_logged) {
			s->wait_logged = true;
			dev_info(s->dev, "waiting for the UFS RPMB W-LUN (%s)\n",
				 dev_name(udev));
		}
		schedule_delayed_work(&s->attach_work,
				      msecs_to_jiffies(SRPMB_RO_ATTACH_POLL_MS));
		return;
	}
	WRITE_ONCE(s->sdev, sdev);
	dev_info(s->dev, "RPMB W-LUN %s found\n", dev_name(&sdev->sdev_gendev));
	srpmb_ro_go_live(s);
}

static const char *const srpmb_ro_state_names[] = {
	[SRPMB_RO_WAITING] = "waiting",
	[SRPMB_RO_READY] = "ready",
	[SRPMB_RO_FAILED] = "failed",
};

static ssize_t state_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct srpmb_ro *s = dev_get_drvdata(dev);
	enum srpmb_ro_state st = READ_ONCE(s->state);

	if (st == SRPMB_RO_FAILED)
		return sysfs_emit(buf, "failed: %s\n", s->fail_reason);
	return sysfs_emit(buf, "%s\n", srpmb_ro_state_names[st]);
}
static DEVICE_ATTR_RO(state);

static ssize_t ready_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct srpmb_ro *s = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(s->state) == SRPMB_RO_READY);
}
static DEVICE_ATTR_RO(ready);

static ssize_t stats_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct srpmb_ro *s = dev_get_drvdata(dev);
	struct scsi_device *sdev = READ_ONCE(s->sdev);
	struct ufs_hba *hba = sdev ? shost_priv(sdev->host) : NULL;
	unsigned int refused = 0;
	int i;

	for (i = 1; i < SRPMB_RO_NR_DECISIONS; i++)
		refused += atomic_read(&s->decisions[i]);
#define D(x) atomic_read(&s->decisions[SRPMB_RO_##x])
	return sysfs_emit(buf,
		"irqs=%d served=%d reads_ok=%d reads_failed=%d out_sent=%d in_sent=%d "
		"refused=%u wsm_counter=%d wsm_write=%d wsm_unknown=%d read_len=%d "
		"frame_key=%d frame_counter=%d frame_write=%d frame_result=%d "
		"frame_config=%d frame_other=%d suspended=%d "
		"guard_out_checked=%d guard_in_checked=%d guard_refused=%d "
		"guard_out_submitted=%d guard_in_submitted=%d\n",
		atomic_read(&s->irqs), D(SERVE_READ), atomic_read(&s->reads_ok),
		atomic_read(&s->reads_failed), atomic_read(&s->out_sent),
		atomic_read(&s->in_sent), refused,
		D(REFUSE_WSM_COUNTER), D(REFUSE_WSM_WRITE), D(REFUSE_WSM_UNKNOWN),
		D(REFUSE_READ_LEN), D(REFUSE_FRAME_KEY), D(REFUSE_FRAME_COUNTER),
		D(REFUSE_FRAME_WRITE), D(REFUSE_FRAME_RESULT),
		D(REFUSE_FRAME_CONFIG), D(REFUSE_FRAME_OTHER),
		atomic_read(&s->suspended_busy),
		hba ? atomic_read(&hba->crownlte_rpmb_out_checked) : -1,
		hba ? atomic_read(&hba->crownlte_rpmb_in_checked) : -1,
		hba ? atomic_read(&hba->crownlte_rpmb_refused) : -1,
		hba ? atomic_read(&hba->crownlte_rpmb_out_submitted) : -1,
		hba ? atomic_read(&hba->crownlte_rpmb_in_submitted) : -1);
#undef D
}
static DEVICE_ATTR_RO(stats);

static struct attribute *srpmb_ro_attrs[] = {
	&dev_attr_state.attr,
	&dev_attr_ready.attr,
	&dev_attr_stats.attr,
	NULL
};
ATTRIBUTE_GROUPS(srpmb_ro);

static phys_addr_t srpmb_ro_cpu_phys(void *va)
{
	if (is_vmalloc_addr(va))
		return page_to_phys(vmalloc_to_page(va)) + offset_in_page(va);
	return virt_to_phys(va);
}

static int srpmb_ro_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *ufs_np;
	struct irq_data *irqd;
	struct srpmb_ro *s;
	int i;

	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->dev = dev;
	spin_lock_init(&s->lock);
	for (i = 0; i < SRPMB_RO_NR_DECISIONS; i++)
		atomic_set(&s->decisions[i], 0);

	ufs_np = of_parse_phandle(dev->of_node, "samsung,ufs", 0);
	if (!ufs_np)
		return dev_err_probe(dev, -EINVAL, "no samsung,ufs phandle\n");
	s->ufs_pdev = of_find_device_by_node(ufs_np);
	of_node_put(ufs_np);
	if (!s->ufs_pdev)
		return dev_err_probe(dev, -EPROBE_DEFER, "UFS device not created yet\n");

	s->irq = platform_get_irq(pdev, 0);
	if (s->irq < 0) {
		put_device(&s->ufs_pdev->dev);
		return s->irq;
	}
	irqd = irq_get_irq_data(s->irq);
	if (!irqd) {
		put_device(&s->ufs_pdev->dev);
		return dev_err_probe(dev, -EINVAL, "no irq_data\n");
	}
	s->hwirq = irqd_to_hwirq(irqd);

	if (device_iommu_mapped(dev)) {
		put_device(&s->ufs_pdev->dev);
		return dev_err_probe(dev, -EINVAL, "WSM must not sit behind an IOMMU\n");
	}
	s->wsm = dma_alloc_coherent(dev, SRPMB_RO_WSM_SIZE, &s->wsm_pa, GFP_KERNEL);
	if (!s->wsm) {
		put_device(&s->ufs_pdev->dev);
		return -ENOMEM;
	}
	/* the SWd gets a physical address: the DMA handle must be one */
	if (srpmb_ro_cpu_phys(s->wsm) != s->wsm_pa) {
		dma_free_coherent(dev, SRPMB_RO_WSM_SIZE, s->wsm, s->wsm_pa);
		put_device(&s->ufs_pdev->dev);
		return dev_err_probe(dev, -EINVAL, "WSM DMA handle is not its physical address\n");
	}

	s->out_frame = devm_kzalloc(dev, SRPMB_RO_FRAME_SIZE, GFP_KERNEL);
	s->in_buf = devm_kzalloc(dev, SRPMB_RO_MAX_READ_LEN, GFP_KERNEL);
	s->wq = alloc_workqueue("srpmb_wq", WQ_MEM_RECLAIM | WQ_UNBOUND | WQ_HIGHPRI, 1);
	s->ws = wakeup_source_register(dev, "srpmb");
	if (!s->out_frame || !s->in_buf || !s->wq || !s->ws) {
		if (s->ws)
			wakeup_source_unregister(s->ws);
		if (s->wq)
			destroy_workqueue(s->wq);
		dma_free_coherent(dev, SRPMB_RO_WSM_SIZE, s->wsm, s->wsm_pa);
		put_device(&s->ufs_pdev->dev);
		return -ENOMEM;
	}
	INIT_WORK(&s->work, srpmb_ro_work);
	INIT_DELAYED_WORK(&s->attach_work, srpmb_ro_attach_work);
	platform_set_drvdata(pdev, s);

	dev_info(dev, "TEE R1 read-only RPMB relay: SPI hwirq %lu, UFS %s; serves Authenticated Data Read (0x0004) only, refuses every other request\n",
		 s->hwirq, dev_name(&s->ufs_pdev->dev));
	schedule_delayed_work(&s->attach_work, 0);
	return 0;
}

static const struct of_device_id srpmb_ro_of_match[] = {
	{ .compatible = "samsung,ufs-srpmb-ro" },
	{ }
};

static struct platform_driver srpmb_ro_driver = {
	.probe = srpmb_ro_probe,
	.driver = {
		.name = "crownlte-srpmb-ro",
		.of_match_table = srpmb_ro_of_match,
		.dev_groups = srpmb_ro_groups,
		/* no remove(): the WSM registration with the SWd cannot be undone */
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(srpmb_ro_driver);
