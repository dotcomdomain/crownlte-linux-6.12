// SPDX-License-Identifier: GPL-2.0
/*
 * Host model of drivers/soc/samsung/crownlte-max77705-pmic.c (int15 s1, Sol
 * R1-S5): the real driver compiled against kshim.h with a simulated MAX77705
 * register file at 0x66, a simulated AP PWM timer 1 (pwm-samsung maths and
 * TCON bits), hrtimers, workqueues and sysfs, with injectable I2C and PWM
 * failures. Runs probe (gates closed / open, self-tests), run, stop, timer
 * expiry, home key, packets, suspend, resume, shutdown and remove.
 *
 * Invariants, checked on every MCONFIG/LEDEN write and every PWM apply:
 *   I1 MOTOR_EN set => PWM running at a validated duty (within
 *      [period - max_duty, max_duty] of the DT table, never a static level)
 *   I2 intensity 0 context => MOTOR_EN only with duty exactly period/2
 *   I3 haptic self-test failed => MOTOR_EN never rises, no hub "on"
 *   I4 LED self-test failed => LEDEN never gains an enable bit
 *   I5 hub callback "on" only while MOTOR_EN is set
 *   I6 (s2) MOTOR_EN rises only over the 4.9 init (MAINCTRL1 BIASEN,
 *      MCONFIG DIVIDER_128)
 * plus per-scenario end states (every stop: EN and LRA off, PWM stopped at
 * the neutral duty; cleanup after a failed self-test).
 *
 * Build: see Makefile (PMIC_SRC selects the driver source).
 */
#include "kshim.h"
#include <soc/samsung/crownlte-max77705-pmic.h>

#define R_MAINCTRL1	0x02
#define R_MCONFIG	0x10
#define R_LEDEN		0x30
#define R_LED1BRT	0x32
#define R_LED3BRT	0x34
#define R_LEDRMP	0x36
#define R_LEDBLNK	0x38
#define EN		0x40
#define LRA		0x80
#define DIV		0x02
#define BIASEN		0x80
#define T_START		1
#define T_MANUAL	2
#define T_INVERT	4
#define T_AUTO		8

static int checks, failures, verbose;
static const char *scen = "";
#define CHECK(c, ...) do { checks++; if (!(c)) { failures++; \
	printf("FAIL [%s] %s:%d: %s: ", scen, __FILE__, __LINE__, #c); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)
#define VIOL(...) do { failures++; printf("FAIL [%s] invariant: ", scen); \
	printf(__VA_ARGS__); printf("\n"); } while (0)

/* ---- simulated world ---- */
static s64 now_ns;
static u8 regs[256], stuck[256], stick_on_set[256];
static int wr_fail[256], rd_fail[256], rd_fail_after_write[256];
static unsigned long n_writes, en_rises, cb_on;
static struct pwm_device sim_pwm;
static struct { u32 tcon, tcntb, tcmpb, cnt; } hw;
static int pwm_fail_n, pwm_disable_no, pwm_fail_disable_at;
static bool zero_ctx, hap_blocked, led_blocked;
static bool cb_last;
static char logbuf[400][256];
static int nlog;

static const u32 periods[7] = { 48828, 65104, 52083, 39062, 43402, 39062, 39062 };
static const u32 duties[7] = { 40527, 54036, 43228, 32421, 36023, 37108, 37108 };

void model_log(const char *lvl, const char *fmt, ...)
{
	va_list ap;
	char *b = logbuf[nlog < 400 ? nlog : 399];

	va_start(ap, fmt);
	vsnprintf(b, 256, fmt, ap);
	va_end(ap);
	if (nlog < 400)
		nlog++;
	if (verbose)
		printf("  [%s] %s %s", scen, lvl, b);
}

static bool logged(const char *s)
{
	int i;

	for (i = 0; i < nlog; i++)
		if (strstr(logbuf[i], s))
			return true;
	return false;
}

static bool duty_valid(const struct pwm_state *s)
{
	u32 p = s->period, d = s->duty_cycle, maxd = p * 95 / 100;
	int i;

	for (i = 0; i < 7; i++)
		if (periods[i] == p)
			maxd = duties[i];
	return p && d > 0 && d < p && d >= p - maxd && d <= maxd;
}

static void monitor(const char *where)
{
	const struct pwm_state *s = &sim_pwm.state;

	if (!(regs[R_MCONFIG] & EN))
		return;
	if (!s->enabled)
		VIOL("I1 %s: MOTOR_EN set with the PWM stopped", where);
	else if (!duty_valid(s))
		VIOL("I1 %s: MOTOR_EN set with duty %llu/%llu", where, s->duty_cycle, s->period);
	else if (zero_ctx && s->duty_cycle != s->period / 2)
		VIOL("I2 %s: intensity 0 drives: duty %llu/%llu", where, s->duty_cycle, s->period);
}

/* ---- I2C ---- */
int i2c_smbus_read_byte_data(const struct i2c_client *c, u8 reg)
{
	if (rd_fail[reg]) {
		rd_fail[reg]--;
		return -EIO;
	}
	return regs[reg];
}

int i2c_smbus_write_byte_data(const struct i2c_client *c, u8 reg, u8 v)
{
	u8 old = regs[reg];

	n_writes++;
	if (wr_fail[reg]) {
		wr_fail[reg]--;
		return -EIO;
	}
	regs[reg] = (v & ~stuck[reg]) | (old & stuck[reg]);
	stuck[reg] |= regs[reg] & stick_on_set[reg];
	if (rd_fail_after_write[reg]) {		/* the write landed, its read-back fails */
		rd_fail[reg] = rd_fail_after_write[reg];
		rd_fail_after_write[reg] = 0;
	}
	if (reg == R_MCONFIG) {
		if (!(old & EN) && (regs[reg] & EN)) {
			en_rises++;
			if (hap_blocked)
				VIOL("I3 MOTOR_EN set after a failed self-test");
			if (!(regs[reg] & DIV) || !(regs[R_MAINCTRL1] & BIASEN))
				VIOL("I6 MOTOR_EN set without the init: MCONFIG 0x%02x MAINCTRL1 0x%02x",
				     regs[reg], regs[R_MAINCTRL1]);
		}
		monitor("MCONFIG write");
	}
	if (reg == R_LEDEN && led_blocked && (regs[reg] & ~old))
		VIOL("I4 LEDEN 0x%02x -> 0x%02x after a failed self-test", old, regs[reg]);
	return 0;
}

int i2c_smbus_write_byte(const struct i2c_client *c, u8 v) { abort(); }
int i2c_smbus_write_word_data(const struct i2c_client *c, u8 r, u16 v) { abort(); }
int i2c_smbus_write_block_data(const struct i2c_client *c, u8 r, u8 n, const u8 *v) { abort(); }
int i2c_smbus_write_i2c_block_data(const struct i2c_client *c, u8 r, u8 n, const u8 *v) { abort(); }
int i2c_master_send(const struct i2c_client *c, const char *b, int n) { abort(); }
int i2c_transfer(void *a, void *m, int n) { abort(); }

/* ---- PWM timer 1 (pwm-samsung maths, 26 MHz, prescaler 0) ---- */
struct pwm_device *devm_pwm_get(struct device *d, const char *con) { return &sim_pwm; }

int pwm_apply_might_sleep(struct pwm_device *p, const struct pwm_state *s)
{
	if (!s->period || s->duty_cycle > s->period)
		return -EINVAL;
	if (pwm_fail_n) {
		pwm_fail_n--;
		return -EIO;
	}
	if (!s->enabled) {
		if (++pwm_disable_no == pwm_fail_disable_at)
			return -EIO;
		if (p->state.enabled)
			hw.tcon &= ~T_AUTO;
	} else {
		u32 tin = 1000000000 / 26000000, tcnt = s->period / tin, tcmp = s->duty_cycle / tin;

		if (!tcmp)
			tcmp = 1;
		if (tcnt <= 1)
			return -ERANGE;
		tcmp = tcnt - tcmp;
		hw.tcntb = tcnt - 1;
		hw.tcmpb = tcmp - 1;
		if (!p->state.enabled)
			hw.tcon = (hw.tcon & ~T_MANUAL) | T_START | T_AUTO;
	}
	hw.tcon |= T_INVERT;
	p->state = *s;
	monitor("PWM apply");
	return 0;
}

int crownlte_pwm_samsung_regs(struct pwm_device *pwm, struct crownlte_pwm_regs *r)
{
	memset(r, 0, sizeof(*r));
	r->tcon = hw.tcon << 8;
	r->tcon_shift = 8;
	r->tcntb = hw.tcntb;
	r->tcmpb = hw.tcmpb;
	r->tcnto[0] = hw.cnt;
	hw.cnt += 7;
	r->tcnto[1] = (hw.tcon & T_AUTO) ? hw.cnt : r->tcnto[0];
	r->rate = 26000000;
	return 0;
}

/* ---- pinctrl ---- */
static struct pinctrl sim_pinctrl;
static struct pinctrl_state sim_pins;
static int pins_selected;
struct pinctrl *devm_pinctrl_get(struct device *d) { return &sim_pinctrl; }
struct pinctrl_state *pinctrl_lookup_state(struct pinctrl *p, const char *n) { return &sim_pins; }
int pinctrl_select_state(struct pinctrl *p, struct pinctrl_state *s) { pins_selected++; return 0; }

/* ---- hub ---- */
void setSensorCallback(bool flag, int duration)
{
	cb_last = flag;
	if (!flag)
		return;
	cb_on++;
	if (!(regs[R_MCONFIG] & EN))
		VIOL("I5 hub told motor on with MOTOR_EN off");
	if (hap_blocked)
		VIOL("I3 hub told motor on after a failed self-test");
}

/* ---- locks, delays ---- */
void mutex_lock(struct mutex *m)
{
	if (m->locked) {
		printf("FAIL [%s] mutex re-entered (deadlock)\n", scen);
		abort();
	}
	m->locked = 1;
}
void mutex_unlock(struct mutex *m) { m->locked = 0; }
void usleep_range(unsigned long a, unsigned long b) { }
void udelay(unsigned long us) { }

/* ---- timers and work ---- */
static struct hrtimer *timers[8];
static int ntimers;
static struct work_struct *works[16];
static int nworks;
static struct workqueue_struct wq0, wq1;
struct workqueue_struct *system_wq = &wq0, *system_highpri_wq = &wq1;

void hrtimer_init(struct hrtimer *t, int clock, enum hrtimer_mode m)
{
	t->active = 0;
	timers[ntimers++] = t;
}
void hrtimer_start(struct hrtimer *t, ktime_t kt, enum hrtimer_mode m)
{
	t->expires = now_ns + kt;
	t->active = 1;
}
int hrtimer_cancel(struct hrtimer *t)
{
	int was = t->active;

	t->active = 0;
	return was;
}
ktime_t hrtimer_get_remaining(const struct hrtimer *t) { return t->expires - now_ns; }
static struct work_struct *dworks[16];
static int ndworks;
void model_work_register(struct work_struct *w) { works[nworks++] = w; }
void model_dwork_mark(struct work_struct *w) { dworks[ndworks++] = w; }
static bool is_delayed(struct work_struct *w)
{
	int i;

	for (i = 0; i < ndworks; i++)
		if (dworks[i] == w)
			return true;
	return false;
}
bool queue_work(struct workqueue_struct *q, struct work_struct *w)
{
	bool was = w->pending;

	w->pending = 1;
	return !was;
}
bool cancel_work_sync(struct work_struct *w) { bool was = w->pending; w->pending = 0; return was; }
bool mod_delayed_work(struct workqueue_struct *q, struct delayed_work *w, unsigned long d)
{
	w->work.pending = 1;
	w->due = now_ns + (s64)d * NSEC_PER_MSEC;
	return true;
}
bool cancel_delayed_work(struct delayed_work *w) { bool was = w->work.pending; w->work.pending = 0; return was; }
bool cancel_delayed_work_sync(struct delayed_work *w) { return cancel_delayed_work(w); }

static void run_works(void)
{
	bool again = true;
	int i;

	while (again) {
		again = false;
		for (i = 0; i < nworks; i++) {
			struct work_struct *w = works[i];

			if (!w->pending)
				continue;
			if (is_delayed(w) && to_delayed_work(w)->due > now_ns)
				continue;
			w->pending = 0;
			w->func(w);
			again = true;
		}
	}
}

static void advance(int ms)
{
	int i, k;

	run_works();
	for (k = 0; k < ms; k++) {
		now_ns += NSEC_PER_MSEC;
		for (i = 0; i < ntimers; i++)
			if (timers[i]->active && timers[i]->expires <= now_ns) {
				timers[i]->active = 0;
				timers[i]->function(timers[i]);
			}
		run_works();
	}
}

/* ---- sysfs / devices ---- */
static struct device *devs[32];
static int ndevs, classes;
char *saved_command_line = "console=ttySAC0";

int class_register(const struct class *c) { classes++; return 0; }
void class_unregister(const struct class *c) { classes--; }

static struct device *mkdev(void *drvdata, const struct attribute_group **groups, const char *name)
{
	struct device *d = calloc(1, sizeof(*d));

	d->drvdata = drvdata;
	d->groups = groups;
	snprintf(d->name, sizeof(d->name), "%s", name);
	d->live = 1;
	devs[ndevs++] = d;
	return d;
}

struct device *device_create_with_groups(const struct class *c, struct device *parent, dev_t devt,
					 void *drvdata, const struct attribute_group **groups,
					 const char *fmt, ...)
{
	return mkdev(drvdata, groups, fmt);
}
void device_unregister(struct device *d) { d->live = 0; }
struct device *crownlte_sec_device_create(struct device *parent, void *drvdata,
					  const struct attribute_group **groups, const char *name)
{
	return mkdev(drvdata, groups, name);
}
void crownlte_sec_device_destroy(struct device *d)
{
	if (!IS_ERR_OR_NULL(d))
		d->live = 0;
}

int sysfs_emit(char *buf, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, PAGE_SIZE, fmt, ap);
	va_end(ap);
	return n;
}
int sysfs_emit_at(char *buf, int at, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf + at, PAGE_SIZE - at, fmt, ap);
	va_end(ap);
	return n;
}
void *devm_kzalloc(struct device *d, size_t n, gfp_t g) { return calloc(1, n); }
void *devm_kcalloc(struct device *d, size_t n, size_t s, gfp_t g) { return calloc(n, s); }

static int kstrtoll_(const char *s, unsigned int base, long long *r)
{
	char *e;

	errno = 0;
	if (!*s || *s == ' ')
		return -EINVAL;
	*r = strtoll(s, &e, base);
	if (e == s || errno)
		return -EINVAL;
	if (*e == '\n')
		e++;
	return *e ? -EINVAL : 0;
}
int kstrtoint(const char *s, unsigned int b, int *r)
{
	long long v;
	int ret = kstrtoll_(s, b, &v);

	if (ret)
		return ret;
	if (v < INT32_MIN || v > INT32_MAX)
		return -ERANGE;
	*r = v;
	return 0;
}
#define KSTRTOU(name, T, MAX) int name(const char *s, unsigned int b, T *r)	{										long long v;								int ret;																	if (*s == '-')									return -EINVAL;							ret = kstrtoll_(s, b, &v);						if (ret)									return ret;							if (v < 0 || (unsigned long long)v > (MAX))					return -ERANGE;							*r = v;									return 0;							}
KSTRTOU(kstrtouint, unsigned int, UINT32_MAX)
KSTRTOU(kstrtou8, u8, 255)
KSTRTOU(kstrtou16, u16, 65535)
KSTRTOU(kstrtoul, unsigned long, UINT64_MAX)

/* ---- OF ---- */
static struct property_m *prop(const struct device_node *np, const char *name)
{
	int i;

	for (i = 0; np && i < np->np; i++)
		if (!strcmp(np->p[i].name, name))
			return (struct property_m *)&np->p[i];
	return NULL;
}
bool of_property_read_bool(const struct device_node *np, const char *name) { return prop(np, name); }
int of_property_read_u32(const struct device_node *np, const char *name, u32 *v)
{
	struct property_m *p = prop(np, name);

	if (!p || !p->n)
		return -EINVAL;
	*v = p->v[0];
	return 0;
}
int of_property_read_u32_array(const struct device_node *np, const char *name, u32 *v, size_t n)
{
	struct property_m *p = prop(np, name);

	if (!p)
		return -EINVAL;
	if ((size_t)p->n < n)
		return -EOVERFLOW;
	memcpy(v, p->v, n * sizeof(u32));
	return 0;
}
struct device_node *of_get_child_by_name(const struct device_node *np, const char *name)
{
	int i;

	for (i = 0; i < 2; i++)
		if (np->child[i] && !strcmp(np->child[i]->name, name))
			return np->child[i];
	return NULL;
}

/* ---- the driver under test ---- */
#ifndef PMIC_SRC
#define PMIC_SRC "../../../../drivers/soc/samsung/crownlte-max77705-pmic.c"
#endif
#include PMIC_SRC

/* ---- scenario helpers (after the poison: no raw writes below) ---- */
static struct device_node n_pmic, n_hap, n_rgb;
static struct i2c_client client;

static void addp(struct device_node *np, const char *name, int n, ...)
{
	struct property_m *p = &np->p[np->np++];
	va_list ap;
	int i;

	p->name = name;
	p->n = n;
	va_start(ap, n);
	for (i = 0; i < n; i++)
		p->v[i] = va_arg(ap, u32);
	va_end(ap);
}

static void world(const char *name, bool hap, bool led, bool hst, bool lst)
{
	int i;

	scen = name;
	now_ns = 0;
	memset(regs, 0, sizeof(regs));
	memset(stuck, 0, sizeof(stuck));
	memset(stick_on_set, 0, sizeof(stick_on_set));
	memset(wr_fail, 0, sizeof(wr_fail));
	memset(rd_fail, 0, sizeof(rd_fail));
	memset(rd_fail_after_write, 0, sizeof(rd_fail_after_write));
	regs[0x00] = 0x05;
	regs[0x01] = 0x02;
	n_writes = en_rises = cb_on = 0;
	memset(&sim_pwm, 0, sizeof(sim_pwm));
	sim_pwm.args_period = 48828;
	memset(&hw, 0, sizeof(hw));
	pwm_fail_n = pwm_disable_no = pwm_fail_disable_at = 0;
	zero_ctx = hap_blocked = led_blocked = cb_last = false;
	nlog = 0;
	ntimers = nworks = ndworks = 0;
	for (i = 0; i < ndevs; i++)
		devs[i]->live = 0;
	ndevs = 0;
	pins_selected = 0;

	memset(&n_pmic, 0, sizeof(n_pmic));
	memset(&n_hap, 0, sizeof(n_hap));
	memset(&n_rgb, 0, sizeof(n_rgb));
	n_pmic.name = "pmic@66";
	n_pmic.available = 1;
	n_pmic.child[0] = &n_hap;
	n_pmic.child[1] = &n_rgb;
	n_hap.name = "haptic";
	n_hap.available = 1;
	addp(&n_hap, "haptic,max_timeout", 1, 10000);
	addp(&n_hap, "haptic,multi_frequency", 1, 7);
	addp(&n_hap, "haptic,duty", 7, 40527, 54036, 43228, 32421, 36023, 37108, 37108);
	addp(&n_hap, "haptic,period", 7, 48828, 65104, 52083, 39062, 43402, 39062, 39062);
	addp(&n_hap, "haptic,normal_ratio", 1, 83);
	addp(&n_hap, "haptic,overdrive_ratio", 1, 95);
	if (hap)
		addp(&n_hap, "samsung,g-haptic-armed", 0);
	if (hst)
		addp(&n_hap, "samsung,haptic-selftest", 0);
	n_rgb.name = "rgb";
	n_rgb.available = 1;
	addp(&n_rgb, "led_device_type", 1, 0);
	addp(&n_rgb, "normal_powermode_current_uu", 1, 10);
	addp(&n_rgb, "low_powermode_current_uu", 1, 10);
	addp(&n_rgb, "br_ratio_r_uu", 1, 550);
	addp(&n_rgb, "br_ratio_g_uu", 1, 60);
	addp(&n_rgb, "br_ratio_b_uu", 1, 90);
	addp(&n_rgb, "br_ratio_r_low_uu", 1, 70);
	addp(&n_rgb, "br_ratio_g_low_uu", 1, 10);
	addp(&n_rgb, "br_ratio_b_low_uu", 1, 10);
	if (led)
		addp(&n_rgb, "samsung,g-led-armed", 0);
	if (lst)
		addp(&n_rgb, "samsung,led-selftest", 0);
	memset(&client, 0, sizeof(client));
	client.dev.of_node = &n_pmic;
}

static int probe(void)
{
	int ret = mx_driver.probe(&client);

	run_works();
	return ret;
}

static void done(void)
{
	mx_driver.remove(&client);
	run_works();
}

static struct device *find_dev(const char *name)
{
	int i;

	for (i = ndevs - 1; i >= 0; i--)
		if (devs[i]->live && !strcmp(devs[i]->name, name))
			return devs[i];
	return NULL;
}

static struct device_attribute *find_attr(struct device *d, const char *name)
{
	int g, a;

	for (g = 0; d && d->groups && d->groups[g]; g++)
		for (a = 0; d->groups[g]->attrs[a]; a++) {
			struct attribute *at = d->groups[g]->attrs[a];

			if (strcmp(at->name, name))
				continue;
			if (d->groups[g]->is_visible &&
			    !d->groups[g]->is_visible(&d->kobj, at, a))
				return NULL;
			return container_of(at, struct device_attribute, attr);
		}
	return NULL;
}

/* -ENOENT when the file does not exist */
static long wr(const char *dev, const char *attr, const char *val)
{
	struct device *d = find_dev(dev);
	struct device_attribute *a = find_attr(d, attr);
	long r;

	if (!a || !a->store)
		return -ENOENT;
	r = a->store(d, a, val, strlen(val));
	run_works();
	return r;
}

static const char *rd(const char *dev, const char *attr)
{
	static char buf[PAGE_SIZE];
	struct device *d = find_dev(dev);
	struct device_attribute *a = find_attr(d, attr);

	if (!a || !a->show)
		return "<none>";
	buf[a->show(d, a, buf)] = 0;
	return buf;
}

static int pm_suspend(void) { return mx_driver.driver.pm->suspend(&client.dev); }
static int pm_resume(void) { int r = mx_driver.driver.pm->resume(&client.dev); run_works(); return r; }

static u32 neutral_tcmpb(u32 period)
{
	u32 tin = 1000000000 / 26000000, tcnt = period / tin, tcmp = (period / 2) / tin;

	return tcnt - tcmp - 1;
}

/* every stop: EN and LRA off, the PWM stopped at its neutral duty (4.9 config(period/2) + disable) */
static void check_stopped(const char *what)
{
	CHECK(!(regs[R_MCONFIG] & (EN | LRA)), "%s: MCONFIG 0x%02x", what, regs[R_MCONFIG]);
	CHECK(!sim_pwm.state.enabled && sim_pwm.state.duty_cycle == sim_pwm.state.period / 2,
	      "%s: PWM enabled %d duty %llu/%llu", what, sim_pwm.state.enabled,
	      sim_pwm.state.duty_cycle, sim_pwm.state.period);
	CHECK(!(hw.tcon & T_AUTO) && hw.tcmpb == neutral_tcmpb(sim_pwm.state.period),
	      "%s: TCON 0x%x TCMPB %u", what, hw.tcon, hw.tcmpb);
}

/* ---- scenarios ---- */
static void s_closed(void)
{
	int i;

	world("closed", false, false, false, false);
	CHECK(probe() == 0, "probe");
	CHECK(n_writes == 0, "writes %lu with both gates closed", n_writes);
	CHECK(!find_dev("vibrator") && !find_dev("led") && !find_dev("motor"), "sysfs");
	CHECK(crownlte_max77705_haptic_homekey(true) == -ENODEV, "homekey");
	CHECK(logged("hw1 selftest: max77705-pmic PASS") && logged("haptic=gate-closed led=gate-closed"),
	      "hw1 line");
	for (i = 0; i < nlog; i++)
		printf("CLOSED-LOG: %s", logbuf[i]);
	CHECK(pm_suspend() == 0 && pm_resume() == 0, "pm");
	mx_driver.shutdown(&client);
	CHECK(n_writes == 0, "writes %lu after pm/shutdown", n_writes);
	done();
	CHECK(n_writes == 0, "writes %lu after remove", n_writes);
}

static void s_run(void)
{
	world("run", true, true, false, false);
	CHECK(probe() == 0, "probe");
	CHECK(find_dev("vibrator") && find_dev("led") && find_dev("motor"), "sysfs");
	CHECK((regs[R_MCONFIG] & (EN | LRA | DIV)) == (LRA | DIV) && (regs[R_MAINCTRL1] & BIASEN),
	      "probe init MCONFIG 0x%02x", regs[R_MCONFIG]);
	CHECK(!sim_pwm.state.enabled, "probe leaves the PWM stopped");
	CHECK(wr("vibrator", "intensity", "10000") > 0, "intensity");
	CHECK(wr("vibrator", "enable", "100") > 0, "enable");
	CHECK((regs[R_MCONFIG] & (EN | LRA)) == (EN | LRA), "running MCONFIG 0x%02x", regs[R_MCONFIG]);
	CHECK(sim_pwm.state.enabled && sim_pwm.state.duty_cycle == 40527, "duty %llu", sim_pwm.state.duty_cycle);
	CHECK(cb_last, "hub on");
	advance(99);
	CHECK(regs[R_MCONFIG] & EN, "still on at 99 ms");
	CHECK(atoi(rd("vibrator", "enable")) > 0, "enable show while running");
	advance(2);
	check_stopped("expiry");
	CHECK(!cb_last, "hub off after expiry");
	CHECK(!strcmp(rd("vibrator", "enable"), "0\n"), "enable show %s", rd("vibrator", "enable"));
	/* restart: a newer run owns the stop */
	CHECK(wr("vibrator", "enable", "1000") > 0, "enable 1000");
	advance(10);
	CHECK(wr("vibrator", "enable", "50") > 0, "enable 50");
	advance(49);
	CHECK(regs[R_MCONFIG] & EN, "restarted run on");
	advance(2);
	check_stopped("restart expiry");
	advance(1000);
	check_stopped("old arm void");
	/* enable 0 stops at once; a negative value is refused */
	wr("vibrator", "enable", "5000");
	CHECK(wr("vibrator", "enable", "0") > 0, "enable 0");
	check_stopped("enable 0");
	CHECK(wr("vibrator", "enable", "-1") == -EINVAL && !(regs[R_MCONFIG] & EN), "negative");
	/* max_timeout clamp */
	wr("vibrator", "enable", "60000");
	advance(10001);
	check_stopped("max_timeout");
	/* intensity 0: EN only with the neutral 50 % */
	zero_ctx = true;
	CHECK(wr("vibrator", "intensity", "0") > 0, "intensity 0");
	CHECK(wr("vibrator", "enable", "200") > 0, "enable at 0");
	CHECK((regs[R_MCONFIG] & EN) && sim_pwm.state.duty_cycle == 24414, "neutral run");
	CHECK(!cb_last, "hub not told on at intensity 0");
	advance(201);
	check_stopped("intensity 0 expiry");
	zero_ctx = false;
	/* multi_freq 1: next run at 65104/54036 (intensity back to 10000, 4.9) */
	CHECK(wr("vibrator", "multi_freq", "1") > 0, "multi_freq");
	wr("vibrator", "enable", "30");
	CHECK(sim_pwm.state.period == 65104 && sim_pwm.state.duty_cycle == 54036, "freq 1");
	advance(31);
	check_stopped("freq 1 expiry");
	wr("vibrator", "multi_freq", "0");
	/* packets: 50 ms at 5000, 50 ms at 0, then off */
	wr("vibrator", "intensity", "10000");
	CHECK(wr("vibrator", "haptic_engine", "8 50 5000 0 0 50 0 0 0") > 0, "packets");
	CHECK(wr("vibrator", "enable", "1") > 0, "packet run");
	CHECK(regs[R_MCONFIG] & EN, "packet 0 on");
	advance(51);
	CHECK(!(regs[R_MCONFIG] & EN), "packet 1 off");
	advance(51);
	check_stopped("packets end");
	done();
}

/* Sol R1-S2: the home-key click */
static void s_homekey(void)
{
	world("homekey", true, false, false, false);
	CHECK(probe() == 0, "probe");
	CHECK(crownlte_max77705_haptic_homekey(true) == 0, "click");
	CHECK(regs[R_MCONFIG] & EN, "click drives");
	CHECK(sim_pwm.state.enabled && sim_pwm.state.duty_cycle == 40527,
	      "click PWM enabled %d duty %llu", sim_pwm.state.enabled, sim_pwm.state.duty_cycle);
	advance(8);
	check_stopped("click expiry");
	/* intensity 0: no drive at all */
	zero_ctx = true;
	wr("vibrator", "intensity", "0");
	en_rises = 0;
	CHECK(crownlte_max77705_haptic_homekey(false) == 0, "click at 0");
	CHECK(en_rises == 0 && !(regs[R_MCONFIG] & EN), "click at intensity 0 set MOTOR_EN");
	advance(8);
	check_stopped("click at 0");
	zero_ctx = false;
	/* a PWM failure: no EN, stopped */
	wr("vibrator", "intensity", "10000");
	en_rises = 0;
	pwm_fail_n = 1;
	CHECK(crownlte_max77705_haptic_homekey(true) != 0, "click with PWM failure");
	CHECK(en_rises == 0, "EN set after a failed PWM config");
	check_stopped("click PWM failure");
	/* an MCONFIG write failure: stopped */
	wr_fail[R_MCONFIG] = 3;
	CHECK(crownlte_max77705_haptic_homekey(true) != 0, "click with I2C failure");
	advance(1);
	check_stopped("click I2C failure");
	/* during a run: cut to 7 ms at the run's duty */
	wr("vibrator", "intensity", "5000");
	wr("vibrator", "enable", "1000");
	CHECK(crownlte_max77705_haptic_homekey(true) == 0, "click during run");
	advance(8);
	check_stopped("click during run");
	/* suspended: refused */
	CHECK(pm_suspend() == 0, "suspend");
	CHECK(crownlte_max77705_haptic_homekey(true) != 0 && !(regs[R_MCONFIG] & EN), "click suspended");
	CHECK(pm_resume() == 0, "resume");
	done();
	CHECK(crownlte_max77705_haptic_homekey(true) == -ENODEV, "click after remove");
}

static void s_faults(void)
{
	world("faults", true, false, false, false);
	CHECK(probe() == 0, "probe");
	wr("vibrator", "intensity", "10000");
	/* EN-on write fails: no drive, error, stopped */
	en_rises = 0;
	wr_fail[R_MCONFIG] = 3;
	CHECK(wr("vibrator", "enable", "100") < 0, "enable with I2C failure");
	CHECK(en_rises == 0, "EN rose");
	advance(1);
	check_stopped("EN-on failure");
	/* PWM config fails: no EN */
	pwm_fail_n = 1;
	CHECK(wr("vibrator", "enable", "100") < 0, "enable with PWM failure");
	CHECK(en_rises == 0, "EN rose after a PWM failure");
	check_stopped("PWM failure");
	/* EN stuck on at the stop: neutral PWM, suspend refused, retry until it clears */
	CHECK(wr("vibrator", "enable", "100") > 0, "run");
	stuck[R_MCONFIG] = EN;
	advance(101);
	CHECK((regs[R_MCONFIG] & EN) && sim_pwm.state.enabled && sim_pwm.state.duty_cycle == 24414,
	      "fail-safe: EN %d PWM %d duty %llu", !!(regs[R_MCONFIG] & EN), sim_pwm.state.enabled,
	      sim_pwm.state.duty_cycle);
	CHECK(pm_suspend() == -EBUSY, "suspend refused while EN off owed");
	stuck[R_MCONFIG] = 0;
	advance(6000);
	check_stopped("retry");
	CHECK(pm_suspend() == 0, "suspend after the retry");
	CHECK(pm_resume() == 0, "resume");
	/* a read failure on the stop read-back */
	CHECK(wr("vibrator", "enable", "50") > 0, "run");
	rd_fail[R_MCONFIG] = 3;
	advance(51);
	advance(6000);
	check_stopped("read failure retry");
	done();
}

static void s_pm(void)
{
	world("pm", true, true, false, false);
	CHECK(probe() == 0, "probe");
	wr("vibrator", "intensity", "10000");
	wr("vibrator", "enable", "5000");
	CHECK(pm_suspend() == 0, "suspend");
	check_stopped("suspend");
	CHECK(wr("vibrator", "enable", "100") == -ESHUTDOWN && !(regs[R_MCONFIG] & EN), "run suspended");
	regs[R_MCONFIG] = 0;			/* PMIC state lost */
	regs[R_MAINCTRL1] = 0;
	CHECK(pm_resume() == 0, "resume");
	CHECK((regs[R_MCONFIG] & (EN | LRA | DIV)) == (LRA | DIV) && (regs[R_MAINCTRL1] & BIASEN),
	      "resume init MCONFIG 0x%02x", regs[R_MCONFIG]);
	CHECK(wr("vibrator", "enable", "50") > 0 && (regs[R_MCONFIG] & EN), "run after resume");
	advance(51);
	check_stopped("after resume");
	/* shutdown: motor and LED off, 4.9 LED off even if untouched */
	wr("vibrator", "enable", "5000");
	CHECK(wr("led", "led_blink", "0x00ff0000 500 500") > 0, "blink");
	CHECK(regs[R_LEDEN] == 0x08, "LEDEN 0x%02x", regs[R_LEDEN]);
	mx_driver.shutdown(&client);
	check_stopped("shutdown");
	CHECK(regs[R_LEDEN] == 0, "LED off at shutdown");
	CHECK(wr("vibrator", "enable", "100") == -ESHUTDOWN, "run after shutdown");
	done();

	world("pm-led-untouched", false, true, false, false);
	regs[R_LEDEN] = 0x80;			/* left lit before this boot */
	CHECK(probe() == 0, "probe");
	CHECK(regs[R_LEDEN] == 0x80, "probe writes no LED");
	mx_driver.shutdown(&client);
	CHECK(regs[R_LEDEN] == 0, "4.9: LED off at shutdown");
	done();
}

static void s_led(void)
{
	world("led", false, true, false, false);
	CHECK(probe() == 0, "probe");
	CHECK(!find_dev("vibrator"), "haptic closed");
	CHECK(crownlte_max77705_haptic_homekey(true) == -ENODEV, "homekey with G-HAPTIC closed");
	CHECK(wr("led", "led_blink", "0x00ff0000 500 500") > 0, "blink");
	CHECK(regs[R_LEDEN] == 0x08 && regs[R_LED1BRT] == 0x37 && regs[R_LEDBLNK] == 0x41,
	      "LEDEN 0x%02x LED1BRT 0x%02x LEDBLNK 0x%02x", regs[R_LEDEN], regs[R_LED1BRT],
	      regs[R_LEDBLNK]);
	CHECK(!strcmp(rd("led", "led_blink"), "1\n"), "show on");
	CHECK(wr("led", "led_blink", "0x00000000 0 0") > 0 && regs[R_LEDEN] == 0, "off");
	CHECK(!strcmp(rd("led", "led_blink"), "0\n"), "show off");
	CHECK(wr("led", "led_pattern", "1") > 0 && regs[R_LEDEN] == 0x04, "pattern 1");
	CHECK(wr("led", "led_pattern", "0") > 0 && regs[R_LEDEN] == 0, "pattern 0");
	CHECK(wr("led", "led_blink", "garbage") == 7 && regs[R_LEDEN] == 0, "parse error: count, no change");
	CHECK(n_writes && !(regs[R_MCONFIG] & EN) && !sim_pwm.state.enabled, "no haptic write");
	done();
}

static void s_selftest_pass(void)
{
	world("selftest-pass", true, true, true, true);
	zero_ctx = true;			/* the haptic self-test runs at intensity 0 only */
	CHECK(probe() == 0, "probe");
	zero_ctx = false;
	CHECK(logged("int15 selftest: haptic PASS"), "haptic PASS line");
	CHECK(logged("int15 selftest: led PASS"), "led PASS line");
	CHECK(!cb_on, "hub never told on");
	CHECK((regs[R_MCONFIG] & (EN | LRA | DIV)) == (LRA | DIV), "init restored 0x%02x", regs[R_MCONFIG]);
	CHECK(!sim_pwm.state.enabled && regs[R_LEDEN] == 0, "all off");
	CHECK(find_dev("vibrator") && find_dev("led"), "registered");
	wr("vibrator", "intensity", "10000");
	CHECK(wr("vibrator", "enable", "20") > 0 && (regs[R_MCONFIG] & EN), "runs after PASS");
	advance(21);
	check_stopped("after PASS");
	done();
}

/* Sol R1-S4: after a FAIL nothing activates the function; its cleanup still runs */
static void s_selftest_fail(void)
{
	world("selftest-fail-haptic", true, false, true, false);
	pwm_fail_disable_at = 2;		/* the self-test's stop: PWM disable fails */
	zero_ctx = true;
	CHECK(probe() == 0, "probe");
	zero_ctx = false;
	CHECK(logged("int15 selftest: haptic FAIL"), "FAIL line");
	hap_blocked = true;
	CHECK(!find_dev("vibrator") && !find_dev("motor"), "no vibrator sysfs after FAIL");
	CHECK(!(regs[R_MCONFIG] & EN), "EN off after FAIL");
	CHECK(!sim_pwm.state.enabled, "cleanup: PWM still running after the failed self-test");
	CHECK(crownlte_max77705_haptic_homekey(true) != 0, "homekey after FAIL");
	CHECK(pm_suspend() == 0 && pm_resume() == 0, "pm after FAIL");
	CHECK(!(regs[R_MCONFIG] & EN), "resume: no EN");
	advance(10000);
	mx_driver.shutdown(&client);
	CHECK(!(regs[R_MCONFIG] & EN) && !sim_pwm.state.enabled, "shutdown cleanup");
	done();
	hap_blocked = false;

	world("selftest-fail-haptic-owed", true, false, true, false);
	stick_on_set[R_MCONFIG] = EN;		/* EN sticks once set: the self-test stop cannot clear it */
	zero_ctx = true;
	CHECK(probe() == 0, "probe");
	CHECK(logged("int15 selftest: haptic FAIL"), "FAIL line");
	CHECK(!find_dev("vibrator"), "no vibrator sysfs");
	CHECK((regs[R_MCONFIG] & EN) && sim_pwm.state.enabled &&
	      sim_pwm.state.duty_cycle == 24414, "fail-safe neutral while owed");
	CHECK(pm_suspend() == -EBUSY, "suspend refused while owed");
	stick_on_set[R_MCONFIG] = 0;
	stuck[R_MCONFIG] = 0;
	advance(6000);
	zero_ctx = false;
	hap_blocked = true;
	CHECK(!(regs[R_MCONFIG] & EN) && !sim_pwm.state.enabled, "retry cleared EN, PWM stopped");
	CHECK(pm_suspend() == 0 && pm_resume() == 0, "pm after the retry");
	CHECK(crownlte_max77705_haptic_homekey(true) != 0 && !(regs[R_MCONFIG] & EN), "homekey");
	mx_driver.shutdown(&client);
	CHECK(!(regs[R_MCONFIG] & EN), "shutdown");
	done();
	hap_blocked = false;

	world("selftest-fail-led", false, true, false, true);
	stick_on_set[R_LEDEN] = 0x80;		/* the blue blink bit sticks: the off step fails */
	CHECK(probe() == 0, "probe");
	CHECK(logged("int15 selftest: led FAIL"), "FAIL line");
	led_blocked = true;
	CHECK(!find_dev("led"), "no led sysfs after FAIL");
	stick_on_set[R_LEDEN] = 0;		/* the fault was transient */
	stuck[R_LEDEN] = 0;
	mx_driver.shutdown(&client);
	CHECK(regs[R_LEDEN] == 0, "cleanup: LED still lit at shutdown after the failed self-test (0x%02x)",
	      regs[R_LEDEN]);
	done();
	led_blocked = false;

	world("selftest-fail-led-blnk", false, true, false, true);
	stuck[R_LEDBLNK] = 0x01;		/* LEDBLNK bit 0 cannot be set: the blink read-back fails */
	CHECK(probe() == 0, "probe");
	CHECK(logged("int15 selftest: led FAIL"), "FAIL line");
	led_blocked = true;
	CHECK(!find_dev("led") && regs[R_LEDEN] == 0, "LED off and unregistered");
	mx_driver.shutdown(&client);
	CHECK(regs[R_LEDEN] == 0, "shutdown");
	done();
	led_blocked = false;
}

/* devm allocations are never freed in the model */
const char *__asan_default_options(void);
const char *__asan_default_options(void) { return "detect_leaks=0"; }

/* Sol R2-S7: no LED enable over a failed configuration write; haptic: no run over a failed init */
static void s_config_errors(void)
{
	world("cfg-blink-brt", false, true, false, false);
	CHECK(probe() == 0, "probe");
	regs[R_LED1BRT] = 0x55;			/* stale red current */
	wr_fail[R_LED1BRT] = 3;
	CHECK(wr("led", "led_blink", "0x00ff0000 500 500") < 0, "blink with a failed current write");
	CHECK(regs[R_LEDEN] == 0, "LEDEN 0x%02x after a failed red current write (stale 0x55)", regs[R_LEDEN]);
	done();

	world("cfg-blink-blnk", false, true, false, false);
	CHECK(probe() == 0, "probe");
	wr_fail[R_LEDBLNK] = 3;
	CHECK(wr("led", "led_blink", "0x0000ff00 500 500") < 0, "blink with a failed LEDBLNK write");
	CHECK(regs[R_LEDEN] == 0, "LEDEN 0x%02x after a failed LEDBLNK write", regs[R_LEDEN]);
	done();

	world("cfg-blink-reset", false, true, false, false);
	CHECK(probe() == 0, "probe");
	regs[R_LEDRMP] = 0x88;			/* the reset must write LEDRMP 0 */
	wr_fail[R_LEDRMP] = 3;
	CHECK(wr("led", "led_blink", "0x00ff0000 500 500") < 0, "blink with a failed reset");
	CHECK(regs[R_LEDEN] == 0, "LEDEN 0x%02x after a failed reset (LEDRMP)", regs[R_LEDEN]);
	done();

	world("cfg-blink-leden", false, true, false, false);
	CHECK(probe() == 0, "probe");
	rd_fail_after_write[R_LEDEN] = 3;	/* the enable lands, its read-back fails */
	CHECK(wr("led", "led_blink", "0x00ff0000 500 500") < 0, "blink with an unconfirmed enable");
	CHECK(regs[R_LEDEN] == 0, "LEDEN 0x%02x left lit after an unconfirmed enable", regs[R_LEDEN]);
	done();

	world("cfg-pattern2-blnk", false, true, false, false);
	CHECK(probe() == 0, "probe");
	wr_fail[R_LEDBLNK] = 3;
	CHECK(wr("led", "led_pattern", "2") < 0, "pattern 2 with a failed LEDBLNK write");
	CHECK(regs[R_LEDEN] == 0, "LEDEN 0x%02x after pattern 2 with a failed LEDBLNK", regs[R_LEDEN]);
	done();

	world("cfg-pattern6-rmp", false, true, false, false);
	CHECK(probe() == 0, "probe");
	wr_fail[R_LEDRMP] = 3;
	CHECK(wr("led", "led_pattern", "6") < 0, "pattern 6 with a failed LEDRMP write");
	CHECK(regs[R_LEDEN] == 0, "LEDEN 0x%02x after pattern 6 with a failed LEDRMP", regs[R_LEDEN]);
	CHECK(wr("led", "led_pattern", "6") > 0 && regs[R_LEDEN] == 0x60 && regs[R_LEDRMP] == 0x88,
	      "pattern 6: LEDEN 0x%02x LEDRMP 0x%02x", regs[R_LEDEN], regs[R_LEDRMP]);
	done();

	world("cfg-pattern6-leden", false, true, false, false);
	CHECK(probe() == 0, "probe");
	rd_fail_after_write[R_LEDEN] = 3;	/* the blue enable lands, its read-back fails */
	CHECK(wr("led", "led_pattern", "6") < 0, "pattern 6 with an unconfirmed enable");
	CHECK(regs[R_LEDEN] == 0, "LEDEN 0x%02x: half of pattern 6 left lit", regs[R_LEDEN]);
	done();

	world("cfg-pattern1-reset", false, true, false, false);
	CHECK(probe() == 0, "probe");
	regs[R_LEDBLNK] = 0x41;
	wr_fail[R_LEDBLNK] = 3;			/* the reset's LEDBLNK 0 */
	CHECK(wr("led", "led_pattern", "1") < 0, "pattern 1 with a failed reset");
	CHECK(regs[R_LEDEN] == 0, "LEDEN 0x%02x after pattern 1 with a failed reset", regs[R_LEDEN]);
	done();

	world("cfg-led-r", false, true, false, false);
	CHECK(probe() == 0, "probe");
	rd_fail_after_write[R_LEDEN] = 3;	/* the red enable lands, its read-back fails */
	CHECK(wr("led", "led_r", "300") < 0, "led_r with an unconfirmed enable");
	CHECK(regs[R_LEDEN] == 0, "LEDEN 0x%02x left lit after an unconfirmed led_r", regs[R_LEDEN]);
	CHECK(wr("led", "led_r", "300") > 0 && regs[R_LEDEN] == 0x04, "led_r 300");
	CHECK(wr("led", "led_r", "0") > 0 && regs[R_LEDEN] == 0, "led_r 0");
	done();

	/* haptic: resume init fails (DIVIDER_128 cannot be set): no run until it reads back */
	world("cfg-haptic-resume", true, false, false, false);
	CHECK(probe() == 0, "probe");
	CHECK(pm_suspend() == 0, "suspend");
	regs[R_MCONFIG] = 0;			/* PMIC state lost */
	stuck[R_MCONFIG] = DIV;			/* DIVIDER_128 stays 0 */
	CHECK(pm_resume() == 0, "resume");
	wr("vibrator", "intensity", "10000");
	en_rises = 0;
	CHECK(wr("vibrator", "enable", "100") < 0, "run over a failed init refused");
	CHECK(en_rises == 0 && !(regs[R_MCONFIG] & EN), "MOTOR_EN over a failed init");
	CHECK(crownlte_max77705_haptic_homekey(true) != 0 && !(regs[R_MCONFIG] & EN), "click over a failed init");
	stuck[R_MCONFIG] = 0;			/* recovers: the next run re-inits */
	CHECK(wr("vibrator", "enable", "50") > 0 && (regs[R_MCONFIG] & (EN | DIV)) == (EN | DIV),
	      "run after the init recovered");
	advance(51);
	check_stopped("after recovery");
	done();
}

/* Sol R2-S6: hardware found active at probe */
static void preset_active(void)
{
	regs[R_MCONFIG] = EN | LRA | DIV;	/* motor enabled before this boot */
	regs[R_MAINCTRL1] = BIASEN;
	hw.tcon = T_START | T_AUTO | T_INVERT;	/* PWM timer 1 running (the core thinks it is off) */
	hw.tcntb = 1283;
	hw.tcmpb = 100;
	regs[R_LEDEN] = 0x83;			/* LED0 (white) on + blue blinking */
	regs[R_LED3BRT] = 0x30;
	regs[R_LEDRMP] = 0x88;
	regs[R_LEDBLNK] = 0x41;
}

static void s_found_active(void)
{
	world("found-closed", false, false, false, false);
	preset_active();
	CHECK(probe() == 0, "probe");
	CHECK(n_writes == 0, "gate closed: %lu writes", n_writes);
	CHECK(logged("mconfig=0xc2 leden=0x83 haptic=gate-closed led=gate-closed"), "found state logged");
	done();

	world("found-open", true, true, false, false);
	preset_active();
	CHECK(probe() == 0, "probe");
	CHECK(!(regs[R_MCONFIG] & EN) && !(hw.tcon & T_AUTO), "motor found on: MCONFIG 0x%02x TCON 0x%x",
	      regs[R_MCONFIG], hw.tcon);
	CHECK(regs[R_LEDEN] == 0x83, "4.9: no LED write at probe without the self-test");
	CHECK(find_dev("vibrator") && find_dev("led"), "registered");
	done();

	world("found-pass", true, true, true, true);
	preset_active();
	zero_ctx = true;
	CHECK(probe() == 0, "probe");
	zero_ctx = false;
	CHECK(logged("int15 selftest: haptic PASS") && logged("int15 selftest: led PASS"), "PASS");
	CHECK(!(regs[R_MCONFIG] & EN) && !sim_pwm.state.enabled && !(hw.tcon & T_AUTO), "motor off");
	CHECK(regs[R_LEDEN] == 0 && regs[R_LEDRMP] == 0 && regs[R_LEDBLNK] == 0, "LED off: LEDEN 0x%02x",
	      regs[R_LEDEN]);
	done();

	world("found-fail-motor", true, false, true, false);
	preset_active();
	pwm_fail_disable_at = 2;		/* the self-test's PWM stop fails */
	zero_ctx = true;
	CHECK(probe() == 0, "probe");
	zero_ctx = false;
	hap_blocked = true;
	CHECK(logged("int15 selftest: haptic FAIL"), "FAIL");
	CHECK(!(regs[R_MCONFIG] & EN) && !sim_pwm.state.enabled, "blocked: motor found on not cleared");
	mx_driver.shutdown(&client);
	CHECK(!(regs[R_MCONFIG] & EN) && !sim_pwm.state.enabled, "shutdown");
	done();
	hap_blocked = false;

	world("found-fail-led", false, true, false, true);
	preset_active();
	regs[R_LEDEN] = 0x03;			/* only LED0 (white) found on */
	wr_fail[R_LEDEN] = 3;			/* the self-test's blink enable fails */
	CHECK(probe() == 0, "probe");
	CHECK(logged("int15 selftest: led FAIL"), "FAIL");
	led_blocked = true;
	CHECK(regs[R_LEDEN] == 0, "blocked: LED found on not cleared (LEDEN 0x%02x)", regs[R_LEDEN]);
	regs[R_LEDEN] = 0x03;			/* lit again behind our back */
	mx_driver.shutdown(&client);
	CHECK(regs[R_LEDEN] == 0, "shutdown: LEDEN 0x%02x", regs[R_LEDEN]);
	done();
	led_blocked = false;

	world("found-quarantine", true, false, true, false);
	preset_active();
	stuck[R_MCONFIG] = EN;			/* the found EN cannot be cleared */
	CHECK(probe() == 0, "probe");
	CHECK(!find_dev("vibrator") && logged("quarantined-off-owed"), "quarantined");
	CHECK((regs[R_MCONFIG] & EN) && sim_pwm.state.enabled && sim_pwm.state.duty_cycle == 24414,
	      "neutral fail-safe while owed");
	CHECK(pm_suspend() == -EBUSY, "suspend refused while owed");
	stuck[R_MCONFIG] = 0;
	advance(6000);
	CHECK(!(regs[R_MCONFIG] & EN) && !sim_pwm.state.enabled, "retry cleared the found EN");
	CHECK(pm_suspend() == 0 && pm_resume() == 0, "pm after the retry");
	CHECK(wr("vibrator", "enable", "100") == -ENOENT && !(regs[R_MCONFIG] & EN), "never registered");
	done();
}

int main(int argc, char **argv)
{
	verbose = argc > 1 && !strcmp(argv[1], "-v");
	s_closed();
	s_run();
	s_homekey();
	s_faults();
	s_pm();
	s_led();
	s_selftest_pass();
	s_selftest_fail();
	s_config_errors();
	s_found_active();
	printf("max77705-pmic model: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
