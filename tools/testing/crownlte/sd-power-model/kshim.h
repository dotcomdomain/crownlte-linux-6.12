/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Host shim for the crownlte G-SD power model (int15 s1): just enough of
 * the kernel for the real crownlte-acpm-sd.c, the dw_mmc.h structures, the
 * dw_mmc.c / mmc core / mmc regulator functions extract.py copies, and a
 * small regulator core with the 6.12 consumer semantics the MMC code uses.
 */
#ifndef SD_MODEL_KSHIM_H
#define SD_MODEL_KSHIM_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <asm-generic/errno.h>

#ifndef __KERNEL__
#define __KERNEL__
#endif

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;
typedef unsigned long long dma_addr_t;
typedef unsigned long long resource_size_t;
typedef long long ktime_t;
typedef int suspend_state_t;
typedef unsigned int gfp_t;

#define __iomem
#define __force
#define __init
#define __exit
#define __must_check
#define GFP_KERNEL 0
#define THIS_MODULE NULL
#define BIT(n) (1UL << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define USEC_PER_MSEC 1000L
#define NSEC_PER_MSEC 1000000L
#define likely(x) (x)
#define wmb() do { } while (0)
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define unlikely(x) (x)
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define EXPORT_SYMBOL(x)
#define EXPORT_SYMBOL_GPL(x)
#define MODULE_DEVICE_TABLE(a, b)
#define MODULE_DESCRIPTION(x)
#define MODULE_LICENSE(x)
#define MODULE_AUTHOR(x)
#define MODULE_ALIAS(x)

#ifndef ENOMEDIUM
#define ENOMEDIUM 123
#endif
#define EPROBE_DEFER 517
#define ENOTRECOVERABLE 131

#define MAX_ERRNO 4095
#define IS_ERR_VALUE(x) ((unsigned long)(void *)(x) >= (unsigned long)-MAX_ERRNO)
static inline void *ERR_PTR(long e) { return (void *)e; }
static inline long PTR_ERR(const void *p) { return (long)p; }
static inline bool IS_ERR(const void *p) { return IS_ERR_VALUE((unsigned long)p); }
static inline bool IS_ERR_OR_NULL(const void *p) { return !p || IS_ERR(p); }

static inline int fls(unsigned int x) { return x ? 32 - __builtin_clz(x) : 0; }
#define ffs(x) __builtin_ffs(x)
#define ilog2(n) (fls(n) - 1)

/* ---- logging: one model hook (model.c) ---- */
struct device;
void model_log(int level, const struct device *dev, const char *fmt, ...);
#define KERN_ERR 3
#define dev_err(d, ...) model_log(3, d, __VA_ARGS__)
#define dev_warn(d, ...) model_log(4, d, __VA_ARGS__)
#define dev_info(d, ...) model_log(6, d, __VA_ARGS__)
#define dev_dbg(d, ...) model_log(7, d, __VA_ARGS__)
#define dev_err_ratelimited dev_err
#define dev_warn_ratelimited dev_warn
#define pr_err(...) model_log(3, NULL, __VA_ARGS__)
#define pr_warn(...) model_log(4, NULL, __VA_ARGS__)
#define pr_info(...) model_log(6, NULL, __VA_ARGS__)
#define pr_debug(...) model_log(7, NULL, __VA_ARGS__)
#define WARN_ON(c) ({ int __w = !!(c); if (__w) model_log(2, NULL, "WARN_ON %s:%d", __FILE__, __LINE__); __w; })
struct va_format { const char *fmt; va_list *va; };
static inline int dev_err_probe(const struct device *dev, int err, const char *fmt, ...)
{
	model_log(3, dev, "probe error %d", err);
	return err;
}

/* ---- time ---- */
extern long long model_time_us;
static inline ktime_t ktime_get(void) { return model_time_us * 1000; }
static inline s64 ktime_us_delta(ktime_t a, ktime_t b) { return (a - b) / 1000; }
static inline unsigned long long ktime_get_boottime_ns(void) { return model_time_us * 1000ULL; }
static inline void usleep_range(unsigned long a, unsigned long b) { model_time_us += a; }
static inline void udelay(unsigned long us) { model_time_us += us; }
static inline void mdelay(unsigned long ms) { model_time_us += ms * 1000; }
static inline void msleep(unsigned int ms) { model_time_us += ms * 1000; }
static inline void fsleep(unsigned long us) { model_time_us += us; }

/* ---- locks, bits, lists, timers ---- */
typedef struct { int locked; } spinlock_t;
static inline void spin_lock_bh(spinlock_t *l) { l->locked++; }
static inline void spin_unlock_bh(spinlock_t *l) { l->locked--; }
static inline void set_bit(int nr, unsigned long *a) { *a |= 1UL << nr; }
static inline void clear_bit(int nr, unsigned long *a) { *a &= ~(1UL << nr); }
static inline int test_bit(int nr, const unsigned long *a) { return !!(*a & (1UL << nr)); }
struct list_head { struct list_head *next, *prev; };
struct timer_list { int pending; };
struct work_struct { int x; };
/* int15 s5: delayed work, mutex, jiffies (1 ms), runtime PM, detect change */
struct delayed_work { struct work_struct work; int pending; unsigned long delay;
	void (*fn)(struct work_struct *); };
struct workqueue_struct { int x; };
extern struct workqueue_struct *system_wq;
#define INIT_DELAYED_WORK(dw, f) do { (dw)->fn = (f); (dw)->pending = 0; } while (0)
static inline bool mod_delayed_work(struct workqueue_struct *wq, struct delayed_work *dw,
				    unsigned long d)
{
	dw->pending = 1;
	dw->delay = d;
	return true;
}
static inline bool cancel_delayed_work_sync(struct delayed_work *dw)
{
	int p = dw->pending;

	dw->pending = 0;
	return p;
}
#define to_delayed_work(w) container_of(w, struct delayed_work, work)
struct mutex { int locked; };
void model_mutex_fail(void);
static inline void mutex_init(struct mutex *m) { m->locked = 0; }
static inline void mutex_lock(struct mutex *m) { if (m->locked) model_mutex_fail(); m->locked = 1; }
static inline void mutex_unlock(struct mutex *m) { m->locked = 0; }
#define jiffies ((unsigned long)(model_time_us / 1000))
#define msecs_to_jiffies(ms) ((unsigned long)(ms))
#define time_before(a, b) ((long)((a) - (b)) < 0)
#define READ_ONCE(x) (x)
struct hrtimer { int x; };
struct scatterlist { int x; };
struct sg_mapping_iter { int x; };
static inline int del_timer(struct timer_list *t) { int p = t->pending; t->pending = 0; return p; }

/* ---- MMIO: model.c owns the register file ---- */
u32 model_readl(const volatile void *addr);
void model_writel(u32 v, volatile void *addr);
#define readl_relaxed(a) model_readl(a)
#define writel_relaxed(v, a) model_writel((v), (a))
#define readl(a) model_readl(a)
#define writel(v, a) model_writel((v), (a))
#define readw_relaxed(a) ((u16)model_readl(a))
#define writew_relaxed(v, a) model_writel((v), (a))
#define __raw_writel(v, a) model_writel((v), (a))
#define __raw_readl(a) model_readl(a)
/* evaluated once: a condition that does not hold yet is a timeout */
#define readl_poll_timeout(addr, val, cond, sleep_us, timeout_us)	\
	({ int __r = -ETIMEDOUT; (val) = model_readl(addr);		\
	   if (cond) __r = 0; else model_time_us += (timeout_us); __r; })
#define readl_poll_timeout_atomic readl_poll_timeout

/* ---- devices, OF, sysfs ---- */
struct device_node { const char *name; struct device_node *child[4]; int nchild;
	bool selftest; };
struct device { struct device_node *of_node; void *driver_data; const char *name; };
struct platform_device { struct device dev; };
static inline void *dev_get_drvdata(const struct device *d) { return d->driver_data; }
static inline void *platform_get_drvdata(const struct platform_device *p) { return p->dev.driver_data; }
extern int model_rpm_gets, model_rpm_puts;
static inline int pm_runtime_get_sync(struct device *d) { model_rpm_gets++; return 0; }
static inline void pm_runtime_mark_last_busy(struct device *d) { }
static inline int pm_runtime_put_autosuspend(struct device *d) { model_rpm_puts++; return 0; }
struct of_device_id { const char *compatible; const void *data; };
struct device_driver { const char *name; const struct of_device_id *of_match_table;
	bool suppress_bind_attrs; const void *pm; int probe_type; };
struct platform_driver { struct device_driver driver; int (*probe)(struct platform_device *);
	void (*remove_new)(struct platform_device *); };
#define module_platform_driver(d) static struct platform_driver *model_driver_ptr __attribute__((unused)) = &(d)
void *devm_kzalloc(struct device *dev, size_t n, gfp_t f);
bool of_property_read_bool(const struct device_node *np, const char *name);
struct device_node *of_get_child_by_name(const struct device_node *np, const char *name);
static inline void of_node_put(struct device_node *np) { }
struct attribute { const char *name; };
struct device_attribute { struct attribute attr;
	ssize_t (*show)(struct device *, struct device_attribute *, char *); };
struct attribute_group { struct attribute **attrs; };
#define DEVICE_ATTR_RO(n) struct device_attribute dev_attr_##n = { { #n }, n##_show }
int devm_device_add_group(struct device *dev, const struct attribute_group *g);
#define sysfs_emit(buf, ...) sprintf(buf, __VA_ARGS__)

/* ---- regulator core (consumer + driver API) ---- */
#define REGULATOR_VOLTAGE 0
#define REGULATOR_CHANGE_VOLTAGE 0x1
#define REGULATOR_CHANGE_STATUS 0x8
struct regulator_dev;
struct regulator_ops {
	int (*enable)(struct regulator_dev *);
	int (*disable)(struct regulator_dev *);
	int (*is_enabled)(struct regulator_dev *);
	int (*list_voltage)(struct regulator_dev *, unsigned int);
	int (*map_voltage)(struct regulator_dev *, int, int);
	int (*get_voltage_sel)(struct regulator_dev *);
	int (*set_voltage_sel)(struct regulator_dev *, unsigned int);
	int (*set_voltage_time_sel)(struct regulator_dev *, unsigned int, unsigned int);
};
struct regulator_desc {
	const char *name; const char *of_match; const char *regulators_node; int id;
	const struct regulator_ops *ops; int type; void *owner;
	const unsigned int *volt_table; unsigned int n_voltages;
	unsigned int enable_time; unsigned int ramp_delay;
};
struct regulation_constraints {
	const char *name; int min_uV, max_uV; unsigned int valid_ops_mask;
	unsigned int ramp_delay; bool apply_uV; bool always_on;
};
struct regulator_init_data { struct regulation_constraints constraints; };
struct regulator_config {
	struct device *dev; const struct regulator_init_data *init_data;
	void *driver_data; struct device_node *of_node;
};
struct regulator_dev {
	const struct regulator_desc *desc; struct regulation_constraints *constraints;
	void *reg_data; int use_count; struct device_node *of_node;
};
struct regulator { struct regulator_dev *rdev; int min_uV, max_uV; };
static inline void *rdev_get_drvdata(struct regulator_dev *r) { return r->reg_data; }
static inline int rdev_get_id(struct regulator_dev *r) { return r->desc->id; }
static inline const char *rdev_get_name(struct regulator_dev *r) { return r->desc->name; }
int regulator_list_voltage_table(struct regulator_dev *rdev, unsigned int sel);
int regulator_map_voltage_iterate(struct regulator_dev *rdev, int min_uV, int max_uV);
struct regulator_dev *devm_regulator_register(struct device *dev,
		const struct regulator_desc *desc, const struct regulator_config *cfg);
struct regulator_init_data *of_get_regulator_init_data(struct device *dev,
		struct device_node *node, const struct regulator_desc *desc);
int regulator_enable(struct regulator *r);
int regulator_disable(struct regulator *r);
int regulator_set_voltage(struct regulator *r, int min_uV, int max_uV);
int regulator_get_voltage(struct regulator *r);
int regulator_is_supported_voltage(struct regulator *r, int min_uV, int max_uV);
int regulator_count_voltages(struct regulator *r);
int regulator_list_voltage(struct regulator *r, unsigned int sel);
static inline int regulator_set_voltage_triplet(struct regulator *regulator,
						int min_uV, int target_uV, int max_uV)
{
	if (regulator_set_voltage(regulator, target_uV, max_uV) == 0)
		return 0;
	return regulator_set_voltage(regulator, min_uV, max_uV);
}

/* ---- MMC ---- */
#define MMC_POWER_OFF 0
#define MMC_POWER_UP 1
#define MMC_POWER_ON 2
#define MMC_POWER_UNDEFINED 3
#define MMC_SIGNAL_VOLTAGE_330 0
#define MMC_SIGNAL_VOLTAGE_180 1
#define MMC_SIGNAL_VOLTAGE_120 2
#define MMC_BUSMODE_OPENDRAIN 1
#define MMC_BUSMODE_PUSHPULL 2
#define MMC_CS_DONTCARE 0
#define MMC_CS_HIGH 1
#define MMC_BUS_WIDTH_1 0
#define MMC_BUS_WIDTH_4 2
#define MMC_BUS_WIDTH_8 3
#define MMC_TIMING_LEGACY 0
#define MMC_TIMING_MMC_HS 1
#define MMC_TIMING_SD_HS 2
#define MMC_TIMING_UHS_SDR12 3
#define MMC_TIMING_UHS_SDR25 4
#define MMC_TIMING_UHS_SDR50 5
#define MMC_TIMING_UHS_SDR104 6
#define MMC_TIMING_UHS_DDR50 7
#define MMC_TIMING_MMC_DDR52 8
#define MMC_TIMING_MMC_HS200 9
#define MMC_TIMING_MMC_HS400 10
#define MMC_CAP_NEEDS_POLL (1 << 5)
#define MMC_CAP2_FULL_PWR_CYCLE (1 << 2)
#define MMC_CAP2_HS400_ES (1 << 20)
#define MMC_VDD_165_195 0x00000080
#define MMC_VDD_35_36 0x00800000
#define SD_SWITCH_VOLTAGE 11
#define MMC_RSP_R1 0x15
#define MMC_CMD_AC 0
#define R1_ERROR (1 << 19)
#define MMC_GO_IDLE_STATE 0
#define MMC_SEND_STATUS 13

struct mmc_ios {
	unsigned int clock; unsigned short vdd; unsigned int power_delay_ms;
	unsigned char bus_mode, chip_select, power_mode, bus_width, timing,
		signal_voltage, drv_type;
	bool enhanced_strobe;
};
struct mmc_command { u32 opcode, arg, resp[4]; unsigned int flags; int error;
	struct mmc_data *data; };
struct mmc_data { int error; };
struct mmc_request { struct mmc_command *cmd; struct mmc_data *data;
	struct mmc_command *stop; };
struct mmc_host;
struct mmc_card { struct mmc_host *host; };
struct mmc_host_ops {
	void (*request)(struct mmc_host *, struct mmc_request *);
	void (*set_ios)(struct mmc_host *, struct mmc_ios *);
	int (*start_signal_voltage_switch)(struct mmc_host *, struct mmc_ios *);
	int (*card_busy)(struct mmc_host *);
	void (*hs400_enhanced_strobe)(struct mmc_host *, struct mmc_ios *);
	int (*select_drive_strength)(struct mmc_card *, unsigned int, int, int, int *);
};
struct mmc_cqe_ops { void (*cqe_off)(struct mmc_host *); };
struct mmc_supply { struct regulator *vmmc, *vqmmc; };
struct mmc_host {
	struct device class_dev; struct device *parent;
	const struct mmc_host_ops *ops; struct mmc_ios ios;
	u32 caps, caps2, ocr_avail; unsigned int f_init, f_min, f_max, actual_clock;
	struct mmc_supply supply; bool regulator_enabled;
	bool cqe_on; const struct mmc_cqe_ops *cqe_ops;
	void *private;
};
static inline void *mmc_priv(struct mmc_host *h) { return h->private; }
static inline struct device *mmc_dev(struct mmc_host *h) { return h->parent; }
static inline const char *mmc_hostname(struct mmc_host *h) { return "mmc0"; }
static inline int mmc_host_is_spi(struct mmc_host *h) { return 0; }
static inline void mmc_retune_disable(struct mmc_host *h) { }
static inline void mmc_crypto_set_initial_state(struct mmc_host *h) { }
static inline void mmc_pwrseq_pre_power_on(struct mmc_host *h) { }
static inline void mmc_pwrseq_post_power_on(struct mmc_host *h) { }
static inline void mmc_pwrseq_power_off(struct mmc_host *h) { }
static inline void mmc_delay(unsigned int ms) { model_time_us += ms * 1000; }
void mmc_request_done(struct mmc_host *h, struct mmc_request *mrq);
void mmc_detect_change(struct mmc_host *h, unsigned long delay);
int mmc_wait_for_cmd(struct mmc_host *h, struct mmc_command *cmd, int retries);
static inline int mmc_gpio_get_ro(struct mmc_host *h) { return 0; }
static inline int mmc_gpio_get_cd(struct mmc_host *h) { return -1; }

/* prototypes of the copied MMC core functions (extract.py keeps their linkage) */
void mmc_set_initial_state(struct mmc_host *host);
int mmc_set_signal_voltage(struct mmc_host *host, int signal_voltage);
void mmc_set_initial_signal_voltage(struct mmc_host *host);
int mmc_host_set_uhs_voltage(struct mmc_host *host);
int mmc_set_uhs_voltage(struct mmc_host *host, u32 ocr);
void mmc_power_up(struct mmc_host *host, u32 ocr);
void mmc_power_off(struct mmc_host *host);
void mmc_power_cycle(struct mmc_host *host, u32 ocr);
u32 mmc_vddrange_to_ocrmask(int vdd_min, int vdd_max);
int mmc_regulator_set_ocr(struct mmc_host *mmc, struct regulator *supply,
			  unsigned short vdd_bit);
int mmc_regulator_set_vqmmc(struct mmc_host *mmc, struct mmc_ios *ios);

#endif
