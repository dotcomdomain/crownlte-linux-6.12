// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte BCM47752 sensor hub, stage S2: 6.12 glue for the 4.9 SSP/BBD
 * driver (Documentation/crownlte/sensors-s2.md).
 *
 * 1. Bus check: the BBD transport touches spi20 only if the CHUB sysreg
 *    SW_CONF reads SPI and USI_CHUB00 is out of reset (as the S1 test).
 * 2. Power (owner decisions 2026-11-14): /sys/class/sec/sensorhub/mcu_power
 *    switches S2MPS18 LDO37 only through the ACPM exact-rail policy
 *    (L37CTRL 0x6e bits 7:6, vsel must read 0x2c, "on" requests
 *    rate-limited with backoff (R13 F4), read back). GPS_PWR_EN (nSTANDBY) is owned by this driver through the
 *    crownlte_gps in-kernel claimant; lhd's writes to
 *    /sys/class/sec/gps/GPS_PWR_EN/value pass through the claimant, and a
 *    1 is refused while LDO37 is off. Power-off drops GPS_PWR_EN first.
 *    No regulator, no raw PMIC access.
 * 3. Calibration: a read-only RAM copy of the /efs/FactoryApp sensor files
 *    is written once by the ROM-RAM PID1 into write-once sysfs files under
 *    <spi20.0>/efs_cal/. The 4.9 loaders read these copies; calibration
 *    the hub sends back is kept in RAM only. Nothing writes /efs; nothing
 *    in the kernel opens a file. Contents are never logged (sizes only).
 * 4. Passive report: IIO record sizes against the 4.9 table, the patch pin
 *    and the reset/timeout counters, once, ~150 s after boot.
 * 5. Trusted lhd (Sol R1 #3a, R2 #2/#4): global pid 1 authorises the ROM-RAM
 *    setup task (<spi20.0>/setup_task); only that task may hand over the
 *    pinned lhd identity (trusted_lhd) and the calibration. The hub nodes
 *    open only for that lhd, started by that task (Android init), untraced;
 *    it is made non-dumpable and every I/O re-checks the caller.
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/iio/buffer_impl.h>
#include <linux/iio/iio.h>
#include <linux/io.h>
#include <linux/kstrtox.h>
#include <linux/mfd/syscon.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/spi/spi.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include <linux/cred.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/pid.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/mm_types.h>
#include <linux/sched/coredump.h>
#include <linux/sched/signal.h>
#include <linux/pid_namespace.h>
#include <linux/rcupdate.h>
#include <linux/yama.h>
#include <soc/samsung/crownlte_loglimit.h>
#include <linux/crownlte_gps.h>
#include <linux/crownlte_sec_class.h>
#include <soc/samsung/acpm_mfd.h>

#include <linux/kref.h>
#include "ssp.h"
#include "crownlte_shub_s2.h"
#include "crownlte_shub_session.h"

#define S2_TAG		"shub s2: "
#define S2_OWNER	"shub-s2"

/* exynos-usi.c: USI_CON offset from the wrapper base, SW_CONF SPI */
#define S2_USI_CON		0x04
#define S2_USI_CON_RESET	BIT(0)
#define S2_SW_CONF_MASK		0x7
#define S2_SW_CONF_SPI		BIT(1)

/* ------------------------------------------------------------------ bus */

int crownlte_shub_s2_bus_check(struct device *dev)
{
	struct spi_device *spi = to_spi_device(dev);
	struct device *ctrl = spi->controller->dev.parent;
	struct device_node *usi_np;
	struct regmap *sysreg;
	void __iomem *usi;
	u32 off = 0, sw_conf = 0, con = ~0u;
	int ret;

	usi_np = of_parse_phandle(dev->of_node, "samsung,shub-usi", 0);
	if (!usi_np) {
		dev_err(dev, S2_TAG "samsung,shub-usi missing: no bus access\n");
		return -ENODEV;
	}
	sysreg = syscon_regmap_lookup_by_phandle(usi_np, "samsung,sysreg");
	ret = PTR_ERR_OR_ZERO(sysreg);
	if (!ret)
		ret = of_property_read_u32_index(usi_np, "samsung,sysreg", 1, &off);
	if (!ret)
		ret = regmap_read(sysreg, off, &sw_conf);
	/* exynos-usi owns the wrapper; this only reads USI_CON */
	usi = ret ? NULL : of_iomap(usi_np, 0);
	of_node_put(usi_np);
	if (!ret && !usi)
		ret = -ENOMEM;
	if (!ret) {
		ret = pm_runtime_resume_and_get(ctrl);
		if (!ret) {
			con = readl(usi + S2_USI_CON);
			pm_runtime_mark_last_busy(ctrl);
			pm_runtime_put_autosuspend(ctrl);
		}
		iounmap(usi);
	}
	if (ret || (sw_conf & S2_SW_CONF_MASK) != S2_SW_CONF_SPI ||
	    (con & S2_USI_CON_RESET)) {
		dev_err(dev, S2_TAG "bus check failed (err %d sw_conf=%#x usi_con=%#x): no SPI access, no ttyBCM\n",
			ret, sw_conf, con);
		return -ENODEV;
	}
	dev_info(dev, S2_TAG "bus ok: sw_conf=%#x usi_con=%#x, spi mode %u, %u Hz\n",
		 sw_conf, con, (unsigned int)(spi->mode & SPI_MODE_X_MASK),
		 spi->max_speed_hz);
	return 0;
}

/* -EPROBE_DEFER until GPS_PWR_EN and the ACPM write policy exist */
int crownlte_shub_s2_deps_ready(struct device *dev)
{
	int gps = crownlte_gps_pwr_en_get();
	int policy = exynos_acpm_mfd_shub_rail_policy();

	if (gps == -ENODEV || policy == -EAGAIN)
		return dev_err_probe(dev, -EPROBE_DEFER,
				     S2_TAG "waiting for %s\n",
				     gps == -ENODEV ? "GPS_PWR_EN" : "the ACPM write policy");
	return 0;
}

/* ---------------------------------------------------------------- power */

/*
 * R17 (Sol R16): the hub-stack teardown gate. One rw_semaphore, taken
 * shared (down_read) at the outermost level of every externally entered
 * producer, and nowhere else (never nested, never under another lock):
 *  - /dev/ttyBCM open, release, read, write, poll (bcm_gps_spi.c);
 *  - /dev/bbd_sensor, bbd_control, bbd_patch open, release, read, poll and
 *    the control write; the /sys/bbd stores bbd, lk_timeout, lk_enable
 *    (bbd.c);
 *  - the SSP enable_irq store (reset + debug timer, ssp_sysfs.c);
 *  - the mcu_power store (hub power, here).
 * An entry checks dead under it: once set, it refuses (a release is still
 * admitted, its stale session touches nothing). The ttyBCM removal and the
 * shutdown take it exclusively and set dead, which waits for every
 * admitted producer to return; only then do they retire the session,
 * stop the IRQ hand-off, cancel and flush works and timers, destroy the
 * workqueues and release the wakelocks, with the gate held to the end.
 * The HOST_REQ IRQ does not take it: it checks the ttyBCM dead flag under
 * irq_lock, which the teardown sets under irq_lock before it syncs the IRQ.
 * Lock order: misc_mtx (misc_open() calls the ttyBCM open under it) and a
 * sysfs active reference -> s2_gate -> s2_session_mutex, s2_power_lock,
 * ssp_enable_mutex, comm_mutex, reset_mutex, xfer_lock and every other
 * hub lock. The teardown takes misc_mtx (misc_deregister()) before the
 * gate, never under it; removes no sysfs node; and nothing it waits for
 * (works, timers, the PM notifier chain) takes the gate.
 */
static DECLARE_RWSEM(s2_gate);
static bool s2_gate_dead;	/* s2_gate */

bool crownlte_shub_gate_enter(void)
{
	down_read(&s2_gate);
	if (!s2_gate_dead)
		return true;
	up_read(&s2_gate);
	return false;
}

void crownlte_shub_gate_hold(void)
{
	down_read(&s2_gate);
}

void crownlte_shub_gate_exit(void)
{
	up_read(&s2_gate);
}

void crownlte_shub_gate_close(void)
{
	down_write(&s2_gate);
	s2_gate_dead = true;
}

void crownlte_shub_gate_close_done(void)
{
	up_write(&s2_gate);
}

/*
 * Sol R11: s2_power_lock is the hub power-op mutex. It covers a whole power
 * operation (pre-read, rail write, verify, settle sleep and the RX link
 * reset), every session cleanup (retirement, final close) and the patch
 * download link reset, so no link reset can be deferred past another power
 * operation or a session change.
 * R17: every lock below is inner to s2_gate (the teardown gate above).
 * Lock order: s2_session_mutex -> s2_power_lock -> xfer_lock -> ssp_pkt_lock
 * -> pending_mutex; s2_power_lock -> comm_mutex -> pending_mutex and
 * s2_power_lock -> bbd node locks (session cleanup). s2_trust_lock is never
 * held with it. Taken only in process context: the mcu_power store (lhd
 * syscall), probe, session cleanup (lhd open/close syscalls, /sys/bbd store
 * holds, the s2_watch work) and bbd_control() (lhd control write); never in
 * the RX worker, never with an inner lock held.
 */
static DEFINE_MUTEX(s2_power_lock);
static bool s2_power_dt;	/* DT samsung,acpm-shub-power */
static bool s2_power_claimed;	/* GPS_PWR_EN claimant held */
static int s2_power_state;	/* last successful mcu_power value */
/* Sol R10-S2: an RX link reset is owed (shub_power_link_step()); s2_power_lock */
static bool s2_link_reset_owed = true;
static struct device *s2_sec_dev;

static int s2_l37_read(u8 *v)
{
	return exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, ACPM_MFD_SHUB_L37_REG, v);
}

/* The ACPM transport checks vsel/mode/on-count first and reads back after. */
static int s2_l37_set(bool on)
{
	return exynos_acpm_update_reg(ACPM_MFD_TYPE_PMIC, ACPM_MFD_SHUB_L37_REG,
				      on ? ACPM_MFD_SHUB_L37_ON : ACPM_MFD_SHUB_RAIL_OFF,
				      ACPM_MFD_SHUB_RAIL_MASK);
}

/* integration-8 r1: lhd switches mcu_power at every start; the first 16 at info */
static struct crownlte_loglimit s2_mcu_power_ll =
	CROWNLTE_LOGLIMIT_INIT("shub s2 mcu_power switches", 16);

int crownlte_shub_s2_mcu_power_set(bool on)
{
	u8 l37 = 0, l37_before = 0;
	int ret, pwr, pre_rd, post_rd;
	bool restarted;

	mutex_lock(&s2_power_lock);
	if (!s2_power_dt || exynos_acpm_mfd_shub_rail_policy() != 1 ||
	    !s2_power_claimed) {
		mutex_unlock(&s2_power_lock);
		pr_err("[SSP] " S2_TAG "mcu_power %d refused: LDO37 policy or GPS_PWR_EN claim not available\n",
		       on);
		return -EPERM;
	}
	/*
	 * Sol R9-S3 / R10-S2: was the hub verifiably powered before this
	 * write? A failed read means unknown (never the cached state).
	 */
	pre_rd = s2_l37_read(&l37_before);
	if (!on) {
		/* nSTANDBY low before the rail goes (no back-powering) */
		crownlte_gps_pwr_en_user_gate(S2_OWNER, false);
		crownlte_gps_pwr_en_set(S2_OWNER, 0);
	}
	ret = s2_l37_set(on);
	if (!ret && on)
		crownlte_gps_pwr_en_user_gate(S2_OWNER, true);
	if (!ret)
		s2_power_state = on;
	post_rd = s2_l37_read(&l37);
	pwr = crownlte_gps_pwr_en_get();
	/*
	 * Sol R10-S2: reset only after an on that reads back on, if owed. Sol
	 * R11: the flag is cleared here and the reset below runs in the same
	 * s2_power_lock section, so it cannot be overtaken by another power
	 * operation or a session change.
	 */
	restarted = shub_power_link_step(&s2_link_reset_owed, on, !pre_rd,
		(l37_before & ACPM_MFD_SHUB_RAIL_MASK) == ACPM_MFD_SHUB_L37_ON,
		!post_rd, (l37 & ACPM_MFD_SHUB_RAIL_MASK) == ACPM_MFD_SHUB_L37_ON);

	/* 4.9 set_mcu_power: msleep(20) after every switch */
	msleep(20);
	if (ret || crownlte_loglimit(&s2_mcu_power_ll))
		pr_info("[SSP] set_mcu_power: enable vdd_mcu_1p8(%d), is enabled %d (LDO37 via ACPM exact-rail: L37CTRL=%#04x, GPS_PWR_EN=%d, ret %d)\n",
			on, s2_power_state, l37, pwr, ret);
	else
		pr_debug("[SSP] set_mcu_power: enable vdd_mcu_1p8(%d), is enabled %d (LDO37 via ACPM exact-rail: L37CTRL=%#04x, GPS_PWR_EN=%d, ret %d)\n",
			 on, s2_power_state, l37, pwr, ret);
	/*
	 * Sol R8 S3: a powered-on hub starts its transport from scratch. Sol
	 * R9-S3/R10-S2: only when owed (an off attempt, an on from a state not
	 * verified on, an unknown state) and the rail reads back on; an
	 * idempotent "1" while the hub verifiably runs keeps its history.
	 */
	if (restarted)
		bbd_hub_restarted("LDO37 on after off/unknown");
	mutex_unlock(&s2_power_lock);
	return ret;
}

/*
 * Sol R11: an RX link reset outside a power write (patch download start),
 * serialised with power operations and session cleanup. Process context,
 * no inner lock held (bbd_control(), lhd's control write).
 */
void crownlte_shub_s2_hub_restarted(const char *why)
{
	mutex_lock(&s2_power_lock);
	bbd_hub_restarted(why);
	mutex_unlock(&s2_power_lock);
}

int crownlte_shub_s2_mcu_power_get(void)
{
	u8 l37 = 0;
	int ret = s2_l37_read(&l37);

	if (ret)
		return ret;
	return (l37 & ACPM_MFD_SHUB_RAIL_MASK) == ACPM_MFD_SHUB_L37_ON;
}

static ssize_t mcu_power_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	int v = crownlte_shub_s2_mcu_power_get();

	return v < 0 ? v : sysfs_emit(buf, "%d\n", v);
}

static ssize_t mcu_power_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	unsigned int v;
	int ret = kstrtouint(buf, 8, &v);	/* 4.9: kstrtoll(buf, 8) */

	if (ret)
		return ret;
	if (v > 1)
		return -EINVAL;
	if (!crownlte_shub_gate_enter())	/* R17: the hub stack was torn down */
		return -ENODEV;
	ret = crownlte_shub_s2_mcu_power_set(v);
	crownlte_shub_gate_exit();
	return ret ? ret : count;
}
/* 0664 as 4.9: the vendor rc chowns it root:system and lhd (gid system) writes */
static DEVICE_ATTR(mcu_power, 0664, mcu_power_show, mcu_power_store);

static struct attribute *s2_sensorhub_attrs[] = {
	&dev_attr_mcu_power.attr,
	NULL
};
ATTRIBUTE_GROUPS(s2_sensorhub);

int crownlte_shub_s2_power_init(struct device *dev)
{
	bool dt = of_property_read_bool(dev->of_node, "samsung,acpm-shub-power");
	int policy = exynos_acpm_mfd_shub_rail_policy();
	u8 l37 = 0;
	int ret;

	ret = crownlte_gps_pwr_en_claim(S2_OWNER);
	if (ret) {
		dev_err(dev, S2_TAG "GPS_PWR_EN claim failed %d: mcu_power refuses every write\n",
			ret);
		return ret;
	}
	mutex_lock(&s2_power_lock);
	s2_power_claimed = true;
	s2_power_dt = dt;
	mutex_unlock(&s2_power_lock);
	s2_l37_read(&l37);

	s2_sec_dev = crownlte_sec_device_create(NULL, NULL, s2_sensorhub_groups,
						"sensorhub");
	if (IS_ERR(s2_sec_dev)) {
		ret = PTR_ERR(s2_sec_dev);
		s2_sec_dev = NULL;
		dev_err(dev, S2_TAG "/sys/class/sec/sensorhub failed %d\n", ret);
		return ret;
	}
	dev_info(dev, S2_TAG "mcu_power -> LDO37 via ACPM exact-rail policy (%s; L37CTRL=%#04x), GPS_PWR_EN claimed (lhd writes pass the claimant, 1 refused while LDO37 is off)\n",
		 !dt ? "no samsung,acpm-shub-power" : policy == 1 ? "allowed" : "policy refuses",
		 l37);
	return 0;
}

/* ----------------------------------------------------- trusted lhd */

#define S2_AID_GPS	1021	/* android_filesystem_config.h AID_GPS; lhd runs as gps */

static DEFINE_MUTEX(s2_trust_lock);
static bool s2_trust_set;
static dev_t s2_trust_dev;
static unsigned long s2_trust_ino;

/*
 * Sol R3 #1: on ROM-RAM (SELinux permissive) only Yama stops a same-uid
 * process (gpsd, gllogd) from attaching to lhd, or writing its memory through
 * /proc/<pid>/mem or process_vm_writev() (all PTRACE_MODE_ATTACH checks).
 * The real init sets kernel.yama.ptrace_scope = 2 before it creates the
 * container that runs Android, so from the first userspace instruction of
 * every lhd only CAP_SYS_PTRACE holders can attach; Yama decides inside
 * ptrace admission itself (ptrace_attach() under cred_guard_mutex). The hub
 * is authorised, opened and used only while the scope is >= 2.
 */
#define S2_MIN_PTRACE_SCOPE	2

static bool s2_ptrace_locked(void)
{
	return yama_ptrace_scope() >= S2_MIN_PTRACE_SCOPE;
}

/*
 * Sol R2 #2: the ROM-RAM setup runs in the CLONE_NEWPID child of the real
 * init (init.c container_spawn()): pid 1 of its own namespace, not global
 * pid 1. Global pid 1 writes that child's global pid to <spi20.0>/setup_task
 * right after clone(), once. Only that exact task (its struct pid is held,
 * so a reused number never matches) may then write trusted_lhd, the efs_cal files
 * and seal. The same task later execs Android init, which starts lhd, so
 * G9 also requires lhd's parent to be it. An arbitrary namespace pid 1 is
 * never authorised.
 */
static struct pid *s2_setup_pid;

static bool s2_caller_is_global_init(void)
{
	return task_active_pid_ns(current) == &init_pid_ns && task_pid_nr(current) == 1;
}

static bool s2_writer_is_setup(const char *what)
{
	bool ok;

	mutex_lock(&s2_trust_lock);
	ok = s2_setup_pid && task_tgid(current) == s2_setup_pid;
	mutex_unlock(&s2_trust_lock);
	if (!ok)
		pr_err("[SSP] " S2_TAG "%s: write by pid %d (%s) refused: not the setup task authorised by global pid 1\n",
		       what, task_pid_nr(current), current->comm);
	return ok;
}

static ssize_t setup_task_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct task_struct *t;
	struct pid *pid;
	unsigned int nr;
	bool leader = false;
	u64 start = 0;
	int ret = -EPERM;

	if (!s2_caller_is_global_init()) {
		pr_err("[SSP] " S2_TAG "setup_task: write by pid %d (%s) refused: only global pid 1\n",
		       task_pid_nr(current), current->comm);
		return -EPERM;
	}
	if (!s2_ptrace_locked()) {
		pr_err("[SSP] " S2_TAG "setup_task: refused: kernel.yama.ptrace_scope is %d, needs >= %d before Android starts\n",
		       yama_ptrace_scope(), S2_MIN_PTRACE_SCOPE);
		return -EPERM;
	}
	if (kstrtouint(buf, 10, &nr) || nr <= 1)
		return -EINVAL;
	pid = find_get_pid(nr);		/* the caller is in the initial pid namespace */
	if (!pid)
		return -ESRCH;
	rcu_read_lock();
	t = pid_task(pid, PIDTYPE_PID);
	if (t && thread_group_leader(t)) {
		leader = true;
		start = t->start_boottime;
	}
	rcu_read_unlock();
	if (!leader) {
		put_pid(pid);
		return -ESRCH;
	}
	mutex_lock(&s2_trust_lock);
	if (!s2_setup_pid) {
		s2_setup_pid = pid;
		pid = NULL;
		ret = 0;
	}
	mutex_unlock(&s2_trust_lock);
	put_pid(pid);
	if (ret)
		pr_err("[SSP] " S2_TAG "setup_task already set (write-once): refused\n");
	else
		pr_info("[SSP] " S2_TAG "setup task authorised by global pid 1: global pid %u (start %llu ns)\n",
			nr, start);
	return ret ? ret : count;
}

/* "1" only for the authorised setup task itself (it waits for this) */
static ssize_t setup_task_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	bool me;

	mutex_lock(&s2_trust_lock);
	me = s2_setup_pid && task_tgid(current) == s2_setup_pid;
	mutex_unlock(&s2_trust_lock);
	return sysfs_emit(buf, "%d\n", me);
}
static DEVICE_ATTR_RW(setup_task);

/* any thread of p traced? (Sol R2 #4) */
static bool s2_group_traced(struct task_struct *p)
{
	struct task_struct *t;
	bool traced = false;

	rcu_read_lock();
	for_each_thread(p, t) {
		if (t->ptrace) {
			traced = true;
			break;
		}
	}
	rcu_read_unlock();
	return traced;
}

/* caller holds s2_trust_lock */
static bool s2_parent_is_setup(void)
{
	struct task_struct *parent;
	bool ok;

	rcu_read_lock();
	parent = rcu_dereference(current->real_parent);
	ok = s2_setup_pid && parent && task_tgid(parent) == s2_setup_pid;
	rcu_read_unlock();
	return ok;
}

/* -------------------------------------------------------- sessions */
/*
 * Sol R4: one session per execution of the pinned lhd (crownlte_shub_session.h).
 * Every open hub file holds its session (kref); one session is current.
 * A dead execution (its mm has no users: exited or exec'd) is retired when
 * the next legitimate lhd opens a hub node, or by the 1 s watchdog, whichever
 * comes first. Retirement quiesces and resets the transport (HOST_REQ, worker,
 * TX/RX rings, TX policy, BBD nodes, LHD killer, download window, SSP state)
 * before a new session can start; stale files stay refused for I/O, and
 * their release touches nothing of the current session.
 * Lock order: s2_session_mutex -> s2_trust_lock -> transport locks.
 */
struct s2_session {
	struct shub_sess core;	/* owner = pid, mm = mm (tokens) */
	struct kref ref;	/* one per open file, plus one while current */
	struct pid *pid;	/* the execution's thread group */
	struct mm_struct *mm;	/* its address space (mmgrab'd) */
	/*
	 * Sol R13-S2 (R14): started by a /sys/bbd store before any hub node
	 * was open. The session then holds one extra file count, so the
	 * store's own release does not end it; the first hub node open of the
	 * same execution drops it, after which the last node close ends the
	 * session as usual. If lhd dies or execs first, the watchdog (or the
	 * next lhd's open) retires it.
	 */
	bool sysfs_pin;
};

static DEFINE_MUTEX(s2_session_mutex);
static struct s2_session *s2_cur;
static bool s2_dead;		/* R16: hub stack removed; no new session (session mutex) */
static unsigned long long s2_session_seq;
static void s2_watch_fn(struct work_struct *work);
/*
 * eff-1: deferrable. The watch only retires a session whose lhd execution
 * has ended while its descriptors live on elsewhere; every open re-checks
 * s2_session_dead() itself (shub_sess_decide()), so a later retirement on an
 * idle phone delays nothing a caller waits for. A deferrable timer runs at
 * the next tick of a busy CPU instead of waking an idle one every second.
 */
static DECLARE_DEFERRABLE_WORK(s2_watch, s2_watch_fn);

static void s2_session_free(struct kref *ref)
{
	struct s2_session *s = container_of(ref, struct s2_session, ref);

	put_pid(s->pid);
	mmdrop(s->mm);
	kfree(s);
}

/*
 * Sol R5 #2: the execution behind s is gone unless a live thread of its own
 * thread group still runs on the recorded mm (shub_sess_alive()). So lhd
 * exec'ing (new mm) or exiting ends it even if a CLONE_VM child or a
 * not-yet-exec'd vfork child keeps the old mm in use.
 */
static bool s2_session_dead(struct s2_session *s)
{
	struct task_struct *g, *t;
	bool alive = false;

	rcu_read_lock();
	g = pid_task(s->pid, PIDTYPE_TGID);
	if (g) {
		for_each_thread(g, t) {
			if (shub_sess_thread_keeps_alive(s->mm, READ_ONCE(t->mm),
							 t->flags & PF_EXITING)) {
				alive = true;
				break;
			}
		}
	}
	rcu_read_unlock();
	return !alive;
}

static struct shub_sess *s2_cur_core(void)
{
	return s2_cur ? &s2_cur->core : NULL;
}

/*
 * s2_session_mutex held. Full transport/BBD/SSP cleanup, before any new
 * session can be authorised: on retirement and on the final close (Sol R5 #4).
 */
static void s2_session_cleanup_locked(void)
{
	/* Sol R11: serialised with power operations and their link resets */
	mutex_lock(&s2_power_lock);
	bcm_spi_session_retired();
	bbd_session_retired();
	mutex_unlock(&s2_power_lock);
}

/* s2_session_mutex held */
static void s2_retire_locked(const char *why)
{
	struct shub_sess *core = s2_cur_core();
	struct s2_session *s = s2_cur;

	if (!s)
		return;
	shub_sess_retire(&core);
	s2_cur = NULL;
	cancel_delayed_work(&s2_watch);
	pr_info("[SSP] " S2_TAG "session %llu (lhd pid %d) retired: %s; its %u open descriptor(s) stay refused\n",
		s->core.id, pid_nr(s->pid), why, s->core.files);
	/* quiesce and reset the transport before any new session can open it */
	s2_session_cleanup_locked();
	kref_put(&s->ref, s2_session_free);	/* the "current" reference */
}

static void s2_watch_fn(struct work_struct *work)
{
	mutex_lock(&s2_session_mutex);
	if (s2_cur) {
		if (s2_session_dead(s2_cur))
			s2_retire_locked("execution ended (watchdog)");
		else
			schedule_delayed_work(&s2_watch, HZ);
	}
	mutex_unlock(&s2_session_mutex);
}

/* s2_session_mutex held; NULL on allocation failure */
static struct s2_session *s2_session_start(struct pid *tgid)
{
	struct s2_session *s = kzalloc(sizeof(*s), GFP_KERNEL);

	if (!s)
		return NULL;
	kref_init(&s->ref);			/* the "current" reference */
	s->pid = get_pid(tgid);
	s->mm = current->mm;
	mmgrab(s->mm);
	s->core.id = ++s2_session_seq;
	s->core.owner = s->pid;
	s->core.mm = s->mm;
	s2_cur = s;
	schedule_delayed_work(&s2_watch, HZ);
	pr_info("[SSP] " S2_TAG "session %llu started for lhd pid %d\n",
		s->core.id, pid_nr(s->pid));
	return s;
}

bool crownlte_shub_s2_session_current(struct s2_session *s)
{
	bool live;

	mutex_lock(&s2_session_mutex);
	live = shub_sess_live(s2_cur_core(), s ? &s->core : NULL);
	mutex_unlock(&s2_session_mutex);
	return live;
}

static struct s2_session *s2_trusted_open(const char *node, bool store);

struct s2_session *crownlte_shub_s2_trusted_open(const char *node)
{
	return s2_trusted_open(node, false);
}

static struct s2_session *s2_trusted_open(const char *node, bool store)
{
	bool started = false;
	struct file *exe = get_task_exe_file(current);
	uid_t uid = from_kuid(&init_user_ns, current_euid());
	struct pid *tgid = task_tgid(current);
	struct s2_session *s = NULL;
	const char *why = NULL;
	struct inode *inode;

	mutex_lock(&s2_session_mutex);
	mutex_lock(&s2_trust_lock);
	inode = exe ? file_inode(exe) : NULL;
	if (s2_dead)
		why = "hub stack removed (driver unbound); reboot to use the hub";
	else if (!s2_ptrace_locked())
		why = "kernel.yama.ptrace_scope < 2 (same-uid ptrace possible)";
	else if (!s2_trust_set)
		why = "no trusted lhd identity from the setup task";
	else if (uid != S2_AID_GPS)
		why = "euid is not gps";
	else if (!inode)
		why = "no executable";
	else if (inode->i_sb->s_dev != s2_trust_dev || inode->i_ino != s2_trust_ino)
		why = "executable is not the pinned lhd";
	else if (!sb_rdonly(inode->i_sb))
		why = "executable is not on a read-only mount";
	else if (!s2_parent_is_setup())
		why = "not started by the trusted setup task (Android init)";
	mutex_unlock(&s2_trust_lock);
	if (!why) {
		/*
		 * Sol R2 #4: no same-uid ptrace attach from now on (a non-dumpable
		 * target needs CAP_SYS_PTRACE), then refuse if already traced.
		 */
		if (current->mm)
			set_dumpable(current->mm, SUID_DUMP_DISABLE);
		if (s2_group_traced(current))
			why = "traced";
	}
	if (!why) {
		switch (shub_sess_decide(s2_cur_core(), tgid, current->mm,
					 s2_cur && s2_session_dead(s2_cur))) {
		case SHUB_SESS_BUSY_OTHER:
			why = "another live process holds the hub nodes";
			break;
		case SHUB_SESS_BUSY_EARLIER:
			why = "an earlier, still running execution of this process holds the hub nodes";
			break;
		case SHUB_SESS_RETIRE_NEW:
			/* Sol R4: the old execution is gone; its descriptors survive elsewhere */
			s2_retire_locked("execution ended; replaced by a new lhd");
			fallthrough;
		case SHUB_SESS_NEW:
			if (!s2_session_start(tgid))
				why = "no memory for a session";
			else
				started = true;
			break;
		case SHUB_SESS_JOIN:
			break;
		}
	}
	if (!why) {
		s = s2_cur;
		if (store && started) {
			/* Sol R13-S2: the store must not be the last reference */
			s->sysfs_pin = true;
			s->core.files++;
		}
		/*
		 * Sol R14-S4: a hub node takes the pin over only once its open
		 * succeeded (crownlte_shub_s2_open_done()); an open that fails
		 * after this point releases its own count and leaves the pin
		 */
		s->core.files++;
		kref_get(&s->ref);
	}
	mutex_unlock(&s2_session_mutex);

	if (why)
		pr_err_ratelimited("[SSP] " S2_TAG "%s open by pid %d (%s, euid %u%s%pD4) refused: %s\n",
				   node, task_tgid_nr(current), current->comm, uid,
				   exe ? ", " : "", exe, why);
	else
		pr_info("[SSP] " S2_TAG "%s open by pinned lhd pid %d (%pD4; child of the setup task, untraced, now non-dumpable): ok, session %llu\n",
			node, task_tgid_nr(current), exe, s->core.id);
	if (exe)
		fput(exe);
	return why ? ERR_PTR(-EPERM) : s;
}

int crownlte_shub_s2_trusted_io(struct s2_session *s, const char *node)
{
	struct file *exe = NULL;
	const char *why = NULL;

	mutex_lock(&s2_session_mutex);
	if (s && s->core.retired)
		why = "stale descriptor of a retired session";
	else if (!shub_sess_io_ok(s2_cur_core(), s ? &s->core : NULL,
				  task_tgid(current), current->mm))
		why = "caller is not the lhd execution that opened the hub nodes";
	mutex_unlock(&s2_session_mutex);
	if (!why && !s2_ptrace_locked())
		why = "kernel.yama.ptrace_scope < 2";
	if (!why) {
		/* Sol R3 #2: the pinned executable, on every operation */
		struct inode *inode;

		exe = get_task_exe_file(current);
		inode = exe ? file_inode(exe) : NULL;
		if (!inode || inode->i_sb->s_dev != s2_trust_dev ||
		    inode->i_ino != s2_trust_ino || !sb_rdonly(inode->i_sb))
			why = "executable is not the pinned lhd";
		if (exe)
			fput(exe);
	}
	if (!why && s2_group_traced(current))
		why = "traced";
	if (why) {
		pr_err_ratelimited("[SSP] " S2_TAG "%s I/O by pid %d (%s) refused: %s\n",
				   node, task_tgid_nr(current), current->comm, why);
		return -EPERM;
	}
	return 0;
}

/*
 * Sol R5 #4, sysfs side: a /sys/bbd store has no file of its own, and its
 * action (bbd_control(): PassThru=1 arms the LHD killer, ESW:READY queues
 * SSP init) must not run after the session's final cleanup. The store holds
 * the current session like an open file while it acts (files++, a kref):
 * a final close cannot end the session in the middle of the store, and if
 * the store turns out to be the last holder, crownlte_shub_s2_trusted_close()
 * ends the session after it, with the full cleanup. NULL: refused.
 */
/*
 * Sol R14-S4: a hub node open of s completed. The first one of a session a
 * /sys/bbd store started takes over its pin, from then on the last node
 * close ends the session as usual.
 */
void crownlte_shub_s2_open_done(struct s2_session *s)
{
	mutex_lock(&s2_session_mutex);
	if (s && s->sysfs_pin && shub_sess_live(s2_cur_core(), &s->core)) {
		s->sysfs_pin = false;
		s->core.files--;	/* this open's own count remains */
	}
	mutex_unlock(&s2_session_mutex);
}

struct s2_session *crownlte_shub_s2_io_hold(const char *node)
{
	struct s2_session *s = NULL;
	bool member;

	/*
	 * R13 F1: lhd writes /sys/bbd attributes before it opens any hub node
	 * (as on 4.9). A caller that is not the current session's execution
	 * goes through the same checks as a first open (pinned executable on a
	 * read-only mount, euid gps, child of the setup task, untraced,
	 * ptrace_scope >= 2); that starts or joins its session, or retires a
	 * dead one. A different live execution, an earlier one, or a stale
	 * writer stays refused (crownlte_shub_s2_trusted_open()).
	 */
	mutex_lock(&s2_session_mutex);
	member = shub_sess_io_ok(s2_cur_core(), NULL, task_tgid(current), current->mm);
	mutex_unlock(&s2_session_mutex);
	if (!member) {
		s = s2_trusted_open(node, true);
		return IS_ERR(s) ? NULL : s;
	}

	if (crownlte_shub_s2_trusted_io(NULL, node))
		return NULL;
	mutex_lock(&s2_session_mutex);
	if (shub_sess_io_ok(s2_cur_core(), NULL, task_tgid(current), current->mm)) {
		s = s2_cur;
		s->core.files++;
		kref_get(&s->ref);
	}
	mutex_unlock(&s2_session_mutex);
	if (!s)
		pr_err_ratelimited("[SSP] " S2_TAG "%s I/O by pid %d (%s) refused: the hub session ended\n",
				   node, task_tgid_nr(current), current->comm);
	return s;
}


/*
 * Release of a hub file, in two steps so the transport tears down only a
 * live session's state, serialised against retirement and new opens:
 *   live = close_begin(s); if (live) <tear down>; close_end(s);
 */
bool crownlte_shub_s2_close_begin(struct s2_session *s)
{
	mutex_lock(&s2_session_mutex);
	return shub_sess_live(s2_cur_core(), s ? &s->core : NULL);
}

void crownlte_shub_s2_close_end(struct s2_session *s)
{
	struct shub_sess *core = s2_cur_core();
	struct s2_session *ended_s = s2_cur;
	bool ended = false;

	if (s)
		shub_sess_close(&core, &s->core, &ended);
	if (ended) {
		s2_cur = NULL;
		cancel_delayed_work(&s2_watch);
		/* Sol R5 #4: the same cleanup as a retirement (LHD killer, SSP, rings) */
		s2_session_cleanup_locked();
	}
	mutex_unlock(&s2_session_mutex);
	if (ended) {
		pr_info("[SSP] " S2_TAG "session %llu ended: all hub nodes closed\n",
			ended_s->core.id);
		kref_put(&ended_s->ref, s2_session_free);	/* "current" */
	}
	if (s)
		kref_put(&s->ref, s2_session_free);		/* the file's */
}

void crownlte_shub_s2_trusted_close(struct s2_session *s)
{
	crownlte_shub_s2_close_begin(s);
	crownlte_shub_s2_close_end(s);
}

/* "<major>:<minor> <inode>" of /vendor/bin/hw/lhd, after PID1 hashed it */
static ssize_t trusted_lhd_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	unsigned int maj, min;
	unsigned long ino;
	int ret = -EPERM;

	if (!s2_writer_is_setup("trusted_lhd"))
		return -EPERM;
	if (sscanf(buf, "%u:%u %lu", &maj, &min, &ino) != 3 || !ino)
		return -EINVAL;
	mutex_lock(&s2_trust_lock);
	if (!s2_trust_set) {
		s2_trust_dev = MKDEV(maj, min);
		s2_trust_ino = ino;
		s2_trust_set = true;
		ret = 0;
	}
	mutex_unlock(&s2_trust_lock);
	if (ret)
		pr_err("[SSP] " S2_TAG "trusted_lhd already set (write-once): refused\n");
	else
		pr_info("[SSP] " S2_TAG "trusted lhd identity set by PID1: dev %u:%u inode %lu\n",
			maj, min, ino);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(trusted_lhd);

/* ---------------------------------------------------------- calibration */

struct s2_cal_slot {
	const char *name;	/* /efs/FactoryApp file name */
	unsigned int min, max;	/* accepted import size */
	u8 *buf;
	unsigned int len;
	bool imported;
};

static struct s2_cal_slot s2_cal[SHUB_CAL_SLOTS] = {
	[SHUB_CAL_GYRO_MAG]	= { "gyro_cal_data", 25, 25 },
	[SHUB_CAL_ACCEL]	= { "calibration_data", 12, 64 },
	[SHUB_CAL_BARO]		= { "baro_delta", 1, 10 },
	[SHUB_CAL_MAG_HWOFFSET]	= { "hw_offset", 3, 3 },
};
static DEFINE_MUTEX(s2_cal_lock);
static bool s2_cal_sealed;

void crownlte_shub_s2_cal_seal(const char *why)
{
	int i, n = 0;

	mutex_lock(&s2_cal_lock);
	if (s2_cal_sealed) {
		mutex_unlock(&s2_cal_lock);
		return;
	}
	s2_cal_sealed = true;
	for (i = 0; i < SHUB_CAL_SLOTS; i++)
		n += s2_cal[i].imported;
	mutex_unlock(&s2_cal_lock);
	pr_info("[SSP] " S2_TAG "efs_cal sealed (%s): %d of %d calibration files imported, no further imports\n",
		why, n, SHUB_CAL_SLOTS);
}

int crownlte_shub_s2_cal_read(enum shub_cal_slot slot, unsigned int off,
			      void *buf, unsigned int len)
{
	struct s2_cal_slot *c = &s2_cal[slot];
	int ret;

	mutex_lock(&s2_cal_lock);
	if (!c->imported || !c->buf) {
		ret = -ENOENT;
	} else if (off >= c->len) {
		ret = -EINVAL;
	} else {
		ret = min(len, c->len - off);
		memcpy(buf, c->buf + off, ret);
	}
	mutex_unlock(&s2_cal_lock);
	return ret;
}

int crownlte_shub_s2_cal_update(enum shub_cal_slot slot, unsigned int off,
				const void *buf, unsigned int len)
{
	struct s2_cal_slot *c = &s2_cal[slot];
	int ret = 0;

	mutex_lock(&s2_cal_lock);
	if (off + len > c->max) {
		ret = -EINVAL;
	} else {
		if (!c->buf)
			c->buf = kzalloc(c->max, GFP_KERNEL);
		if (!c->buf) {
			ret = -ENOMEM;
		} else {
			memcpy(c->buf + off, buf, len);
			c->len = max(c->len, off + len);
			c->imported = true;
		}
	}
	mutex_unlock(&s2_cal_lock);
	pr_info("[SSP] " S2_TAG "%s: %u bytes from the hub kept in RAM only (/efs is not written): %d\n",
		c->name, len, ret);
	return ret;
}

static ssize_t s2_cal_store(enum shub_cal_slot slot, const char *buf,
			    size_t count)
{
	struct s2_cal_slot *c = &s2_cal[slot];
	const char *why = NULL;
	u8 *copy;

	/* Sol R1: only the ROM-RAM PID1 imports calibration */
	if (!s2_writer_is_setup(c->name))
		return -EPERM;
	if (count > c->max) {
		pr_err("[SSP] " S2_TAG "efs_cal/%s import refused: size out of range (%zu bytes)\n",
		       c->name, count);
		return -EPERM;
	}
	/* slot-sized, so a later RAM update from the hub always fits */
	copy = kzalloc(c->max, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	memcpy(copy, buf, count);
	mutex_lock(&s2_cal_lock);
	if (s2_cal_sealed)
		why = "sealed";
	else if (c->imported)
		why = "already imported (write-once)";
	else if (count < c->min)
		why = "size out of range";
	if (!why) {
		c->buf = copy;
		c->len = count;
		c->imported = true;
		copy = NULL;
	}
	mutex_unlock(&s2_cal_lock);
	kfree(copy);
	if (why) {
		pr_err("[SSP] " S2_TAG "efs_cal/%s import refused: %s (%zu bytes)\n",
		       c->name, why, count);
		return -EPERM;
	}
	pr_info("[SSP] " S2_TAG "efs_cal/%s imported: %zu bytes (read-only RAM copy of /efs/FactoryApp/%s)\n",
		c->name, count, c->name);
	return count;
}

#define S2_CAL_ATTR(_slot, _file)						\
static ssize_t _file##_store(struct device *dev,				\
			     struct device_attribute *attr,			\
			     const char *buf, size_t count)			\
{										\
	return s2_cal_store(_slot, buf, count);					\
}										\
static DEVICE_ATTR_WO(_file)

S2_CAL_ATTR(SHUB_CAL_GYRO_MAG, gyro_cal_data);
S2_CAL_ATTR(SHUB_CAL_ACCEL, calibration_data);
S2_CAL_ATTR(SHUB_CAL_BARO, baro_delta);
S2_CAL_ATTR(SHUB_CAL_MAG_HWOFFSET, hw_offset);

static ssize_t seal_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	if (!s2_writer_is_setup("efs_cal/seal"))
		return -EPERM;
	crownlte_shub_s2_cal_seal("writer");
	return count;
}
static DEVICE_ATTR_WO(seal);

/* which slots were imported; never the contents */
static ssize_t status_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	int i, n = 0;

	mutex_lock(&s2_cal_lock);
	for (i = 0; i < SHUB_CAL_SLOTS; i++)
		n += sysfs_emit_at(buf, n, "%s %s %u\n", s2_cal[i].name,
				   s2_cal[i].imported ? "imported" : "absent",
				   s2_cal[i].imported ? s2_cal[i].len : 0);
	n += sysfs_emit_at(buf, n, "sealed %d\n", s2_cal_sealed);
	mutex_unlock(&s2_cal_lock);
	return n;
}
static DEVICE_ATTR_RO(status);

static struct attribute *s2_cal_attrs[] = {
	&dev_attr_gyro_cal_data.attr,
	&dev_attr_calibration_data.attr,
	&dev_attr_baro_delta.attr,
	&dev_attr_hw_offset.attr,
	&dev_attr_seal.attr,
	&dev_attr_status.attr,
	NULL
};

static const struct attribute_group s2_cal_group = {
	.name = "efs_cal",
	.attrs = s2_cal_attrs,
};

int crownlte_shub_s2_cal_init(struct device *dev)
{
	int ret = devm_device_add_group(dev, &s2_cal_group);

	if (!ret)
		ret = device_create_file(dev, &dev_attr_trusted_lhd);
	if (!ret)
		ret = device_create_file(dev, &dev_attr_setup_task);

	if (ret)
		dev_err(dev, S2_TAG "efs_cal sysfs failed %d: uncalibrated\n", ret);
	else
		dev_info(dev, S2_TAG "efs_cal: write-once import of the /efs/FactoryApp sensor calibration (RAM copy; the kernel opens no file)\n");
	return ret;
}

/* ------------------------------------------------------- passive report */

struct s2_iio_rec {
	const char *name;
	unsigned int expect;	/* 4.9 record = report_data_len + 8 */
	unsigned int computed;	/* storage bytes of the timestamp channel */
	struct iio_dev *indio_dev;
};

#define S2_MAX_IIO	32
static struct s2_iio_rec s2_iio[S2_MAX_IIO];
static unsigned int s2_iio_n, s2_iio_bad;

void crownlte_shub_s2_report_iio(struct iio_dev *indio_dev,
				 unsigned int report_data_len)
{
	const struct iio_chan_spec *ch = indio_dev->channels;
	struct s2_iio_rec *r;

	if (s2_iio_n >= S2_MAX_IIO || !ch)
		return;
	r = &s2_iio[s2_iio_n++];
	r->name = indio_dev->name;
	r->indio_dev = indio_dev;
	r->expect = report_data_len + 8;
	r->computed = ch->scan_type.storagebits / 8 *
		      max_t(unsigned int, ch->scan_type.repeat, 1);
	if (r->computed != r->expect)
		s2_iio_bad++;
	pr_info("[SSP] " S2_TAG "iio %-26s record %u bytes (4.9 table %u) %s\n",
		r->name, r->computed, r->expect,
		r->computed == r->expect ? "ok" : "MISMATCH");
}

static struct delayed_work s2_report_work;
static bool s2_report_armed;
static void *s2_report_data;

static void s2_report_fn(struct work_struct *work)
{
	struct ssp_data *data = s2_report_data;
	unsigned int i, enabled = 0, bad = 0;

	for (i = 0; i < s2_iio_n; i++) {
		struct iio_buffer *b = s2_iio[i].indio_dev->buffer;
		unsigned int bpd = b ? b->bytes_per_datum : 0;

		if (bpd)
			enabled++;
		if (bpd && bpd != s2_iio[i].expect) {
			bad++;
			pr_err("[SSP] " S2_TAG "iio %s bytes_per_datum %u != %u\n",
			       s2_iio[i].name, bpd, s2_iio[i].expect);
		}
	}
	pr_info("[SSP] " S2_TAG "report: iio devices %u (static mismatch %u), buffers used %u (bytes_per_datum mismatch %u)\n",
		s2_iio_n, s2_iio_bad, enabled, bad);
	if (data)
		pr_info("[SSP] " S2_TAG "report: hub state %s, fw %u, resets %u, timeouts %u, comm fail %u, crashed %u, no-resp %u, sensor_state %#llx, enabled %#llx\n",
			data->bSspShutdown ? "down" : "up", data->uCurFirmRev,
			data->uResetCnt, data->uTimeOutCnt, data->uComFailCnt,
			data->mcuCrashedCnt, data->IsNoRespCnt,
			(unsigned long long)data->uSensorState,
			(unsigned long long)atomic64_read(&data->aSensorEnable));
	pr_info("[SSP] " S2_TAG "report: mcu_power %d, GPS_PWR_EN %d\n",
		crownlte_shub_s2_mcu_power_get(), crownlte_gps_pwr_en_get());
}

void crownlte_shub_s2_schedule_report(struct device *dev, void *ssp_data)
{
	unsigned long at = msecs_to_jiffies(150000), up = jiffies - INITIAL_JIFFIES;

	/* integration-8: a trial diagnostic, DT opt-in on the hub node */
	if (!of_property_read_bool(dev->of_node, "samsung,shub-s2-report")) {
		pr_info("[SSP] " S2_TAG "report: not armed (no samsung,shub-s2-report)\n");
		return;
	}

	s2_report_data = ssp_data;
	INIT_DELAYED_WORK(&s2_report_work, s2_report_fn);
	s2_report_armed = true;
	queue_delayed_work(system_long_wq, &s2_report_work, at > up ? at - up : 0);
}

/*
 * R16 (Sol R15-S1): first step of the ttyBCM removal. No new session
 * (s2_dead), the current one is retired (full transport/BBD/SSP cleanup
 * while the transport still exists; its files become stale, so their I/O,
 * poll and release touch nothing), then the session watchdog and the 150 s
 * report work are cancelled synchronously (outside the session mutex,
 * which the watchdog takes). R17: called with the teardown gate held
 * exclusively (no file operation or store in progress).
 */
void crownlte_shub_s2_teardown(void)
{
	mutex_lock(&s2_session_mutex);
	s2_dead = true;
	if (s2_cur)
		s2_retire_locked("hub stack removed");
	mutex_unlock(&s2_session_mutex);
	cancel_delayed_work_sync(&s2_watch);
	if (s2_report_armed)
		cancel_delayed_work_sync(&s2_report_work);
}
