#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
int16 G-POWEROFF: host test of the real power-off code of
drivers/soc/samsung/exynos9810-diagnostic-restart.c (diagnostic_poweroff_*,
diagnostic_stop_locked, diagnostic_dfd_prepare, diagnostic_clear_mask,
diagnostic_prepare_locked) against a model of the PMU (INFORM2/INFORM3,
SWRESET, PS_HOLD_CONTROL, DFD), the MAX77705 charger status registers, the
power supplies, the power key and the PMIC (PS_HOLD low powers off unless
the key is held, or a fault keeps it on).

Each case runs the power-off prepare chain and the atomic handler and ends
in one of: RESET (SWRESET, with INFORM2/INFORM3 as sboot would see them),
OFF (PS_HOLD low accepted), SPIN (the final loop, for the watchdog) or HANG
(a model time cap). The 4.9 rules checked (sec_reboot.c sec_power_off(),
exynos-reboot.c exynos_reboot()):
 - a charging source: INFORM2 0 (SEC_POWER_OFF), SWRESET, no PS_HOLD write;
   plus (int16) INFORM3 normal 0x12345670 so a sticky REBOOT_MODE 4 clears;
 - none: PS_HOLD_CONTROL bit 8 cleared, every other bit kept (bit 31 EN),
   INFORM2/INFORM3 untouched; only with the key released; 1 s per try;
   five failed tries: the INFORM2 0 reset; ACPM STOP on both branches;
 - the source: CHGIN/WCIN OK with DTLS valid, boost off, confirmed after
   500 ms; OV/UV/invalid/boost: none; an unreadable charger: 4.9's cached
   ac/usb/wireless ONLINE; refcounts (I2C adapter, OF nodes, GPIO device)
   balanced; the key GPIO found as 4.9 (/gpio_keys, KEY_POWER), polarity
   from its flags, never one that can sleep; reset refused without CAL, on a
   revision change, with a strict-policy STOP failure, unconfirmed INFORM or
   DFD; the restart path's STOP policy unchanged by the refactor.
Also the restart guard's TRIAL ONLY exception (sleep-1.md section 19.4):
the trial sleep watch's own panic, restarted by panic() on the panic CPU,
resets with a checked SWRESET (CAL, revision, normal INFORM2/INFORM3 read
only, DFD, no ACPM STOP); every other panic or restart takes the ordinary
path; the exception needs the DT property and the original reset policy.
uart-a fix3 (sleep-1.md 20.7): the checked restart route
(diagnostic_check(), behind exynos9810_diagnostic_restart_check() and the
emergency restart) refuses with a CPU reset disable from SWRESET pending
(0x41c PEND_LITTLE or PEND_BIG), and only then (4.9's 0xfffffffc passes).
Mutants (each must FAIL): see MUTANTS.
Usage: poweroff-test.py [--src TREE] [--driver FILE] [--mutants]
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

DRV = "drivers/soc/samsung/exynos9810-diagnostic-restart.c"
FUNCS = ("diagnostic_default_cmd", "diagnostic_clear_mask", "diagnostic_dfd_prepare", "diagnostic_stop_locked",
         "diagnostic_prepare_locked", "diagnostic_poweroff_read_source",
         "diagnostic_poweroff_cached_source", "diagnostic_poweroff_source",
         "diagnostic_poweroff_key", "diagnostic_poweroff_prepare",
         "diagnostic_poweroff_reset", "diagnostic_poweroff",
         "diagnostic_poweroff_register", "diagnostic_restart_final",
         "diagnostic_sleep_watch_panic_reset", "diagnostic_restart_guard",
         "diagnostic_check")


def cut(text, pat, what):
    m = re.search(pat, text, re.M | re.S)
    if not m:
        sys.exit("poweroff-test: %s not found" % what)
    return m.group(0)


def cut_func(text, name):
    m = re.search(r"^static [^\n]*\b%s\(" % name, text, re.M)
    if not m:
        sys.exit("poweroff-test: %s not found" % name)
    i = text.index("{", m.end())
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[m.start():j + 1] + "\n"
    sys.exit("poweroff-test: unbalanced %s" % name)


def extract(text):
    defs = cut(text, r"^#define INFORM2 0x808\n.*?^#define\s+MAX77705_CNFG00_OTG_BOOST[^\n]*\n", "defines")
    enum = cut(text, r"^enum diagnostic_poweroff_mode \{.*?^\};\n", "enum")
    struct = cut(text, r"^struct diagnostic_restart \{.*?^\};\n", "struct")
    body = "".join(cut_func(text, f) for f in FUNCS)
    return defs, enum, struct, body


HARNESS = r"""
#include <errno.h>
#include <limits.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
#define __iomem
#define BIT(n) (1u << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define smp_load_acquire(p) (*(p))
#define smp_store_release(p, v) (*(p) = (v))
#define IS_ENABLED(x) (x)
#define CONFIG_EXYNOS9810_DIAGNOSTIC_ORIGINAL_RESET ORIG
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define PTR_ERR(p) ((long)(intptr_t)(p))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define KEY_POWER 116
#define NOTIFY_DONE 0
#define NOTIFY_STOP 0x8001
#define I2C_SMBUS_READ 1
#define I2C_SMBUS_BYTE_DATA 2
#define POWER_SUPPLY_PROP_ONLINE 4
enum { SYS_OFF_MODE_POWER_OFF_PREPARE, SYS_OFF_MODE_POWER_OFF, SYS_OFF_MODE_RESTART_PREPARE };
struct notifier_block { void *notifier_call; };
struct sys_off_handler { int mode, prio; void *cb; void *data; int live; };
struct sys_off_data { int mode; void *cb_data; const char *cmd; };
struct device_node;
struct device { struct device_node *of_node; };
struct device_node { int code, has_code, has_gpios, args_count, gdev_found, cansleep, bad_hwnum, refs; u32 args[2]; };
struct gpio_device { int refs; };
struct gpio_desc { int dummy; };
struct i2c_adapter { int refs; };
struct power_supply { int online, get_err; const char *name; int refs; };
union i2c_smbus_data { u8 byte; u16 word; };
union power_supply_propval { int intval; };
struct of_phandle_args { struct device_node *np; int args_count; u32 args[16]; };

/* ---- the log ---- */
static char logbuf[16384];
static void tlog(const char *fmt, ...)
{
	va_list ap;
	size_t n = strlen(logbuf);
	va_start(ap, fmt);
	if (n < sizeof(logbuf) - 1)
		vsnprintf(logbuf + n, sizeof(logbuf) - n, fmt, ap);
	va_end(ap);
}
#define pr_emerg(...) tlog(__VA_ARGS__)
#define dev_warn(d, ...) tlog(__VA_ARGS__)
#define dev_err(d, ...) tlog(__VA_ARGS__)

/* ---- the world ---- */
enum { OUT_NONE, OUT_RESET, OUT_OFF, OUT_SPIN, OUT_HANG };
static jmp_buf done;
static int outcome;
static long now_ms;
static u32 pmu_regs[0x4000 / 4];
static u8 *pmu_base;
static u32 reset_inform2, reset_inform3;
static int pshold_works, pshold_writes, pshold_bad, swresets;
static u32 pshold_init;
static int inform_stuck, dfd_stuck, rdis_on_dfd;
static int key_pressed_until_ms, key_err, key_active_low;
static int cal_ok, cur_rev, stops, stop_ret, locked;
/* charger */
static u8 c_intok, c_dtls0, c_cnfg0;
static int i2c_fail_at = -1, i2c_reads, confirm_unplug, confirm_plug_valid;
static long read_ms[16];
static struct i2c_adapter adapter;
static int adapter_found = 1;
/* supplies */
static struct power_supply psy[3] = { { .name = "ac" }, { .name = "usb" }, { .name = "wireless" } };
static int psy_missing[3];
/* keys */
static struct device_node keys_node, child_nodes[4], gpio_bank;
static int nchildren, have_keys;
static struct gpio_device gdev_obj;
static struct gpio_desc key_desc;
/* handlers */
static struct sys_off_handler handlers[8];
static int nhandlers, reg_fail_at = -1, regs;

static int key_pressed(void) { return now_ms < key_pressed_until_ms; }
static void tick(long ms)
{
	now_ms += ms;
	if (now_ms > 600000) { outcome = OUT_HANG; longjmp(done, 1); }
}
static void mdelay(long ms) { tick(ms); }
static void msleep(long ms)
{
	tick(ms);
	if (confirm_unplug) { c_intok = 0; c_dtls0 = 0; }
	if (confirm_plug_valid) { c_intok = BIT(6); c_dtls0 = 3 << 5; }
}
static void cpu_relax(void) { outcome = OUT_SPIN; longjmp(done, 1); }

static u32 readl(const void *a)
{
	size_t off = (const u8 *)a - pmu_base;
	return pmu_regs[off / 4];
}
static void writel(u32 v, void *a)
{
	size_t off = (u8 *)a - pmu_base;
	if ((off == 0x808 || off == 0x80c) && inform_stuck)
		return;
	if (off == 0x500 && rdis_on_dfd)
		pmu_regs[0x41c / 4] |= 2;	/* PEND_BIG set during the DFD preparation */
	if (off == 0x500 && dfd_stuck)
		return;		/* the DFD clear does not take */
	if (off == 0x500) {
		pmu_regs[off / 4] = 0;	/* the clear command: reset-disable bits cleared */
		return;
	}
	if (off >= 0x3c00 && off < 0x3d00 && dfd_stuck)
		return;
	pmu_regs[off / 4] = v;
	if (off == 0x400 && (v & 1)) {
		swresets++;
		reset_inform2 = pmu_regs[0x808 / 4];
		reset_inform3 = pmu_regs[0x80c / 4];
		outcome = OUT_RESET;
		longjmp(done, 1);
	}
	if (off == 0x330c) {
		pshold_writes++;
		if (v != (pshold_init & ~BIT(8)))
			pshold_bad++;	/* anything but bit 8 changed */
		if (!(v & BIT(8)) && pshold_works && !key_pressed()) {
			outcome = OUT_OFF;
			longjmp(done, 1);
		}
	}
}

static int cal_if_is_initialized(void) { return cal_ok; }
static void id_get_rev(unsigned int *m, unsigned int *s) { *m = cur_rev; *s = 0; }
static int diagnostic_context_lock;
#define mutex_lock(l) (locked++)
#define mutex_unlock(l) (locked--)
#define lockdep_assert_held(l) do { if (!locked) tlog("LOCKDEP: not held\n"); } while (0)

%(defs)s
%(enum)s
%(struct)s
static struct diagnostic_restart *diagnostic_context;
static int panic_cpu = -1, cur_cpu, sw_panicked_cpu = -1;
#define atomic_read(p) (*(p))
#define raw_smp_processor_id() cur_cpu
#define rcu_read_lock() ((void)0)
#define rcu_read_unlock() ((void)0)
#define rcu_dereference(p) (p)
static bool exynos9810_sleep_watch_panicked(unsigned int cpu) { return (int)cpu == sw_panicked_cpu; }
static void diagnostic_optional_stop(struct diagnostic_restart *ctx) { (void)ctx; stops++; }
static int acpm_ipc_prepare_restart(struct device *s, struct device_node *f) { (void)s; (void)f; stops++; return stop_ret; }
static int diagnostic_reasons_valid(struct diagnostic_restart *ctx)
{
	return readl(ctx->pmu + INFORM2) == NORMAL_INFORM2 && readl(ctx->pmu + INFORM3) == NORMAL_INFORM3;
}

/* I2C */
static struct i2c_adapter *of_get_i2c_adapter_by_node(struct device_node *np)
{
	(void)np;
	if (!adapter_found)
		return NULL;
	adapter.refs++;
	return &adapter;
}
static void i2c_put_adapter(struct i2c_adapter *a) { a->refs--; }
static int i2c_smbus_xfer(struct i2c_adapter *a, u16 addr, unsigned short fl, char rw,
			  u8 reg, int size, union i2c_smbus_data *d)
{
	(void)a; (void)fl;
	if (addr != 0x69 || rw != I2C_SMBUS_READ || size != I2C_SMBUS_BYTE_DATA)
		return -EINVAL;
	if (i2c_reads < 16)
		read_ms[i2c_reads] = now_ms;
	if (i2c_reads++ == i2c_fail_at || i2c_fail_at == 99)
		return -EIO;
	if (reg == 0xb2) d->byte = c_intok;
	else if (reg == 0xb3) d->byte = c_dtls0;
	else if (reg == 0xb7) d->byte = c_cnfg0;
	else return -EINVAL;
	return 0;
}
/* power supplies */
static struct power_supply *power_supply_get_by_name(const char *n)
{
	for (int i = 0; i < 3; i++)
		if (!strcmp(n, psy[i].name)) {
			if (psy_missing[i])
				return NULL;
			psy[i].refs++;
			return &psy[i];
		}
	return NULL;
}
static int power_supply_get_property(struct power_supply *p, int prop, union power_supply_propval *v)
{
	if (prop != POWER_SUPPLY_PROP_ONLINE)
		return -EINVAL;
	if (p->get_err) {
		v->intval = 1;	/* garbage on error: must not count */
		return -ENODATA;
	}
	v->intval = p->online;
	return 0;
}
static void power_supply_put(struct power_supply *p) { p->refs--; }
/* OF and GPIO */
static struct device_node *cur_child;
static struct device_node *of_find_node_by_path(const char *p)
{
	if (strcmp(p, "/gpio_keys") || !have_keys)
		return NULL;
	keys_node.refs++;
	return &keys_node;
}
static void of_node_put(struct device_node *n) { if (n) n->refs--; }
static struct device_node *next_child(struct device_node *parent, struct device_node *prev)
{
	int i = prev ? (int)(prev - child_nodes) + 1 : 0;
	if (prev)
		prev->refs--;
	if (!parent || i >= nchildren)
		return NULL;
	child_nodes[i].refs++;
	return &child_nodes[i];
}
#define for_each_available_child_of_node(parent, child) \
	for (child = next_child(parent, NULL); child; child = next_child(parent, child))
static int of_property_read_u32(struct device_node *n, const char *p, u32 *v)
{
	if (strcmp(p, "linux,code") || !n->has_code)
		return -EINVAL;
	*v = n->code;
	return 0;
}
static int of_property_read_bool(struct device_node *n, const char *p) { (void)n; (void)p; return 1; }
static int of_parse_phandle_with_args(struct device_node *n, const char *l, const char *c, int i,
				      struct of_phandle_args *a)
{
	(void)c; (void)i;
	if (strcmp(l, "gpios") || !n->has_gpios)
		return -ENOENT;
	gpio_bank.refs++;
	a->np = &gpio_bank;
	a->args_count = n->args_count;
	a->args[0] = n->args[0];
	a->args[1] = n->args[1];
	cur_child = n;
	return 0;
}
#define of_fwnode_handle(np) ((void *)(np))
static struct gpio_device *gpio_device_find_by_fwnode(void *fw)
{
	if (fw != &gpio_bank || !cur_child->gdev_found)
		return NULL;
	gdev_obj.refs++;
	return &gdev_obj;
}
static void gpio_device_put(struct gpio_device *g) { g->refs--; }
static struct gpio_desc *gpio_device_get_desc(struct gpio_device *g, unsigned int hw)
{
	(void)g; (void)hw;
	return cur_child->bad_hwnum ? ERR_PTR(-EINVAL) : &key_desc;
}
static int key_cansleep;
static int gpiod_cansleep(struct gpio_desc *d) { (void)d; return key_cansleep; }
static int gpiod_get_raw_value(struct gpio_desc *d)
{
	(void)d;
	if (key_err)
		return -EIO;
	return key_active_low ? !key_pressed() : key_pressed();
}
static struct device_node *of_parse_phandle(struct device_node *n, const char *p, int i)
{ (void)n; (void)p; (void)i; return NULL; }
static struct sys_off_handler *register_sys_off_handler(int mode, int prio, void *cb, void *data)
{
	if (regs++ == reg_fail_at)
		return ERR_PTR(-ENOMEM);
	handlers[nhandlers] = (struct sys_off_handler){ mode, prio, cb, data, 1 };
	return &handlers[nhandlers++];
}
static void unregister_sys_off_handler(struct sys_off_handler *h)
{
	if (!h || IS_ERR(h))
		return;
	h->live = 0;
}

%(body)s

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %%s: ", cname); printf(__VA_ARGS__); printf("\n"); } } while (0)
static const char *cname;
static struct diagnostic_restart ctx;
static struct device_node bus_node;

static void child(int i, int code, int flags)
{
	child_nodes[i] = (struct device_node){ .code = code, .has_code = 1, .has_gpios = 1, .args_count = 2,
					       .gdev_found = 1, .args = { 4, flags } };
}
static void reset_world(void)
{
	memset(&ctx, 0, sizeof(ctx));
	memset(pmu_regs, 0, sizeof(pmu_regs));
	pmu_base = (u8 *)pmu_regs;
	diagnostic_context = &ctx;
	panic_cpu = -1; cur_cpu = 0; sw_panicked_cpu = -1;
	ctx.pmu = pmu_base;
	ctx.revision = 1;
	ctx.charger_bus = &bus_node;
	pmu_regs[0x808 / 4] = 0x12345678;
	pmu_regs[0x80c / 4] = 0x12345670;
	pshold_init = 0x80005300;
	pmu_regs[0x330c / 4] = pshold_init;
	logbuf[0] = 0;
	now_ms = 0; outcome = OUT_NONE;
	pshold_works = 1; pshold_writes = pshold_bad = swresets = 0;
	inform_stuck = dfd_stuck = rdis_on_dfd = 0;
	key_pressed_until_ms = 0; key_err = 0; key_active_low = 1; key_cansleep = 0;
	cal_ok = 1; cur_rev = 1; stops = 0; stop_ret = 0; locked = 0;
	c_intok = 0; c_dtls0 = 0; c_cnfg0 = 0x05;
	i2c_fail_at = -1; i2c_reads = 0; confirm_unplug = confirm_plug_valid = 0;
	adapter.refs = 0; adapter_found = 1;
	for (int i = 0; i < 3; i++) { psy[i].online = 0; psy[i].get_err = 0; psy[i].refs = 0; psy_missing[i] = 0; }
	memset(child_nodes, 0, sizeof(child_nodes));
	keys_node.refs = 0; gpio_bank.refs = 0; gdev_obj.refs = 0;
	have_keys = 1; nchildren = 4;
	child(0, 0x2bf, 1); child(1, 114, 1); child(2, 115, 1); child(3, KEY_POWER, 1);
	nhandlers = 0; reg_fail_at = -1; regs = 0;
}
static void plug_chgin(void) { c_intok = BIT(6); c_dtls0 = 3 << 5; }
static void plug_wcin(void) { c_intok = BIT(5); c_dtls0 = 3 << 3; }

/* the prepare chain (unless skip), then the atomic handler */
static int run(int skip_prepare)
{
	struct sys_off_data d = { .cb_data = &ctx };
	if (setjmp(done))
		return outcome;
	if (!skip_prepare)
		diagnostic_poweroff_prepare(&d);
	diagnostic_poweroff(&d);
	return OUT_NONE;	/* returned: never allowed */
}
static void balanced(void)
{
	CHECK(adapter.refs == 0, "I2C adapter refs %%d", adapter.refs);
	CHECK(keys_node.refs == 0 && gpio_bank.refs == 0, "OF refs keys %%d bank %%d", keys_node.refs, gpio_bank.refs);
	for (int i = 0; i < 4; i++)
		CHECK(child_nodes[i].refs == 0, "child %%d refs %%d", i, child_nodes[i].refs);
	CHECK(gdev_obj.refs == (ctx.power_key ? 1 : 0), "gpio_device refs %%d (key %%s)", gdev_obj.refs, ctx.power_key ? "found" : "none");
	for (int i = 0; i < 3; i++)
		CHECK(psy[i].refs == 0, "psy %%s refs %%d", psy[i].name, psy[i].refs);
	CHECK(locked == 0, "lock held at the end");
	CHECK(!strstr(logbuf, "LOCKDEP"), "STOP without the context lock");
}
static void expect_lpm(void)
{
	int o = run(0);
	CHECK(o == OUT_RESET, "outcome %%d, want RESET (LPM)", o);
	CHECK(reset_inform2 == 0, "INFORM2 at reset %%#x, want 0 (SEC_POWER_OFF)", reset_inform2);
	CHECK(reset_inform3 == 0x12345670, "INFORM3 at reset %%#x, want 0x12345670", reset_inform3);
	CHECK(pshold_writes == 0, "PS_HOLD written %%d times before the LPM reset", pshold_writes);
	CHECK(stops == 1, "ACPM STOP %%d times, want 1", stops);
	balanced();
}
static void expect_off(int tries_min)
{
	int o = run(0);
	CHECK(o == OUT_OFF, "outcome %%d, want OFF (PS_HOLD)", o);
	CHECK(pshold_bad == 0, "PS_HOLD write changed more than bit 8");
	CHECK(pshold_writes >= tries_min, "PS_HOLD writes %%d", pshold_writes);
	CHECK(pmu_regs[0x808 / 4] == 0x12345678 && pmu_regs[0x80c / 4] == 0x12345670,
	      "INFORM touched on the power-off path: %%#x %%#x", pmu_regs[0x808 / 4], pmu_regs[0x80c / 4]);
	CHECK(swresets == 0, "SWRESET on the power-off path");
	CHECK(stops == 1, "ACPM STOP %%d times, want 1", stops);
	balanced();
}

/* the restart guard with @cmd; true if it reset */
static bool guard(const char *cmd)
{
	outcome = OUT_NONE;
	if (!setjmp(done))
		CHECK(diagnostic_restart_guard(NULL, 0, (void *)cmd) == NOTIFY_STOP,
		      "restart guard let the restart fall through");
	CHECK(stops == 0, "ACPM STOP in the atomic restart");
	return outcome == OUT_RESET;
}

/* the trial sleep watch's own panic on CPU 2, restarted by panic() */
static void sw_panic(void)
{
	reset_world();
	ctx.sleep_watch_panic_reset = true;
	cur_cpu = 2; panic_cpu = 2; sw_panicked_cpu = 2;
	pmu_regs[0x41c / 4] = 0xfffffffc;
}

static void test_sleep_watch_restart(void)
{
	bool r;

	cname = "sleep watch panic: checked SWRESET"; sw_panic();
	r = guard(NULL);
	CHECK(r && swresets == 1 && reset_inform2 == 0x12345678 && reset_inform3 == 0x12345670,
	      "reset %%d swresets %%d INFORM %%#x/%%#x", r, swresets, reset_inform2, reset_inform3);
	CHECK(strstr(logbuf, "checked PMU SWRESET on CPU2") && strstr(logbuf, "0x41c 0xfffffffc"), "log: %%s", logbuf);
	cname = "sleep watch panic, DFD on, clear works"; sw_panic(); pmu_regs[0x500 / 4] = 1 | BIT(9);
	r = guard(NULL);
	CHECK(r && pmu_regs[0x500 / 4] == 0, "reset %%d DFD %%#x", r, pmu_regs[0x500 / 4]);

	cname = "sleep watch panic without the DT property"; sw_panic(); ctx.sleep_watch_panic_reset = false;
	CHECK(!guard(NULL) && strstr(logbuf, "physical reset required"), "reset without the property");
	cname = "another panic (not the watch's)"; sw_panic(); sw_panicked_cpu = -1;
	CHECK(!guard(NULL), "reset for a panic the watch did not raise");
	cname = "the watch panicked on another CPU than the panic CPU"; sw_panic(); sw_panicked_cpu = 3;
	CHECK(!guard(NULL), "reset for a panic won by another CPU");
	cname = "restart from a CPU that is not the panic CPU"; sw_panic(); cur_cpu = 1; sw_panicked_cpu = 1;
	CHECK(!guard(NULL), "reset off the panic CPU");
	cname = "no panic in progress"; sw_panic(); panic_cpu = -1;
	CHECK(!guard(NULL), "reset without a panic");
	cname = "restart with a command"; sw_panic();
	CHECK(!guard("recovery"), "reset with a command");
	cname = "restart with an empty command"; sw_panic();
	CHECK(!guard(""), "reset with an empty command (not panic's)");
	cname = "sleep watch panic, INFORM3 not normal"; sw_panic(); pmu_regs[0x80c / 4] = 0x12345674;
	CHECK(!guard(NULL) && strstr(logbuf, "not the normal ones") && strstr(logbuf, "CL0 watchdog is the backstop"),
	      "reset with a non-normal INFORM3");
	CHECK(pmu_regs[0x80c / 4] == 0x12345674 && pmu_regs[0x808 / 4] == 0x12345678, "INFORM written");
	cname = "sleep watch panic, INFORM2 not normal"; sw_panic(); pmu_regs[0x808 / 4] = 0;
	CHECK(!guard(NULL), "reset with a non-normal INFORM2");
	cname = "sleep watch panic, DFD stuck"; sw_panic(); pmu_regs[0x500 / 4] = 1 | BIT(9); dfd_stuck = 1;
	CHECK(!guard(NULL) && strstr(logbuf, "DFD"), "reset with DFD stuck");
	cname = "fix2 item 4: sleep watch panic, 0x41c PEND_LITTLE set"; sw_panic(); pmu_regs[0x41c / 4] = 0xfffffffd;
	CHECK(!guard(NULL) && swresets == 0 && strstr(logbuf, "0x41c CPU reset disable from SWRESET set") &&
	      strstr(logbuf, "CL0 watchdog is the backstop"), "reset with 0x41c bit 0 set: %%s", logbuf);
	CHECK(pmu_regs[0x41c / 4] == 0xfffffffd, "0x41c written");
	cname = "fix2 item 4: sleep watch panic, 0x41c PEND_BIG set"; sw_panic(); pmu_regs[0x41c / 4] = 0xfffffffe;
	CHECK(!guard(NULL) && swresets == 0, "reset with 0x41c bit 1 set");
	cname = "fix2 item 4: 0x41c set by the DFD preparation"; sw_panic(); pmu_regs[0x500 / 4] = 1 | BIT(9);
	rdis_on_dfd = 1;
	CHECK(!guard(NULL) && swresets == 0 && strstr(logbuf, "after the DFD preparation"),
	      "reset with 0x41c set after the DFD preparation: %%s", logbuf);
	cname = "fix2 item 4: 0x41c upper bits (4.9 default 0xfffffffc) do not refuse"; sw_panic();
	pmu_regs[0x41c / 4] = 0xfffffffc;
	CHECK(guard(NULL) && swresets == 1, "refused with the 4.9 default");
	cname = "sleep watch panic, CAL down"; sw_panic(); cal_ok = 0;
	CHECK(!guard(NULL), "reset without CAL");
	cname = "sleep watch panic, revision changed"; sw_panic(); cur_rev = 2;
	CHECK(!guard(NULL), "reset after a revision change");
	cname = "sleep watch panic, no context"; sw_panic(); diagnostic_context = NULL;
	CHECK(!guard(NULL), "reset without a context");

	cname = "ordinary prepared restart still resets"; reset_world();
	ctx.default_requested = true; ctx.prepared = true;
	CHECK(guard(NULL), "prepared restart refused");
	cname = "ordinary emergency restart still resets"; reset_world(); ctx.emergency_prepared = true;
	CHECK(guard("recovery") && reset_inform3 == 0x12345670, "emergency restart refused");
	cname = "ordinary panic restart refused"; reset_world(); panic_cpu = 0;
	CHECK(!guard(NULL), "panic restart reset without the exception");
}

/* uart-a fix3: the route check (sleep's .prepare, A2, the emergency restart) */
static void test_route_check(void)
{
	const char *why;

	cname = "fix3: route check passes on a normal world"; reset_world();
	pmu_regs[0x41c / 4] = 0xfffffffc;
	why = diagnostic_check(&ctx);
	CHECK(!why, "refused: %%s", why ? why : "");
	cname = "fix3: route check, 0x41c PEND_LITTLE"; reset_world(); pmu_regs[0x41c / 4] = 0xfffffffd;
	why = diagnostic_check(&ctx);
	CHECK(why && !strcmp(why, "0x41c CPU reset disable from SWRESET pending"), "why %%s", why ? why : "(none)");
	cname = "fix3: route check, 0x41c PEND_BIG"; reset_world(); pmu_regs[0x41c / 4] = 2;
	why = diagnostic_check(&ctx);
	CHECK(why && strstr(why, "0x41c"), "why %%s", why ? why : "(none)");
	CHECK(pmu_regs[0x41c / 4] == 2 && swresets == 0, "0x41c written or SWRESET by the check");
	cname = "fix3: route check, the other refusals still first"; reset_world(); pmu_regs[0x41c / 4] = 3;
	pmu_regs[0x500 / 4] = 1;
	why = diagnostic_check(&ctx);
	CHECK(why && !strcmp(why, "DFD dump enabled"), "why %%s", why ? why : "(none)");
	cname = "fix3: route check, no context"; reset_world();
	CHECK(diagnostic_check(NULL) != NULL, "no context accepted");
}

int main(void)
{
	int o;

	test_sleep_watch_restart();
	test_route_check();

	cname = "no cable"; reset_world(); expect_off(1);
	CHECK(i2c_reads == 3, "reads %%d, want 3 (no confirm without a source)", i2c_reads);
	CHECK(now_ms == 0, "PS_HOLD after %%ld ms, want at once", now_ms);

	cname = "CHGIN valid"; reset_world(); plug_chgin(); expect_lpm();
	CHECK(i2c_reads == 6 && read_ms[3] - read_ms[2] >= 500, "confirm: %%d reads, gap %%ld ms", i2c_reads, read_ms[3] - read_ms[2]);
	CHECK(strstr(logbuf, "reset into LPM") != NULL, "no LPM log");

	cname = "CHGIN valid, daily INFORM3 0 (no shim)"; reset_world(); pmu_regs[0x80c / 4] = 0; plug_chgin();
	o = run(0);
	CHECK(o == OUT_RESET && reset_inform2 == 0 && reset_inform3 == 0x12345670, "outcome %%d %%#x %%#x", o, reset_inform2, reset_inform3);
	cname = "CHGIN valid, trial REBOOT_MODE path: INFORM3 recovery value"; reset_world(); pmu_regs[0x80c / 4] = 0x12345674; plug_chgin();
	o = run(0);
	CHECK(o == OUT_RESET && reset_inform3 == 0x12345670, "outcome %%d INFORM3 %%#x", o, reset_inform3);

	cname = "WCIN only valid"; reset_world(); plug_wcin(); expect_lpm();
	cname = "CHGIN overvoltage"; reset_world(); c_intok = 0; c_dtls0 = 2 << 5; expect_off(1);
	cname = "CHGIN_OK with DTLS overvoltage"; reset_world(); c_intok = BIT(6); c_dtls0 = 2 << 5; expect_off(1);
	cname = "CHGIN undervoltage"; reset_world(); c_intok = BIT(6); c_dtls0 = 1 << 5; expect_off(1);
	cname = "WCIN_OK, DTLS invalid"; reset_world(); c_intok = BIT(5); c_dtls0 = 0; expect_off(1);
	cname = "DTLS valid, INT_OK clear"; reset_world(); c_intok = 0; c_dtls0 = (3 << 5) | (3 << 3); expect_off(1);
	cname = "OTG boost on (OTG bit)"; reset_world(); plug_chgin(); c_cnfg0 = 0x05 | BIT(1); expect_off(1);
	cname = "OTG boost on (BOOST bit)"; reset_world(); plug_chgin(); c_cnfg0 = 0x05 | BIT(3); expect_off(1);
	cname = "unplugged during the 500 ms confirm"; reset_world(); plug_chgin(); confirm_unplug = 1; expect_off(1);
	cname = "plugged during the 500 ms (no confirm without a source)"; reset_world(); confirm_plug_valid = 1; expect_off(1);

	cname = "I2C fails: cached ac online"; reset_world(); plug_chgin(); i2c_fail_at = 0; psy[0].online = 1; expect_lpm();
	CHECK(strstr(logbuf, "cached") != NULL, "no cached-fallback log");
	cname = "I2C fails: cached usb online"; reset_world(); i2c_fail_at = 1; psy[1].online = 1; expect_lpm();
	cname = "I2C fails: cached wireless online"; reset_world(); i2c_fail_at = 2; psy[2].online = 1; expect_lpm();
	cname = "I2C fails: nothing online"; reset_world(); plug_chgin(); i2c_fail_at = 0; expect_off(1);
	cname = "I2C fails: supplies missing"; reset_world(); i2c_fail_at = 99; psy_missing[0] = psy_missing[1] = psy_missing[2] = 1; expect_off(1);
	cname = "I2C fails: get_property error"; reset_world(); i2c_fail_at = 99; psy[0].get_err = 1; expect_off(1);
	cname = "confirm read fails: cached"; reset_world(); plug_chgin(); i2c_fail_at = 3; psy[0].online = 0; expect_off(1);
	cname = "confirm read fails: cached online"; reset_world(); plug_chgin(); i2c_fail_at = 4; psy[1].online = 1; expect_lpm();
	cname = "no adapter: cached"; reset_world(); plug_chgin(); adapter_found = 0; psy[0].online = 1; expect_lpm();
	cname = "no charger bus: cached"; reset_world(); plug_chgin(); ctx.charger_bus = NULL; expect_off(1);
	CHECK(i2c_reads == 0, "I2C read without a bus");

	cname = "key held 3 s"; reset_world(); key_pressed_until_ms = 3000; expect_off(1);
	CHECK(now_ms == 3000 && pshold_writes == 1, "PS_HOLD at %%ld ms after %%d writes", now_ms, pshold_writes);
	CHECK(strstr(logbuf, "not released") && !strstr(strstr(logbuf, "not released") + 1, "not released"), "key log not once");
	cname = "key held, active-high flags"; reset_world(); key_active_low = 0;
	for (int i = 0; i < 4; i++) child_nodes[i].args[1] = 0;
	key_pressed_until_ms = 2000; expect_off(1);
	CHECK(now_ms == 2000, "PS_HOLD at %%ld ms, want 2000", now_ms);
	cname = "key held forever"; reset_world(); key_pressed_until_ms = INT_MAX;
	o = run(0);
	CHECK(o == OUT_RESET && pshold_writes == 0 && now_ms >= 60000 && now_ms <= 61000 && reset_inform2 == 0 &&
	      reset_inform3 == 0x12345670, "outcome %%d writes %%d at %%ld ms INFORM2 %%#x", o, pshold_writes, now_ms, reset_inform2);
	cname = "key read error: released"; reset_world(); key_err = 1; key_pressed_until_ms = INT_MAX; pshold_works = 1;
	o = run(0);
	CHECK(o == OUT_RESET && pshold_writes == 5 && now_ms == 5000, "outcome %%d, PS_HOLD writes %%d with an unreadable key", o, pshold_writes);
	cname = "no /gpio_keys: no wait"; reset_world(); have_keys = 0; key_pressed_until_ms = 5000; pshold_works = 0;
	o = run(0);
	CHECK(o == OUT_RESET && pshold_writes == 5 && now_ms == 5000, "outcome %%d writes %%d at %%ld", o, pshold_writes, now_ms);
	balanced();
	cname = "no KEY_POWER child"; reset_world(); nchildren = 3; o = run(0); CHECK(o == OUT_OFF && !ctx.power_key, "outcome %%d", o); balanced();
	cname = "key GPIO can sleep"; reset_world(); key_cansleep = 1; o = run(0); CHECK(o == OUT_OFF && !ctx.power_key, "outcome %%d", o); balanced();
	cname = "key gpio device missing"; reset_world(); child_nodes[3].gdev_found = 0; o = run(0); CHECK(o == OUT_OFF && !ctx.power_key, "outcome %%d", o); balanced();
	cname = "key bad hwnum"; reset_world(); child_nodes[3].bad_hwnum = 1; o = run(0); CHECK(o == OUT_OFF && !ctx.power_key, "outcome %%d", o); balanced();
	cname = "key args_count 1"; reset_world(); child_nodes[3].args_count = 1; o = run(0); CHECK(o == OUT_OFF && !ctx.power_key, "outcome %%d", o); balanced();
	cname = "key no gpios"; reset_world(); child_nodes[3].has_gpios = 0; o = run(0); CHECK(o == OUT_OFF && !ctx.power_key, "outcome %%d", o); balanced();
	cname = "key no code, then KEY_POWER"; reset_world(); child_nodes[0].has_code = 0; o = run(0); CHECK(o == OUT_OFF && ctx.power_key, "outcome %%d", o); balanced();
	cname = "second prepare keeps one key ref"; reset_world();
	{ struct sys_off_data d = { .cb_data = &ctx }; diagnostic_poweroff_prepare(&d); diagnostic_poweroff_prepare(&d); }
	CHECK(gdev_obj.refs == 1, "gpio_device refs %%d after two prepares", gdev_obj.refs);

	cname = "PS_HOLD does not power off"; reset_world(); pshold_works = 0;
	o = run(0);
	CHECK(o == OUT_RESET && pshold_writes == 5 && reset_inform2 == 0 && reset_inform3 == 0x12345670 && now_ms == 5000,
	      "outcome %%d writes %%d INFORM2 %%#x at %%ld", o, pshold_writes, reset_inform2, now_ms);
	cname = "PS_HOLD fails, CAL down at prepare: spin"; reset_world(); pshold_works = 0; cal_ok = 0;
	o = run(0); CHECK(o == OUT_SPIN && swresets == 0, "outcome %%d", o);
	cname = "PS_HOLD fails, CAL lost after prepare: spin"; reset_world(); pshold_works = 0;
	{ struct sys_off_data d = { .cb_data = &ctx }; if (!setjmp(done)) { diagnostic_poweroff_prepare(&d); cal_ok = 0; diagnostic_poweroff(&d); } }
	CHECK(outcome == OUT_SPIN && swresets == 0, "outcome %%d", outcome);

	cname = "LPM: INFORM write ignored"; reset_world(); plug_chgin(); inform_stuck = 1; expect_off(1);
	cname = "LPM: DFD on, clear works"; reset_world(); plug_chgin(); pmu_regs[0x500 / 4] = 1 | BIT(9);
	o = run(0); CHECK(o == OUT_RESET && reset_inform2 == 0 && pmu_regs[0x500 / 4] == 0, "outcome %%d DFD %%#x", o, pmu_regs[0x500 / 4]);
	cname = "LPM: DFD on, clear fails"; reset_world(); plug_chgin(); pmu_regs[0x500 / 4] = 1 | BIT(9); dfd_stuck = 1;
	o = run(0); CHECK(o == OUT_OFF && swresets == 0, "outcome %%d", o);
	cname = "LPM: CAL down"; reset_world(); plug_chgin(); cal_ok = 0;
	o = run(0); CHECK(o == OUT_OFF && swresets == 0 && strstr(logbuf, "no reset is permitted"), "outcome %%d", o);
	cname = "LPM: revision changed at prepare"; reset_world(); plug_chgin(); cur_rev = 2;
	o = run(0); CHECK(o == OUT_OFF && swresets == 0, "outcome %%d", o);
	cname = "LPM: revision changed after prepare"; reset_world(); plug_chgin();
	{ struct sys_off_data d = { .cb_data = &ctx }; if (!setjmp(done)) { diagnostic_poweroff_prepare(&d); cur_rev = 2; diagnostic_poweroff(&d); } }
	CHECK(outcome == OUT_OFF && swresets == 0, "outcome %%d", outcome);
	cname = "revision 0: no STOP, LPM"; reset_world(); plug_chgin(); ctx.revision = 0; cur_rev = 0;
	o = run(0); CHECK(o == OUT_RESET && stops == 0, "outcome %%d stops %%d", o, stops);
#if ORIG
	cname = "ORIG: STOP best effort, LPM"; reset_world(); plug_chgin(); stop_ret = -5; expect_lpm();
#else
	cname = "strict: STOP refused, cable: PS_HOLD"; reset_world(); plug_chgin(); stop_ret = -5;
	o = run(0); CHECK(o == OUT_OFF && swresets == 0, "outcome %%d", o);
	cname = "strict: STOP refused, PS_HOLD fails: spin"; reset_world(); stop_ret = -5; pshold_works = 0;
	o = run(0); CHECK(o == OUT_SPIN, "outcome %%d", o);
	cname = "strict: STOP ok, LPM"; reset_world(); plug_chgin(); expect_lpm();
#endif
	cname = "unprepared: PS_HOLD"; reset_world(); plug_chgin();
	o = run(1); CHECK(o == OUT_OFF && stops == 0 && strstr(logbuf, "not prepared"), "outcome %%d", o);
	cname = "unprepared, PS_HOLD fails: no reset, spin"; reset_world(); pshold_works = 0;
	o = run(1); CHECK(o == OUT_SPIN && swresets == 0 && pshold_writes == 5, "outcome %%d writes %%d", o, pshold_writes);

	/* registration */
	cname = "register"; reset_world();
	{
		struct device dev = { 0 };
		diagnostic_poweroff_register(&dev, &ctx);
		CHECK(nhandlers == 2 && handlers[0].mode == SYS_OFF_MODE_POWER_OFF_PREPARE && handlers[0].prio == 255 &&
		      handlers[1].mode == SYS_OFF_MODE_POWER_OFF && handlers[1].prio == 255 &&
		      handlers[0].cb == (void *)diagnostic_poweroff_prepare && handlers[1].cb == (void *)diagnostic_poweroff &&
		      handlers[0].data == &ctx && handlers[1].data == &ctx && handlers[0].live && handlers[1].live,
		      "handlers %%d", nhandlers);
		CHECK(ctx.poweroff_prepare_handler == &handlers[0] && ctx.poweroff_handler == &handlers[1], "ctx handlers");
		CHECK(strstr(logbuf, "no samsung,poweroff-charger-bus") != NULL, "no missing-bus warning");
	}
	cname = "register, the second fails"; reset_world(); reg_fail_at = 1;
	{
		struct device dev = { 0 };
		diagnostic_poweroff_register(&dev, &ctx);
		CHECK(!ctx.poweroff_prepare_handler && !ctx.poweroff_handler && !handlers[0].live, "prepare handler left registered");
	}
	cname = "register, the first fails"; reset_world(); reg_fail_at = 0;
	{
		struct device dev = { 0 };
		diagnostic_poweroff_register(&dev, &ctx);
		CHECK(!ctx.poweroff_prepare_handler && !ctx.poweroff_handler && nhandlers == 0, "handlers %%d", nhandlers);
	}

	/* the restart path's STOP policy through the refactor */
	cname = "restart prepare"; reset_world();
	locked = 1;
	pmu_regs[0x808 / 4] = 0; pmu_regs[0x80c / 4] = 0;
	{
		bool ok = diagnostic_prepare_locked(&ctx);
		CHECK(ok && stops == 1 && pmu_regs[0x808 / 4] == 0x12345678 && pmu_regs[0x80c / 4] == 0x12345670, "ok %%d stops %%d", ok, stops);
		stop_ret = -5; stops = 0;
		ok = diagnostic_prepare_locked(&ctx);
		CHECK(ok == (bool)ORIG && stops == 1, "STOP failure: ok %%d (ORIG %%d)", ok, ORIG);
		ctx.revision = 0; cur_rev = 0; stops = 0;
		ok = diagnostic_prepare_locked(&ctx);
		CHECK(ok && stops == 0, "revision 0: ok %%d stops %%d", ok, stops);
	}
	locked = 0;

	printf("poweroff-test (ORIG=%%d): %%d checks, %%d failures\n", ORIG, checks, fails);
	return fails != 0;
}
"""

MUTANTS = {
    "route-no-41c": ("\tif (readl(ctx->pmu + CPU_RESET_DISABLE_FROM_SOFTRESET) &\n\t    CPU_RESET_DISABLE_PEND)\n"
                     "\t\treturn \"0x41c CPU reset disable from SWRESET pending\";\n", ""),
    "route-41c-one-bit": ("\tif (readl(ctx->pmu + CPU_RESET_DISABLE_FROM_SOFTRESET) &\n\t    CPU_RESET_DISABLE_PEND)\n",
                          "\tif (readl(ctx->pmu + CPU_RESET_DISABLE_FROM_SOFTRESET) &\n\t    1)\n"),
    "route-41c-any-bit": ("\tif (readl(ctx->pmu + CPU_RESET_DISABLE_FROM_SOFTRESET) &\n\t    CPU_RESET_DISABLE_PEND)\n",
                          "\tif (readl(ctx->pmu + CPU_RESET_DISABLE_FROM_SOFTRESET) &\n\t    ~0U)\n"),
    "no-inform3": ("\twritel(NORMAL_INFORM3, ctx->pmu + INFORM3);\n\twritel(SEC_POWER_OFF",
                   "\twritel(SEC_POWER_OFF"),
    "inform2-normal": ("writel(SEC_POWER_OFF, ctx->pmu + INFORM2);", "writel(NORMAL_INFORM2, ctx->pmu + INFORM2);"),
    "no-confirm": ("\t\t\tmsleep(POWEROFF_CONFIRM_MS);\n\t\t\tret = diagnostic_poweroff_read_source(adap);\n",
                   "\t\t\tmsleep(POWEROFF_CONFIRM_MS);\n"),
    "boost-ignored": ("if (c0.byte & MAX77705_CNFG00_OTG_BOOST)\n\t\treturn 0;", "if (0)\n\t\treturn 0;"),
    "dtls-ignored": ("MAX77705_DTLS00_CHGIN(d0.byte) == MAX77705_IN_DTLS_VALID", "1"),
    "wcin-dropped": ("((ok.byte & MAX77705_INT_OK_WCIN) &&", "(0 &&"),
    "pshold-whole-reg": ("writel(v & ~PS_HOLD_OUT_HIGH, ctx->pmu + PS_HOLD_CONTROL);",
                         "writel(0, ctx->pmu + PS_HOLD_CONTROL);"),
    "no-key-wait": ("if (raw >= 0 && raw != ctx->power_key_active_low) {", "if (0) {"),
    "polarity-ignored": ("if (raw >= 0 && raw != ctx->power_key_active_low) {", "if (raw == 0) {"),
    "no-try-limit": ("if (tries >= POWEROFF_TRIES || held >= POWEROFF_KEY_WAIT_S) {",
                     "if (held >= POWEROFF_KEY_WAIT_S) {"),
    "no-key-bound": ("if (tries >= POWEROFF_TRIES || held >= POWEROFF_KEY_WAIT_S) {",
                     "if (tries >= POWEROFF_TRIES) {"),
    "no-dfd": ("\t    diagnostic_dfd_prepare(ctx) ||\n", ""),
    "reset-ok-ignored": ("if (!READ_ONCE(ctx->poweroff_reset_ok) || !cal_if_is_initialized()) {",
                         "if (!cal_if_is_initialized()) {"),
    "no-stop": ("\tif (!diagnostic_stop_locked(ctx))\n\t\treset_ok = false;\n\tWRITE_ONCE", "\tWRITE_ONCE"),
    "no-cached-fallback": ("\tret = diagnostic_poweroff_cached_source();\n", "\tret = 0;\n"),
    "cached-ignores-error": ("if (!power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &val) &&\n\t\t    val.intval)",
                             "if ((power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &val), val.intval))"),
    "adapter-leak": ("\t\ti2c_put_adapter(adap);\n", ""),
    "key-node-leak": ("\t\tctx->power_key = desc;\n\t\tof_node_put(child);\n", "\t\tctx->power_key = desc;\n"),
    "cansleep-allowed": ("if (IS_ERR(desc) || gpiod_cansleep(desc)) {", "if (IS_ERR(desc)) {"),
    "lpm-without-cal-check": ("\treset_ok = cal_if_is_initialized();\n", "\treset_ok = true;\n"),
    "register-leaves-prepare": ("\t\tunregister_sys_off_handler(ctx->poweroff_prepare_handler);\n\t\tctx->poweroff_prepare_handler = NULL;\n", ""),
    "sw-no-panicked-check": ("\t    atomic_read(&panic_cpu) == (int)cpu &&\n\t    exynos9810_sleep_watch_panicked(cpu)) {",
                             "\t    atomic_read(&panic_cpu) == (int)cpu) {"),
    "sw-no-panic-cpu-check": ("\t    atomic_read(&panic_cpu) == (int)cpu &&\n", ""),
    "sw-no-property": ("\tif (ctx && ctx->sleep_watch_panic_reset && !cmd &&", "\tif (ctx && !cmd &&"),
    "sw-any-cmd": ("\tif (ctx && ctx->sleep_watch_panic_reset && !cmd &&", "\tif (ctx && ctx->sleep_watch_panic_reset &&"),
    "sw-no-reasons": ("\telse if (!diagnostic_reasons_valid(ctx))\n\t\twhy = \"INFORM2/INFORM3 are not the normal ones\";\n", ""),
    "sw-no-dfd": ("\telse if (diagnostic_dfd_prepare(ctx))\n\t\twhy = \"DFD preparation not confirmed\";\n", ""),
    "sw-no-cal": ("\tif (!cal_if_is_initialized())\n\t\twhy = \"CAL not initialised\";\n\telse if (main_rev",
                  "\tif (0)\n\t\twhy = \"CAL not initialised\";\n\telse if (main_rev"),
    "sw-no-revision": ("\telse if (main_rev != ctx->revision)\n", "\telse if (0)\n"),
    "sw-no-41c": ("\t\twhy = \"0x41c CPU reset disable from SWRESET set\";\n", "\t\twhy = NULL;\n"),
    "sw-no-41c-recheck": ("\t\twhy = \"0x41c CPU reset disable from SWRESET set after the DFD preparation\";\n",
                          "\t\twhy = NULL;\n"),
    "sw-41c-any-bit": ("\telse if ((rdis = readl(ctx->pmu + CPU_RESET_DISABLE_FROM_SOFTRESET)) &\n\t\t CPU_RESET_DISABLE_PEND)\n"
                       "\t\twhy = \"0x41c CPU reset disable from SWRESET set\";\n",
                       "\telse if ((rdis = readl(ctx->pmu + CPU_RESET_DISABLE_FROM_SOFTRESET)))\n"
                       "\t\twhy = \"0x41c CPU reset disable from SWRESET set\";\n"),
    "restart-stop-policy": ("\tif (IS_ENABLED(CONFIG_EXYNOS9810_DIAGNOSTIC_ORIGINAL_RESET)) {\n\t\tdiagnostic_optional_stop(ctx);\n\t\treturn true;\n\t}",
                            "\tif (1) {\n\t\tdiagnostic_optional_stop(ctx);\n\t\treturn true;\n\t}"),
}


def run(text, tmp, tag, quiet=False):
    defs, enum, struct, body = extract(text)
    src = HARNESS % dict(defs=defs, enum=enum, struct=struct, body=body)
    c = os.path.join(tmp, "po-%s.c" % tag)
    open(c, "w").write(src)
    ok = True
    out = ""
    for orig in (1, 0):
        exe = os.path.join(tmp, "po-%s-%d" % (tag, orig))
        r = subprocess.run(["gcc", "-O1", "-g", "-std=gnu11", "-Wall", "-Wno-unused-function", "-Wno-unused-variable",
                            "-Wno-unused-but-set-variable", "-DORIG=%d" % orig, "-o", exe, c],
                           capture_output=True, text=True)
        if r.returncode:
            return False, "compile failed (ORIG=%d):\n%s" % (orig, r.stderr[-3000:])
        r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
        out += r.stdout
        ok = ok and r.returncode == 0
    return ok, out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default=".")
    ap.add_argument("--driver")
    ap.add_argument("--mutants", action="store_true")
    a = ap.parse_args()
    text = open(a.driver or os.path.join(a.src, DRV)).read()
    # the exception is armed only by the trial DT property with the original
    # policy, never next to the trial panic-restart route (fix2 item 4)
    refusal = re.search(r"^static const char \*diagnostic_sleep_watch_refusal\(struct device_node \*np\)\n\{\n(.*?)^\}",
                        text, re.M | re.S)
    if not re.search(r"ctx->sleep_watch_panic_reset =\n\t\tof_property_read_bool\(dev->of_node, "
                     r"\"samsung,sleep-watch-panic-reset\"\) &&\n\t\t!diagnostic_sleep_watch_refusal\(dev->of_node\);",
                     text) or not refusal or \
            "if (!IS_ENABLED(CONFIG_EXYNOS9810_DIAGNOSTIC_ORIGINAL_RESET))\n\t\treturn" not in refusal.group(1) or \
            "if (of_property_read_bool(np, TRIAL_PANIC_RESET_MARKER))\n\t\treturn" not in refusal.group(1) or \
            "if (IS_ENABLED(CONFIG_CROWNLTE_TRIAL_PANIC_RESET))\n\t\treturn" not in refusal.group(1) or \
            '#define TRIAL_PANIC_RESET_MARKER "samsung,trial-panic-reset"\n' not in text:
        print("poweroff-test: sleep-watch exception not gated on the DT property, the original policy and "
              "the absence of the trial panic-restart route")
        return 1
    with tempfile.TemporaryDirectory() as tmp:
        ok, out = run(text, tmp, "real")
        print(out, end="")
        if not ok:
            print("poweroff-test: FAIL")
            return 1
        if a.mutants:
            caught = 0
            for name, (old, new) in sorted(MUTANTS.items()):
                if text.count(old) != 1:
                    print("MUTANT %s: pattern found %d times (test out of date)" % (name, text.count(old)))
                    return 1
                mok, mout = run(text.replace(old, new), tmp, "m")
                if mok:
                    print("MUTANT %s: NOT caught" % name)
                else:
                    caught += 1
                    first = [l for l in mout.splitlines() if l.startswith("FAIL")][:1] or [mout.strip().splitlines()[-1] if mout.strip() else "?"]
                    print("MUTANT %s: caught (%s)" % (name, first[0][:110]))
            print("poweroff-test mutants: %d of %d caught" % (caught, len(MUTANTS)))
            if caught != len(MUTANTS):
                return 1
        print("poweroff-test: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
