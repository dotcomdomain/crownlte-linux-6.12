/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Exynos9810 (crownlte) platform layer for the Samsung r38p1-01bet0 kbase.
 *
 * Private state shared by the platform, DVFS and self-test files.
 */
#ifndef _MALI_EXYNOS9810_H_
#define _MALI_EXYNOS9810_H_

#include <linux/bits.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/pm_qos.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>

struct device;
struct devfreq;
struct kbase_device;
struct regmap;
struct thermal_cooling_device;

#define XG_PFX			"mali exynos9810: "
#define XG_ST_PFX		"mali selftest: "

/* PMU (0x14060000), 4.9 flexpmu_cal_local_exynos9810.h embedded_g3d_* */
#define XG_PMU_G3D_CONFIGURATION	0x4040
#define XG_PMU_G3D_STATUS		0x4044
#define XG_PMU_G3D_LOCAL_PWR_MASK	0xf	/* 4.9 gpu_pmu_status_local_pwr_mask */

/*
 * PMU PWR_EMBEDDED_G3D block (G3D rail sequencer). OPTION 0x4680 / DURATION
 * 0x4684 are named in 4.9 flexpmu_cal_system_exynos9810.h pmucal_lpm_init;
 * 0x4678/0x467c are the registers the APM firmware G3D rail routine writes
 * (1/0) and polls (bit 0); CONFIGURATION/STATUS by the usual PMU layout.
 */
#define XG_PMU_G3D_PWR_CONFIGURATION	0x4678
#define XG_PMU_G3D_PWR_STATUS		0x467c
#define XG_PMU_G3D_PWR_STATUS_ON	BIT(0)

/* S2MPS18 PMIC (ACPM type 1) BUCK6 = vdd_g3d control, read only here */
#define XG_S2MPS18_B6CTRL		0x2a

enum xg_pd_mode {
	XG_PD_OFF,		/* stage 1: domain never switched */
	XG_PD_BOOT_ON,		/* switch on at probe if off; never off */
	XG_PD_RUNTIME,		/* + off after kbase GPU power-off (4.9) */
};

/* CMU_G3D (0x17400000): PLL_CON0_MUX_CLKCMU_EMBEDDED_G3D_USER, bit 4 MUX_SEL */
#define XG_CMU_G3D_MUX_USER		0x0100
#define XG_CMU_G3D_MUX_USER_SEL		BIT(4)
#define XG_CMU_G3D_MAP_SIZE		0x1000

#define XG_MAX_LEVELS			16
#define XG_TABLE_COLS			5	/* kHz, min %, max %, stay, MIF kHz */

struct xg_level {
	unsigned int khz;
	unsigned int min_util;
	unsigned int max_util;
	unsigned int staycount;
	unsigned int mif_khz;
};

struct exynos9810_gpu {
	struct kbase_device *kbdev;
	struct device *dev;
	struct regmap *pmu;
	void __iomem *cmu;	/* CMU_G3D, read only */
	u32 cal_id;
	u32 gpu_id;
	unsigned int boot_khz;	/* CMU readback at probe */

	/* DVFS. Step 0 is the highest level (4.9 gpu_dvfs_table order). */
	struct xg_level levels[XG_MAX_LEVELS];
	unsigned int nr_levels;
	bool dvfs_enabled;

	spinlock_t lock;		/* governor state below */
	unsigned int step;		/* governor target */
	unsigned int down_req;
	unsigned int hs_step;		/* interactive highspeed level */
	unsigned int hs_load;
	unsigned int hs_delay;
	unsigned int delay_count;
	unsigned int thermal_cap;	/* lowest step index thermal allows */
	unsigned int user_max_step;	/* sysfs gpu_max_clock */
	unsigned int user_min_step;	/* sysfs gpu_min_clock */
	unsigned int last_util;
	bool hold;			/* self-test owns the clock */
	bool gpu_on;			/* between power_on and power_off callbacks */
	/* eff-1 (lock): kbase metrics timer parked while the GPU stays off */
	bool metrics_parked;
	unsigned long off_jiffies;	/* last power_off callback */

	struct mutex set_lock;		/* serializes CAL rate changes */
	unsigned int cur_step;		/* applied level (set_lock) */
	unsigned long nr_sets;
	unsigned long nr_set_errors;
	struct workqueue_struct *wq;
	struct work_struct set_work;
	struct delayed_work idle_work;

	struct thermal_cooling_device *cdev;

	struct devfreq *mif;
	struct dev_pm_qos_request mif_req;
	bool mif_lookup_done;

	struct kobject *kobj;
	struct delayed_work selftest_work;
	unsigned long nr_power_on;
	unsigned long nr_power_off;

	/* G3D power domain (mali_exynos9810_pd.c). Lock order: pd_lock, set_lock. */
	enum xg_pd_mode pd_mode;
	u32 pd_cal_id;
	u32 pd_need_smc;
	unsigned int pd_off_delay_ms;
	struct mutex pd_lock;
	struct delayed_work pd_off_work;
	bool pd_failed;			/* a transition failed: no more power-off */
	bool pd_state_lost;		/* domain cycled since the last kbase power on */
	unsigned long nr_pd_on;
	unsigned long nr_pd_off;
	unsigned long nr_pd_errors;
	/* gpu-pm-1: power-on failures (written under pd_lock) */
	bool pd_dead;			/* the last power-on attempt failed */
	/*
	 * R1-S1/S2: a power-on transition failed part-way (e.g. the DTZPC
	 * restore after the domain and its clock were already on). "Domain
	 * on" is then not "usable": no register access, and the next attempt
	 * reruns the whole approved on-sequence instead of short-cutting.
	 */
	bool pd_incomplete;
	unsigned long pd_retry_at;	/* jiffies: no new attempt before */

	/*
	 * gpu-pm-1: system suspend (mali_exynos9810_pm.c). sys_suspended and
	 * sys_resume_reset under lock; the rest is written only from the kbase
	 * power callbacks (serialised by kbase pm.lock or kbase suspended) and
	 * the PM trial, read by sysfs.
	 */
	bool sys_suspended;		/* power_suspend done, no power-on since */
	bool sys_resume_reset;		/* the next power-on reports state lost */
	bool fenced;			/* kbdev->reg_fenced set by us */
	const char *sys_pd_last;	/* domain outcome of the last suspend */
	unsigned long nr_sys_suspend;
	unsigned long nr_sys_resume;
	unsigned long nr_sys_pd_off;	/* switched off by the suspend */
	unsigned long nr_sys_pd_was_off;	/* already off (runtime PM) */
	unsigned long nr_sys_pd_skip;	/* kept on: no runtime control, latch, busy */
	unsigned long nr_sys_pd_fail;
	unsigned long nr_sys_late_resume;	/* cleared by PM_POST_SUSPEND */
	unsigned long nr_fence;
	unsigned long nr_unfence;
	struct delayed_work pm_test_work;
	u32 pm_test_ms;
	char pm_test_result[192];
};

extern struct exynos9810_gpu *exynos9810_gpu;

bool xg_pd_is_on(struct exynos9810_gpu *g, u32 *cfg, u32 *status);
u32 xg_cmu_mux(struct exynos9810_gpu *g);

int xg_dvfs_init(struct exynos9810_gpu *g);
int xg_dvfs_late_init(struct exynos9810_gpu *g);
void xg_dvfs_term(struct exynos9810_gpu *g);
void xg_dvfs_power_on(struct exynos9810_gpu *g);
void xg_dvfs_power_off(struct exynos9810_gpu *g);
int xg_dvfs_apply(struct exynos9810_gpu *g, unsigned int step, unsigned long *readback);
int xg_dvfs_khz_to_step(struct exynos9810_gpu *g, unsigned int khz);
unsigned int xg_dvfs_cur_khz(struct exynos9810_gpu *g);
void xg_dvfs_hold(struct exynos9810_gpu *g, bool hold);
int xg_sysfs_init(struct exynos9810_gpu *g);
void xg_sysfs_term(struct exynos9810_gpu *g);

int xg_pd_init(struct exynos9810_gpu *g);
void xg_pd_term(struct exynos9810_gpu *g);
int xg_pd_on_locked(struct exynos9810_gpu *g, const char *why);
int xg_pd_off_locked(struct exynos9810_gpu *g, const char *why);
bool xg_pd_may_power_off(struct exynos9810_gpu *g);
int xg_pd_power_on(struct exynos9810_gpu *g);
bool xg_pd_usable(struct exynos9810_gpu *g, u32 *cfg, u32 *st, u32 *pwr,
		  u32 *mux);
void xg_pd_power_off(struct exynos9810_gpu *g);
const char *xg_pd_suspend(struct exynos9810_gpu *g);

void xg_dvfs_suspend(struct exynos9810_gpu *g);
void xg_dvfs_resume(struct exynos9810_gpu *g);
bool xg_dvfs_metrics_parked(struct exynos9810_gpu *g);

void xg_power_suspend(struct kbase_device *kbdev);
int xg_pm_power_on_done(struct exynos9810_gpu *g, int pd_ret);
int xg_pm_init(struct exynos9810_gpu *g);
void xg_pm_term(struct exynos9810_gpu *g);
extern struct kobj_attribute xg_attr_gpu_pm;
const char *xg_pd_mode_str(struct exynos9810_gpu *g);

void xg_selftest_schedule(struct exynos9810_gpu *g);
void xg_selftest_cancel(struct exynos9810_gpu *g);

#endif /* _MALI_EXYNOS9810_H_ */
