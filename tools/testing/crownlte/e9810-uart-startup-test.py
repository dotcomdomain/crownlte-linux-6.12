#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exynos9810 UART deep resume: the r19 path through startup, with fake registers.

Extracts the real samsung_tty.c code (the context save/restore, the s3c64xx
IRQ handler, the r20 diagnostic, the s3c64xx startup and the system resume)
and runs it against a register model in which UINTP is a latch: a set bit
holds the IRQ line until it is written 1, whatever UINTM says
(Documentation/crownlte/sleep-1.md 21). Usage, from the kernel tree:
tools/testing/crownlte/e9810-uart-startup-test.py
"""

import os
import subprocess
import sys
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[3]
if len(sys.argv) > 1:
    root = Path(sys.argv[1])
driver = (root / "drivers/tty/serial/samsung_tty.c").read_text()
header = (root / "include/linux/serial_s3c.h").read_text()


def function(signature):
    start = driver.index(signature)
    return driver[start:driver.index("\n}\n", start) + 3]


definitions = "\n".join(line for line in header.splitlines()
                        if line.startswith("#define ") and not line.endswith("\\"))
unserved = next(line for line in driver.splitlines()
                if line.startswith("#define EXYNOS9810_UINT_UNSERVED"))
regs = driver.split("static const u8 exynos9810_uart_context_regs[]", 1)[1].split("};", 1)[0]
handler = function("static irqreturn_t s3c64xx_serial_handle_irq(")
startup = driver[driver.index("static const u8 exynos9810_uart_diag_regs[]"):
                 driver.index("\n}\n", driver.index("static int s3c64xx_serial_startup(")) + 3]
hw_ok = function("static bool exynos9810_uart_context_pending(") + \
    function("static bool s3c24xx_serial_hw_ok(")
pm = "".join(function(f) for f in (
    "static int exynos9810_uart_context_clocks_on(",
    "static bool exynos9810_uart_live(",
    "static int exynos9810_uart_suspend_noirq(",
    "static int exynos9810_uart_restore_context(struct s3c24xx_uart_port *ourport)\n{",
    "static void exynos9810_uart_fail_live(",
    "static int exynos9810_uart_resume("))
resume = function("static int s3c24xx_serial_resume(struct device *dev)")

test = r'''
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BIT(n) (1U << (n))
#define IS_ERR(p) ((intptr_t)(p) < 0)
#define PTR_ERR(p) ((intptr_t)(p))
''' + definitions + "\n" + unserved + r'''

typedef enum { IRQ_NONE, IRQ_HANDLED } irqreturn_t;
#define IRQF_SHARED 0x80
typedef int suspend_state_t;
#define PM_SUSPEND_ON 0
#define PM_SUSPEND_TO_IDLE 1
#define PM_SUSPEND_MEM 3
static suspend_state_t pm_suspend_target_state;
static bool slept;
static bool exynos9810_sleep_deep_slept(void) { return slept; }

#define READ_ONCE(x) (x)
struct device { struct s3c24xx_uart_port *uart; };
struct kfifo { unsigned int in, out; };
#define kfifo_is_empty(f) ((f)->in == (f)->out)
struct tty_struct { unsigned long flags; };
struct tty_port { bool suspended, initialized; struct kfifo xmit_fifo; struct tty_struct *tty; };
struct uart_state { struct tty_port port; };
struct uart_port { bool suspended; struct device *dev; int irq; struct uart_state *state; unsigned char x_char; };
struct info { bool loses_context; };
struct s3c24xx_uart_dma { int unused; };
static const u8 exynos9810_uart_context_regs[]''' + regs + r'''};
struct s3c24xx_uart_port {
	struct uart_port port;
	struct info *info;
	int *clk, *baudclk;
	struct s3c24xx_uart_dma *dma;
	bool pm_clocks_on, tx_parked, irq_parked;
	unsigned int irq_work;
	u32 context[ARRAY_SIZE(exynos9810_uart_context_regs)];
	bool context_saved, tx_enabled, rx_enabled;
};
#define to_ourport(p) ((struct s3c24xx_uart_port *)(p))
#define s3c24xx_dev_to_port(d) ((d)->uart ? &(d)->uart->port : NULL)
static bool tty_port_suspended(const struct tty_port *t) { return t->suspended; }
static bool tty_port_initialized(const struct tty_port *t) { return t->initialized; }
#define TTY_IO_ERROR 1
#define set_bit(nr, addr) (*(addr) |= 1UL << (nr))
static struct tty_struct *tty_port_tty_get(struct tty_port *t) { return t->tty; }
static void tty_hangup(struct tty_struct *t) { (void)t; assert(0); }
static void tty_kref_put(struct tty_struct *t) { (void)t; }
static void disable_irq(unsigned int irq) { (void)irq; assert(0); }
static void enable_irq(unsigned int irq) { (void)irq; assert(0); }
static void s3c24xx_serial_start_tx(struct uart_port *p) { (void)p; assert(0); }
''' + hw_ok + r'''

/* registers: UINTP and UINTSP are write-1-to-clear latches */
static u32 mmio[64];
static unsigned int uintp_writes;
static int pclk, baudclk, *failing_clk;
static int stuck_reg = -1;
static u32 relatch;	/* a level that comes straight back after the ack */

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

static u32 rd_regl(const struct uart_port *port, unsigned int reg)
{
	assert(port && pclk && baudclk && reg < 64);
	return mmio[reg];
}

static void wr_regl(const struct uart_port *port, unsigned int reg, u32 value)
{
	assert(port && pclk && baudclk && reg < 64);
	if ((int)reg == stuck_reg)
		return;
	if (reg == S3C64XX_UINTP) {
		uintp_writes++;
		mmio[reg] &= ~value;
		mmio[reg] |= relatch;
	} else if (reg == S3C64XX_UINTSP) {
		mmio[reg] &= ~value;
	} else {
		mmio[reg] = value;
	}
}

static void s3c24xx_clear_bit(const struct uart_port *port, unsigned int bit, unsigned int reg)
{
	wr_regl(port, reg, rd_regl(port, reg) & ~BIT(bit));
}

static char lines[16][320];
static unsigned int nlines, nerr, nwarn;
static void dev_info(struct device *dev, const char *fmt, ...)
{
	va_list ap;

	(void)dev;
	assert(nlines < 16);
	va_start(ap, fmt);
	vsnprintf(lines[nlines++], sizeof(lines[0]), fmt, ap);
	va_end(ap);
}
#define dev_err(...) (nerr++)
#define dev_warn_once(...) (nwarn++)

static unsigned int rx_calls, tx_calls;
/* each served entry moves a byte (the real paths: e9810-uart-ops-test.py) */
static irqreturn_t s3c24xx_serial_rx_irq(struct s3c24xx_uart_port *p) { p->irq_work++; rx_calls++; return IRQ_HANDLED; }
static irqreturn_t s3c24xx_serial_tx_irq(struct s3c24xx_uart_port *p) { p->irq_work++; tx_calls++; return IRQ_HANDLED; }

static int s3c24xx_serial_request_dma(struct s3c24xx_uart_port *p) { (void)p; assert(0); return 0; }
static void devm_kfree(struct device *d, void *p) { (void)d; (void)p; }
static const char *s3c24xx_serial_portname(struct uart_port *p) { (void)p; return "ttySAC1"; }
static bool uart_console(struct uart_port *p) { (void)p; return false; }
#define uart_port_lock_irqsave(p, f) ((void)(p), *(f) = 0)
#define uart_port_unlock_irqrestore(p, f) ((void)(p), (void)(f))
static void enable_rx_pio(struct s3c24xx_uart_port *p) { (void)p; }

static unsigned int requests;
static bool line_at_request;
static int request_irq(int irq, irqreturn_t (*h)(int, void *), unsigned long f,
		       const char *n, void *id)
{
	(void)irq; (void)h; (void)f; (void)n; (void)id;
	requests++;
	line_at_request = mmio[S3C64XX_UINTP] != 0;
	return 0;
}

static int exynos9810_uart_restore_context(struct s3c24xx_uart_port *ourport);
''' + handler + startup + r'''
/* serial_core's resume of a port shut down at suspend: pm ON, startup */
static int s3c24xx_uart_drv;
static unsigned int failed_startups, pm_on;
static int uart_resume_port(int *drv, struct uart_port *port)
{
	(void)drv;
	port->suspended = false;
	if (port->state->port.suspended) {
		if (!pm_on++) {	/* exynos9810_uart_pm(ON), e9810-uart-ops-test.py */
			if (!clk_prepare_enable(&pclk)) {
				if (clk_prepare_enable(&baudclk))
					clk_disable_unprepare(&pclk);
				else
					to_ourport(port)->pm_clocks_on = true;
			}
		}
		if (s3c64xx_serial_startup(port))
			failed_startups++;	/* uart_shutdown(): no IRQ, no xmit buffer */
		port->state->port.suspended = false;
	}
	return 0;
}
#define s3c24xx_port_to_cfg(p) NULL
static void s3c24xx_serial_resetport(struct uart_port *p, const void *cfg) { (void)p; (void)cfg; assert(0); }
''' + pm + resume + r'''
static struct info info = { .loses_context = true };
static struct uart_state state;
static struct device dev;
static struct s3c24xx_uart_port uart;
static const size_t nregs = ARRAY_SIZE(exynos9810_uart_context_regs);

static void fresh(void)
{
	size_t i;

	memset(mmio, 0, sizeof(mmio));
	memset(&state, 0, sizeof(state));
	uart = (struct s3c24xx_uart_port){ .info = &info, .clk = &pclk, .baudclk = &baudclk };
	uart.port.dev = &dev;
	uart.port.state = &state;
	dev.uart = &uart;
	pclk = baudclk = 0;
	pm_on = failed_startups = requests = nlines = nerr = nwarn = 0;
	rx_calls = tx_calls = uintp_writes = 0;
	relatch = 0;
	stuck_reg = -1;
	failing_clk = NULL;
	line_at_request = false;
	for (i = 0; i < nregs; i++)
		mmio[exynos9810_uart_context_regs[i]] = 0x10 + i;
	mmio[S3C64XX_UINTM] = 0xe;	/* open, RX unmasked */
	uart.rx_enabled = true;
}

/* uart_suspend_port() shut the port down; then suspend_noirq; then deep */
static void suspend_shut_down_and_deep(u32 reset_latch)
{
	size_t i;

	pclk = baudclk = 1;
	uart.rx_enabled = uart.tx_enabled = false;
	mmio[S3C64XX_UINTP] = 0;
	mmio[S3C64XX_UINTM] = 0xf;
	uart.port.suspended = true;
	state.port.suspended = true;
	pclk = baudclk = 0;		/* uart_change_pm(OFF) */
	assert(exynos9810_uart_suspend_noirq(&dev) == 0 && !pclk && !baudclk);
	for (i = 0; i < nregs; i++)	/* the deep reset */
		mmio[exynos9810_uart_context_regs[i]] = 0;
	mmio[S3C64XX_UINTM] = 0;	/* reset value: all four unmasked */
	mmio[S3C64XX_UINTP] = reset_latch;
	mmio[S3C64XX_UINTSP] = reset_latch;
}

static const char *find(const char *prefix)
{
	unsigned int i;
	const char *hit = NULL;

	for (i = 0; i < nlines; i++)
		if (!strncmp(lines[i], prefix, strlen(prefix))) {
			assert(!hit);	/* one line */
			hit = lines[i];
		}
	return hit;
}

int main(void)
{
	unsigned int cases = 0, i;
	const char *l;

	/*
	 * 1. r19: BT open, shut down at suspend, deep resets the UART with an
	 * ERROR latch; a MODEM latch appears after resume_noirq. No line at
	 * request_irq; one r20 line with what startup found.
	 */
	fresh();
	pm_suspend_target_state = PM_SUSPEND_MEM;
	slept = true;
	suspend_shut_down_and_deep(S3C64XX_UINTM_ERR_MSK);
	assert(exynos9810_uart_restore_context(&uart) == 0);	/* resume_noirq */
	assert(!mmio[S3C64XX_UINTP] && !mmio[S3C64XX_UINTSP] && mmio[S3C64XX_UINTM] == 0xf);
	mmio[S3C64XX_UINTP] = mmio[S3C64XX_UINTSP] = BIT(3);
	assert(s3c24xx_serial_resume(&dev) == 0);
	assert(requests == 1 && !line_at_request && !failed_startups);
	for (i = 0; i < nregs; i++)	/* startup resets the FIFOs through UFCON */
		if (exynos9810_uart_context_regs[i] != S3C2410_UFCON)
			assert(mmio[exynos9810_uart_context_regs[i]] == 0x10 + i);
	l = find("UART deep resume startup");
	assert(l && !strcmp(l, "UART deep resume startup (slept 1): UINTP 0x8 UINTSP 0x8 UINTM 0xf UCON 0x15 ULCON 0x10 UFSTAT 0 UMSTAT 0; after the clear, before request_irq: UINTP 0 UINTSP 0\n"));
	assert(mmio[S3C64XX_UINTM] == 0xe);	/* RX unmasked after request_irq */
	cases++;

	/* 2. the handler: unserved latches acked and unclaimed; RX/TX served */
	fresh();
	pclk = baudclk = 1;
	uart.pm_clocks_on = true;
	mmio[S3C64XX_UINTP] = S3C64XX_UINTM_ERR_MSK;
	assert(s3c64xx_serial_handle_irq(80, &uart) == IRQ_NONE && !mmio[S3C64XX_UINTP]);
	mmio[S3C64XX_UINTP] = BIT(3);
	assert(s3c64xx_serial_handle_irq(80, &uart) == IRQ_NONE && !mmio[S3C64XX_UINTP]);
	uintp_writes = 0;
	assert(s3c64xx_serial_handle_irq(80, &uart) == IRQ_NONE && !uintp_writes);
	mmio[S3C64XX_UINTP] = S3C64XX_UINTM_RXD_MSK | S3C64XX_UINTM_ERR_MSK;
	assert(s3c64xx_serial_handle_irq(80, &uart) == IRQ_HANDLED && rx_calls == 1);
	assert(mmio[S3C64XX_UINTP] == S3C64XX_UINTM_ERR_MSK);
	assert(s3c64xx_serial_handle_irq(80, &uart) == IRQ_NONE && !mmio[S3C64XX_UINTP]);
	mmio[S3C64XX_UINTP] = S3C64XX_UINTM_TXD_MSK;
	assert(s3c64xx_serial_handle_irq(80, &uart) == IRQ_HANDLED && tx_calls == 1);
	assert(!mmio[S3C64XX_UINTP] && nwarn == 4);
	cases++;

	/* 3. a level that comes straight back: unclaimed every time (genirq) */
	relatch = S3C64XX_UINTM_ERR_MSK;
	mmio[S3C64XX_UINTP] = relatch;
	for (i = 0; i < 100000; i++)
		assert(s3c64xx_serial_handle_irq(80, &uart) == IRQ_NONE);
	relatch = BIT(3);
	mmio[S3C64XX_UINTP] = relatch;
	assert(s3c64xx_serial_handle_irq(80, &uart) == IRQ_NONE && mmio[S3C64XX_UINTP]);
	cases++;

	/*
	 * 4. the restore fails in resume_noirq, resume and startup: the port
	 * is resumed and fails its startup (shut down, no IRQ); a later open
	 * retries and works
	 */
	fresh();
	pm_suspend_target_state = PM_SUSPEND_MEM;
	suspend_shut_down_and_deep(0);
	stuck_reg = S3C2410_UBRDIV;
	assert(exynos9810_uart_restore_context(&uart) == -EIO);
	assert(s3c24xx_serial_resume(&dev) == -EIO);
	assert(failed_startups == 1 && !requests && nerr == 3);
	assert(mmio[S3C64XX_UINTM] == 0xf && uart.context_saved);
	assert(!find("UART deep resume startup"));
	assert(!state.port.suspended && pclk == 1 && baudclk == 1);	/* pm ON stays */
	stuck_reg = -1;
	/* the next open (in a deep cycle's window too: no r20 line) */
	assert(s3c64xx_serial_startup(&uart.port) == 0);
	assert(requests == 1 && !line_at_request && !uart.context_saved);
	assert(mmio[S3C2410_UBRDIV] == 0x11 && !find("UART deep resume startup"));
	cases++;

	/* 5. a clock that does not come up: same route, the port fails */
	fresh();
	pm_suspend_target_state = PM_SUSPEND_MEM;
	suspend_shut_down_and_deep(0);
	failing_clk = &baudclk;
	assert(exynos9810_uart_restore_context(&uart) == -EIO);
	assert(s3c24xx_serial_resume(&dev) == -EIO && failed_startups == 1 && !requests);
	failing_clk = NULL;
	cases++;

	/*
	 * 6. a live (wake) tty after a context loss: RX kept for the
	 * handler, the unserved ERROR/MODEM latches dropped
	 */
	fresh();
	pclk = baudclk = 1;
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	pclk = baudclk = 0;
	for (i = 0; i < nregs; i++)
		mmio[exynos9810_uart_context_regs[i]] = 0;
	mmio[S3C64XX_UINTM] = 0;
	mmio[S3C64XX_UINTP] = mmio[S3C64XX_UINTSP] = 0xb;
	assert(exynos9810_uart_restore_context(&uart) == 0);
	assert(mmio[S3C64XX_UINTP] == S3C64XX_UINTM_RXD_MSK);
	assert(mmio[S3C64XX_UINTSP] == S3C64XX_UINTM_RXD_MSK);
	assert(mmio[S3C64XX_UINTM] == 0xe);
	cases++;

	/* 7. the r20 line: deep cycles only, slept as the sleep driver says */
	fresh();
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;		/* s2idle */
	suspend_shut_down_and_deep(0);
	assert(exynos9810_uart_restore_context(&uart) == 0);
	assert(s3c24xx_serial_resume(&dev) == 0 && requests == 1);
	assert(!find("UART deep resume startup"));
	fresh();
	pm_suspend_target_state = PM_SUSPEND_MEM;
	slept = false;						/* early return */
	suspend_shut_down_and_deep(0);
	assert(exynos9810_uart_restore_context(&uart) == 0);
	assert(s3c24xx_serial_resume(&dev) == 0);
	l = find("UART deep resume startup");
	assert(l && !strncmp(l, "UART deep resume startup (slept 0): UINTP 0 ", 44));
	fresh();							/* a port nobody opened */
	pm_suspend_target_state = PM_SUSPEND_MEM;
	uart.port.suspended = true;
	uart.rx_enabled = false;
	mmio[S3C64XX_UINTM] = 0xf;
	pclk = baudclk = 0;
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	assert(exynos9810_uart_restore_context(&uart) == 0);
	assert(s3c24xx_serial_resume(&dev) == 0 && !requests && !nlines);
	cases++;

	printf("Exynos9810 UART deep resume startup: %u cases passed\n", cases);
	return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    binary = Path(tmp) / "uart-startup"
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra",
                    "-Werror", "-Wno-unused-function", "-Wno-unused-parameter",
                    "-x", "c", "-",
                    "-o", str(binary)], input=test, text=True, check=True)
    subprocess.run([binary], check=True)
