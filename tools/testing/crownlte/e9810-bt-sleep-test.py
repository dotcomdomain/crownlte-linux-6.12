#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""crownlte BT_WAKE across a deep sleep (sleep-1.md 25, fix2 25.6): the real
bcm43xx_bt_suspend_noirq()/bcm43xx_bt_resume_noirq() of
drivers/misc/samsung-bcm43xx-bt.c against a mock GPIO, for every BT_REG_ON
state, deep and s2idle."""

import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[3]
driver = (root / "drivers/misc/samsung-bcm43xx-bt.c").read_text()


def function(signature):
    start = driver.index(signature)
    return driver[start:driver.index("\n}\n", start) + 3]


names = driver[driver.index("static const char * const bt_pwr_names[] = {"):]
names = names[:names.index("};\n") + 3]
code = names + function("static int bcm43xx_bt_suspend_noirq(") + \
    function("static int bcm43xx_bt_resume_noirq(")
assert "static struct crownlte_loglimit bt_sleep_ll" in driver
ops = driver[driver.index("static const struct dev_pm_ops bcm43xx_bt_pm_ops = {"):]
ops = ops[:ops.index("};\n")]
assert ".suspend_noirq = bcm43xx_bt_suspend_noirq," in ops
assert ".resume_noirq = bcm43xx_bt_resume_noirq," in ops
# fix2 (Sol R1-1): BT_WAKE only in noirq, never at .suspend/.resume
assert ".suspend =" not in ops and ".resume =" not in ops
assert "#include <linux/suspend.h>" in driver

test = r'''
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

enum bt_pwr { BT_PWR_OFF, BT_PWR_ON, BT_PWR_ON_BOOT, BT_PWR_UNKNOWN };
typedef int suspend_state_t;
#define PM_SUSPEND_TO_IDLE 1
#define PM_SUSPEND_MEM 3
static suspend_state_t pm_suspend_target_state;
struct gpio_desc { int value; unsigned int writes; };
struct device { int unused; };
struct mutex { int held; };
struct bcm43xx_bt {
	struct mutex lock;
	enum bt_pwr pwr;
	bool wake_dropped;
	struct gpio_desc *bt_wake, *host_wake;
};

static struct gpio_desc bt_wake, host_wake;
static struct bcm43xx_bt bt = { .bt_wake = &bt_wake, .host_wake = &host_wake };
static struct device dev;
static char line[256];
static int bt_sleep_ll;

static struct bcm43xx_bt *dev_get_drvdata(struct device *d) { (void)d; return &bt; }
static void mutex_lock(struct mutex *m) { assert(!m->held); m->held = 1; }
static void mutex_unlock(struct mutex *m) { assert(m->held); m->held = 0; }
static void gpiod_set_value_cansleep(struct gpio_desc *g, int v)
{
	assert(bt.lock.held && g == &bt_wake);
	g->value = v;
	g->writes++;
}
static int gpiod_get_value_cansleep(struct gpio_desc *g) { return g->value; }
static bool crownlte_loglimit(int *l) { return *l != 0; }
static void dev_info(struct device *d, const char *fmt, ...)
{
	va_list ap;

	(void)d;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
}
''' + code + r'''
static void sleep_cycle(enum bt_pwr pwr, int wake_before, int want_wake_asleep,
			unsigned int want_writes, const char *want)
{
	bt.pwr = pwr;
	bt.wake_dropped = false;
	bt_wake.value = wake_before;
	bt_wake.writes = 0;
	host_wake.value = 1;
	line[0] = 0;
	bt_sleep_ll = 1;
	pm_suspend_target_state = PM_SUSPEND_MEM;
	assert(bcm43xx_bt_suspend_noirq(&dev) == 0 && !bt.lock.held);
	assert(bt_wake.value == want_wake_asleep);
	assert(!strcmp(line, want));
	assert(bcm43xx_bt_resume_noirq(&dev) == 0 && !bt.lock.held);
	assert(bt_wake.value == wake_before && !bt.wake_dropped);
	assert(bt_wake.writes == want_writes);
}

int main(void)
{
	/* deep, powered: low for the sleep, high again on resume */
	sleep_cycle(BT_PWR_ON, 1, 0, 2,
		    "deep suspend: BT_REG_ON state ON, BT_WAKE 1 -> 0 (reads 0), BT_HOST_WAKE=1\n");
	/* not powered by this driver, or not known: BT_WAKE is not touched */
	sleep_cycle(BT_PWR_OFF, 0, 0, 0,
		    "deep suspend: BT_REG_ON state OFF, BT_WAKE unchanged (reads 0), BT_HOST_WAKE=1\n");
	sleep_cycle(BT_PWR_ON_BOOT, 0, 0, 0,
		    "deep suspend: BT_REG_ON state ON (bootloader), BT_WAKE unchanged (reads 0), BT_HOST_WAKE=1\n");
	sleep_cycle(BT_PWR_UNKNOWN, 1, 1, 0,
		    "deep suspend: BT_REG_ON state UNKNOWN, BT_WAKE unchanged (reads 1), BT_HOST_WAKE=1\n");
	/* the log limit spent: same writes, no line */
	pm_suspend_target_state = PM_SUSPEND_MEM;
	bt.pwr = BT_PWR_ON;
	bt_wake.value = 1;
	bt_wake.writes = 0;
	line[0] = 0;
	bt_sleep_ll = 0;
	assert(bcm43xx_bt_suspend_noirq(&dev) == 0 && !bt_wake.value && !line[0]);
	assert(bcm43xx_bt_resume_noirq(&dev) == 0 && bt_wake.value == 1 && bt_wake.writes == 2);
	/* a resume with nothing dropped writes nothing */
	bt_wake.writes = 0;
	assert(bcm43xx_bt_resume_noirq(&dev) == 0 && !bt_wake.writes);
	/*
	 * s2idle (Sol R1-2): powered, BT_WAKE stays high, no line, the lock
	 * not even taken; its resume writes nothing
	 */
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	bt.pwr = BT_PWR_ON;
	bt.wake_dropped = false;
	bt_wake.value = 1;
	bt_wake.writes = 0;
	line[0] = 0;
	bt_sleep_ll = 1;
	bt.lock.held = 1;
	assert(bcm43xx_bt_suspend_noirq(&dev) == 0);
	bt.lock.held = 0;
	assert(bt_wake.value == 1 && !bt_wake.writes && !line[0] && !bt.wake_dropped);
	assert(bcm43xx_bt_resume_noirq(&dev) == 0);
	assert(bt_wake.value == 1 && !bt_wake.writes);
	/*
	 * an aborted deep suspend (a later device's noirq suspend fails and the
	 * core resumes this one): balanced; a following s2idle cycle then finds
	 * nothing dropped
	 */
	pm_suspend_target_state = PM_SUSPEND_MEM;
	bt_sleep_ll = 0;
	assert(bcm43xx_bt_suspend_noirq(&dev) == 0 && !bt_wake.value && bt.wake_dropped);
	assert(bcm43xx_bt_resume_noirq(&dev) == 0 && bt_wake.value == 1 && !bt.wake_dropped);
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	bt_wake.writes = 0;
	assert(bcm43xx_bt_suspend_noirq(&dev) == 0 && bcm43xx_bt_resume_noirq(&dev) == 0);
	assert(bt_wake.value == 1 && !bt_wake.writes);
	/* powered off: deep and s2idle both leave BT_WAKE alone */
	bt.pwr = BT_PWR_OFF;
	bt_wake.value = 0;
	for (int deep = 0; deep < 2; deep++) {
		pm_suspend_target_state = deep ? PM_SUSPEND_MEM : PM_SUSPEND_TO_IDLE;
		assert(bcm43xx_bt_suspend_noirq(&dev) == 0 && bcm43xx_bt_resume_noirq(&dev) == 0);
	}
	assert(!bt_wake.value && !bt_wake.writes);
	printf("crownlte BT_WAKE across a deep sleep: 9 cases passed\n");
	return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    binary = Path(tmp) / "bt-sleep"
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-x", "c", "-",
                    "-o", str(binary)], input=test, text=True, check=True)
    subprocess.run([str(binary)], check=True)
