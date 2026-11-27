#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise Exynos9810's UART context restore with fake clocks and registers."""

import os
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[3]
driver = (root / "drivers/tty/serial/samsung_tty.c").read_text()
header = (root / "include/linux/serial_s3c.h").read_text()
registers = {"S3C2410_ULCON", "S3C2410_UBRDIV", "S3C2443_DIVSLOT",
             "S3C2410_UFCON", "S3C2410_UMCON", "S3C2410_UCON",
             "S3C2410_UCON_RXIRQMODE", "S3C2410_UCON_TXIRQMODE",
             "S3C2410_UFSTAT", "S3C2410_UMSTAT", "S3C2410_UTRSTAT"}
definitions = "\n".join(line for line in header.splitlines()
                        if line.startswith("#define ") and
                        (line.split()[1] in registers or line.split()[1].startswith("S3C64XX_UINT")))
unserved = next(line for line in driver.splitlines()
                if line.startswith("#define EXYNOS9810_UINT_UNSERVED"))
regs = driver.split("static const u8 exynos9810_uart_context_regs[]", 1)[1].split("};", 1)[0]
stop_regs = driver.split("static const u8 exynos9810_uart_stop_regs[]", 1)[1].split("};", 1)[0]


def function(signature):
    start = driver.index(signature)
    return driver[start:driver.index("\n}\n", start) + 3]


pm = "".join(function(f) for f in ("static int exynos9810_uart_context_clocks_on(",
                                   "static int exynos9810_uart_suspend_noirq(",
                                   "static int exynos9810_uart_restore_context(struct s3c24xx_uart_port *ourport)\n{"))

with tempfile.TemporaryDirectory() as tmp:
    binary = Path(tmp) / "uart-resume"
    test = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
''' + definitions + "\n" + unserved + r'''

typedef uint8_t u8;
typedef uint32_t u32;
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BIT(n) (1U << (n))
#define IS_ERR(p) ((intptr_t)(p) < 0)
#define PTR_ERR(p) ((intptr_t)(p))
static char info_line[512];
static int dev_info_sink(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(info_line, sizeof(info_line), fmt, ap);
	va_end(ap);
	return 0;
}
#define dev_info(d, ...) ((void)dev_info_sink(__VA_ARGS__))
#define dev_err(...) (readback_errors++)
#define uart_port_lock_irqsave(p, f) ((void)(p), *(f) = 0)
#define uart_port_unlock_irqrestore(p, f) ((void)(p), (void)(f))
enum { PM_SUSPEND_ON, PM_SUSPEND_TO_IDLE, PM_SUSPEND_MEM };
static int pm_suspend_target_state = PM_SUSPEND_TO_IDLE;

static const u8 exynos9810_uart_context_regs[]''' + regs + r'''};
static const u8 exynos9810_uart_stop_regs[]''' + stop_regs + r'''};

struct uart_port { bool suspended; };
struct info { bool loses_context; };
struct s3c24xx_uart_port {
	struct uart_port port;
	struct info *info;
	int *clk, *baudclk;
	u32 context[ARRAY_SIZE(exynos9810_uart_context_regs)];
	bool context_saved, tx_enabled, rx_enabled, failed;
};
struct device { struct s3c24xx_uart_port *uart; };
#define to_ourport(p) ((struct s3c24xx_uart_port *)(p))
#define s3c24xx_dev_to_port(dev) (&(dev)->uart->port)

static u32 mmio[64], writes[32];
static unsigned int nwrites, readback_errors;
static int pclk, baudclk, *failing_clk;
static int stuck_reg = -1;

/* wake31-a fix3 (sleep-1.md 23.8): a console port; the USI wrapper report */
static bool console_port;
static bool uart_console(struct uart_port *p) { (void)p; return console_port; }
static int usi_report = -1;	/* the last report, -1 none */
static unsigned int usi_reports;
static void exynos9810_usi_uart_may_stop(struct device *d, bool may_stop)
{
	(void)d;
	usi_report = may_stop;
	usi_reports++;
}

static int clk_prepare_enable(int *clk)
{
	if (clk == failing_clk)
		return -EIO;
	++*clk;
	return 0;
}

static void clk_disable_unprepare(int *clk)
{
	assert(*clk > 0);
	--*clk;
}

static unsigned int umstat_reads;

static u32 rd_regl(const struct uart_port *port, unsigned int reg)
{
	assert(port && pclk && baudclk);
	umstat_reads += reg == S3C2410_UMSTAT;
	return mmio[reg];
}

static void wr_regl(const struct uart_port *port, unsigned int reg, u32 value)
{
	assert(port && pclk && baudclk && nwrites < ARRAY_SIZE(writes));
	writes[nwrites++] = reg;
	if ((int)reg == stuck_reg)
		return;
	if (reg == S3C64XX_UINTP || reg == S3C64XX_UINTSP)
		mmio[reg] &= ~value;
	else
		mmio[reg] = value;
}
''' + pm + r'''
int main(void)
{
	struct info info = { .loses_context = true };
	struct s3c24xx_uart_port uart = { .info = &info, .clk = &pclk, .baudclk = &baudclk };
	struct device dev = { .uart = &uart };
	const size_t nregs = ARRAY_SIZE(exynos9810_uart_context_regs);
	const unsigned int pending = S3C64XX_UINTM_RXD_MSK;
	size_t i;

	/* No suspend-noirq context to restore on an earlier unwind. */
	assert(exynos9810_uart_restore_context(&uart) == 0 && nwrites == 0);

	/* A suspended tty: restore the line before exposing any local IRQ. */
	uart.port.suspended = true;
	for (i = 0; i < nregs; i++)
		mmio[exynos9810_uart_context_regs[i]] = i + 1;
	assert(exynos9810_uart_suspend_noirq(&dev) == 0 && !pclk && !baudclk);
	for (i = 0; i < nregs; i++)
		mmio[exynos9810_uart_context_regs[i]] = 0;
	mmio[S3C64XX_UINTP] = mmio[S3C64XX_UINTSP] = 0xf;
	assert(exynos9810_uart_restore_context(&uart) == 0);
	assert(!uart.context_saved && !pclk && !baudclk && nwrites == nregs + 4);
	assert(writes[0] == S3C64XX_UINTM && writes[nwrites - 1] == S3C64XX_UINTM);
	for (i = 0; i < nregs; i++) {
		assert(writes[i + 1] == exynos9810_uart_context_regs[i]);
		assert(mmio[exynos9810_uart_context_regs[i]] == i + 1);
	}
	assert(!mmio[S3C64XX_UINTP] && !mmio[S3C64XX_UINTSP]);
	assert(mmio[S3C64XX_UINTM] == 0xf);

	/* A retained wake tty: leave its pending RX data alone. */
	nwrites = 0;
	uart.port.suspended = false;
	uart.rx_enabled = true;
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	mmio[S3C64XX_UINTP] = mmio[S3C64XX_UINTSP] = pending;
	assert(exynos9810_uart_restore_context(&uart) == 0 && nwrites == 1);
	assert(mmio[S3C64XX_UINTP] == pending && mmio[S3C64XX_UINTSP] == pending);
	assert(mmio[S3C64XX_UINTM] == (0xf & ~pending));

	/* Failed baud clock enable pairs the bus clock and allows a retry. */
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	failing_clk = &baudclk;
	nwrites = 0;
	assert(exynos9810_uart_restore_context(&uart) == -EIO);
	assert(!nwrites && uart.context_saved && !pclk && !baudclk);
	assert(readback_errors == 1);	/* uart-a: the clock failure is reported */
	assert(uart.failed);		/* fix3: the port is failed */
	failing_clk = NULL;

	/* A failed register restore keeps IRQs masked and reports an error. */
	stuck_reg = S3C2410_UBRDIV;
	mmio[stuck_reg] = 0;
	assert(exynos9810_uart_restore_context(&uart) == -EIO);
	assert(mmio[S3C64XX_UINTM] == 0xf && readback_errors == 2);
	assert(uart.context_saved && uart.failed && !pclk && !baudclk);
	stuck_reg = -1;
	assert(exynos9810_uart_restore_context(&uart) == 0);
	assert(!uart.context_saved && !uart.failed && mmio[S3C64XX_UINTM] == (0xf & ~pending));
	assert(mmio[S3C64XX_UINTP] == pending && mmio[S3C64XX_UINTSP] == pending);

	/*
	 * fix3: a failed port saves nothing at the next suspend (no clocks, no
	 * reads), so a restore cannot bring back registers nobody trusts.
	 */
	stuck_reg = S3C2410_UBRDIV;
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	mmio[stuck_reg] = 0x77;
	assert(exynos9810_uart_restore_context(&uart) == -EIO && uart.failed);
	stuck_reg = -1;
	uart.context_saved = true;	/* an older context still there */
	nwrites = 0;
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	assert(!uart.context_saved && uart.failed && !pclk && !baudclk && !nwrites);
	assert(exynos9810_uart_restore_context(&uart) == 0 && !nwrites && uart.failed);

	/* wake31-a fix2: a failed port writes nothing in a deep cycle either */
	pm_suspend_target_state = PM_SUSPEND_MEM;
	usi_reports = 0;
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	assert(!uart.context_saved && !nwrites && !pclk && !baudclk);
	assert(usi_reports == 1 && usi_report == 1);	/* fix3: the wrapper stops (fix2) */

	/*
	 * wake31-a fix2 (sleep-1.md 23.7): a deep (mem) suspend_noirq saves
	 * the context, masks every source, then clears the UCON RX/TX IRQ
	 * modes (K49 samsung.c:2364). An aborted suspend's restore writes the
	 * saved UCON back, then UINTM (RX unmasked again).
	 */
	uart.failed = false;
	uart.port.suspended = false;
	uart.rx_enabled = true;
	uart.tx_enabled = false;
	for (i = 0; i < nregs; i++)
		mmio[exynos9810_uart_context_regs[i]] = i + 1;
	mmio[S3C2410_UCON] = 0xf3c5;
	mmio[S3C64XX_UINTM] = 0xf & ~pending;
	mmio[S3C64XX_UINTP] = mmio[S3C64XX_UINTSP] = 0;
	/* wakewin-a (sleep-1.md 25): the stop's state on the same line */
	mmio[S3C2410_UFSTAT] = 0x31;
	mmio[S3C2410_UMSTAT] = 0x1;
	mmio[S3C2410_UTRSTAT] = 0x6;
	nwrites = 0;
	usi_reports = 0;
	info_line[0] = 0;
	umstat_reads = 0;
	assert(exynos9810_uart_suspend_noirq(&dev) == 0 && !pclk && !baudclk);
	assert(nwrites == 2 && writes[0] == S3C64XX_UINTM && writes[1] == S3C2410_UCON);
	assert(!umstat_reads);	/* fix2 (Sol R1-4): the CTS delta latch kept */
	{
		char want[256];

		snprintf(want, sizeof(want),
			 "UART deep suspend: UCON 0xf3c5 -> 0xf3c0 (RX/TX IRQ modes off), UINTM 0xf; UINTP 0 UINTSP 0 UFSTAT 0x31 UTRSTAT 0x6 UMCON %#x\n",
			 mmio[S3C2410_UMCON]);
		assert(mmio[S3C2410_UMCON] && !strcmp(info_line, want));
	}
	assert(usi_reports == 1 && usi_report == 1);	/* fix3: the wrapper may stop */
	assert(mmio[S3C64XX_UINTM] == 0xf && mmio[S3C2410_UCON] == 0xf3c0);
	assert(uart.context_saved && uart.context[nregs - 1] == 0xf3c5);
	nwrites = 0;
	assert(exynos9810_uart_restore_context(&uart) == 0);
	assert(writes[0] == S3C64XX_UINTM && writes[1] == S3C2410_UCON &&
	       writes[nwrites - 1] == S3C64XX_UINTM);
	assert(mmio[S3C2410_UCON] == 0xf3c5 && mmio[S3C64XX_UINTM] == (0xf & ~pending));
	assert(!uart.context_saved && !uart.failed && !pclk && !baudclk);
	for (i = 0; i < nregs; i++)
		if (exynos9810_uart_context_regs[i] != S3C2410_UCON)
			assert(mmio[exynos9810_uart_context_regs[i]] == i + 1);

	/* s2idle: suspend_noirq only reads, the restore only sets UINTM */
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	nwrites = 0;
	usi_reports = 0;
	assert(exynos9810_uart_suspend_noirq(&dev) == 0 && !nwrites);
	assert(usi_reports == 1 && usi_report == 0);
	assert(mmio[S3C2410_UCON] == 0xf3c5 && mmio[S3C64XX_UINTM] == (0xf & ~pending));
	assert(exynos9810_uart_restore_context(&uart) == 0 && nwrites == 1);
	assert(writes[0] == S3C64XX_UINTM && mmio[S3C2410_UCON] == 0xf3c5);

	/*
	 * wake31-a fix3 (sleep-1.md 23.8, Sol R2-1/2): a console port in a
	 * deep suspend_noirq saves its context and writes nothing (UCON keeps
	 * its RX/TX modes, UINTM as it was), and tells its USI wrapper not to
	 * stop the clock request. The restore only sets UINTM.
	 */
	pm_suspend_target_state = PM_SUSPEND_MEM;
	console_port = true;
	nwrites = 0;
	usi_reports = 0;
	assert(exynos9810_uart_suspend_noirq(&dev) == 0 && !nwrites && !pclk && !baudclk);
	assert(uart.context_saved && usi_reports == 1 && usi_report == 0);
	assert(mmio[S3C2410_UCON] == 0xf3c5 && mmio[S3C64XX_UINTM] == (0xf & ~pending));
	assert(exynos9810_uart_restore_context(&uart) == 0 && nwrites == 1);
	assert(writes[0] == S3C64XX_UINTM && mmio[S3C2410_UCON] == 0xf3c5);
	console_port = false;

	puts("Exynos9810 UART restore: 9 cases passed");
	return 0;
}
'''
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra",
                    "-Werror", "-x", "c", "-",
                    "-o", str(binary)], input=test, text=True, check=True)
    subprocess.run([binary], check=True)
