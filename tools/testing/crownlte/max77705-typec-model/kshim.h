/* Minimal kernel API shim to compile exynos9810-max77705-muic.c on the host. */
#ifndef KSHIM_H
#define KSHIM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int irqreturn_t;
typedef unsigned int gfp_t;
#define GFP_KERNEL 0
#define IRQ_HANDLED 1
#define IRQF_TRIGGER_LOW 8
#define IRQF_ONESHOT 0x2000
#define HZ 1000
#define BIT(n) (1u << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define container_of(p, T, m) ((T *)((char *)(p) - offsetof(T, m)))
#define WARN_ON(x) (x)
#define clamp_t(T, v, lo, hi) ((T)(v) < (T)(lo) ? (T)(lo) : (T)(v) > (T)(hi) ? (T)(hi) : (T)(v))
#define EXPORT_SYMBOL_GPL(x)
#define MODULE_PARM_DESC(a, b)
#define MODULE_DEVICE_TABLE(a, b)
#define MODULE_DESCRIPTION(x)
#define MODULE_LICENSE(x)
#define module_param_named(n, v, t, p)
#define module_i2c_driver(d)
#define pm_sleep_ptr(p) (p)
#define DEFINE_SIMPLE_DEV_PM_OPS(name, s, r) \
	const struct dev_pm_ops name = { .resume = r }

extern unsigned long jiffies;
#define time_after(a, b) ((long)((b) - (a)) < 0)
#define time_before(a, b) time_after(b, a)
#define time_after_eq(a, b) ((long)((a) - (b)) >= 0)
static inline unsigned long msecs_to_jiffies(unsigned int ms) { return ms; }
static inline unsigned int jiffies_to_msecs(unsigned long j) { return j; }
void msleep(unsigned int ms);
#define MSEC_PER_SEC 1000
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
/* int13 (eff-1 alignment): the model keeps the exact delay */
static inline unsigned long round_jiffies_relative(unsigned long j) { return j; }
/* int13: the owner loglimit, never limiting in the model */
struct crownlte_loglimit { const char *name; unsigned int n; };
#define CROWNLTE_LOGLIMIT_INIT(name, n) { (name), (n) }
static inline bool crownlte_loglimit(struct crownlte_loglimit *l) { return true; }

typedef struct { int v; } atomic_t;
#define ATOMIC_INIT(i) { (i) }
static inline void atomic_inc(atomic_t *a) { a->v++; }
static inline int atomic_read(atomic_t *a) { return a->v; }

struct device_node { int armed_otg, armed_irq, typec, selftest; u32 cpu_max; };
struct device { struct device_node *of_node; void *drvdata; };
struct dev_pm_ops { int (*prepare)(struct device *); void (*complete)(struct device *); int (*resume)(struct device *); };
#define SYSTEM_SLEEP_PM_OPS(s, r) .resume = (r),
#define __maybe_unused __attribute__((unused))
static inline void *dev_get_drvdata(struct device *d) { return d->drvdata; }
extern int model_verbose;
void model_log(const char *lvl, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define dev_info(d, ...) model_log("info", __VA_ARGS__)
#define dev_warn(d, ...) model_log("warn", __VA_ARGS__)
#define dev_err(d, ...) model_log("err ", __VA_ARGS__)
#define dev_err_ratelimited dev_err
static inline int dev_err_probe(struct device *d, int e, const char *f, ...) { return e; }
static inline void *devm_kzalloc(struct device *d, size_t n, gfp_t g) { return calloc(1, n); }

#define MAX_ERRNO 4095
#define IS_ERR_VALUE(x) ((unsigned long)(void *)(x) >= (unsigned long)-MAX_ERRNO)
static inline void *ERR_PTR(long e) { return (void *)e; }
static inline long PTR_ERR(const void *p) { return (long)p; }
static inline bool IS_ERR(const void *p) { return IS_ERR_VALUE((unsigned long)p); }
static inline bool IS_ERR_OR_NULL(const void *p) { return !p || IS_ERR(p); }

struct mutex { int locked; };
#define DEFINE_MUTEX(n) struct mutex n = { 0 }
static inline void mutex_init(struct mutex *m) { m->locked = 0; }
void mutex_lock(struct mutex *m);
void mutex_unlock(struct mutex *m);

struct work_struct { void (*fn)(struct work_struct *); };
struct delayed_work { struct work_struct work; long due; int deferrable; };
struct workqueue_struct { int x; };
extern struct workqueue_struct *system_freezable_power_efficient_wq;
extern struct workqueue_struct *system_wq;	/* eff-2: the path-switch poll */
#define lockdep_assert_held(l) ((void)(l))
#ifndef U8_MAX
#define U8_MAX 255
#endif
typedef unsigned long long u64;
#ifndef min_t
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#endif
#ifndef max
#define max(a, b) ((a) > (b) ? (a) : (b))
#endif
#define INIT_DELAYED_WORK(w, f) do { (w)->work.fn = (f); (w)->due = -1; (w)->deferrable = 0; } while (0)
#define INIT_DEFERRABLE_WORK(w, f) do { (w)->work.fn = (f); (w)->due = -1; (w)->deferrable = 1; } while (0)
static inline struct delayed_work *to_delayed_work(struct work_struct *w) { return container_of(w, struct delayed_work, work); }
bool mod_delayed_work(struct workqueue_struct *q, struct delayed_work *w, unsigned long d);
bool schedule_delayed_work(struct delayed_work *w, unsigned long d);
bool cancel_delayed_work(struct delayed_work *w);
bool cancel_delayed_work_sync(struct delayed_work *w);

struct i2c_adapter { int nr; };
struct i2c_client { u16 addr; struct i2c_adapter *adapter; struct device dev; };
struct of_device_id { const char *compatible; };
struct device_driver { const char *name; const struct of_device_id *of_match_table; const struct dev_pm_ops *pm; };
struct i2c_driver { struct device_driver driver; int (*probe)(struct i2c_client *); void (*remove)(struct i2c_client *); void (*shutdown)(struct i2c_client *); };
static inline void i2c_set_clientdata(struct i2c_client *c, void *d) { c->dev.drvdata = d; }
static inline void *i2c_get_clientdata(struct i2c_client *c) { return c->dev.drvdata; }
union i2c_smbus_data { u8 byte; u16 word; u8 block[34]; };
#define I2C_SMBUS_READ 1
#define I2C_SMBUS_WRITE 0
#define I2C_SMBUS_BYTE_DATA 2
int i2c_smbus_xfer(struct i2c_adapter *a, u16 addr, unsigned short flags, char rw, u8 cmd, int size, union i2c_smbus_data *d);
int i2c_smbus_read_byte_data(const struct i2c_client *c, u8 reg);
int i2c_smbus_write_byte_data(const struct i2c_client *c, u8 reg, u8 v);
int i2c_smbus_write_i2c_block_data(const struct i2c_client *c, u8 reg, u8 len, const u8 *v);
int i2c_smbus_read_i2c_block_data(const struct i2c_client *c, u8 reg, u8 len, u8 *v);

bool of_property_read_bool(const struct device_node *np, const char *name);
int of_property_read_u32(const struct device_node *np, const char *name, u32 *v);
int of_irq_get(struct device_node *np, int i);

struct wakeup_source { int active; };
struct wakeup_source *wakeup_source_register(struct device *d, const char *n);
static inline void wakeup_source_unregister(struct wakeup_source *w) { }
void __pm_stay_awake(struct wakeup_source *w);
void __pm_relax(struct wakeup_source *w);

struct freq_constraints { int x; };
struct cpufreq_policy { struct freq_constraints constraints; };
struct freq_qos_request { int active; };
enum freq_qos_req_type { FREQ_QOS_MIN = 1, FREQ_QOS_MAX };
struct cpufreq_policy *cpufreq_cpu_get(unsigned int cpu);
static inline void cpufreq_cpu_put(struct cpufreq_policy *p) { }
int freq_qos_add_request(struct freq_constraints *c, struct freq_qos_request *r, enum freq_qos_req_type t, int v);
int freq_qos_remove_request(struct freq_qos_request *r);

enum usb_role { USB_ROLE_NONE, USB_ROLE_HOST, USB_ROLE_DEVICE };
struct usb_role_switch;
struct usb_role_switch *usb_role_switch_get(struct device *d);
void usb_role_switch_put(struct usb_role_switch *s);
int usb_role_switch_set_role(struct usb_role_switch *s, enum usb_role r);
enum usb_role usb_role_switch_get_role(struct usb_role_switch *s);

typedef irqreturn_t (*irq_handler_t)(int, void *);
int request_threaded_irq(unsigned int irq, irq_handler_t h, irq_handler_t t, unsigned long f, const char *n, void *d);
void free_irq(unsigned int irq, void *d);
int enable_irq_wake(unsigned int irq);
int disable_irq_wake(unsigned int irq);
void disable_irq_nosync(unsigned int irq);
/* int15 hook */
typedef struct { int locked; } spinlock_t;
static inline void spin_lock_init(spinlock_t *l) { l->locked = 0; }
void spin_lock(spinlock_t *l);
void spin_unlock(spinlock_t *l);
struct task_struct { int id; };
extern struct task_struct model_task;
#define current (&model_task)
#define CONFIG_EXYNOS9810_DIAGNOSTIC_MUIC 1
#define IS_ENABLED(x) (x)
/* int15 s4: the read-only sysfs status */
#include <stdarg.h>
#include <sys/types.h>
struct device_attribute {
	ssize_t (*show)(struct device *, struct device_attribute *, char *);
};
#define DEVICE_ATTR_RO(name) \
	struct device_attribute dev_attr_##name = { .show = name##_show }
extern int model_sysfs_files;
static inline int device_create_file(struct device *d, const struct device_attribute *a)
{
	model_sysfs_files++;
	return 0;
}
static inline void device_remove_file(struct device *d, const struct device_attribute *a)
{
	model_sysfs_files--;
}
static inline int sysfs_emit(char *buf, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, 4096, fmt, ap);
	va_end(ap);
	return n;
}
#endif
