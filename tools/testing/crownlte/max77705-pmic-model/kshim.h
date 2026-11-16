/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Minimal kernel API shim to compile drivers/soc/samsung/crownlte-max77705-pmic.c
 * on the host (int15 s1). The simulated hardware (MAX77705 register file at
 * 0x66, the AP PWM timer 1, hrtimer, workqueues, sysfs) lives in model.c.
 */
#ifndef KSHIM_H
#define KSHIM_H
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/types.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef unsigned long long u64;
typedef long long s64;
typedef s64 ktime_t;
typedef unsigned short umode_t;
typedef unsigned int gfp_t;
#define GFP_KERNEL 0
#define PAGE_SIZE 4096UL
#define NSEC_PER_SEC 1000000000L
#define NSEC_PER_MSEC 1000000L
#define IS_ENABLED(x) 1
#define IS_REACHABLE(x) 1

#define BIT(n) (1U << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define container_of(p, T, m) ((T *)((char *)(p) - offsetof(T, m)))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define min(a, b) ({ __typeof__(a) _a = (a); __typeof__(b) _b = (b); _a < _b ? _a : _b; })
#define max(a, b) ({ __typeof__(a) _a = (a); __typeof__(b) _b = (b); _a > _b ? _a : _b; })
#define max3(a, b, c) max(max(a, b), c)
#define min_t(T, a, b) ((T)(a) < (T)(b) ? (T)(a) : (T)(b))
#define max_t(T, a, b) ((T)(a) > (T)(b) ? (T)(a) : (T)(b))
#define clamp_t(T, v, lo, hi) min_t(T, max_t(T, v, lo), hi)
#define clamp(v, lo, hi) min(max(v, lo), hi)
#define EXPORT_SYMBOL_GPL(x)
#define MODULE_DEVICE_TABLE(a, b)
#define MODULE_DESCRIPTION(x)
#define MODULE_LICENSE(x)
#define module_i2c_driver(d)
#define pm_sleep_ptr(p) (p)
#define MKDEV(a, b) 0
#define __maybe_unused __attribute__((unused))

/* ---- logging (model.c keeps the lines) ---- */
void model_log(const char *lvl, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define dev_info(d, ...) model_log("info", __VA_ARGS__)
#define dev_err(d, ...) model_log("err ", __VA_ARGS__)
#define dev_err_ratelimited(d, ...) model_log("err ", __VA_ARGS__)
#define dev_err_probe(d, e, ...) ({ model_log("err ", __VA_ARGS__); (int)(e); })
struct crownlte_loglimit { const char *name; unsigned int n; };
#define CROWNLTE_LOGLIMIT_INIT(name, n) { (name), (n) }
static inline bool crownlte_loglimit(struct crownlte_loglimit *l) { return true; }

/* ---- errors / pointers ---- */
#define MAX_ERRNO 4095
static inline void *ERR_PTR(long e) { return (void *)e; }
static inline long PTR_ERR(const void *p) { return (long)p; }
static inline bool IS_ERR(const void *p) { return (unsigned long)p >= (unsigned long)-MAX_ERRNO; }
static inline bool IS_ERR_OR_NULL(const void *p) { return !p || IS_ERR(p); }
#ifndef ESHUTDOWN
#define ESHUTDOWN 108
#endif
#define EPROBE_DEFER 517

/* ---- locking ---- */
struct mutex { int locked; };
#define DEFINE_MUTEX(n) struct mutex n = { 0 }
static inline void mutex_init(struct mutex *m) { m->locked = 0; }
void mutex_lock(struct mutex *m);
void mutex_unlock(struct mutex *m);
void usleep_range(unsigned long a, unsigned long b);
void udelay(unsigned long us);

/* ---- device model, sysfs ---- */
struct kobject { int unused; };
struct device_node;
struct attribute { const char *name; umode_t mode; };
struct device;
struct device_attribute {
	struct attribute attr;
	ssize_t (*show)(struct device *, struct device_attribute *, char *);
	ssize_t (*store)(struct device *, struct device_attribute *, const char *, size_t);
};
#define __ATTR(_n, _m, _s, _st) { .attr = { .name = #_n, .mode = (_m) }, .show = (_s), .store = (_st) }
#define DEVICE_ATTR(_n, _m, _s, _st) struct device_attribute dev_attr_##_n = __ATTR(_n, _m, _s, _st)
#define DEVICE_ATTR_RW(_n) DEVICE_ATTR(_n, 0644, _n##_show, _n##_store)
#define DEVICE_ATTR_WO(_n) DEVICE_ATTR(_n, 0200, NULL, _n##_store)
struct attribute_group {
	const char *name;
	umode_t (*is_visible)(struct kobject *, struct attribute *, int);
	struct attribute **attrs;
};
#define ATTRIBUTE_GROUPS(_n) \
	static const struct attribute_group _n##_group = { .attrs = _n##_attrs }; \
	static const struct attribute_group *_n##_groups[] = { &_n##_group, NULL }
struct device {
	struct device_node *of_node;
	void *drvdata;
	struct kobject kobj;
	const struct attribute_group **groups;
	char name[32];
	int live;
};
#define kobj_to_dev(k) container_of(k, struct device, kobj)
static inline void *dev_get_drvdata(const struct device *d) { return d->drvdata; }
struct class { const char *name; };
int class_register(const struct class *c);
void class_unregister(const struct class *c);
struct device *device_create_with_groups(const struct class *c, struct device *parent, dev_t devt,
					 void *drvdata, const struct attribute_group **groups,
					 const char *fmt, ...);
void device_unregister(struct device *d);
int sysfs_emit(char *buf, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int sysfs_emit_at(char *buf, int at, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void *devm_kzalloc(struct device *d, size_t n, gfp_t g);
void *devm_kcalloc(struct device *d, size_t n, size_t s, gfp_t g);
extern char *saved_command_line;

int kstrtoint(const char *s, unsigned int base, int *res);
int kstrtouint(const char *s, unsigned int base, unsigned int *res);
int kstrtou8(const char *s, unsigned int base, u8 *res);
int kstrtou16(const char *s, unsigned int base, u16 *res);
int kstrtoul(const char *s, unsigned int base, unsigned long *res);

/* ---- OF ---- */
struct property_m { const char *name; int n; u32 v[8]; };
struct device_node {
	const char *name;
	int available;
	struct property_m p[48];
	int np;
	struct device_node *child[2];
};
struct of_device_id { const char *compatible; };
bool of_property_read_bool(const struct device_node *np, const char *name);
int of_property_read_u32(const struct device_node *np, const char *name, u32 *v);
int of_property_read_u32_array(const struct device_node *np, const char *name, u32 *v, size_t n);
struct device_node *of_get_child_by_name(const struct device_node *np, const char *name);
static inline bool of_device_is_available(const struct device_node *np) { return np && np->available; }
static inline void of_node_put(struct device_node *np) { }
#define for_each_compatible_node(dn, type, compat) for ((dn) = NULL; (dn); )

/* ---- I2C ---- */
struct i2c_client { struct device dev; };
struct dev_pm_ops { int (*suspend)(struct device *); int (*resume)(struct device *); };
#define DEFINE_SIMPLE_DEV_PM_OPS(name, s, r) const struct dev_pm_ops name = { .suspend = s, .resume = r }
struct device_driver {
	const char *name;
	const struct of_device_id *of_match_table;
	const struct dev_pm_ops *pm;
	bool suppress_bind_attrs;
};
struct i2c_driver {
	struct device_driver driver;
	int (*probe)(struct i2c_client *);
	void (*remove)(struct i2c_client *);
	void (*shutdown)(struct i2c_client *);
};
static inline void i2c_set_clientdata(struct i2c_client *c, void *d) { c->dev.drvdata = d; }
static inline void *i2c_get_clientdata(const struct i2c_client *c) { return c->dev.drvdata; }
int i2c_smbus_read_byte_data(const struct i2c_client *c, u8 reg);
int i2c_smbus_write_byte_data(const struct i2c_client *c, u8 reg, u8 v);
int i2c_smbus_write_byte(const struct i2c_client *c, u8 v);
int i2c_smbus_write_word_data(const struct i2c_client *c, u8 reg, u16 v);
int i2c_smbus_write_block_data(const struct i2c_client *c, u8 reg, u8 n, const u8 *v);
int i2c_smbus_write_i2c_block_data(const struct i2c_client *c, u8 reg, u8 n, const u8 *v);
int i2c_master_send(const struct i2c_client *c, const char *b, int n);
int i2c_transfer(void *a, void *m, int n);

/* ---- PWM ---- */
enum pwm_polarity { PWM_POLARITY_NORMAL, PWM_POLARITY_INVERSED };
struct pwm_state { u64 period; u64 duty_cycle; enum pwm_polarity polarity; bool enabled; };
struct pwm_device { struct pwm_state state; u64 args_period; };
static inline void pwm_get_state(const struct pwm_device *p, struct pwm_state *s) { *s = p->state; }
static inline void pwm_init_state(const struct pwm_device *p, struct pwm_state *s)
{
	*s = p->state;
	s->period = p->args_period;
	s->polarity = PWM_POLARITY_NORMAL;
	s->duty_cycle = 0;
}
static inline bool pwm_is_enabled(const struct pwm_device *p) { return p->state.enabled; }
int pwm_apply_might_sleep(struct pwm_device *p, const struct pwm_state *s);
struct pwm_device *devm_pwm_get(struct device *d, const char *con);

/* ---- pinctrl ---- */
struct pinctrl { int x; };
struct pinctrl_state { int x; };
struct pinctrl *devm_pinctrl_get(struct device *d);
struct pinctrl_state *pinctrl_lookup_state(struct pinctrl *p, const char *name);
int pinctrl_select_state(struct pinctrl *p, struct pinctrl_state *s);

/* ---- time, timers, work ---- */
#define CLOCK_MONOTONIC 1
enum hrtimer_mode { HRTIMER_MODE_REL };
enum hrtimer_restart { HRTIMER_NORESTART, HRTIMER_RESTART };
struct hrtimer { enum hrtimer_restart (*function)(struct hrtimer *); int active; s64 expires; };
void hrtimer_init(struct hrtimer *t, int clock, enum hrtimer_mode m);
void hrtimer_start(struct hrtimer *t, ktime_t kt, enum hrtimer_mode m);
int hrtimer_cancel(struct hrtimer *t);
static inline bool hrtimer_active(const struct hrtimer *t) { return t->active; }
ktime_t hrtimer_get_remaining(const struct hrtimer *t);
static inline ktime_t ms_to_ktime(u64 ms) { return (ktime_t)ms * NSEC_PER_MSEC; }
static inline s64 ktime_to_ms(ktime_t k) { return k / NSEC_PER_MSEC; }
static inline unsigned long msecs_to_jiffies(unsigned int ms) { return ms; }

struct work_struct { void (*func)(struct work_struct *); int pending; };
struct delayed_work { struct work_struct work; s64 due; };
struct workqueue_struct { int x; };
extern struct workqueue_struct *system_wq, *system_highpri_wq;
void model_work_register(struct work_struct *w);
#define INIT_WORK(w, f) do { (w)->func = (f); (w)->pending = 0; model_work_register(w); } while (0)
void model_dwork_mark(struct work_struct *w);
#define INIT_DELAYED_WORK(w, f) do { INIT_WORK(&(w)->work, f); (w)->due = -1; 	model_dwork_mark(&(w)->work); } while (0)
static inline struct delayed_work *to_delayed_work(struct work_struct *w)
{
	return container_of(w, struct delayed_work, work);
}
bool queue_work(struct workqueue_struct *q, struct work_struct *w);
bool cancel_work_sync(struct work_struct *w);
bool mod_delayed_work(struct workqueue_struct *q, struct delayed_work *w, unsigned long d);
bool cancel_delayed_work(struct delayed_work *w);
bool cancel_delayed_work_sync(struct delayed_work *w);

/* ---- sensor hub, sec class ---- */
void setSensorCallback(bool flag, int duration);
struct device *crownlte_sec_device_create(struct device *parent, void *drvdata,
					  const struct attribute_group **groups,
					  const char *name);
void crownlte_sec_device_destroy(struct device *dev);
#endif
