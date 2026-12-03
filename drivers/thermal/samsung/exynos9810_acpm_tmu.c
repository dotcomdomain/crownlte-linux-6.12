// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos 9810 TMU temperatures read through the ACPM TMU plugin.
 *
 * The protocol is Samsung 4.9 exynos_acpm_tmu.[ch]: 16-byte messages on the
 * ACPM channel named by the acpm-tmu node (12 on crownlte). TMU_IPC_INIT is
 * sent once after the plugin is attached; TMU_IPC_READ_TEMP carries the TMU
 * node's "id" as tzid and returns whole degrees Celsius.
 *
 * Unlike 4.9 exynos_tmu.c this driver never writes TMU registers: no trim,
 * threshold, interrupt, CORE_EN or THERM_TRIP_EN programming. It only reads
 * and logs what the bootloader left, once, at probe. Temperatures are only
 * reported when the plugin is attached, TMU_IPC_INIT succeeded, the channel
 * is AP-polled (so the reply really is copied back) and the TMU core is
 * enabled; otherwise get_temp fails instead of inventing a value.
 *
 * Opt-in 4.9 thermal parity, per sensor node (see
 * Documentation/crownlte/perf-tuning.md). Nothing here writes TMU or PMIC
 * registers; the bootloader-armed hardware trip stays as it is.
 *  - samsung,ect-thermal = "<ECT THERMAL function>" + samsung,cooling-cpu:
 *    once the zone's cooling maps are bound, log every trip with the CPU
 *    frequency its cooling state means and the ECT value for that
 *    temperature (4.9 took its step ladder from there).
 *  - samsung,ect-pidtm = "<ECT PIDTM block>" + samsung,cooling-cpu: switch
 *    the zone to power_allocator, but only once a power actor (a cooling
 *    device with an energy model) is bound to its control trip; then apply
 *    the ECT PID constants (k_po, k_pu, k_i, integral_cutoff), as 4.9
 *    exynos_tmu.c did. Until then, or if that never happens, the zone keeps
 *    the step_wise governor and its existing cooling map.
 *  - samsung,hotplug-temps = <out in> + samsung,cooling-cpu: 4.9 took the
 *    big cores offline at hotplug_out_threshold and brought them back below
 *    hotplug_in_threshold. Here the cluster is held at its lowest frequency
 *    instead (a freq QoS maximum), which needs no CPU hotplug.
 *  - samsung,limited-freq = <kHz> + samsung,cooling-cpu: 4.9
 *    exynos9810_tmu_read() capped cluster 1 at the ECT PIDTM
 *    limited_frequency while the plugin's READ_TEMP status byte was 2 and
 *    released it on status 0 or 1. Same freq QoS request as the hotplug
 *    cap; the hotplug cap (lowest level) wins when both apply.
 *  - samsung,ect-pidtm no longer needs samsung,cooling-cpu, so G3D gets the
 *    same guarded power_allocator switch (it stays step_wise until the GPU
 *    cooling device is a power actor).
 *
 * Power management (4.9 exynos_tmu_suspend/resume):
 *  - acpm-tmu samsung,suspend-ipc (opt-in): TMU_IPC_AP_SUSPEND (flag 0: no
 *    CP network on 6.12) when the core device suspends, after every sensor
 *    (device links), and TMU_IPC_AP_RESUME when it resumes. Temperature
 *    reads are refused in between. Without the property nothing is sent
 *    (the S0/s2idle behaviour of integration 10).
 *    integration-12: hw2 and sleep-1 both implemented this IPC on the same
 *    DT property; hw2 left it to the suspend track. One implementation
 *    remains, sleep-1's (acpm_tmu_pm_suspend()/_resume() below): only
 *    before a deep (PM_SUSPEND_MEM) sleep, with the AP_RESUME latch the
 *    sleep arbiter reads; it also sets hw2's ipc_suspended, so READ_TEMP
 *    is refused in the window as hw2 intended.
 *  - every sensor re-reads TMU CONTROL at resume (read only). A changed
 *    CORE_EN or THERM_TRIP_EN is logged at crit level; with CORE_EN clear
 *    the zone stops reporting and the unreadable-sensor rule below shuts
 *    the phone down, because the plugin would then return stale values.
 *    4.9 reprogrammed the TMU here; this driver does not write TMU
 *    registers.
 *
 * acpm-tmu samsung,hw2-selftest-zones / -cdevs (string lists): about 90 s
 * after boot, one "hw2 selftest: thermal PASS|FAIL" line checks that each
 * listed zone exists exactly once with a plausible temperature and each
 * listed cooling device exists exactly once (the vendor thermal HAL links
 * them by name, once, at boot).
 */

#include <linux/bitops.h>
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/thermal.h>
#include <linux/suspend.h>
#include <linux/types.h>
#include <linux/pm.h>
#include <linux/workqueue.h>
#include <soc/samsung/acpm_ipc_ctrl.h>
#include <soc/samsung/crownlte-suspend.h>
#include <soc/samsung/crownlte-trial.h>
#include <soc/samsung/crownlte_loglimit.h>
#include <soc/samsung/ect_parser.h>

#include "../thermal_core.h"

#define ACPM_TMU_PLUGIN		"exynos9810_acpm_tmu.fw"
#define ACPM_TMU_MAX_SENSORS	8
#define ACPM_TMU_SELFTEST_MS	105000
#define ACPM_TMU_PARITY_PERIOD_MS	1000
#define ACPM_TMU_PARITY_TRIES		180	/* give up after ~3 min */
#define ACPM_TMU_HW2_SELFTEST_MS	90000
#define ACPM_TMU_HW2_MIN_MC		(-40000)	/* plausible zone range */
#define ACPM_TMU_HW2_MAX_MC		130000
#define ACPM_TMU_HW2_MAX_NAMES		16

/* 4.9 exynos_acpm_tmu.h */
#define TMU_IPC_INIT		0x01
#define TMU_IPC_READ_TEMP	0x02
#define TMU_IPC_AP_SUSPEND	0x04
#define TMU_IPC_AP_RESUME	0x10
#define CAP_APM_IRQ		0x1
#define CAP_APM_DIVIDER		0x2

/*
 * 4.9 struct tmu_ipc_request/response, decoded by word so nothing depends
 * on structure layout. Word 0 (ctx/fw_use) carries the ACPM sequence number.
 * REQ  word1: type[7:0] tzid[23:16]
 * RESP word1: type[7:0] ret[15:8] (s8) tzid[23:16] temp[31:24]; word2: stat[7:0]
 */
#define TMU_W1_REQ(type, tz)	((u32)(type) | ((u32)(tz) << 16))
#define TMU_W1_TYPE(w)		((w) & 0xff)
#define TMU_W1_RET(w)		((s8)(((w) >> 8) & 0xff))
#define TMU_W1_TZID(w)		(((w) >> 16) & 0xff)
#define TMU_W1_TEMP(w)		(((w) >> 24) & 0xff)
#define TMU_W2_STAT(w)		((w) & 0xff)
/* AP_SUSPEND flag (4.9 req.rsvd); AP_RESUME reply rsvd = cold count, rsvd2 = APM irq */
#define TMU_W1_REQ_FLAG(type, flag)	((u32)(type) | ((u32)(flag) << 8))
#define TMU_W2_RSVD(w)		(((w) >> 8) & 0xff)
#define TMU_W2_RSVD2(w)		(((w) >> 16) & 0xff)
/* 4.9 exynos9810_tmu_read(): status 2 applies limited_frequency, 0/1 release */
#define TMU_STAT_LIMIT		2
#define CAP_TAG_HOTPLUG		BIT(0)
#define CAP_TAG_LIMITED		BIT(1)

/* 4.9 exynos_tmu.c register map (CONFIG_SOC_EXYNOS9810). Read only here. */
#define TMU_REG_TRIMINFO(p)	((p) <= 7 ? (p) * 4 : ((p) - 8) * 4 + 0x400)
#define TMU_REG_CONTROL		0x20
#define TMU_REG_CONTROL1	0x24
#define TMU_CORE_EN		BIT(0)
#define TMU_THERM_TRIP_EN	BIT(12)
#define TMU_TRIP_MODE(c)	(((c) >> 13) & 0x7)
#define TMU_NUM_PROBE(c)	(((c) >> 16) & 0xf)
#define TMU_REG_THD_TEMP(s)	((s) == 0 ? 0x50 : (s) < 8 ? 0x170 + ((s) - 1) * 0x20 : \
				 0x450 + ((s) - 8) * 0x20)
#define TMU_THD_FALL_OFFSET	0x10
#define TMU_RISE7_SHIFT		16
#define TMU_REG_INTEN(s)	((s) < 5 ? 0x110 + (s) * 0x10 : (s) < 8 ? 0x310 + ((s) - 5) * 0x10 : \
				 0x650 + ((s) - 8) * 0x10)
#define TMU_INTEN_RISE7		BIT(7)
#define TMU_TEMP_MASK		0x1ff
#define TMU_TRIM_85_SHIFT	9
#define TMU_CALIB_SEL(t)	(((t) >> 23) & 0x1)
#define TMU_TWO_POINT_TRIMMING	1
#define TMU_TOTAL_SENSORS	16
#define TMU_REG_EXTENT		0x700	/* highest register read: INTEN(15) */
#define TMU_NO_TEMP		(-999)

struct acpm_tmu_sensor {
	struct device *dev;
	const char *name;
	u32 id;
	u32 sensors;
	u32 control;
	u32 control1;
	bool core_en;
	bool trip_en;
	int rise7_min_c;	/* lowest decoded rise7 threshold, TMU_NO_TEMP if none */
	struct thermal_zone_device *tzd;
	void __iomem *base;	/* TMU block, read only (resume check) */
	unsigned int failures;	/* consecutive get_temp failures */
	/* opt-in 4.9 parity */
	const char *ect_thermal;	/* ECT THERMAL function name */
	const char *ect_pidtm;		/* ECT PIDTM block name */
	int cooling_cpu;		/* -1: none */
	struct delayed_work parity_work;
	unsigned int parity_tries;
	bool pa_done;			/* power_allocator switch decided */
	int hp_out, hp_in;		/* mC; hp_out == 0: off */
	bool hp_want;			/* hotplug cap wanted (written in get_temp) */
	unsigned int lim_khz;		/* samsung,limited-freq; 0: off */
	bool lim_want;			/* limited-frequency cap wanted (get_temp) */
	bool cap_on;			/* freq QoS machinery published */
	u8 cap_tag;			/* applied CAP_TAG_* (hp_lock) */
	struct mutex hp_lock;
	struct work_struct hp_work;
	struct freq_qos_request hp_req;
	struct notifier_block hp_nb;
};

/*
 * A zone whose sensor stays unreadable gets no trip handling from the
 * thermal core (get_temp errors only re-arm polling), so the software
 * critical trip would silently stop protecting. After this many
 * consecutive failures (~10 s at the 1 s polling interval) treat the zone
 * as critical. The bootloader-armed TMU hardware trip stays the backstop.
 */
#define ACPM_TMU_MAX_FAILURES	10

static struct acpm_tmu_core {
	struct device *dev;
	unsigned int channel;
	int channel_ret;
	int channel_mode;
	int plugin_ret;
	struct exynos_acpm_plugin_status plugin;
	bool init_sent;
	int init_ret;
	u32 init_reply[4];
	u8 caps;
	bool ready;
	bool suspend_ipc;		/* DT samsung,suspend-ipc */
	bool ipc_suspended;		/* AP_SUSPEND sent, AP_RESUME not yet */
	struct acpm_tmu_sensor *sensors[ACPM_TMU_MAX_SENSORS];
	unsigned int num_sensors;
	struct delayed_work selftest;
	/* sleep-1: 4.9 AP_SUSPEND/AP_RESUME at system PM (suspend_ipc above) */
	bool suspend_acked;		/* AP_SUSPEND acknowledged, no resume yet */
	bool pm_sent;			/* AP_SUSPEND attempted: AP_RESUME owed */
	u32 suspend_reply[4];
	unsigned int suspends, resumes;
	/* AP_RESUME results (fix round 1, Sol finding 4) */
	unsigned int resumes_acked;
	bool resume_failed;		/* latched: an AP_RESUME was not acked */
	int resume_ret;
	u32 resume_reply[4];
	struct delayed_work hw2_selftest;
} acpm_tmu;

static struct crownlte_loglimit acpm_tmu_cap_ll =
	CROWNLTE_LOGLIMIT_INIT("acpm-tmu cluster cap changes", 20);
static struct crownlte_loglimit acpm_tmu_pm_ll =
	CROWNLTE_LOGLIMIT_INIT("acpm-tmu suspend/resume", 10);

/* acpm_tmu.dev/ready/sensors[]; IPC is serialized separately. */
static DEFINE_MUTEX(acpm_tmu_state_lock);
static DEFINE_MUTEX(acpm_tmu_ipc_lock);

static int acpm_tmu_xfer(u32 msg[4])
{
	struct ipc_config config = {
		.cmd = msg,
		.response = true,
		.indirection = false,
	};
	int ret;

	mutex_lock(&acpm_tmu_ipc_lock);
	/* On a polled channel the reply with our sequence number replaces msg. */
	ret = acpm_ipc_send_data(acpm_tmu.channel, &config);
	mutex_unlock(&acpm_tmu_ipc_lock);
	return ret;
}

static int acpm_tmu_read(struct acpm_tmu_sensor *s, int *millicelsius, int *stat,
			 u32 raw[4])
{
	u32 msg[4] = { 0, TMU_W1_REQ(TMU_IPC_READ_TEMP, s->id), 0, 0 };
	int ret;

	if (raw)
		memset(raw, 0, 4 * sizeof(u32));
	if (!READ_ONCE(acpm_tmu.ready))
		return -ENODEV;
	if (!READ_ONCE(s->core_en))
		return -ENODATA;
	/* the plugin was told that the AP sleeps: no request until AP_RESUME */
	if (READ_ONCE(acpm_tmu.ipc_suspended))
		return -EAGAIN;
	ret = acpm_tmu_xfer(msg);
	if (raw)
		memcpy(raw, msg, sizeof(msg));
	if (ret)
		return ret;
	/*
	 * Replies are matched by a 6-bit sequence number only. A late reply to
	 * an earlier (timed-out) request can carry a reused number, so accept
	 * only a reply that echoes this request's type and zone.
	 */
	if (TMU_W1_TYPE(msg[1]) != TMU_IPC_READ_TEMP || TMU_W1_TZID(msg[1]) != s->id) {
		pr_warn_ratelimited("acpm-tmu: %s: reply %08x does not match READ_TEMP tzid %u\n",
				    s->name, msg[1], s->id);
		return -EPROTO;
	}
	if (TMU_W1_RET(msg[1]) < 0)
		return -EIO;
	*millicelsius = TMU_W1_TEMP(msg[1]) * 1000;
	if (stat)
		*stat = TMU_W2_STAT(msg[2]);
	return 0;
}

static u8 acpm_tmu_cap_tag(bool hp, bool lim)
{
	return (hp ? CAP_TAG_HOTPLUG : 0) | (lim ? CAP_TAG_LIMITED : 0);
}

/* get_temp context (zone lock held); the QoS update itself runs in hp_work */
static void acpm_tmu_cap_eval(struct acpm_tmu_sensor *s, int temp, int stat)
{
	bool hp = READ_ONCE(s->hp_want), lim = READ_ONCE(s->lim_want);

	/* 4.9 exynos_throttle_cpu_hotplug(): out at >= out, back below in */
	if (s->hp_out) {
		if (!hp && temp >= s->hp_out)
			hp = true;
		else if (hp && temp < s->hp_in)
			hp = false;
	}
	/* 4.9 exynos9810_tmu_read(): any other status keeps the state */
	if (s->lim_khz) {
		if (stat == TMU_STAT_LIMIT)
			lim = true;
		else if (stat == 0 || stat == 1)
			lim = false;
	}
	if (hp != READ_ONCE(s->hp_want) || lim != READ_ONCE(s->lim_want)) {
		if (crownlte_loglimit(&acpm_tmu_cap_ll))
			dev_info(s->dev, "%s: %d mC status %d: cpu%d cluster hotplug cap %s (out %d / in %d mC), limited-frequency cap %s (%u kHz on status 2)\n",
				 s->name, temp, stat, s->cooling_cpu,
				 hp ? "wanted" : "not wanted", s->hp_out, s->hp_in,
				 lim ? "wanted" : "not wanted", s->lim_khz);
		WRITE_ONCE(s->hp_want, hp);
		WRITE_ONCE(s->lim_want, lim);
	}
	/* also retries a cap that could not be applied yet */
	if (acpm_tmu_cap_tag(hp, lim) != READ_ONCE(s->cap_tag))
		schedule_work(&s->hp_work);
}

static int acpm_tmu_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct acpm_tmu_sensor *s = thermal_zone_device_priv(tz);
	int stat = -1;
	int ret = acpm_tmu_read(s, temp, &stat, NULL);

	if (!ret) {
		s->failures = 0;
		if (smp_load_acquire(&s->cap_on))
			acpm_tmu_cap_eval(s, *temp, stat);
		return 0;
	}
	/* suspend-IPC window: not a sensor fault (the core does not poll then) */
	if (ret == -EAGAIN)
		return ret;
	if (++s->failures == ACPM_TMU_MAX_FAILURES) {
		dev_crit(s->dev, "%s: temperature unreadable %u times (last %d); treating as critical\n",
			 s->name, s->failures, ret);
		thermal_zone_device_critical(tz);
	}
	return ret;
}

static const struct thermal_zone_device_ops acpm_tmu_ops = {
	.get_temp = acpm_tmu_get_temp,
};

/* ---- 4.9 thermal hotplug equivalent: a freq QoS cap on the cluster ---- */

static void acpm_tmu_hp_sync(struct acpm_tmu_sensor *s)
{
	struct cpufreq_policy *policy;
	bool hp, lim;
	s32 khz;
	u8 tag;
	int ret;

	mutex_lock(&s->hp_lock);
	hp = READ_ONCE(s->hp_want);
	lim = READ_ONCE(s->lim_want);
	tag = acpm_tmu_cap_tag(hp, lim);
	if (!freq_qos_request_active(&s->hp_req) || tag == s->cap_tag) {
		mutex_unlock(&s->hp_lock);
		return;
	}
	policy = cpufreq_cpu_get(s->cooling_cpu);
	if (hp && !policy) {
		/* no policy to read the lowest level from: retried from get_temp */
		mutex_unlock(&s->hp_lock);
		return;
	}
	if (hp)
		khz = policy->cpuinfo.min_freq;
	else if (lim)
		khz = min_t(u32, s->lim_khz, FREQ_QOS_MAX_DEFAULT_VALUE);
	else
		khz = FREQ_QOS_MAX_DEFAULT_VALUE;
	ret = freq_qos_update_request(&s->hp_req, khz);
	if (ret >= 0)
		WRITE_ONCE(s->cap_tag, tag);
	if (ret < 0)
		dev_err(s->dev, "%s: cpu%d cluster max request %d kHz failed: %d (retried on the next read)\n",
			s->name, s->cooling_cpu, khz, ret);
	else if (crownlte_loglimit(&acpm_tmu_cap_ll))
		dev_info(s->dev, "%s: cpu%d cluster max %s %d kHz (hotplug cap %d, limited-frequency cap %d)%s ret=%d\n",
			 s->name, s->cooling_cpu,
			 khz == FREQ_QOS_MAX_DEFAULT_VALUE ? "released, request" : "capped at",
			 khz == FREQ_QOS_MAX_DEFAULT_VALUE ? 0 : khz, hp, lim,
			 policy && khz != FREQ_QOS_MAX_DEFAULT_VALUE &&
			 khz >= policy->cpuinfo.max_freq ? " (at or above cpuinfo max: no effect)" : "",
			 ret);
	if (policy)
		cpufreq_cpu_put(policy);
	mutex_unlock(&s->hp_lock);
}

static void acpm_tmu_hp_work(struct work_struct *work)
{
	acpm_tmu_hp_sync(container_of(work, struct acpm_tmu_sensor, hp_work));
}

/* The request lives on the policy's constraints: follow the policy. */
static void acpm_tmu_hp_attach(struct acpm_tmu_sensor *s, struct cpufreq_policy *policy)
{
	int ret;

	mutex_lock(&s->hp_lock);
	if (freq_qos_request_active(&s->hp_req) ||
	    !cpumask_test_cpu(s->cooling_cpu, policy->related_cpus)) {
		mutex_unlock(&s->hp_lock);
		return;
	}
	s->cap_tag = 0;
	ret = freq_qos_add_request(&policy->constraints, &s->hp_req, FREQ_QOS_MAX,
				   FREQ_QOS_MAX_DEFAULT_VALUE);
	mutex_unlock(&s->hp_lock);
	if (ret < 0)
		dev_err(s->dev, "%s: cluster cap request on policy%u failed: %d\n",
			s->name, policy->cpu, ret);
	else
		dev_info(s->dev, "%s: cluster cap armed on policy%u: hotplug-equivalent cap at %u kHz from %d mC, release below %d mC (0: off); limited-frequency %u kHz on ACPM status 2 (0: off) (ret=%d)\n",
			 s->name, policy->cpu, policy->cpuinfo.min_freq, s->hp_out,
			 s->hp_in, s->lim_khz, ret);
	acpm_tmu_hp_sync(s);
}

static int acpm_tmu_hp_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	struct acpm_tmu_sensor *s = container_of(nb, struct acpm_tmu_sensor, hp_nb);
	struct cpufreq_policy *policy = data;

	if (!cpumask_test_cpu(s->cooling_cpu, policy->related_cpus))
		return NOTIFY_DONE;
	if (event == CPUFREQ_CREATE_POLICY) {
		acpm_tmu_hp_attach(s, policy);
	} else if (event == CPUFREQ_REMOVE_POLICY) {
		mutex_lock(&s->hp_lock);
		if (freq_qos_request_active(&s->hp_req))
			freq_qos_remove_request(&s->hp_req);
		s->cap_tag = 0;
		mutex_unlock(&s->hp_lock);
	}
	return NOTIFY_OK;
}

static void acpm_tmu_hp_init(struct acpm_tmu_sensor *s)
{
	struct device_node *np = s->dev->of_node;
	struct cpufreq_policy *policy;
	u32 t[2] = { 0, 0 }, lim = 0;
	bool has_hp, has_lim;
	int ret;

	has_hp = !of_property_read_u32_array(np, "samsung,hotplug-temps", t, 2);
	has_lim = !of_property_read_u32(np, "samsung,limited-freq", &lim);
	if (!has_hp && !has_lim)
		return;
	if (s->cooling_cpu < 0) {
		dev_err(s->dev, "%s: samsung,hotplug-temps/limited-freq need samsung,cooling-cpu; ignored\n",
			s->name);
		return;
	}
	if (has_hp && (!t[0] || t[1] >= t[0] || t[0] > 125000)) {
		dev_err(s->dev, "%s: samsung,hotplug-temps <%u %u> needs out > in and out <= 125000; ignored\n",
			s->name, t[0], t[1]);
		has_hp = false;
	}
	if (has_lim && !lim) {
		dev_err(s->dev, "%s: samsung,limited-freq 0 ignored\n", s->name);
		has_lim = false;
	}
	if (!has_hp && !has_lim)
		return;
	if (has_hp) {
		s->hp_out = t[0];
		s->hp_in = t[1];
	}
	if (has_lim)
		s->lim_khz = lim;
	mutex_init(&s->hp_lock);
	INIT_WORK(&s->hp_work, acpm_tmu_hp_work);
	s->hp_nb.notifier_call = acpm_tmu_hp_notify;
	ret = cpufreq_register_notifier(&s->hp_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret) {
		dev_err(s->dev, "%s: cluster cap unavailable: %d\n", s->name, ret);
		return;
	}
	smp_store_release(&s->cap_on, true);	/* get_temp may use it from here on */
	policy = cpufreq_cpu_get(s->cooling_cpu);
	if (policy) {
		acpm_tmu_hp_attach(s, policy);
		cpufreq_cpu_put(policy);
	}
}

/* ---- ECT parity report and the guarded power_allocator switch ---- */

static int acpm_tmu_ect_param(struct ect_pidtm_block *b, const char *name)
{
	int i;

	for (i = 0; i < b->num_of_parameter; i++)
		if (!strcmp(b->param_name_list[i], name))
			return b->param_value_list[i];
	return -1;
}

static bool acpm_tmu_cdev_is_power_actor(struct thermal_cooling_device *cdev)
{
	return cdev->ops->get_requested_power && cdev->ops->state2power &&
	       cdev->ops->power2state;
}

/*
 * Instances bound to the zone's last passive trip (power_allocator's control
 * trip): how many, and how many of them are power actors. tz->lock held.
 */
static void acpm_tmu_count_actors(struct thermal_zone_device *tz,
				  unsigned int *bound, unsigned int *actors)
{
	const struct thermal_trip_desc *td, *last = NULL;
	struct thermal_instance *ins;

	*bound = *actors = 0;
	for_each_trip_desc(tz, td)
		if (td->trip.type == THERMAL_TRIP_PASSIVE)
			last = td;
	if (!last)
		return;
	list_for_each_entry(ins, &last->thermal_instances, trip_node) {
		(*bound)++;
		if (acpm_tmu_cdev_is_power_actor(ins->cdev))
			(*actors)++;
	}
}

/* frequency of cooling state @state of a cpufreq cooling device on @policy */
static unsigned int acpm_tmu_state_khz(struct cpufreq_policy *policy, unsigned long state)
{
	unsigned int n = cpufreq_table_count_valid_entries(policy);

	if (!policy->freq_table || state >= n)
		return 0;
	/* cpufreq_cooling: state 0 is the highest frequency */
	if (policy->freq_table_sorted == CPUFREQ_TABLE_SORTED_ASCENDING)
		return policy->freq_table[n - 1 - state].frequency;
	return policy->freq_table[state].frequency;
}

static void acpm_tmu_report_trips(struct acpm_tmu_sensor *s, struct cpufreq_policy *policy)
{
	struct thermal_zone_device *tz = s->tzd;
	struct ect_ap_thermal_function *fn = NULL;
	const struct thermal_trip_desc *td;
	struct thermal_instance *ins;
	unsigned int checked = 0, worse = 0;
	void *block;

	if (s->ect_thermal) {
		block = ect_get_block(BLOCK_AP_THERMAL);
		fn = block ? ect_ap_thermal_get_function(block, (char *)s->ect_thermal) : NULL;
		if (!fn)
			dev_warn(s->dev, "%s: ECT THERMAL function %s not found\n",
				 s->name, s->ect_thermal);
	}
	if (fn) {
		int i;

		for (i = 0; i < fn->num_of_range; i++)
			dev_info(s->dev, "%s: ECT %s range %u-%u C max %u kHz flag %u\n",
				 s->name, s->ect_thermal,
				 fn->range_list[i].lower_bound_temperature,
				 fn->range_list[i].upper_bound_temperature,
				 fn->range_list[i].max_frequency, fn->range_list[i].flag);
	}

	mutex_lock(&tz->lock);
	for_each_trip_desc(tz, td) {
		const struct thermal_trip *trip = &td->trip;
		bool any = false;

		list_for_each_entry(ins, &td->thermal_instances, trip_node) {
			unsigned int khz = 0, ect = 0;
			const char *verdict = "";
			int i;

			any = true;
			if (policy && !strncmp(ins->cdev->type, "thermal-cpufreq-", 16))
				khz = acpm_tmu_state_khz(policy, ins->upper);
			/* ECT range that starts at this trip temperature */
			for (i = 0; fn && i < fn->num_of_range; i++)
				if (fn->range_list[i].lower_bound_temperature * 1000 ==
				    trip->temperature)
					ect = fn->range_list[i].max_frequency;
			if (ect && khz) {
				checked++;
				if (khz == ect) {
					verdict = " = ECT";
				} else if (khz < ect) {
					verdict = " below ECT (more throttling)";
				} else {
					verdict = " ABOVE ECT";
					worse++;
				}
			}
			dev_info(s->dev, "%s: trip %d mC %s hyst %d -> %s state %lu..%lu = %u kHz (ECT %u kHz)%s\n",
				 s->name, trip->temperature, thermal_trip_type_name(trip->type),
				 trip->hysteresis, ins->cdev->type, ins->lower, ins->upper,
				 khz, ect, verdict);
		}
		if (!any)
			dev_info(s->dev, "%s: trip %d mC %s hyst %d (no cooling device)\n",
				 s->name, trip->temperature,
				 thermal_trip_type_name(trip->type), trip->hysteresis);
	}
	dev_info(s->dev, "%s: governor %s polling %u/%u ms, sustainable %u mW, k_po %d k_pu %d k_i %d integral_cutoff %d (FRAC_BITS 10); ECT ladder %u checked, %u above ECT\n",
		 s->name, tz->governor ? tz->governor->name : "none",
		 jiffies_to_msecs(tz->passive_delay_jiffies),
		 jiffies_to_msecs(tz->polling_delay_jiffies),
		 tz->tzp ? tz->tzp->sustainable_power : 0,
		 tz->tzp ? tz->tzp->k_po : 0, tz->tzp ? tz->tzp->k_pu : 0,
		 tz->tzp ? tz->tzp->k_i : 0, tz->tzp ? tz->tzp->integral_cutoff : 0,
		 checked, worse);
	mutex_unlock(&tz->lock);
}

/* The DT copies of the ECT PIDTM hotplug and limited-frequency values. */
static void acpm_tmu_ect_crosscheck(struct acpm_tmu_sensor *s, struct ect_pidtm_block *b)
{
	int lf = acpm_tmu_ect_param(b, "limited_frequency");
	int out = acpm_tmu_ect_param(b, "hotplug_out_threshold");
	int in = acpm_tmu_ect_param(b, "hotplug_in_threshold");

	if (lf > 0 && !s->lim_khz)
		dev_warn(s->dev, "%s: ECT limited_frequency %d kHz not applied (no samsung,limited-freq)\n",
			 s->name, lf);
	else if (lf > 0 && (u32)lf != s->lim_khz)
		dev_warn(s->dev, "%s: DT samsung,limited-freq %u kHz != ECT limited_frequency %d kHz\n",
			 s->name, s->lim_khz, lf);
	if (out > 0 && in > 0 && !s->hp_out)
		dev_warn(s->dev, "%s: ECT hotplug out/in %d/%d C not applied (no samsung,hotplug-temps)\n",
			 s->name, out, in);
	else if (out > 0 && in > 0 && (out * 1000 != s->hp_out || in * 1000 != s->hp_in))
		dev_warn(s->dev, "%s: DT samsung,hotplug-temps %d/%d mC != ECT %d/%d C\n",
			 s->name, s->hp_out, s->hp_in, out, in);
}

/* 4.9 exynos_tmu.c: PID constants from the ECT PIDTM block (<< FRAC_BITS). */
static void acpm_tmu_power_allocator(struct acpm_tmu_sensor *s)
{
	struct thermal_zone_device *tz = s->tzd;
	struct ect_pidtm_block *b;
	int k_po, k_pu, k_i, cutoff, p_control, ret;
	char gov[] = "power_allocator";
	void *block;

	block = ect_get_block(BLOCK_PIDTM);
	b = block ? ect_pidtm_get_block(block, (char *)s->ect_pidtm) : NULL;
	if (!b) {
		dev_err(s->dev, "%s: ECT PIDTM block %s not found: governor unchanged\n",
			s->name, s->ect_pidtm);
		return;
	}
	k_po = acpm_tmu_ect_param(b, "k_po");
	k_pu = acpm_tmu_ect_param(b, "k_pu");
	k_i = acpm_tmu_ect_param(b, "k_i");
	cutoff = acpm_tmu_ect_param(b, "integral_cutoff");
	p_control = acpm_tmu_ect_param(b, "p_control_t");
	dev_info(s->dev, "%s: ECT PIDTM %s: k_po %d k_pu %d k_i %d i_max %d integral_cutoff %d p_control_t %d mW hotplug out/in %d/%d C limited_frequency %d\n",
		 s->name, s->ect_pidtm, k_po, k_pu, k_i,
		 acpm_tmu_ect_param(b, "i_max"), cutoff, p_control,
		 acpm_tmu_ect_param(b, "hotplug_out_threshold"),
		 acpm_tmu_ect_param(b, "hotplug_in_threshold"),
		 acpm_tmu_ect_param(b, "limited_frequency"));
	acpm_tmu_ect_crosscheck(s, b);
	if (k_po < 0 || k_pu < 0 || k_i < 0 || cutoff < 0 || p_control <= 0 ||
	    k_po > 10000 || k_pu > 10000 || k_i > 10000) {
		dev_err(s->dev, "%s: ECT PID constants incomplete: governor unchanged\n", s->name);
		return;
	}
	if (!tz->tzp || tz->tzp->sustainable_power != p_control) {
		dev_err(s->dev, "%s: DT sustainable-power %u mW != ECT p_control_t %d mW: governor unchanged\n",
			s->name, tz->tzp ? tz->tzp->sustainable_power : 0, p_control);
		return;
	}
	/* writable: thermal_zone_device_set_policy() strim()s its argument */
	ret = thermal_zone_device_set_policy(tz, gov);
	if (ret) {
		dev_err(s->dev, "%s: power_allocator not set (%d): governor unchanged\n",
			s->name, ret);
		return;
	}
	/* bind estimated them from sustainable power; 4.9 used the ECT ones */
	mutex_lock(&tz->lock);
	tz->tzp->k_po = k_po << 10;
	tz->tzp->k_pu = k_pu << 10;
	tz->tzp->k_i = k_i << 10;
	tz->tzp->integral_cutoff = cutoff;
	mutex_unlock(&tz->lock);
	dev_info(s->dev, "%s: governor power_allocator, ECT PID constants applied\n", s->name);
}

static void acpm_tmu_parity_work(struct work_struct *work)
{
	struct acpm_tmu_sensor *s = container_of(to_delayed_work(work),
						 struct acpm_tmu_sensor, parity_work);
	struct thermal_zone_device *tz = s->tzd;
	struct cpufreq_policy *policy = NULL;
	unsigned int bound, actors;
	bool last = ++s->parity_tries >= ACPM_TMU_PARITY_TRIES;

	mutex_lock(&tz->lock);
	acpm_tmu_count_actors(tz, &bound, &actors);
	mutex_unlock(&tz->lock);
	if (s->cooling_cpu >= 0)
		policy = cpufreq_cpu_get(s->cooling_cpu);

	/* wait for the cpufreq cooling device(s) to bind */
	if ((!bound || (s->cooling_cpu >= 0 && !policy)) && !last) {
		if (policy)
			cpufreq_cpu_put(policy);
		queue_delayed_work(system_long_wq, &s->parity_work,
				   msecs_to_jiffies(ACPM_TMU_PARITY_PERIOD_MS));
		return;
	}
	if (s->ect_pidtm && !s->pa_done) {
		s->pa_done = true;
		if (bound && actors == bound)
			acpm_tmu_power_allocator(s);
		else
			dev_err(s->dev, "%s: power_allocator NOT enabled: %u of %u cooling devices on the control trip are power actors (energy model missing?); keeping %s\n",
				s->name, actors, bound,
				tz->governor ? tz->governor->name : "none");
	}
	acpm_tmu_report_trips(s, policy);
	if (policy)
		cpufreq_cpu_put(policy);
}

static void acpm_tmu_parity_init(struct acpm_tmu_sensor *s)
{
	struct device_node *np = s->dev->of_node, *cpu_np;

	s->cooling_cpu = -1;
	cpu_np = of_parse_phandle(np, "samsung,cooling-cpu", 0);
	if (cpu_np) {
		s->cooling_cpu = of_cpu_node_to_id(cpu_np);
		of_node_put(cpu_np);
	}
	of_property_read_string(np, "samsung,ect-thermal", &s->ect_thermal);
	/* without samsung,cooling-cpu only the frequency report is missing */
	of_property_read_string(np, "samsung,ect-pidtm", &s->ect_pidtm);
	acpm_tmu_hp_init(s);
	if (!s->ect_thermal && !s->ect_pidtm)
		return;
	INIT_DELAYED_WORK(&s->parity_work, acpm_tmu_parity_work);
	queue_delayed_work(system_long_wq, &s->parity_work,
			   msecs_to_jiffies(ACPM_TMU_PARITY_PERIOD_MS));
}

static void acpm_tmu_selftest(struct work_struct *work)
{
	const struct exynos_acpm_plugin_status *p = &acpm_tmu.plugin;
	struct acpm_tmu_sensor *sensors[ACPM_TMU_MAX_SENSORS];
	unsigned int count, i;
	int round;

	pr_info("acpm-tmu selftest: plugin ret=%d found=%u index=%u id=%u base=%#x size=%#x image=%u loaded=%u dp_a=%d reply=%08x %08x %08x %08x is_attached_after=%u\n",
		acpm_tmu.plugin_ret, p->found, p->index, p->id, p->base, p->size,
		p->image_bytes, p->loaded, p->attach_ret, p->dp_response[0],
		p->dp_response[1], p->dp_response[2], p->dp_response[3],
		p->post_attached);
	pr_info("acpm-tmu selftest: channel %u ret=%d polled=%d; TMU_IPC_INIT sent=%u ret=%d reply=%08x %08x %08x %08x caps=%#x apm_irq=%u apm_divider=%u ready=%u\n",
		acpm_tmu.channel, acpm_tmu.channel_ret, acpm_tmu.channel_mode,
		acpm_tmu.init_sent, acpm_tmu.init_ret, acpm_tmu.init_reply[0],
		acpm_tmu.init_reply[1], acpm_tmu.init_reply[2], acpm_tmu.init_reply[3],
		acpm_tmu.caps, !!(acpm_tmu.caps & CAP_APM_IRQ),
		!!(acpm_tmu.caps & CAP_APM_DIVIDER), READ_ONCE(acpm_tmu.ready));

	mutex_lock(&acpm_tmu_state_lock);
	count = acpm_tmu.num_sensors;
	memcpy(sensors, acpm_tmu.sensors, sizeof(sensors));
	mutex_unlock(&acpm_tmu_state_lock);

	for (i = 0; i < count; i++)
		pr_info("acpm-tmu selftest: %s id=%u CONTROL=%#010x CORE_EN=%u THERM_TRIP_EN=%u TRIP_MODE=%u rise7_min=%d C zone=%s\n",
			sensors[i]->name, sensors[i]->id, sensors[i]->control,
			sensors[i]->core_en, sensors[i]->trip_en,
			TMU_TRIP_MODE(sensors[i]->control), sensors[i]->rise7_min_c,
			sensors[i]->tzd ? "registered" : "not-registered");

	for (round = 0; round < 3; round++) {
		for (i = 0; i < count; i++) {
			int mc = 0, zone_mc = 0, zone_ret = -ENODEV, ret;
			u32 raw[4];

			ret = acpm_tmu_read(sensors[i], &mc, NULL, raw);
			if (sensors[i]->tzd)
				zone_ret = thermal_zone_get_temp(sensors[i]->tzd, &zone_mc);
			pr_info("acpm-tmu selftest: round %d %s tzid=%u ret=%d temp=%d mC stat=%u resp_type=%#x resp_ret=%d resp_tzid=%u raw=%08x %08x %08x %08x zone_ret=%d zone=%d mC\n",
				round, sensors[i]->name, sensors[i]->id, ret,
				ret ? 0 : mc, TMU_W2_STAT(raw[2]), TMU_W1_TYPE(raw[1]),
				TMU_W1_RET(raw[1]), TMU_W1_TZID(raw[1]),
				raw[0], raw[1], raw[2], raw[3], zone_ret,
				zone_ret ? 0 : zone_mc);
		}
		if (round < 2)
			msleep(1000);
	}
	pr_info("acpm-tmu selftest: done sensors=%u\n", count);
}

struct acpm_tmu_hw2_cdev {
	const char *name;
	unsigned int found;
	int id;
	unsigned long max_state;
};

static int acpm_tmu_hw2_cdev_cb(struct thermal_cooling_device *cdev, void *data)
{
	struct acpm_tmu_hw2_cdev *c = data;

	if (strncmp(cdev->type, c->name, THERMAL_NAME_LENGTH))
		return 0;
	c->found++;
	c->id = cdev->id;
	c->max_state = cdev->max_state;
	return 0;
}

static void acpm_tmu_hw2_fail(int *err, char *stage, size_t size, int ret,
			      const char *kind, const char *name)
{
	if (*err)
		return;
	*err = ret;
	snprintf(stage, size, "%s:%s", kind, name);
}

/* "hw2 selftest: thermal": the names the vendor thermal HAL links at boot */
static void acpm_tmu_hw2_selftest_run(void)
{
	struct device_node *np = NULL;
	unsigned int tmu = 0, tmu_reg = 0, zones = 0, cdevs = 0, i;
	char buf[640], stage[48] = "";
	size_t len = 0;
	int nz, nc, err = 0;

	mutex_lock(&acpm_tmu_state_lock);
	if (acpm_tmu.dev)
		np = of_node_get(acpm_tmu.dev->of_node);
	for (i = 0; i < acpm_tmu.num_sensors; i++) {
		tmu++;
		if (acpm_tmu.sensors[i]->tzd)
			tmu_reg++;
	}
	mutex_unlock(&acpm_tmu_state_lock);
	if (!np)
		return;

	buf[0] = '\0';
	if (!READ_ONCE(acpm_tmu.ready))
		acpm_tmu_hw2_fail(&err, stage, sizeof(stage),
				  acpm_tmu.init_ret ? acpm_tmu.init_ret : -ENODEV, "acpm", "init");
	if (!tmu || tmu_reg != tmu)
		acpm_tmu_hw2_fail(&err, stage, sizeof(stage), -ENODEV, "tmu", "zones");

	nz = of_property_count_strings(np, "samsung,hw2-selftest-zones");
	for (i = 0; nz > 0 && i < nz && i < ACPM_TMU_HW2_MAX_NAMES; i++) {
		struct thermal_zone_device *tz;
		const char *name;
		int t = 0, ret;

		if (of_property_read_string_index(np, "samsung,hw2-selftest-zones", i, &name))
			continue;
		tz = thermal_zone_get_zone_by_name(name);
		if (IS_ERR(tz)) {
			ret = PTR_ERR(tz);
			len += scnprintf(buf + len, sizeof(buf) - len, " %s=%s", name,
					 ret == -EEXIST ? "dup" : "missing");
			acpm_tmu_hw2_fail(&err, stage, sizeof(stage), ret, "zone", name);
			continue;
		}
		ret = thermal_zone_get_temp(tz, &t);
		if (ret) {
			len += scnprintf(buf + len, sizeof(buf) - len, " %s=err%d", name, ret);
			acpm_tmu_hw2_fail(&err, stage, sizeof(stage), ret, "temp", name);
			continue;
		}
		len += scnprintf(buf + len, sizeof(buf) - len, " %s=%d", name, t);
		if (t < ACPM_TMU_HW2_MIN_MC || t > ACPM_TMU_HW2_MAX_MC) {
			acpm_tmu_hw2_fail(&err, stage, sizeof(stage), -ERANGE, "range", name);
			continue;
		}
		zones++;
	}

	nc = of_property_count_strings(np, "samsung,hw2-selftest-cdevs");
	for (i = 0; nc > 0 && i < nc && i < ACPM_TMU_HW2_MAX_NAMES; i++) {
		struct acpm_tmu_hw2_cdev c = { };

		if (of_property_read_string_index(np, "samsung,hw2-selftest-cdevs", i, &c.name))
			continue;
		for_each_thermal_cooling_device(acpm_tmu_hw2_cdev_cb, &c);
		if (c.found != 1) {
			len += scnprintf(buf + len, sizeof(buf) - len, " %s=%s", c.name,
					 c.found ? "dup" : "missing");
			acpm_tmu_hw2_fail(&err, stage, sizeof(stage),
					  c.found ? -EEXIST : -ENODEV, "cdev", c.name);
			continue;
		}
		len += scnprintf(buf + len, sizeof(buf) - len, " %s=cdev%d/max%lu",
				 c.name, c.id, c.max_state);
		cdevs++;
	}
	of_node_put(np);

	if (err)
		pr_err("hw2 selftest: thermal FAIL stage=%s err=%d tmu=%u/%u zones=%u/%d cdevs=%u/%d suspend-ipc=%u:%s\n",
		       stage, err, tmu_reg, tmu, zones, max(nz, 0), cdevs, max(nc, 0),
		       acpm_tmu.suspend_ipc, buf);
	else
		pr_info("hw2 selftest: thermal PASS tmu=%u/%u zones=%u/%d cdevs=%u/%d suspend-ipc=%u:%s\n",
			tmu_reg, tmu, zones, max(nz, 0), cdevs, max(nc, 0),
			acpm_tmu.suspend_ipc, buf);
}

/*
 * integration-12: the trial DTB's timed self-tests run one at a time
 * (crownlte-trial.h token); the report waits while another trial holds it
 * and is tried again every 5 s.
 */
static const char acpm_tmu_hw2_who[] = "hw2 thermal self-test";
static unsigned int acpm_tmu_hw2_waits;

static void acpm_tmu_hw2_selftest(struct work_struct *work)
{
	if (!crownlte_trial_claim(acpm_tmu_hw2_who)) {
		if (!acpm_tmu_hw2_waits++)
			pr_info("hw2 selftest: thermal waits for the %s trial to end\n",
				crownlte_trial_holder() ?: "other");
		queue_delayed_work(system_long_wq, &acpm_tmu.hw2_selftest, msecs_to_jiffies(5000));
		return;
	}
	acpm_tmu_hw2_selftest_run();
	crownlte_trial_release(acpm_tmu_hw2_who);
}

/*
 * integration-12: hw2's acpm_tmu_core_suspend()/_resume() (AP_SUSPEND at
 * every system suspend) are not built: sleep-1's acpm_tmu_pm_suspend()/
 * _resume() below own this IPC (deep only, AP_RESUME latch).
 */

static int acpm_tmu_core_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	const char *fw_name = ACPM_TMU_PLUGIN;
	unsigned int size = 0;
	int ret;

	mutex_lock(&acpm_tmu_state_lock);
	ret = acpm_tmu.dev ? -EBUSY : 0;
	mutex_unlock(&acpm_tmu_state_lock);
	if (ret)
		return ret;

	of_property_read_string(np, "samsung,acpm-plugin", &fw_name);
	ret = exynos_acpm_get_plugin_status(fw_name, &acpm_tmu.plugin);
	if (ret == -EPROBE_DEFER)
		return ret;
	acpm_tmu.plugin_ret = ret;

	acpm_tmu.channel_ret = acpm_ipc_request_channel(np, NULL, &acpm_tmu.channel, &size);
	acpm_tmu.channel_mode = -ENODEV;
	if (!acpm_tmu.channel_ret && size != 4 * sizeof(u32))
		acpm_tmu.channel_ret = -EPROTO;
	if (!acpm_tmu.channel_ret)
		acpm_tmu.channel_mode = acpm_ipc_get_ch_mode(acpm_tmu.channel);

	if (acpm_tmu.plugin_ret) {
		acpm_tmu.init_ret = acpm_tmu.plugin_ret;
		dev_err(dev, "plugin %s not attached (%d); TMU_IPC_INIT not sent\n",
			fw_name, acpm_tmu.plugin_ret);
	} else if (acpm_tmu.channel_ret) {
		acpm_tmu.init_ret = acpm_tmu.channel_ret;
		dev_err(dev, "ACPM channel unavailable (%d); TMU_IPC_INIT not sent\n",
			acpm_tmu.channel_ret);
	} else if (acpm_tmu.channel_mode != 1) {
		/* An interrupt-mode reply is never copied back: refuse. */
		acpm_tmu.init_ret = -EOPNOTSUPP;
		dev_err(dev, "ACPM channel %u is not AP-polled (%d); TMU_IPC_INIT not sent\n",
			acpm_tmu.channel, acpm_tmu.channel_mode);
	} else {
		u32 msg[4] = { 0, TMU_W1_REQ(TMU_IPC_INIT, 0), 0, 0 };

		acpm_tmu.init_sent = true;
		ret = acpm_tmu_xfer(msg);
		memcpy(acpm_tmu.init_reply, msg, sizeof(msg));
		/* Only a reply that echoes INIT is INIT reply (see acpm_tmu_read). */
		if (!ret && TMU_W1_TYPE(msg[1]) != TMU_IPC_INIT)
			ret = -EPROTO;
		if (!ret && TMU_W1_RET(msg[1]) < 0)
			ret = -EIO;
		if (!ret)
			acpm_tmu.caps = TMU_W1_RET(msg[1]) & (CAP_APM_IRQ | CAP_APM_DIVIDER);
		acpm_tmu.init_ret = ret;
		dev_info(dev, "TMU_IPC_INIT on channel %u ret=%d reply=%08x %08x %08x %08x caps=%#x\n",
			 acpm_tmu.channel, ret, msg[0], msg[1], msg[2], msg[3], acpm_tmu.caps);
	}

	acpm_tmu.suspend_ipc = of_property_read_bool(np, "samsung,suspend-ipc");
	mutex_lock(&acpm_tmu_state_lock);
	acpm_tmu.dev = dev;
	WRITE_ONCE(acpm_tmu.ready, acpm_tmu.init_sent && !acpm_tmu.init_ret);
	mutex_unlock(&acpm_tmu_state_lock);
	dev_info(dev, "suspend IPC (AP_SUSPEND/AP_RESUME) %s\n",
		 acpm_tmu.suspend_ipc ? "on (samsung,suspend-ipc)" : "off");

	if (of_property_present(np, "samsung,hw2-selftest-zones") ||
	    of_property_present(np, "samsung,hw2-selftest-cdevs")) {
		unsigned long now = jiffies - INITIAL_JIFFIES;
		unsigned long at = msecs_to_jiffies(ACPM_TMU_HW2_SELFTEST_MS);

		INIT_DELAYED_WORK(&acpm_tmu.hw2_selftest, acpm_tmu_hw2_selftest);
		queue_delayed_work(system_long_wq, &acpm_tmu.hw2_selftest,
				   at > now ? at - now : 0);
	}

	if (acpm_tmu.suspend_ipc)	/* read above (one DT read) */
		dev_info(dev, "system PM: AP_SUSPEND/AP_RESUME IPC on channel %u, deep sleep only (%s)\n",
			 acpm_tmu.channel, acpm_tmu.ready ? "ready" :
			 "NOT ready: suspend will report no ack");

	if (of_property_read_bool(np, "samsung,tmu-selftest")) {
		unsigned long now = jiffies - INITIAL_JIFFIES;
		unsigned long at = msecs_to_jiffies(ACPM_TMU_SELFTEST_MS);

		INIT_DELAYED_WORK(&acpm_tmu.selftest, acpm_tmu_selftest);
		queue_delayed_work(system_long_wq, &acpm_tmu.selftest,
				   at > now ? at - now : 0);
	}
	return 0;
}

static int acpm_tmu_decode(u32 code, u32 trim, u32 cal_type, u32 efuse,
			   u32 first, u32 second)
{
	int e1 = trim & TMU_TEMP_MASK;
	int e2 = (trim >> TMU_TRIM_85_SHIFT) & TMU_TEMP_MASK;

	/* 4.9 code_to_temp_with_sensorinfo(), without the 10..125 C clamp. */
	if (!e1)
		e1 = efuse & TMU_TEMP_MASK;
	if (cal_type != TMU_TWO_POINT_TRIMMING)
		return (int)code - e1 + (int)first;
	if (!e2)
		e2 = (efuse >> TMU_TRIM_85_SHIFT) & TMU_TEMP_MASK;
	if (e2 == e1)
		return TMU_NO_TEMP;
	return ((int)code - e1) * ((int)second - (int)first) / (e2 - e1) + (int)first;
}

/* Read-only: what did the bootloader leave in the TMU hardware trip path? */
static void acpm_tmu_report_hw_trip(struct acpm_tmu_sensor *s, void __iomem *base)
{
	struct device_node *np = s->dev->of_node;
	u32 first = 25, second = 85, efuse = 55, cal_type;
	unsigned long mask = s->sensors;
	unsigned int sensor;

	of_property_read_u32(np, "samsung,tmu_first_point_trim", &first);
	of_property_read_u32(np, "samsung,tmu_second_point_trim", &second);
	of_property_read_u32(np, "samsung,tmu_efuse_value", &efuse);

	s->control = readl(base + TMU_REG_CONTROL);
	s->control1 = readl(base + TMU_REG_CONTROL1);
	s->core_en = s->control & TMU_CORE_EN;
	s->trip_en = s->control & TMU_THERM_TRIP_EN;
	s->rise7_min_c = TMU_NO_TEMP;
	cal_type = TMU_CALIB_SEL(readl(base + TMU_REG_TRIMINFO(0)));
	dev_info(s->dev, "acpm-tmu: %s id=%u hw-trip (read-only, not programmed): CONTROL=%#010x CORE_EN=%u THERM_TRIP_EN=%u TRIP_MODE=%u CONTROL1=%#010x NUM_PROBE=%u cal_type=%u\n",
		 s->name, s->id, s->control, s->core_en, s->trip_en,
		 TMU_TRIP_MODE(s->control), s->control1, TMU_NUM_PROBE(s->control1),
		 cal_type);

	for_each_set_bit(sensor, &mask, TMU_TOTAL_SENSORS) {
		u32 trim = readl(base + TMU_REG_TRIMINFO(sensor));
		u32 rise = readl(base + TMU_REG_THD_TEMP(sensor));
		u32 fall = readl(base + TMU_REG_THD_TEMP(sensor) + TMU_THD_FALL_OFFSET);
		u32 inten = readl(base + TMU_REG_INTEN(sensor));
		u32 rise7 = (rise >> TMU_RISE7_SHIFT) & TMU_TEMP_MASK;
		u32 fall7 = (fall >> TMU_RISE7_SHIFT) & TMU_TEMP_MASK;
		int rise7_c = acpm_tmu_decode(rise7, trim, cal_type, efuse, first, second);
		int fall7_c = acpm_tmu_decode(fall7, trim, cal_type, efuse, first, second);

		if (rise7 && rise7_c != TMU_NO_TEMP &&
		    (s->rise7_min_c == TMU_NO_TEMP || rise7_c < s->rise7_min_c))
			s->rise7_min_c = rise7_c;
		dev_info(s->dev, "acpm-tmu: %s sensor %u TRIMINFO=%#010x THD_RISE=%#010x rise7=%u (%d C) THD_FALL=%#010x fall7=%u (%d C) INTEN=%#010x RISE7_EN=%u\n",
			 s->name, sensor, trim, rise, rise7, rise7_c, fall, fall7,
			 fall7_c, inten, !!(inten & TMU_INTEN_RISE7));
	}
}

/*
 * Placeholder cooling device (DT samsung,stub-cooling-device = "<type>").
 * 4.9 registered isp_cooling as "thermal-isp-0"; the vendor thermal HAL
 * (thermal_info_config.json) lists it and aborts if no cooling device of
 * that type exists. There is no ISP driver on 6.12, so the stub has a
 * single state 0 ("no throttling"), refuses any other state and touches no
 * hardware. Nothing binds it to a zone (no cooling-maps reference it).
 */
static int acpm_tmu_stub_cdev_get_max_state(struct thermal_cooling_device *cdev,
					    unsigned long *state)
{
	*state = 0;
	return 0;
}

static int acpm_tmu_stub_cdev_get_cur_state(struct thermal_cooling_device *cdev,
					    unsigned long *state)
{
	*state = 0;
	return 0;
}

static int acpm_tmu_stub_cdev_set_cur_state(struct thermal_cooling_device *cdev,
					    unsigned long state)
{
	return state ? -EINVAL : 0;
}

static const struct thermal_cooling_device_ops acpm_tmu_stub_cdev_ops = {
	.get_max_state = acpm_tmu_stub_cdev_get_max_state,
	.get_cur_state = acpm_tmu_stub_cdev_get_cur_state,
	.set_cur_state = acpm_tmu_stub_cdev_set_cur_state,
};

static void acpm_tmu_register_stub_cdev(struct device *dev, struct device_node *np)
{
	struct thermal_cooling_device *cdev;
	const char *type;

	if (of_property_read_string(np, "samsung,stub-cooling-device", &type))
		return;
	cdev = devm_thermal_of_cooling_device_register(dev, NULL, type, NULL,
						       &acpm_tmu_stub_cdev_ops);
	if (IS_ERR(cdev))
		dev_warn(dev, "stub cooling device %s: %ld\n", type, PTR_ERR(cdev));
	else
		dev_info(dev, "stub cooling device %s = cooling_device%d, max_state 0 (no driver behind it, never throttles)\n",
			 type, cdev->id);
}

/*
 * 4.9 re-initialised the TMU here (trim, thresholds, CORE_EN, THERM_TRIP_EN).
 * This driver writes no TMU register: it only checks whether the block kept
 * the bootloader's state across sleep.
 */
static int acpm_tmu_sensor_resume(struct device *dev)
{
	struct acpm_tmu_sensor *s = dev_get_drvdata(dev);
	bool core_en, trip_en;
	u32 control;

	if (!s || !s->base)
		return 0;
	control = readl(s->base + TMU_REG_CONTROL);
	if (control == s->control)
		return 0;
	/* other CONTROL bits may be the plugin's business: note them quietly */
	if (!((control ^ s->control) & (TMU_CORE_EN | TMU_THERM_TRIP_EN))) {
		if (crownlte_loglimit(&acpm_tmu_pm_ll))
			dev_info(dev, "%s: TMU CONTROL %#010x -> %#010x across sleep (CORE_EN/THERM_TRIP_EN unchanged)\n",
				 s->name, s->control, control);
		s->control = control;
		return 0;
	}
	core_en = control & TMU_CORE_EN;
	trip_en = control & TMU_THERM_TRIP_EN;
	dev_crit(dev, "%s: TMU CONTROL %#010x -> %#010x across sleep: CORE_EN %u->%u THERM_TRIP_EN %u->%u%s%s\n",
		 s->name, s->control, control, s->core_en, core_en, s->trip_en, trip_en,
		 s->trip_en && !trip_en ? "; hardware thermal trip LOST (software critical trips remain)" : "",
		 s->tzd && s->core_en && !core_en ?
		 "; temperatures stale: zone reports errors and goes critical" : "");
	s->control = control;
	s->trip_en = trip_en;
	WRITE_ONCE(s->core_en, core_en);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(acpm_tmu_sensor_pm, NULL, acpm_tmu_sensor_resume);

static int acpm_tmu_sensor_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct acpm_tmu_sensor *s;
	struct resource *res;
	void __iomem *base;
	bool ready;
	int ret;

	mutex_lock(&acpm_tmu_state_lock);
	ret = acpm_tmu.dev ? 0 : -EPROBE_DEFER;
	ready = acpm_tmu.ready;
	mutex_unlock(&acpm_tmu_state_lock);
	if (ret)
		return ret;

	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->dev = dev;
	s->cooling_cpu = -1;
	if (of_property_read_u32(np, "id", &s->id) || s->id > 0xff)
		return dev_err_probe(dev, -EINVAL, "missing or invalid id\n");
	if (of_property_read_u32(np, "sensors", &s->sensors) || !s->sensors ||
	    s->sensors >= BIT(TMU_TOTAL_SENSORS))
		return dev_err_probe(dev, -EINVAL, "missing or invalid sensors mask\n");
	if (of_property_read_string(np, "tmu_name", &s->name))
		s->name = dev_name(dev);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < TMU_REG_EXTENT)
		return dev_err_probe(dev, -EINVAL, "TMU register window too small\n");
	/* BIG/LITTLE and G3D/ISP share one TMU block: map, do not claim. */
	base = devm_ioremap(dev, res->start, TMU_REG_EXTENT);
	if (!base)
		return -ENOMEM;
	acpm_tmu_report_hw_trip(s, base);
	s->base = base;		/* kept for the read-only resume check */

	/* suspend after, resume before the core (4.9: AP_SUSPEND after all zones) */
	if (!device_link_add(dev, acpm_tmu.dev, DL_FLAG_STATELESS))
		dev_warn(dev, "%s: no device link to the ACPM TMU core (PM order by probe order only)\n",
			 s->name);

	if (ready && s->core_en) {
		s->tzd = devm_thermal_of_zone_register(dev, 0, s, &acpm_tmu_ops);
		if (IS_ERR(s->tzd))
			return dev_err_probe(dev, PTR_ERR(s->tzd),
					     "%s: thermal zone registration failed\n", s->name);
		dev_info(dev, "%s tzid=%u thermal zone registered\n", s->name, s->id);
		acpm_tmu_parity_init(s);
	} else {
		s->tzd = NULL;
		dev_err(dev, "%s tzid=%u thermal zone NOT registered: %s\n", s->name, s->id,
			!ready ? "ACPM TMU not initialised" : "TMU CORE_EN is clear");
	}

	acpm_tmu_register_stub_cdev(dev, np);
	platform_set_drvdata(pdev, s);

	mutex_lock(&acpm_tmu_state_lock);
	if (acpm_tmu.num_sensors < ACPM_TMU_MAX_SENSORS)
		acpm_tmu.sensors[acpm_tmu.num_sensors++] = s;
	mutex_unlock(&acpm_tmu_state_lock);
	return 0;
}

/*
 * 4.9 exynos_tmu_suspend()/exynos_tmu_resume() (exynos_tmu.c:1670-1720)
 * send TMU_IPC_AP_SUSPEND (rsvd = CP network state; no modem here, so 0)
 * once every zone is suspended, and TMU_IPC_AP_RESUME on the first resume
 * (exynos_acpm_tmu.c:156-260), with a response. The APM TMU plugin then
 * stops or hands over its TMU polling while the AP sleeps. Only with DT
 * samsung,suspend-ipc. 4.9 also turned the TMU cores off by register
 * writes; this driver writes no TMU register, here or anywhere.
 *
 * The thermal core stops zone polling at PM_SUSPEND_PREPARE, and this is
 * the only device whose IPC goes to the plugin, so after AP_SUSPEND no
 * READ_TEMP follows until AP_RESUME. Never fails the suspend: the reply is
 * recorded, and the suspend driver refuses its real-sleep stage unless the
 * plugin acknowledged (exynos9810_acpm_tmu_suspend_acked()).
 */
static int acpm_tmu_pm_xfer(u32 type, u32 msg[4])
{
	int ret;

	msg[0] = 0;
	msg[1] = TMU_W1_REQ(type, 0);
	msg[2] = 0;
	msg[3] = 0;
	ret = acpm_tmu_xfer(msg);
	/* Accept only a reply that echoes the request type (see acpm_tmu_read). */
	if (!ret && TMU_W1_TYPE(msg[1]) != type)
		ret = -EPROTO;
	if (!ret && TMU_W1_RET(msg[1]) < 0)
		ret = -EIO;
	return ret;
}

static int acpm_tmu_pm_suspend(struct device *dev)
{
	u32 msg[4] = { };
	int ret;

	/*
	 * crownlte sleep-1: only before a platform ("deep") sleep. s2idle keeps
	 * the integration-10 behaviour (no IPC): the plugin keeps running while
	 * the SoC stays up.
	 */
	WRITE_ONCE(acpm_tmu.suspend_acked, false);
	acpm_tmu.pm_sent = false;
	if (!acpm_tmu.suspend_ipc || pm_suspend_target_state != PM_SUSPEND_MEM)
		return 0;
	acpm_tmu.suspends++;
	acpm_tmu.pm_sent = true;
	if (!READ_ONCE(acpm_tmu.ready)) {
		dev_err(dev, "AP_SUSPEND not sent: plugin/channel not ready\n");
		return 0;
	}
	/* int12 (hw2): READ_TEMP refused from here until AP_RESUME */
	WRITE_ONCE(acpm_tmu.ipc_suspended, true);
	ret = acpm_tmu_pm_xfer(TMU_IPC_AP_SUSPEND, msg);
	memcpy(acpm_tmu.suspend_reply, msg, sizeof(msg));
	WRITE_ONCE(acpm_tmu.suspend_acked, !ret);
	if (ret)
		dev_err(dev, "AP_SUSPEND #%u (cp_state 0) ret=%d reply=%08x %08x %08x %08x -> NO ACK\n",
			acpm_tmu.suspends, ret, msg[0], msg[1], msg[2], msg[3]);
	else if (crownlte_loglimit(&acpm_tmu_pm_ll))
		dev_info(dev, "AP_SUSPEND #%u (cp_state 0) ret=0 reply=%08x %08x %08x %08x -> ack\n",
			 acpm_tmu.suspends, msg[0], msg[1], msg[2], msg[3]);
	return 0;
}

static int acpm_tmu_pm_resume(struct device *dev)
{
	u32 msg[4] = { };
	int ret;

	/* Only after an AP_SUSPEND attempt (deep sleep), see above. */
	if (!acpm_tmu.suspend_ipc || !acpm_tmu.pm_sent)
		return 0;
	acpm_tmu.pm_sent = false;
	acpm_tmu.resumes++;
	WRITE_ONCE(acpm_tmu.suspend_acked, false);
	if (!READ_ONCE(acpm_tmu.ready))
		ret = -ENODEV;
	else
		ret = acpm_tmu_pm_xfer(TMU_IPC_AP_RESUME, msg);
	/*
	 * Kept and latched (fix round 1, Sol finding 4): after a failed
	 * AP_RESUME the plugin may still be in its AP-suspended mode, so no
	 * later sleep may rely on it. The suspend driver refuses its real
	 * sleep and fails S1c on it.
	 */
	memcpy(acpm_tmu.resume_reply, msg, sizeof(msg));
	WRITE_ONCE(acpm_tmu.resume_ret, ret);
	/* int12 (hw2): reads go on even without an ack; the latch below records it */
	WRITE_ONCE(acpm_tmu.ipc_suspended, false);
	if (ret) {
		WRITE_ONCE(acpm_tmu.resume_failed, true);
		dev_err(dev, "AP_RESUME #%u ret=%d reply=%08x %08x %08x %08x -> NO ACK (latched: no further real sleep this boot)\n",
			acpm_tmu.resumes, ret, msg[0], msg[1], msg[2], msg[3]);
	} else {
		WRITE_ONCE(acpm_tmu.resumes_acked, acpm_tmu.resumes_acked + 1);
		if (crownlte_loglimit(&acpm_tmu_pm_ll))
			dev_info(dev, "AP_RESUME #%u ret=0 reply=%08x %08x %08x %08x -> ack\n",
				 acpm_tmu.resumes, msg[0], msg[1], msg[2], msg[3]);
	}
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(acpm_tmu_pm_ops, acpm_tmu_pm_suspend,
				acpm_tmu_pm_resume);

/* sleep-1 arbiter: AP_SUSPEND/AP_RESUME configured and no AP_RESUME failed. */
bool exynos9810_acpm_tmu_suspend_configured(void)
{
	return acpm_tmu.suspend_ipc && READ_ONCE(acpm_tmu.ready) &&
	       !READ_ONCE(acpm_tmu.resume_failed);
}

/* For the suspend driver's syscore gate (crownlte-suspend.h). */
bool exynos9810_acpm_tmu_suspend_acked(u32 reply[4])
{
	bool acked = READ_ONCE(acpm_tmu.suspend_acked);

	if (reply)
		memcpy(reply, acpm_tmu.suspend_reply, sizeof(acpm_tmu.suspend_reply));
	/* No ack counts after a failed AP_RESUME (latched). */
	return acpm_tmu.suspend_ipc && acked && !READ_ONCE(acpm_tmu.resume_failed);
}

bool exynos9810_acpm_tmu_resume_status(unsigned int *acked, int *last_ret,
				       u32 reply[4])
{
	if (acked)
		*acked = READ_ONCE(acpm_tmu.resumes_acked);
	if (last_ret)
		*last_ret = READ_ONCE(acpm_tmu.resume_ret);
	if (reply)
		memcpy(reply, acpm_tmu.resume_reply, sizeof(acpm_tmu.resume_reply));
	return !READ_ONCE(acpm_tmu.resume_failed);
}

static const struct of_device_id acpm_tmu_core_match[] = {
	{ .compatible = "samsung,exynos9810-acpm-tmu" },
	{ }
};

static const struct of_device_id acpm_tmu_sensor_match[] = {
	{ .compatible = "samsung,exynos9810-tmu" },
	{ }
};

static struct platform_driver acpm_tmu_core_driver = {
	.probe = acpm_tmu_core_probe,
	.driver = {
		.name = "exynos9810-acpm-tmu",
		.of_match_table = acpm_tmu_core_match,
		.pm = pm_sleep_ptr(&acpm_tmu_pm_ops),
		.suppress_bind_attrs = true,
	},
};

static struct platform_driver acpm_tmu_sensor_driver = {
	.probe = acpm_tmu_sensor_probe,
	.driver = {
		.name = "exynos9810-tmu",
		.of_match_table = acpm_tmu_sensor_match,
		.pm = pm_sleep_ptr(&acpm_tmu_sensor_pm),
		.suppress_bind_attrs = true,
	},
};

static int __init acpm_tmu_init(void)
{
	int ret;

	ret = platform_driver_register(&acpm_tmu_core_driver);
	if (ret)
		return ret;
	ret = platform_driver_register(&acpm_tmu_sensor_driver);
	if (ret)
		platform_driver_unregister(&acpm_tmu_core_driver);
	return ret;
}
device_initcall(acpm_tmu_init);
