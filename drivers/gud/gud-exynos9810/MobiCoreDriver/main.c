/*
 * Copyright (c) 2013-2016 TRUSTONIC LIMITED
 * All Rights Reserved.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 */

#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/module.h>
#include <linux/cdev.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/reboot.h>
#include <linux/suspend.h>
#include <linux/kthread.h>
#include <linux/namei.h>
#include <linux/fs.h>
#include <linux/workqueue.h>
#include <linux/timekeeping.h>
#include <crypto/sha2.h>		/* sha256(): T3 blob guard */

#include "public/mc_user.h"
#include "public/mc_admin.h"	/* MC_ADMIN_DEVNODE */
#include "public/mc_linux_api.h"

#include "platform.h"		/* MC_PM_RUNTIME */
#include "main.h"
#include "fastcall.h"
#include "arm.h"
#include "mmu.h"
#include "scheduler.h"
#include "pm.h"
#include "logging.h"
#include "admin.h"
#include "user.h"
#include "mcp.h"
#include "iwp.h"
#include "nq.h"
#include "client.h"

#include "build_tag.h"
#define MC_DEVICE_PROPNAME     "samsung,exynos-tee"

/* Define a MobiCore device structure for use with dev_debug() etc */
static struct device_driver driver = {
	.name = "Trustonic"
};

static struct device device = {
	.driver = &driver
};

struct mc_device_ctx g_ctx = {
	.mcd = &device
};

static struct {
	/* TEE start return code */
	struct mutex start_mutex;
	/* TEE start return code */
	int start_ret;
#ifdef MC_PM_RUNTIME
	/* Whether hibernation succeeded */
	bool did_hibernate;
	/* Reboot notifications */
	struct notifier_block reboot_notifier;
	/* PM notifications */
	struct notifier_block pm_notifier;
#endif
	/* Devices */
	dev_t device;
	struct class *class;
	/* Admin device */
	struct cdev admin_cdev;
	/* User device */
	dev_t user_dev;
	struct cdev user_cdev;
	/* Debug counters */
	struct mutex struct_counters_buf_mutex;
	char struct_counters_buf[256];
	int struct_counters_buf_len;
	/* crownlte: start bookkeeping for the boot self-test (NWd only) */
	bool tee_started;
	bool admin_dev_ok;
	bool user_dev_ok;
	const char *start_stage;
	s64 start_begin_ms;
	s64 start_end_ms;
	int core_switch_ret;
	struct task_struct *start_thread;
	struct delayed_work selftest_work;
	u32 selftest_ms;
} main_ctx;

static inline s64 mc_uptime_ms(void)
{
	return ktime_to_ms(ktime_get_boottime());
}

static inline void mc_set_start_stage(const char *stage)
{
	WRITE_ONCE(main_ctx.start_stage, stage);
}

bool mc_tee_started(void)
{
	/* Pairs with smp_store_release() in mobicore_start() */
	return smp_load_acquire(&main_ctx.tee_started);
}

static int mobicore_start(void);
static void mobicore_stop(void);

int kasnprintf(struct kasnprintf_buf *buf, const char *fmt, ...)
{
	va_list args;
	int max_size = buf->size - buf->off;
	int i;

	va_start(args, fmt);
	i = vsnprintf(buf->buf + buf->off, max_size, fmt, args);
	if (i >= max_size) {
		int new_size = PAGE_ALIGN(buf->size + i + 1);
		char *new_buf = krealloc(buf->buf, new_size, buf->gfp);

		if (!new_buf) {
			i = -ENOMEM;
		} else {
			buf->buf = new_buf;
			buf->size = new_size;
			max_size = buf->size - buf->off;
			i = vsnprintf(buf->buf + buf->off, max_size, fmt, args);
		}
	}

	if (i > 0)
		buf->off += i;

	va_end(args);
	return i;
}

static inline void kasnprintf_buf_reset(struct kasnprintf_buf *buf)
{
	kfree(buf->buf);
	buf->buf = NULL;
	buf->size = 0;
	buf->off = 0;
}

ssize_t debug_generic_read(struct file *file, char __user *user_buf,
			   size_t count, loff_t *ppos,
			   int (*function)(struct kasnprintf_buf *buf))
{
	struct kasnprintf_buf *buf = file->private_data;
	int ret = 0;

	mutex_lock(&buf->mutex);
	/* Add/update buffer */
	if (!*ppos) {
		kasnprintf_buf_reset(buf);
		ret = function(buf);
		if (ret < 0) {
			kasnprintf_buf_reset(buf);
			goto end;
		}
	}

	ret = simple_read_from_buffer(user_buf, count, ppos, buf->buf,
				      buf->off);

end:
	mutex_unlock(&buf->mutex);
	return ret;
}

int debug_generic_open(struct inode *inode, struct file *file)
{
	struct kasnprintf_buf *buf;

	file->private_data = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!file->private_data)
		return -ENOMEM;

	buf = file->private_data;
	mutex_init(&buf->mutex);
	buf->gfp = GFP_KERNEL;
	return 0;
}

int debug_generic_release(struct inode *inode, struct file *file)
{
	struct kasnprintf_buf *buf = file->private_data;

	if (!buf)
		return 0;

	kasnprintf_buf_reset(buf);
	kfree(buf);
	return 0;
}

static ssize_t debug_structs_read(struct file *file, char __user *user_buf,
				  size_t count, loff_t *ppos)
{
	return debug_generic_read(file, user_buf, count, ppos,
				  clients_debug_structs);
}

static const struct file_operations mc_debug_structs_ops = {
	.read = debug_structs_read,
	.llseek = default_llseek,
	.open = debug_generic_open,
	.release = debug_generic_release,
};

static ssize_t debug_struct_counters_read(struct file *file,
					  char __user *user_buf,
					  size_t count, loff_t *ppos)
{
	if (!*ppos) {
		int ret;

		mutex_lock(&main_ctx.struct_counters_buf_mutex);
		ret = snprintf(main_ctx.struct_counters_buf,
			       sizeof(main_ctx.struct_counters_buf),
			       "clients:  %d\n"
			       "cbufs:    %d\n"
			       "cwsms:    %d\n"
			       "sessions: %d\n"
			       "swsms:    %d\n"
			       "mmus:     %d\n"
			       "maps:     %d\n"
			       "slots:    %d\n",
			       atomic_read(&g_ctx.c_clients),
			       atomic_read(&g_ctx.c_cbufs),
			       atomic_read(&g_ctx.c_cwsms),
			       atomic_read(&g_ctx.c_sessions),
			       atomic_read(&g_ctx.c_wsms),
			       atomic_read(&g_ctx.c_mmus),
			       atomic_read(&g_ctx.c_maps),
			       atomic_read(&g_ctx.c_slots));
		mutex_unlock(&main_ctx.struct_counters_buf_mutex);
		if (ret > 0)
			main_ctx.struct_counters_buf_len = ret;
	}

	return simple_read_from_buffer(user_buf, count, ppos,
				       main_ctx.struct_counters_buf,
				       main_ctx.struct_counters_buf_len);
}

static const struct file_operations mc_debug_struct_counters_ops = {
	.read = debug_struct_counters_read,
	.llseek = default_llseek,
};

static inline int device_user_init(void)
{
	struct device *dev;
	int ret = 0;

	main_ctx.user_dev = MKDEV(MAJOR(main_ctx.device), 1);
	/* Create the user node */
	mc_user_init(&main_ctx.user_cdev);
	ret = cdev_add(&main_ctx.user_cdev, main_ctx.user_dev, 1);
	if (ret) {
		mc_dev_err("user cdev_add failed");
		return ret;
	}

	main_ctx.user_cdev.owner = THIS_MODULE;
	dev = device_create(main_ctx.class, NULL, main_ctx.user_dev, NULL,
			    MC_USER_DEVNODE);
	if (IS_ERR(dev)) {
		cdev_del(&main_ctx.user_cdev);
		mc_dev_err("user device_create failed");
		return PTR_ERR(dev);
	}
	main_ctx.user_dev_ok = true;

	/* Create debugfs structs entry */
	debugfs_create_file("structs", 0400, g_ctx.debug_dir, NULL,
			    &mc_debug_structs_ops);

	return 0;
}

static inline void device_user_exit(void)
{
	main_ctx.user_dev_ok = false;
	device_destroy(main_ctx.class, main_ctx.user_dev);
	cdev_del(&main_ctx.user_cdev);
}

#ifdef MC_PM_RUNTIME
static int reboot_notifier(struct notifier_block *nb, unsigned long event,
			   void *dummy)
{
	switch (event) {
	case SYS_HALT:
	case SYS_POWER_OFF:
		main_ctx.did_hibernate = true;
		break;
	}

	return 0;
}

static int suspend_notifier(struct notifier_block *nb, unsigned long event,
			    void *dummy)
{
	int ret = 0;

	main_ctx.did_hibernate = false;
	switch (event) {
	case PM_SUSPEND_PREPARE:
		return mc_scheduler_suspend();
	case PM_POST_SUSPEND:
		return mc_scheduler_resume();
	case PM_HIBERNATION_PREPARE:
		/* Try to stop the TEE nicely (ignore failure) */
		mc_scheduler_suspend();
		/* Make sure the TEE cannot run anymore */
		mc_scheduler_stop();
		/* Flush log buffer */
		mc_logging_run();
		break;
	case PM_POST_HIBERNATION:
		if (main_ctx.did_hibernate) {
			/* Really did hibernate */
			clients_kill_sessions();
			main_ctx.start_ret = TEE_START_NOT_TRIGGERED;
			return mobicore_start();
		}

		/* Did not hibernate, just restart the TEE */
		ret = mc_scheduler_start();
		if (!ret)
			ret = mc_scheduler_resume();
	}

	return ret;
}
#endif /* MC_PM_RUNTIME */

static int mobicore_start(void)
{
	struct mc_version_info version_info;
#ifdef CONFIG_TRUSTONIC_TEE_LPAE
	bool dynamic_lpae = false;
#endif
	int ret;

	mutex_lock(&main_ctx.start_mutex);
	if (main_ctx.start_ret != TEE_START_NOT_TRIGGERED)
		goto got_ret;

	main_ctx.start_begin_ms = mc_uptime_ms();
	mc_set_start_stage("log-mem-trace");
	ret = mc_logging_start();
	if (ret) {
		mc_dev_err("Log start failed");
		goto err_log;
	}

	mc_set_start_stage("nq");
	ret = nq_start();
	if (ret) {
		mc_dev_err("NQ start failed");
		goto err_nq;
	}

	mc_set_start_stage("threads");
	ret = mcp_start();
	if (ret) {
		mc_dev_err("MCP start failed");
		goto err_mcp;
	}

	ret = iwp_start();
	if (ret) {
		mc_dev_err("IWP start failed");
		goto err_iwp;
	}

	ret = mc_scheduler_start();
	if (ret) {
		mc_dev_err("Scheduler start failed");
		goto err_sched;
	}

	ret = mc_pm_start();
	if (ret) {
		mc_dev_err("Power Management start failed");
		goto err_pm;
	}

	/* Must be called before creating the user device node to avoid race */
	mc_set_start_stage("mcp-get-version");
	ret = mcp_get_version(&version_info);
	if (ret)
		goto err_mcp_cmd;
	mc_set_start_stage("version-check");

	/* CMP version is meaningless in this case and is thus not printed */
	mc_dev_info("\n"
		    "    product_id        = %s\n"
		    "    version_mci       = 0x%08x\n"
		    "    version_so        = 0x%08x\n"
		    "    version_mclf      = 0x%08x\n"
		    "    version_container = 0x%08x\n"
		    "    version_mc_config = 0x%08x\n"
		    "    version_tl_api    = 0x%08x\n"
		    "    version_dr_api    = 0x%08x\n"
		    "    version_nwd       = 0x%08x\n",
		    version_info.product_id,
		    version_info.version_mci,
		    version_info.version_so,
		    version_info.version_mclf,
		    version_info.version_container,
		    version_info.version_mc_config,
		    version_info.version_tl_api,
		    version_info.version_dr_api,
		    version_info.version_nwd);

	/*
	 * crownlte: 4.9 jumps to err_version with ret == 0, so a rejected MCI
	 * version tore everything down yet reported success. Report -EPROTO.
	 */
	if (MC_VERSION_MAJOR(version_info.version_mci) > 1) {
		mc_dev_err("MCI too recent for this driver");
		ret = -EPROTO;
		goto err_version;
	}

	if ((MC_VERSION_MAJOR(version_info.version_mci) == 0) &&
	    (MC_VERSION_MINOR(version_info.version_mci) < 6)) {
		mc_dev_err("MCI too old for this driver");
		ret = -EPROTO;
		goto err_version;
	}

	/* Determine which features are supported */
	switch (version_info.version_mci) {
	case MC_VERSION(1, 6):	/* 400 */
		g_ctx.f_monotonic_time = true;
		fallthrough;
	case MC_VERSION(1, 5):	/* 400 */
		g_ctx.f_iwp = true;
		fallthrough;
	case MC_VERSION(1, 4):	/* 310 */
#ifdef CONFIG_TRUSTONIC_TEE_LPAE
		dynamic_lpae = true;
#endif
		fallthrough;
	case MC_VERSION(1, 3):
		g_ctx.f_time = true;
		fallthrough;
	case MC_VERSION(1, 2):
		g_ctx.f_client_login = true;
		fallthrough;
	case MC_VERSION(1, 1):
		g_ctx.f_multimap = true;
		fallthrough;
	case MC_VERSION(1, 0):	/* 302 */
		g_ctx.f_mem_ext = true;
		g_ctx.f_ta_auth = true;
		fallthrough;
	case MC_VERSION(0, 7):
		g_ctx.f_timeout = true;
		fallthrough;
	case MC_VERSION(0, 6):	/* 301 */
		break;
	}

#ifdef CONFIG_TRUSTONIC_TEE_LPAE
	if (!dynamic_lpae)
		g_ctx.f_lpae = true;
#endif
	mc_dev_info("SWd uses %sLPAE MMU table format",
		    g_ctx.f_lpae ? "" : "non-");

#ifdef MC_PM_RUNTIME
	main_ctx.reboot_notifier.notifier_call = reboot_notifier;
	ret = register_reboot_notifier(&main_ctx.reboot_notifier);
	if (ret) {
		mc_dev_err("reboot notifier register failed");
		goto err_pm_notif;
	}

	main_ctx.pm_notifier.notifier_call = suspend_notifier;
	ret = register_pm_notifier(&main_ctx.pm_notifier);
	if (ret) {
		unregister_reboot_notifier(&main_ctx.reboot_notifier);
		mc_dev_err("PM notifier register failed");
		goto err_pm_notif;
	}
#endif

	mc_set_start_stage("user-device");
	ret = device_user_init();
	if (ret)
		goto err_create_dev_user;

	main_ctx.start_ret = 0;
	main_ctx.start_end_ms = mc_uptime_ms();
	mc_set_start_stage("started");
	smp_store_release(&main_ctx.tee_started, true);
	goto got_ret;

err_create_dev_user:
#ifdef MC_PM_RUNTIME
	unregister_reboot_notifier(&main_ctx.reboot_notifier);
	unregister_pm_notifier(&main_ctx.pm_notifier);
err_pm_notif:
#endif
err_version:
err_mcp_cmd:
	mc_pm_stop();
err_pm:
	mc_scheduler_stop();
err_sched:
	iwp_stop();
err_iwp:
	mcp_stop();
err_mcp:
	nq_stop();
err_nq:
	mc_logging_stop();
err_log:
	main_ctx.start_ret = ret;
	main_ctx.start_end_ms = mc_uptime_ms();
got_ret:
	mutex_unlock(&main_ctx.start_mutex);
	return main_ctx.start_ret;
}

static void mobicore_stop(void)
{
	smp_store_release(&main_ctx.tee_started, false);
	device_user_exit();
#ifdef MC_PM_RUNTIME
	unregister_reboot_notifier(&main_ctx.reboot_notifier);
	unregister_pm_notifier(&main_ctx.pm_notifier);
#endif
	mc_pm_stop();
	mc_scheduler_stop();
	mc_logging_stop();
	iwp_stop();
	mcp_stop();
	nq_stop();
}

int mc_wait_tee_start(void)
{
	int ret;

	mutex_lock(&main_ctx.start_mutex);
	while (main_ctx.start_ret == TEE_START_NOT_TRIGGERED) {
		mutex_unlock(&main_ctx.start_mutex);
		ssleep(1);
		mutex_lock(&main_ctx.start_mutex);
	}

	ret = main_ctx.start_ret;
	mutex_unlock(&main_ctx.start_mutex);
	return ret;
}

static ssize_t debug_sessions_read(struct file *file, char __user *user_buf,
				   size_t count, loff_t *ppos)
{
	return debug_generic_read(file, user_buf, count, ppos,
				  mcp_debug_sessions);
}

static const struct file_operations mc_debug_sessions_ops = {
	.read = debug_sessions_read,
	.llseek = default_llseek,
	.open = debug_generic_open,
	.release = debug_generic_release,
};

static ssize_t debug_mcpcmds_read(struct file *file, char __user *user_buf,
				  size_t count, loff_t *ppos)
{
	return debug_generic_read(file, user_buf, count, ppos,
				  mcp_debug_mcpcmds);
}

static const struct file_operations mc_debug_mcpcmds_ops = {
	.read = debug_mcpcmds_read,
	.llseek = default_llseek,
	.open = debug_generic_open,
	.release = debug_generic_release,
};

static inline int device_admin_init(void)
{
	struct device *dev;
	int ret = 0;

	ret = alloc_chrdev_region(&main_ctx.device, 0, 2, "trustonic_tee");
	if (ret) {
		mc_dev_err("alloc_chrdev_region failed");
		return ret;
	}

	main_ctx.class = class_create("trustonic_tee");
	if (IS_ERR(main_ctx.class)) {
		mc_dev_err("class_create failed");
		ret = PTR_ERR(main_ctx.class);
		goto err_class;
	}

	/* Create the ADMIN node */
	ret = mc_admin_init(&main_ctx.admin_cdev, mobicore_start,
			    mobicore_stop);
	if (ret)
		goto err_init;

	ret = cdev_add(&main_ctx.admin_cdev, main_ctx.device, 1);
	if (ret) {
		mc_dev_err("admin cdev_add failed");
		goto err_cdev;
	}

	main_ctx.admin_cdev.owner = THIS_MODULE;
	dev = device_create(main_ctx.class, NULL, main_ctx.device, NULL,
			    MC_ADMIN_DEVNODE);
	if (IS_ERR(dev)) {
		mc_dev_err("admin device_create failed");
		ret = PTR_ERR(dev);
		goto err_device;
	}
	main_ctx.admin_dev_ok = true;

	/* Create debugfs sessions and MCP commands entries */
	debugfs_create_file("sessions", 0400, g_ctx.debug_dir, NULL,
			    &mc_debug_sessions_ops);
	debugfs_create_file("last_mcp_commands", 0400, g_ctx.debug_dir, NULL,
			    &mc_debug_mcpcmds_ops);
	return 0;

err_device:
	cdev_del(&main_ctx.admin_cdev);
err_cdev:
	mc_admin_exit();
err_init:
	class_destroy(main_ctx.class);
err_class:
	unregister_chrdev_region(main_ctx.device, 2);
	return ret;
}

static inline void device_admin_exit(void)
{
	main_ctx.admin_dev_ok = false;
	device_destroy(main_ctx.class, main_ctx.device);
	cdev_del(&main_ctx.admin_cdev);
	mc_admin_exit();
	class_destroy(main_ctx.class);
	unregister_chrdev_region(main_ctx.device, 2);
}

#ifndef MC_DELAYED_TEE_START
/*
 * crownlte TEE staging (T2/T3): optional session guard. With DT
 * samsung,tee-session-guard every session/trustlet open from any client (user
 * ioctl, GP, kernel API, proxy) is logged with its UUID and refused unless the
 * UUID is listed in samsung,tee-session-allow (16-byte UUIDs, max 8). Trustlet
 * opens from a buffer are always refused while the guard is on. A malformed
 * allow list leaves the guard on with an empty list (fail closed). Without the
 * property the driver behaves exactly as before.
 */
#define MC_GUARD_MAX 8
static bool mc_guard_on;
/* Read-only proof for userspace staging: /sys/module/mcDrvModule/parameters/session_guard */
module_param_named(session_guard, mc_guard_on, bool, 0444);
static struct mc_uuid_t mc_guard_allow[MC_GUARD_MAX];
static int mc_guard_n;

/*
 * T3: blob-pinned trustlet/driver opens. open-trustlet (TA from a client
 * buffer) and admin LOAD_DRIVER are checked on the kernel's own copy of the
 * blob: MCLF magic, service type (system trustlet resp. driver), UUID and
 * SHA-256 over the whole copy must match a pin from
 * samsung,tee-trustlet-allow resp. samsung,tee-driver-allow. An absent list
 * keeps the old behaviour (refused before any user data is read); a
 * malformed list allows nothing. LOAD_CHECK and SP trustlets stay refused.
 * OPEN_SESSION / GP open-session (blob from the daemon registry) go through
 * registry_guard.h: pinned UUIDs take only the pinned bytes for exactly that
 * UUID, unpinned ones only SWd selection (the daemon is not asked).
 */
#include "blob_guard.h"
#include "registry_guard.h"
static struct mc_blob_pin mc_pin_tl[MC_PIN_MAX];
static struct mc_blob_pin mc_pin_drv[MC_PIN_MAX];
static int mc_pin_tl_n, mc_pin_drv_n;
/* Read-only proof for userspace staging, next to session_guard */
module_param_named(trustlet_pins, mc_pin_tl_n, int, 0444);
module_param_named(driver_pins, mc_pin_drv_n, int, 0444);

static int mc_pin_init(struct device_node *np, const char *prop,
		       struct mc_blob_pin *pins)
{
	int n = of_property_count_u8_elems(np, prop);
	int i, count;

	BUILD_BUG_ON(sizeof(struct mc_blob_pin) != MC_PIN_LEN);
	if (n == -EINVAL)	/* property absent */
		return 0;
	count = mc_blob_pins_count(n);
	if (count < 0 || of_property_read_u8_array(np, prop, (u8 *)pins, n)) {
		pr_err("tee session-guard: malformed %s (%d bytes): allowing nothing\n",
		       prop, n);
		return 0;
	}
	for (i = 0; i < count; i++)
		pr_info("tee session-guard: %s pin uuid=%16phN sha256=%32phN\n",
			prop, pins[i].uuid, pins[i].sha256);
	return count;
}

static void mc_guard_init(struct device_node *np)
{
	int n;

	if (!np || !of_property_read_bool(np, "samsung,tee-session-guard"))
		return;
	mc_guard_on = true;
	n = of_property_count_u8_elems(np, "samsung,tee-session-allow");
	if (n > 0 && !(n % 16) && n / 16 <= MC_GUARD_MAX &&
	    !of_property_read_u8_array(np, "samsung,tee-session-allow",
				       (u8 *)mc_guard_allow, n))
		mc_guard_n = n / 16;
	else if (n > 0)
		pr_err("tee session-guard: malformed allow list (%d bytes): allowing nothing\n", n);
	pr_info("tee session-guard: ON, %d allowed UUID(s)\n", mc_guard_n);
	for (n = 0; n < mc_guard_n; n++)
		pr_info("tee session-guard: allow %16phN\n", mc_guard_allow[n].value);
	mc_pin_tl_n = mc_pin_init(np, "samsung,tee-trustlet-allow", mc_pin_tl);
	mc_pin_drv_n = mc_pin_init(np, "samsung,tee-driver-allow", mc_pin_drv);
	if (mc_pin_tl_n || mc_pin_drv_n)
		pr_info("tee session-guard: blob pins trustlet=%d driver=%d\n",
			mc_pin_tl_n, mc_pin_drv_n);
}

/*
 * crownlte TEE R1 (Sol review R2-S3): sticky STOP latch, r1_stop.h. Armed by
 * DT samsung,tee-r1-stop (R1 trial DTBs only); latched by the first trigger
 * (crownlte_tee_r1_stop()); never cleared. Latched, every new open is refused
 * here (guard entry points), in mcp_cmd() (OPEN_SESSION, CHECK_LOAD_TA,
 * LOAD_TOKEN; before and after queue_lock) and in iwp_cmd() (SID_OPEN_TA, the
 * GP open), each the last step before the SWd call.
 */
#include <linux/crownlte-tee-r1.h>
#include "r1_stop.h"
static struct mc_r1_stop mc_r1;
static DEFINE_SPINLOCK(mc_r1_lock);

static int mc_r1_stop_get(char *buf, const struct kernel_param *kp)
{
	unsigned long flags;
	int n;

	spin_lock_irqsave(&mc_r1_lock, flags);
	n = scnprintf(buf, PAGE_SIZE,
		      "armed=%d latched=%d triggers=%u refused=%u inflight=%u reason=%s\n",
		      mc_r1.armed, mc_r1.latched, mc_r1.triggers, mc_r1.refused,
		      mc_r1.inflight, mc_r1.latched ? mc_r1.reason : "none");
	spin_unlock_irqrestore(&mc_r1_lock, flags);
	return n;
}

static const struct kernel_param_ops mc_r1_stop_ops = {
	.get = mc_r1_stop_get,
};
/* Read-only: /sys/module/mcDrvModule/parameters/r1_stop */
module_param_cb(r1_stop, &mc_r1_stop_ops, NULL, 0444);

static void mc_r1_stop_init(struct device_node *np)
{
	unsigned long flags;

	if (!np || !of_property_read_bool(np, "samsung,tee-r1-stop"))
		return;
	spin_lock_irqsave(&mc_r1_lock, flags);
	mc_r1.armed = true;
	spin_unlock_irqrestore(&mc_r1_lock, flags);
	pr_info("tee r1-stop: armed (samsung,tee-r1-stop): a relay refusal or read failure, a UFS guard refusal of SECURITY PROTOCOL, MCP 32 or a fatal SWd RPMB line stops every new TEE open until reboot\n");
}

void crownlte_tee_r1_stop(const char *what, const char *detail)
{
	unsigned long flags;
	bool first, armed;

	spin_lock_irqsave(&mc_r1_lock, flags);
	armed = mc_r1.armed;
	first = mc_r1_stop_latch(&mc_r1, what, detail);
	spin_unlock_irqrestore(&mc_r1_lock, flags);
	if (first)
		pr_err("tee r1-stop: LATCHED by %s: %s; every new open-session, open-trustlet, LOAD_DRIVER and LOAD_CHECK is refused until reboot\n",
		       what, detail);
	else if (armed)
		pr_warn_ratelimited("tee r1-stop: trigger %s: %s (already latched)\n",
				    what, detail);
}
EXPORT_SYMBOL_GPL(crownlte_tee_r1_stop);

int mc_r1_stop_check(const char *what)
{
	char reason[MC_R1_STOP_REASON];
	unsigned long flags;
	bool refuse;

	spin_lock_irqsave(&mc_r1_lock, flags);
	refuse = mc_r1_stop_refuses(&mc_r1);
	if (refuse)
		memcpy(reason, mc_r1.reason, sizeof(reason));
	spin_unlock_irqrestore(&mc_r1_lock, flags);
	if (!refuse)
		return 0;
	pr_warn("tee r1-stop: refused %s by %s[%d] (latched by %s)\n",
		what, current->comm, task_pid_nr(current), reason);
	return -EPERM;
}

/*
 * Sol R4-S6: admission of a start/load notification to the NQ (ring or
 * overflow list), ordered with the latch by the latch lock. Returns 0 with the
 * lock held (admit, then mc_r1_stop_admit_end()), or -EPERM (lock released,
 * refusal logged). Only non-sleeping work may run in between.
 */
int mc_r1_stop_admit_begin(const char *what, unsigned long *flags)
	__acquires(&mc_r1_lock)
{
	char reason[MC_R1_STOP_REASON];

	spin_lock_irqsave(&mc_r1_lock, *flags);
	if (!mc_r1_stop_refuses(&mc_r1))
		return 0;
	memcpy(reason, mc_r1.reason, sizeof(reason));
	spin_unlock_irqrestore(&mc_r1_lock, *flags);
	pr_warn("tee r1-stop: refused %s by %s[%d] (latched by %s)\n",
		what, current->comm, task_pid_nr(current), reason);
	return -EPERM;
}

void mc_r1_stop_admit_end(unsigned long flags)
	__releases(&mc_r1_lock)
{
	spin_unlock_irqrestore(&mc_r1_lock, flags);
}

/*
 * An admitted start notification leaves the overflow list (in flight).
 * Sol R5-S1: the latch observation, the ring publication (by the caller,
 * between begin and end; non-sleeping) and the count of a publication after
 * the latch are one critical section of the latch lock, so a trigger is
 * ordered before (counted) or after (not after the latch) the publication.
 */
bool mc_r1_stop_publish_begin(unsigned long *flags)
	__acquires(&mc_r1_lock)
{
	spin_lock_irqsave(&mc_r1_lock, *flags);
	return mc_r1_stop_note_inflight(&mc_r1);
}

void mc_r1_stop_publish_end(unsigned long flags, u32 id, bool late)
	__releases(&mc_r1_lock)
{
	spin_unlock_irqrestore(&mc_r1_lock, flags);
	if (late)
		pr_warn_ratelimited("tee r1-stop: in-flight start notification 0x%x delivered after the latch (admitted before it)\n",
				    id);
}

int mc_session_guard(const struct mc_uuid_t *uuid, bool gp, const char *what)
{
	static const u8 none[16];
	int i;

	if (mc_r1_stop_check(what))
		return -EPERM;
	if (!mc_guard_on)
		return 0;
	for (i = 0; uuid && i < mc_guard_n; i++) {
		if (!memcmp(uuid->value, mc_guard_allow[i].value, 16)) {
			pr_info("tee session-guard: %s uuid=%16phN gp=%d by %s[%d]: allowed\n",
				what, uuid->value, gp, current->comm, task_pid_nr(current));
			return 0;
		}
	}
	pr_warn("tee session-guard: %s uuid=%16phN gp=%d by %s[%d]: REFUSED\n",
		what, uuid ? uuid->value : none, gp, current->comm, task_pid_nr(current));
	return -EPERM;
}

/*
 * Before any user data is copied: with no pin list for this path the
 * request is refused exactly as before T3 (same log line).
 */
int mc_blob_guard_precheck(bool driver, const char *what)
{
	if (mc_r1_stop_check(what))
		return -EPERM;
	if (!mc_guard_on || (driver ? mc_pin_drv_n : mc_pin_tl_n))
		return 0;
	return mc_session_guard(NULL, false, what);
}

/* On the kernel copy that is handed to the SWd; every decision is logged. */
int mc_blob_guard(const struct tee_object *obj, bool driver, const char *what)
{
	static const u8 none[MC_PIN_UUID_LEN];
	enum mc_blob_verdict v;
	u8 digest[MC_PIN_SHA_LEN];
	const u8 *uuid;
	u32 type;

	if (mc_r1_stop_check(what))
		return -EPERM;
	if (!mc_guard_on)
		return 0;
	v = mc_blob_check(obj->data, obj->length, obj->header_length,
			  driver ? SERVICE_TYPE_DRIVER : SERVICE_TYPE_SYSTEM_TRUSTLET,
			  NULL, driver ? mc_pin_drv : mc_pin_tl,
			  driver ? mc_pin_drv_n : mc_pin_tl_n, digest, &uuid, &type);
	if (v == MC_BLOB_ALLOWED) {
		pr_info("tee session-guard: %s uuid=%16phN type=%u len=%u sha256=%32phN by %s[%d]: allowed\n",
			what, uuid, type, obj->length, digest, current->comm,
			task_pid_nr(current));
		return 0;
	}
	pr_warn("tee session-guard: %s uuid=%16phN type=%u len=%u sha256=%32phN by %s[%d]: REFUSED (%s)\n",
		what, uuid ? uuid : none, type, obj->length, digest, current->comm,
		task_pid_nr(current), mc_blob_why[v]);
	return -EPERM;
}

bool mc_session_guard_active(void)
{
	return mc_guard_on;
}

/*
 * Guard on, UUID already accepted by mc_session_guard(): the object for
 * OPEN_SESSION / GP open-session. Every decision is logged.
 */
struct tee_object *mc_guard_registry_object(const struct mc_uuid_t *uuid,
					    bool gp, const char *what)
{
	static const u8 none[MC_PIN_UUID_LEN];
	struct mc_reg_result r;
	struct tee_object *obj;

	obj = mc_registry_object(uuid, gp, g_ctx.f_ta_auth, mc_pin_tl,
				 mc_pin_tl_n, &r);
	switch (r.source) {
	case MC_REG_REFUSED:
		pr_warn("tee session-guard: %s uuid=%16phN gp=%d by %s[%d]: REFUSED (no pin, no SWd selection)\n",
			what, uuid->value, gp, current->comm,
			task_pid_nr(current));
		break;
	case MC_REG_SWD_SELECT:
		pr_info("tee session-guard: %s uuid=%16phN gp=%d by %s[%d]: SWd selection only (no pin, daemon not asked)%s\n",
			what, uuid->value, gp, current->comm,
			task_pid_nr(current), IS_ERR(obj) ? ", no memory" : "");
		break;
	case MC_REG_PINNED:
		if (r.err)
			pr_warn("tee session-guard: %s uuid=%16phN gp=%d by %s[%d]: REFUSED (registry fetch error %d)\n",
				what, uuid->value, gp, current->comm,
				task_pid_nr(current), r.err);
		else if (r.verdict == MC_BLOB_ALLOWED)
			pr_info("tee session-guard: %s uuid=%16phN gp=%d type=%u len=%u sha256=%32phN by %s[%d]: allowed\n",
				what, uuid->value, gp, r.type, r.length,
				r.digest, current->comm, task_pid_nr(current));
		else
			pr_warn("tee session-guard: %s uuid=%16phN gp=%d blob_uuid=%16phN type=%u len=%u sha256=%32phN by %s[%d]: REFUSED (%s)\n",
				what, uuid->value, gp,
				r.have_uuid ? r.uuid : none, r.type, r.length,
				r.digest, current->comm, task_pid_nr(current),
				mc_blob_why[r.verdict]);
		break;
	}
	return obj;
}

/* crownlte: 4.9's tail of mobicore_probe(), run in its own kthread */
static int mobicore_start_thread(void *unused)
{
	int ret = mobicore_start();

	if (ret) {
		mc_dev_err("TEE start failed: %d at stage %s", ret,
			   READ_ONCE(main_ctx.start_stage));
		WRITE_ONCE(main_ctx.core_switch_ret, -ECANCELED);
		return 0;
	}

	/*
	 * ExySp: for sos performance
	 * migrate secure OS to a non-booting little core
	 */
	mc_set_start_stage("core-switch");
	WRITE_ONCE(main_ctx.core_switch_ret,
		   mc_switch_core(NONBOOT_LITTLE_CORE));
	mc_set_start_stage("started");
	return 0;
}
#endif

/*
 * crownlte boot self-test (diagnostic DT only, "samsung,tee-selftest").
 * It only reads state the driver already has: no SMC, no MCP command, no
 * session, no TA, no secure storage. The shared trace-buffer header is a
 * plain read of NWd RAM.
 */
static const char *mc_selftest_node(const char *path, dev_t devt,
				    bool registered, bool *wrong)
{
	struct path p;
	const char *state;

	if (!registered)
		return "not-registered";

	if (kern_path(path, LOOKUP_FOLLOW, &p))
		return "registered/no-devtmpfs-node";

	if (S_ISCHR(d_inode(p.dentry)->i_mode) &&
	    d_inode(p.dentry)->i_rdev == devt) {
		state = "ok";
	} else {
		state = "WRONG-NODE";
		*wrong = true;
	}
	path_put(&p);
	return state;
}

static void mc_selftest_work(struct work_struct *work)
{
	const u32 api = MC_VERSION(MCDRVMODULEAPI_VERSION_MAJOR,
				   MCDRVMODULEAPI_VERSION_MINOR);
	struct mc_logging_selftest_info lg;
	struct nq_selftest_info nq;
	struct mc_version_info v;
	const char *admin_node, *user_node;
	bool started = mc_tee_started();
	int start_ret = READ_ONCE(main_ctx.start_ret);
	int core_switch_ret = READ_ONCE(main_ctx.core_switch_ret);
	bool have_version, wrong_node = false;
	u32 fc[MC_FC_COUNT_NR];
	u32 mcp_total, mcp_ver;
	int sessions, clients;
	char reasons[160] = "";
	int i;

#define SELFTEST_FAIL(why) \
	strlcat(reasons, reasons[0] ? "," why : why, sizeof(reasons))

	for (i = 0; i < MC_FC_COUNT_NR; i++)
		fc[i] = mc_fastcall_count(i);
	mcp_total = mcp_cmd_count(false);
	mcp_ver = mcp_cmd_count(true);
	have_version = !mcp_get_cached_version(&v);
	nq_get_selftest_info(&nq);
	mc_logging_get_selftest_info(&lg);
	sessions = atomic_read(&g_ctx.c_sessions);
	clients = atomic_read(&g_ctx.c_clients);
	admin_node = mc_selftest_node("/dev/" MC_ADMIN_DEVNODE, main_ctx.device,
				      main_ctx.admin_dev_ok, &wrong_node);
	user_node = mc_selftest_node("/dev/" MC_USER_DEVNODE, main_ctx.user_dev,
				     main_ctx.user_dev_ok, &wrong_node);

	pr_info("tee selftest: begin uptime=%lld ms, driver api %u.%u, no SMC/MCP issued by this test\n",
		mc_uptime_ms(), MCDRVMODULEAPI_VERSION_MAJOR,
		MCDRVMODULEAPI_VERSION_MINOR);
	pr_info("tee selftest: start %s ret=%d stage=%s nq_stage=%s info_polls=%u t=%lld..%lld ms core_switch=%d active_cpu=%d\n",
		started ? "ok" : (start_ret == TEE_START_NOT_TRIGGERED ?
				  "PENDING" : "FAILED"),
		start_ret, READ_ONCE(main_ctx.start_stage), nq_start_stage(),
		nq_start_info_polls(), main_ctx.start_begin_ms,
		main_ctx.start_end_ms, core_switch_ret, mc_active_core());
	if (have_version) {
		pr_info("tee selftest: product_id=\"%.*s\"\n",
			(int)strnlen(v.product_id, MC_PRODUCT_ID_LEN),
			v.product_id);
		pr_info("tee selftest: version mci=0x%08x so=0x%08x mclf=0x%08x container=0x%08x mc_config=0x%08x tl_api=0x%08x dr_api=0x%08x nwd=0x%08x\n",
			v.version_mci, v.version_so, v.version_mclf,
			v.version_container, v.version_mc_config,
			v.version_tl_api, v.version_dr_api, v.version_nwd);
	} else {
		pr_info("tee selftest: version not cached (MCP GET_MOBICORE_VERSION never completed)\n");
	}
	pr_info("tee selftest: features lpae=%d iwp=%d monotonic=%d time=%d client_login=%d multimap=%d mem_ext=%d ta_auth=%d timeout=%d\n",
		g_ctx.f_lpae, g_ctx.f_iwp, g_ctx.f_monotonic_time, g_ctx.f_time,
		g_ctx.f_client_login, g_ctx.f_multimap, g_ctx.f_mem_ext,
		g_ctx.f_ta_auth, g_ctx.f_timeout);
	pr_info("tee selftest: mci pa=%pa order=%u (%lu bytes, GFP_USER|__GFP_ZERO); log pa=%pa size=%zu shared=%d version=%u length=%u head=%u\n",
		&nq.mci_pa, nq.mci_order, PAGE_SIZE << nq.mci_order, &lg.pa,
		lg.size, lg.shared, lg.version, lg.length, lg.head);
	pr_info("tee selftest: irq virq=%d hwirq=%lu count=%u\n",
		nq.irq, nq.hwirq, nq.irq_count);
	pr_info("tee selftest: fastcalls init=%u info=%u mem_trace=%u nsiq=%u yield=%u swap_cpu=%u other=%u\n",
		fc[MC_FC_COUNT_INIT], fc[MC_FC_COUNT_INFO],
		fc[MC_FC_COUNT_MEM_TRACE], fc[MC_FC_COUNT_NSIQ],
		fc[MC_FC_COUNT_YIELD], fc[MC_FC_COUNT_SWAP_CPU],
		fc[MC_FC_COUNT_OTHER]);
	pr_info("tee selftest: mcp cmds total=%u get_version=%u other=%u; clients=%d sessions=%d\n",
		mcp_total, mcp_ver, mcp_total - mcp_ver, clients, sessions);
	pr_info("tee selftest: /dev/%s %s (%u:%u), /dev/%s %s (%u:%u)\n",
		MC_ADMIN_DEVNODE, admin_node, MAJOR(main_ctx.device),
		MINOR(main_ctx.device), MC_USER_DEVNODE, user_node,
		MAJOR(main_ctx.user_dev), MINOR(main_ctx.user_dev));

	if (!started)
		SELFTEST_FAIL("not-started");
	if (!have_version)
		SELFTEST_FAIL("no-version");
	else if (v.version_nwd != api)
		SELFTEST_FAIL("api-not-6.3");
	if (started && core_switch_ret)
		SELFTEST_FAIL("core-switch");
	if (!main_ctx.admin_dev_ok || !main_ctx.user_dev_ok)
		SELFTEST_FAIL("devices");
	if (wrong_node)
		SELFTEST_FAIL("wrong-devnode");
	if (fc[MC_FC_COUNT_OTHER])
		SELFTEST_FAIL("unexpected-fastcall");
	if (fc[MC_FC_COUNT_INIT] > 1 || fc[MC_FC_COUNT_MEM_TRACE] > 2 ||
	    fc[MC_FC_COUNT_SWAP_CPU] > 1)
		SELFTEST_FAIL("fastcall-count");
	if (mcp_total != mcp_ver || mcp_ver > 1)
		SELFTEST_FAIL("unexpected-mcp");
	if (sessions || clients)
		SELFTEST_FAIL("sessions");

	if (reasons[0])
		pr_info("tee selftest: FAIL (%s)\n", reasons);
	else
		pr_info("tee selftest: PASS\n");
#undef SELFTEST_FAIL
}

/*
 * This function is called by the kernel during startup or by a insmod command.
 * This device is installed and registered as cdev, then interrupt and
 * queue handling is set up
 */
static int mobicore_probe(struct platform_device *pdev)
{
	int err = 0;

	if (pdev)
		g_ctx.mcd->of_node = pdev->dev.of_node;
	mc_guard_init(pdev ? pdev->dev.of_node : NULL);
	mc_r1_stop_init(pdev ? pdev->dev.of_node : NULL);

#ifdef MOBICORE_COMPONENT_BUILD_TAG
	mc_dev_info("MobiCore %s", MOBICORE_COMPONENT_BUILD_TAG);
#endif
	/* Hardware does not support ARM TrustZone -> Cannot continue! */
	if (!has_security_extensions()) {
		mc_dev_err("Hardware doesn't support ARM TrustZone!");
		return -ENODEV;
	}

	/* Running in secure mode -> Cannot load the driver! */
	if (is_secure_mode()) {
		mc_dev_err("Running in secure MODE!");
		return -ENODEV;
	}

	/* Make sure we can create debugfs entries */
	g_ctx.debug_dir = debugfs_create_dir("trustonic_tee", NULL);

	/* Initialize debug counters */
	atomic_set(&g_ctx.c_clients, 0);
	atomic_set(&g_ctx.c_cbufs, 0);
	atomic_set(&g_ctx.c_cwsms, 0);
	atomic_set(&g_ctx.c_sessions, 0);
	atomic_set(&g_ctx.c_wsms, 0);
	atomic_set(&g_ctx.c_mmus, 0);
	atomic_set(&g_ctx.c_maps, 0);
	atomic_set(&g_ctx.c_slots, 0);
	main_ctx.start_ret = TEE_START_NOT_TRIGGERED;
	mutex_init(&main_ctx.start_mutex);
	mutex_init(&main_ctx.struct_counters_buf_mutex);
	/* Create debugfs info entry */
	debugfs_create_file("structs_counters", 0400, g_ctx.debug_dir, NULL,
			    &mc_debug_struct_counters_ops);

	/* Initialize common API layer */
	client_init();

	/* Initialize plenty of nice features */
	err = mc_fastcall_init();
	if (err) {
		mc_dev_err("Fastcall support init failed!");
		goto err_fastcall;
	}

	err = nq_init();
	if (err) {
		mc_dev_err("NQ init failed!");
		goto fail_nq_init;
	}

	err = mcp_init();
	if (err) {
		mc_dev_err("MCP init failed!");
		goto err_mcp;
	}

	err = iwp_init();
	if (err) {
		mc_dev_err("IWP init failed!");
		goto err_iwp;
	}

	err = mc_logging_init();
	if (err) {
		mc_dev_err("Log init failed!");
		goto err_log;
	}
	/* crownlte TEE R1: SWd log lines in the kernel log from the start */
	if (pdev && of_property_read_bool(pdev->dev.of_node,
					  "samsung,tee-swd-log")) {
		mc_logging_enable();
		mc_dev_info("SWd log forwarding on (samsung,tee-swd-log)");
	}

	err = mc_scheduler_init();
	if (err) {
		mc_dev_err("Scheduler init failed!");
		goto err_sched;
	}

	/*
	 * Create admin dev so that daemon can already communicate with
	 * the driver
	 */
	err = device_admin_init();
	if (err)
		goto err_admin;

	mc_set_start_stage("probed");
	main_ctx.core_switch_ret = -EINPROGRESS;
	if (pdev && of_property_read_bool(pdev->dev.of_node,
					  "samsung,tee-selftest")) {
		main_ctx.selftest_ms = 110000;
		of_property_read_u32(pdev->dev.of_node, "samsung,tee-selftest-ms",
				     &main_ctx.selftest_ms);
		INIT_DELAYED_WORK(&main_ctx.selftest_work, mc_selftest_work);
		schedule_delayed_work(&main_ctx.selftest_work,
				      msecs_to_jiffies(max_t(s64,
					(s64)main_ctx.selftest_ms - mc_uptime_ms(),
					0)));
	}

#ifndef MC_DELAYED_TEE_START
	/*
	 * crownlte: 4.9 calls mobicore_start() and then
	 * mc_switch_core(NONBOOT_LITTLE_CORE) right here, inside the initcall.
	 * The same two calls, in the same order and with the same arguments,
	 * now run in a dedicated kthread. The SMCs are issued from the
	 * tee_fastcall worker on CPU0 either way, so the secure world sees the
	 * identical sequence. The difference is in the NWd only: if the TEE
	 * never reports MC_STATUS_INITIALIZED (the 4.9 wait loop has no
	 * timeout) the boot is not held hostage and the self-test can report
	 * the stage it is stuck in. A failed start no longer unwinds the probe,
	 * so the MCI and log buffers already handed to the SWd are never freed
	 * (4.9 freed the MCI pages in that case).
	 */
	main_ctx.start_thread = kthread_run(mobicore_start_thread, NULL,
					    "tee_start");
	if (IS_ERR(main_ctx.start_thread)) {
		err = PTR_ERR(main_ctx.start_thread);
		main_ctx.start_thread = NULL;
		mc_dev_err("tee_start thread creation failed: %d", err);
		if (main_ctx.selftest_ms)
			cancel_delayed_work_sync(&main_ctx.selftest_work);
		goto err_start;
	}
#endif

	return 0;

err_start:
	device_admin_exit();
err_admin:
	mc_scheduler_exit();
err_sched:
	mc_logging_exit();
err_log:
	iwp_exit();
err_iwp:
	mcp_exit();
err_mcp:
	nq_exit();
fail_nq_init:
	mc_fastcall_exit();
err_fastcall:
	debugfs_remove_recursive(g_ctx.debug_dir);
	return err;
}

#ifdef MC_DEVICE_PROPNAME

static const struct of_device_id of_match_table[] = {
	{ .compatible = MC_DEVICE_PROPNAME },
	{ }
};

static struct platform_driver mc_plat_driver = {
	.probe = mobicore_probe,
	.driver = {
		.name = "mcd",
		.owner = THIS_MODULE,
		.of_match_table = of_match_table,
		/*
		 * crownlte: no remove() exists; a sysfs unbind/bind would rerun
		 * probe and re-send MC_FC_INIT to an initialised TEE.
		 */
		.suppress_bind_attrs = true,
	}
};

#endif /* MC_DEVICE_PROPNAME */

static int __init mobicore_init(void)
{
	dev_set_name(g_ctx.mcd, "TEE");
	/*
	 * Do not remove or change the following trace.
	 * The string "MobiCore" is used to detect if the TEE is in of the image
	 */
	mc_dev_info("MobiCore mcDrvModuleApi version is %d.%d",
		    MCDRVMODULEAPI_VERSION_MAJOR,
		    MCDRVMODULEAPI_VERSION_MINOR);
#ifdef MC_DEVICE_PROPNAME
	return platform_driver_register(&mc_plat_driver);
#else
	return mobicore_probe(NULL);
#endif
}

static void __exit mobicore_exit(void)
{
#ifdef MC_DEVICE_PROPNAME
	platform_driver_unregister(&mc_plat_driver);
#endif
	device_admin_exit();
	mc_scheduler_exit();
	mc_logging_exit();
	iwp_exit();
	mcp_exit();
	nq_exit();
	mc_fastcall_exit();
	debugfs_remove_recursive(g_ctx.debug_dir);
}

module_init(mobicore_init);
module_exit(mobicore_exit);

MODULE_AUTHOR("Trustonic Limited");
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("MobiCore driver");
