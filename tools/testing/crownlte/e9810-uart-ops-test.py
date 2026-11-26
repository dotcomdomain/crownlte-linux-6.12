#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exynos9810 UART: IRQ work accounting, register guards, live-tty resume, deep TX drain.

Extracts the real samsung_tty.c functions (uart_ops callbacks, the s3c64xx
IRQ handler with the real RX drain and TX paths, startup, the pm callback,
the system sleep callbacks) and runs them against a model of the UART (RX and
TX FIFOs, latching UINTP gated by UINTM, write-1-to-clear), its two clocks,
port->lock, the port's IRQ (depth, request/free) and genirq's unhandled-IRQ
detector (kernel/irq/spurious.c note_interrupt(), with no 100 ms reset: the
worst case). Serial core's suspend/resume/pm sequencing is modelled as in
drivers/tty/serial/serial_core.c (Documentation/crownlte/sleep-1.md 21.6).
Usage, from the kernel tree: tools/testing/crownlte/e9810-uart-ops-test.py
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
    """The definition (not a forward declaration) that starts with signature."""
    start = 0
    while True:
        start = driver.index(signature, start)
        brace = driver.find("{", start)
        semi = driver.find(";", start)
        if semi == -1 or brace < semi:
            return driver[start:driver.index("\n}\n", start) + 3]
        start += len(signature)


def defines(text):
    out, cur = [], ""
    for line in text.splitlines():
        if cur:
            cur += "\n" + line
        elif line.startswith(("#define ", "#define\t")):
            cur = line
        else:
            continue
        if not line.endswith("\\"):
            out.append(cur)
            cur = ""
    return "\n".join(out)


regs = driver.split("static const u8 exynos9810_uart_context_regs[]", 1)[1].split("};", 1)[0]
unserved = next(line for line in driver.splitlines()
                if line.startswith("#define EXYNOS9810_UINT_UNSERVED"))
startup = driver[driver.index("static const u8 exynos9810_uart_diag_regs[]"):
                 driver.index("\n}\n", driver.index("static int s3c64xx_serial_startup(")) + 3]

names = [
    "static bool exynos9810_uart_context_pending(",
    "static bool s3c24xx_serial_hw_ok(",
    "static inline void s3c24xx_set_bit(",
    "static inline void s3c24xx_clear_bit(",
    "static bool s3c24xx_serial_txempty_nofifo(",
    "static void s3c24xx_serial_rx_enable(",
    "static void s3c24xx_serial_rx_disable(",
    "static void s3c24xx_serial_stop_tx(",
    "static void enable_tx_pio(",
    "static void s3c24xx_serial_start_tx_pio(",
    "static void s3c24xx_serial_start_tx(",
    "static void s3c24xx_serial_stop_rx(",
    "static unsigned int\ns3c24xx_serial_rx_fifocnt(",
    "static void enable_rx_pio(",
    "static void s3c24xx_serial_rx_drain_fifo(",
    "static irqreturn_t s3c24xx_serial_rx_chars_pio(",
    "static irqreturn_t s3c24xx_serial_rx_irq(",
    "static void s3c24xx_serial_tx_chars(",
    "static irqreturn_t s3c24xx_serial_tx_irq(",
    "static irqreturn_t s3c64xx_serial_handle_irq(",
    "static unsigned int __s3c24xx_serial_tx_empty(",
    "static unsigned int s3c24xx_serial_tx_empty(",
    "static unsigned int s3c24xx_serial_get_mctrl(",
    "static void s3c24xx_serial_set_mctrl(",
    "static void s3c24xx_serial_break_ctl(",
    "static void s3c64xx_serial_shutdown(",
]
code = "\n".join(function(n) for n in names) + startup + "\n".join(function(n) for n in [
    "static int exynos9810_uart_context_clocks_on(",
    "static void exynos9810_uart_pm(",
    "static void s3c24xx_serial_pm(",
    "static void s3c24xx_serial_set_termios(",
    "static bool exynos9810_uart_live(",
    "static void exynos9810_uart_park_tx(",
    "static int s3c24xx_serial_suspend(",
    "static int exynos9810_uart_suspend_noirq(",
    "static int exynos9810_uart_restore_context(",
    "static void exynos9810_uart_fail_live(",
    "static int exynos9810_uart_resume(",
    "static int s3c24xx_serial_resume(",
    "static int s3c24xx_serial_resume_noirq(",
])

test = r'''
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BIT(n) (1U << (n))
#define READ_ONCE(x) (x)
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR(p) ((int)(intptr_t)(p))
#define likely(x) (x)
#define unlikely(x) (x)
''' + defines(header) + "\n" + unserved + r'''

typedef enum { IRQ_NONE, IRQ_HANDLED } irqreturn_t;
#define IRQF_SHARED 0x80
#define TYPE_S3C6400 0
#define TYPE_APPLE_S5L 1
#define S3C24XX_TX_PIO 1
#define S3C24XX_TX_DMA 2
#define S3C24XX_RX_PIO 1
#define S3C24XX_RX_DMA 2
#define RXSTAT_DUMMY_READ (0x10000000)
''' + next(line for line in driver.splitlines()
           if line.startswith("#define S3C2410_UERSTAT_PARITY")) + r'''
#define UPF_CONS_FLOW (1U << 23)
#define UPF_SPD_MASK 0x1030
#define UPF_SPD_CUST 0x0030
#define UPSTAT_AUTOCTS 4
#define TIOCM_LE 0x001
#define TIOCM_DTR 0x002
#define TIOCM_RTS 0x004
#define TIOCM_CTS 0x020
#define TIOCM_CAR 0x040
#define TIOCM_DSR 0x100
#define TIOCM_LOOP 0x8000
#define TIOCSER_TEMT 1
#define TTY_NORMAL 0
#define TTY_BREAK 1
#define TTY_FRAME 2
#define TTY_PARITY 3
#define TTY_IO_ERROR 1
#define UART_XMIT_SIZE 4096
#define WAKEUP_CHARS 256
#define UART_PM_STATE_ON 0
#define UART_PM_STATE_OFF 3
#define CSIZE 0060
#define CS5 0000
#define CS6 0020
#define CS7 0040
#define CS8 0060
#define CSTOPB 0100
#define CREAD 0200
#define PARENB 0400
#define PARODD 01000
#define HUPCL 02000
#define CLOCAL 04000
#define CRTSCTS 020000000000
#define CMSPAR 010000000000
#define IGNBRK 1
#define IGNPAR 4
#define INPCK 020
typedef int suspend_state_t;
#define PM_SUSPEND_TO_IDLE 1
#define PM_SUSPEND_MEM 3
static suspend_state_t pm_suspend_target_state;
static int exynos9810_sleep_deep_slept(void) { return 1; }

/* clocks */
struct clk { int on; bool fail; };
static struct clk pclk, baudclk;
static int clk_prepare_enable(struct clk *c)
{
	if (c->fail)
		return -EIO;
	c->on++;
	return 0;
}
static void clk_disable_unprepare(struct clk *c) { assert(c->on > 0); c->on--; }
static unsigned long clk_get_rate(struct clk *c) { (void)c; return 26000000; }

/* tty, serial core structures */
struct kfifo4k { unsigned char buf[4096]; unsigned int in, out; };
#define kfifo_is_empty(f) ((f)->in == (f)->out)
#define kfifo_len(f) ((f)->in - (f)->out)
static unsigned int kfifo_out_linear(struct kfifo4k *f, unsigned int *tail, unsigned int n)
{
	unsigned int len = f->in - f->out, t = f->out % 4096;

	*tail = t;
	if (len > 4096 - t)
		len = 4096 - t;
	return len < n ? len : n;
}
struct tty_struct { unsigned long flags; unsigned int hangups; };
struct tty_port { struct kfifo4k xmit_fifo; bool suspended, initialized; struct tty_struct *tty; };
struct uart_state { struct tty_port port; int pm_state; };
struct uart_icount { unsigned int rx, tx, brk, frame, overrun; };
struct device { struct s3c24xx_uart_port *uart; bool may_wakeup; };
struct uart_port {
	struct device *dev;
	struct uart_state *state;
	unsigned int irq, fifosize, read_status_mask, ignore_status_mask;
	unsigned int flags, status, custom_divisor, mctrl, frame_time;
	unsigned char x_char;
	bool suspended;
	struct uart_icount icount;
};
struct ktermios { unsigned int c_cflag, c_iflag; };
struct s3c2410_uartcfg { unsigned int ucon, ufcon, ulcon, uart_flags, clk_sel, has_fracval; };
struct s3c24xx_uart_info {
	int type;
	u32 rx_fifomask, rx_fifoshift, rx_fifofull, tx_fifomask, tx_fifoshift, tx_fifofull;
	bool has_divslot, loses_context;
};
struct dma_device { void *dev; };
struct dma_chan { struct dma_device *device; };
struct s3c24xx_uart_dma {
	struct dma_chan *rx_chan, *tx_chan;
	int rx_cookie, tx_cookie, tx_bytes_requested, rx_bytes_requested;
	unsigned long tx_transfer_addr;
	size_t tx_size;
	void *tx_desc;
};
struct dma_tx_state { unsigned int residue; };
enum dma_status { DMA_COMPLETE, DMA_IN_PROGRESS, DMA_PAUSED };
#define DMA_TO_DEVICE 1
static const u8 exynos9810_uart_context_regs[]''' + regs + r'''};
struct s3c24xx_uart_port {
	unsigned char rx_enabled, tx_enabled;
	unsigned int pm_level, min_dma_size, rx_irq, tx_irq, tx_in_progress, tx_mode, rx_mode;
	unsigned long baudclk_rate;
	const struct s3c24xx_uart_info *info;
	struct clk *clk, *baudclk;
	struct uart_port port;
	const struct s3c2410_uartcfg *cfg;
	struct s3c24xx_uart_dma *dma;
	bool pm_clocks_on, tx_parked, irq_parked;
	unsigned int irq_work;
	u32 context[ARRAY_SIZE(exynos9810_uart_context_regs)];
	bool context_saved;
};
#define to_ourport(p) ((struct s3c24xx_uart_port *)((char *)(p) - __builtin_offsetof(struct s3c24xx_uart_port, port)))
#define s3c24xx_dev_to_port(d) ((d)->uart ? &(d)->uart->port : NULL)
#define s3c24xx_port_to_info(p) (to_ourport(p)->info)
#define s3c24xx_port_to_cfg(p) (to_ourport(p)->cfg)
static bool tty_port_initialized(const struct tty_port *t) { return t->initialized; }
static bool tty_port_suspended(const struct tty_port *t) { return t->suspended; }
static unsigned int tty_gets;
static struct tty_struct *tty_port_tty_get(struct tty_port *t) { if (t->tty) tty_gets++; return t->tty; }
static void tty_kref_put(struct tty_struct *t) { (void)t; assert(tty_gets-- > 0); }
static void tty_hangup(struct tty_struct *t) { t->hangups++; }
#define set_bit(nr, addr) (*(addr) |= 1UL << (nr))

/* port->lock */
static int lock_depth;
static unsigned int unlocked_writes;
#define uart_port_lock_irqsave(p, f) ((void)(p), *(f) = 0, assert(lock_depth++ == 0))
#define uart_port_unlock_irqrestore(p, f) ((void)(p), (void)(f), assert(--lock_depth == 0))
#define uart_port_lock(p) ((void)(p), assert(lock_depth++ == 0))
#define uart_port_unlock(p) ((void)(p), assert(--lock_depth == 0))
#define local_irq_save(f) ((f) = 0)
#define local_irq_restore(f) ((void)(f))

/* the port's IRQ */
static bool irq_requested, irq_wake;
static int irq_depth;		/* disable_irq() nesting while requested */
static void disable_irq(unsigned int irq) { (void)irq; irq_depth++; }
static void disable_irq_nosync(unsigned int irq) { (void)irq; assert(0); }
static void enable_irq(unsigned int irq) { (void)irq; assert(irq_depth > 0); irq_depth--; }
static unsigned int requests;
static int request_fail;
static int request_irq(unsigned int irq, irqreturn_t (*h)(int, void *), unsigned long f,
		       const char *n, void *id)
{
	(void)irq; (void)h; (void)f; (void)n; (void)id;
	assert(!irq_requested);
	if (request_fail)
		return request_fail;
	requests++;
	irq_requested = true;
	irq_depth = 0;		/* irq_startup() */
	return 0;
}
static void free_irq(unsigned int irq, void *id) { (void)irq; (void)id; assert(irq_requested); irq_requested = false; }

/* the UART: FIFOs, latching UINTP gated by UINTM, W1C */
static u32 mmio[64];
static unsigned int mmio_ops, rx_n, rx_head, tx_n, tx_sent;
static unsigned char rx_fifo[256];
static u32 uintp_stuck;		/* bits a write of 1 does not clear */
static int stuck_reg = -1, lost_reg = -1;
static bool cts_hold;		/* the peer holds CTS off: TX FIFO does not drain */

static void hw_check(void) { assert(pclk.on && baudclk.on); mmio_ops++; }
static u32 rd_regl(const struct uart_port *port, unsigned int reg)
{
	(void)port;
	hw_check();
	assert(reg < 64);
	if (reg == S3C2410_UFSTAT)
		return (rx_n >= 256 ? S5PV210_UFSTAT_RXFULL : rx_n) |
		       (tx_n >= 256 ? S5PV210_UFSTAT_TXFULL : tx_n << S5PV210_UFSTAT_TXSHIFT);
	if (reg == S3C2410_UTRSTAT)
		return tx_n ? 0 : S3C2410_UTRSTAT_TXE;
	return mmio[reg];
}
static u32 rd_reg(const struct uart_port *port, unsigned int reg)
{
	if (reg == S3C2410_URXH) {
		hw_check();
		assert(rx_n);
		rx_n--;
		return rx_fifo[rx_head++ % 256];
	}
	return rd_regl(port, reg);
}
static void wr_regl(const struct uart_port *port, unsigned int reg, u32 value)
{
	(void)port;
	hw_check();
	assert(reg < 64);
	if (!lock_depth)
		unlocked_writes++;
	if ((int)reg == stuck_reg)
		return;
	if ((int)reg == lost_reg) {	/* one write lost */
		lost_reg = -1;
		return;
	}
	if (reg == S3C64XX_UINTP)
		mmio[reg] &= ~(value & ~uintp_stuck);
	else if (reg == S3C64XX_UINTSP)
		mmio[reg] &= ~value;
	else
		mmio[reg] = value;
}
static void wr_reg(const struct uart_port *port, unsigned int reg, u32 value)
{
	if (reg == S3C2410_UTXH) {
		(void)value;
		hw_check();
		assert(tx_n < 256);
		tx_n++;
		return;
	}
	wr_regl(port, reg, value);
}
/* a source fires: its UINTSP bit always, its UINTP bit only if unmasked */
static void hw_event(u32 bits)
{
	mmio[S3C64XX_UINTSP] |= bits;
	mmio[S3C64XX_UINTP] |= bits & ~mmio[S3C64XX_UINTM];
}
static void hw_rx(unsigned int n)
{
	while (n--) {
		assert(rx_n < 256);
		rx_fifo[(rx_head + rx_n++) % 256] = 'a';
	}
}
/* time passes: the shifter sends up to 64 bytes */
static unsigned long jiffies;
static void hw_tick(void)
{
	unsigned int n = tx_n < 64 ? tx_n : 64;

	if (!cts_hold && pclk.on && baudclk.on) {
		tx_n -= n;
		tx_sent += n;
	}
	jiffies++;
}
static void udelay(unsigned int us) { (void)us; hw_tick(); }
static void usleep_range(unsigned int a, unsigned int b) { (void)a; (void)b; hw_tick(); }
#define time_after(a, b) ((long)((b) - (a)) < 0)
static unsigned long uart_fifo_timeout(struct uart_port *p) { (void)p; return 25; }

/* messages */
static char lines[32][320];
static unsigned int nlines, nerr, nwarn;
static void dev_msg(unsigned int *count, const char *fmt, ...)
{
	va_list ap;

	if (count)
		(*count)++;
	if (nlines < 32) {
		va_start(ap, fmt);
		vsnprintf(lines[nlines++], sizeof(lines[0]), fmt, ap);
		va_end(ap);
	}
}
#define dev_info(d, ...) ((void)(d), dev_msg(NULL, __VA_ARGS__))
#define dev_err(d, ...) ((void)(d), dev_msg(&nerr, __VA_ARGS__))
#define dev_warn(d, ...) ((void)(d), dev_msg(&nwarn, __VA_ARGS__))
#define dev_warn_once(d, ...) ((void)(d), dev_msg(&nwarn, __VA_ARGS__))
#define dev_dbg(...) ((void)0)
static const char *find(const char *needle)
{
	unsigned int i;

	for (i = 0; i < nlines; i++)
		if (strstr(lines[i], needle))
			return lines[i];
	return NULL;
}

/* RX/TX helpers of serial core */
static unsigned int rx_delivered, tx_stopped_flag;
static int uart_handle_break(struct uart_port *p) { (void)p; return 0; }
static int uart_handle_sysrq_char(struct uart_port *p, unsigned char c) { (void)p; (void)c; return 0; }
static void uart_insert_char(struct uart_port *p, unsigned int s, unsigned int o, unsigned char c, unsigned char f)
{ (void)p; (void)s; (void)o; (void)c; (void)f; rx_delivered++; }
static void tty_flip_buffer_push(struct tty_port *t) { (void)t; }
static bool uart_tx_stopped(struct uart_port *p) { (void)p; return tx_stopped_flag; }
static void uart_write_wakeup(struct uart_port *p) { (void)p; }
static void uart_xmit_advance(struct uart_port *p, unsigned int n) { (void)p; (void)n; assert(0); }
static bool uart_fifo_get(struct uart_port *p, unsigned char *ch)
{
	struct kfifo4k *f = &p->state->port.xmit_fifo;

	if (kfifo_is_empty(f))
		return false;
	*ch = f->buf[f->out++ % 4096];
	return true;
}
static unsigned int dma_get_cache_alignment(void) { return 64; }
static void dmaengine_pause(struct dma_chan *c) { (void)c; assert(0); }
static enum dma_status dmaengine_tx_status(struct dma_chan *c, int k, struct dma_tx_state *s) { (void)c; (void)k; (void)s; assert(0); return DMA_COMPLETE; }
static void dmaengine_terminate_all(struct dma_chan *c) { (void)c; assert(0); }
static void dma_sync_single_for_cpu(void *d, unsigned long a, size_t s, int dir) { (void)d; (void)a; (void)s; (void)dir; assert(0); }
static void async_tx_ack(void *d) { (void)d; assert(0); }
static void s3c24xx_uart_copy_rx_to_tty(struct s3c24xx_uart_port *o, struct tty_port *t, unsigned int n) { (void)o; (void)t; (void)n; assert(0); }
static void s3c24xx_serial_start_next_tx(struct s3c24xx_uart_port *o) { (void)o; assert(0); }
static int s3c24xx_serial_start_tx_dma(struct s3c24xx_uart_port *o, unsigned int c, unsigned int t) { (void)o; (void)c; (void)t; assert(0); return 0; }
static irqreturn_t s3c24xx_serial_rx_chars_dma(struct s3c24xx_uart_port *o) { (void)o; assert(0); return IRQ_HANDLED; }
static int s3c24xx_serial_request_dma(struct s3c24xx_uart_port *p) { (void)p; assert(0); return 0; }
static void s3c24xx_serial_release_dma(struct s3c24xx_uart_port *p) { (void)p; assert(0); }
static void devm_kfree(struct device *d, void *p) { (void)d; (void)p; }
static const char *s3c24xx_serial_portname(const struct uart_port *p) { (void)p; return "ttySAC1"; }
static bool uart_console(struct uart_port *p) { (void)p; return false; }
static unsigned int baudclk_retries;
static int s3c24xx_serial_enable_baudclk(struct s3c24xx_uart_port *o)
{
	baudclk_retries++;
	if (clk_prepare_enable(&baudclk))
		return -EINVAL;
	o->baudclk = &baudclk;
	return 0;
}
static void s3c24xx_serial_resetport(struct uart_port *p, const struct s3c2410_uartcfg *c) { (void)p; (void)c; assert(0); }
/* set_termios: compiled; tests only reach its guard */
static const u16 udivslot_table[16];
static unsigned int uart_get_baud_rate(struct uart_port *p, struct ktermios *t, const struct ktermios *o, unsigned int a, unsigned int b) { (void)p; (void)t; (void)o; (void)a; (void)b; assert(0); return 0; }
static unsigned int s3c24xx_serial_getclk(struct s3c24xx_uart_port *o, unsigned int b, struct clk **c, u8 *n) { (void)o; (void)b; (void)c; (void)n; assert(0); return 0; }
static void s3c24xx_serial_setsource(struct uart_port *p, u8 s) { (void)p; (void)s; assert(0); }
static void uart_update_timeout(struct uart_port *p, unsigned int c, unsigned int b) { (void)p; (void)c; (void)b; assert(0); }

static int s3c24xx_uart_drv;
static struct s3c24xx_uart_port uart;
static void s3c24xx_serial_tx_chars(struct s3c24xx_uart_port *ourport);
static void uart_change_pm(struct uart_state *state, int level);
static int uart_suspend_port(int *drv, struct uart_port *port);
static int uart_resume_port(int *drv, struct uart_port *port);
static int exynos9810_uart_restore_context(struct s3c24xx_uart_port *ourport);
static int s3c24xx_serial_enable_baudclk(struct s3c24xx_uart_port *ourport);
''' + code + r'''
/* serial core, as in serial_core.c */
static void uart_change_pm(struct uart_state *state, int level)
{
	if (state->pm_state != level) {
		s3c24xx_serial_pm(&uart.port, level, state->pm_state);
		state->pm_state = level;
	}
}

static int uart_suspend_port(int *drv, struct uart_port *port)
{
	struct tty_port *t = &port->state->port;
	unsigned long flags;
	unsigned int mctrl;
	int tries;

	(void)drv;
	if (port->dev->may_wakeup) {
		irq_wake = true;
		return 0;
	}
	port->suspended = 1;
	if (tty_port_initialized(t)) {
		t->suspended = true;
		t->initialized = false;
		uart_port_lock_irqsave(port, &flags);
		s3c24xx_serial_stop_tx(port);
		s3c24xx_serial_set_mctrl(port, 0);
		mctrl = port->mctrl;
		port->mctrl = 0;
		s3c24xx_serial_stop_rx(port);
		uart_port_unlock_irqrestore(port, flags);
		for (tries = 3; !s3c24xx_serial_tx_empty(port) && tries; tries--)
			hw_tick();
		s3c64xx_serial_shutdown(port);
		port->mctrl = mctrl;
	}
	uart_change_pm(port->state, UART_PM_STATE_OFF);
	return 0;
}

static unsigned int startup_failures;
static int uart_resume_port(int *drv, struct uart_port *port)
{
	struct tty_port *t = &port->state->port;
	unsigned long flags;

	(void)drv;
	if (!port->suspended && port->dev->may_wakeup) {
		irq_wake = false;
		return 0;
	}
	port->suspended = 0;
	if (tty_port_suspended(t)) {
		uart_change_pm(port->state, UART_PM_STATE_ON);
		uart_port_lock_irqsave(port, &flags);
		s3c24xx_serial_set_mctrl(port, 0);
		uart_port_unlock_irqrestore(port, flags);
		if (!s3c64xx_serial_startup(port)) {
			uart_port_lock_irqsave(port, &flags);
			s3c24xx_serial_set_mctrl(port, port->mctrl);
			s3c24xx_serial_start_tx(port);
			uart_port_unlock_irqrestore(port, flags);
			t->initialized = true;
		} else {
			startup_failures++;	/* uart_shutdown(): not initialized, no ->shutdown */
			if (t->tty)
				set_bit(TTY_IO_ERROR, &t->tty->flags);
		}
		t->suspended = false;
	}
	return 0;
}

/* tty open/close/hangup as serial core does them */
static int uart_open(struct uart_port *port)
{
	int ret;

	uart_change_pm(port->state, UART_PM_STATE_ON);
	ret = s3c64xx_serial_startup(port);
	if (!ret)
		port->state->port.initialized = true;
	return ret;
}

static void uart_hangup_close(struct uart_port *port)
{
	struct tty_port *t = &port->state->port;

	if (t->initialized) {
		t->initialized = false;
		s3c64xx_serial_shutdown(port);
	}
	uart_change_pm(port->state, UART_PM_STATE_OFF);
}

/* genirq's unhandled-IRQ detector, without the 100 ms reset (worst case) */
static unsigned int irq_count, irqs_unhandled, max_unhandled;
static bool irq_dead;
static void note_interrupt(irqreturn_t ret)
{
	if (ret == IRQ_NONE)
		irqs_unhandled++;
	if (++irq_count < 100000)
		return;
	irq_count = 0;
	if (irqs_unhandled > max_unhandled)
		max_unhandled = irqs_unhandled;
	if (irqs_unhandled > 99900)
		irq_dead = true;
	irqs_unhandled = 0;
}

/* the line: the GIC delivers while any UINTP bit is set, the IRQ enabled */
static irqreturn_t deliver(void);
static unsigned int entries, claimed;

static struct s3c24xx_uart_info info = {
	.type = TYPE_S3C6400, .loses_context = true, .has_divslot = true,
	.rx_fifomask = S5PV210_UFSTAT_RXMASK, .rx_fifoshift = S5PV210_UFSTAT_RXSHIFT,
	.rx_fifofull = S5PV210_UFSTAT_RXFULL, .tx_fifomask = S5PV210_UFSTAT_TXMASK,
	.tx_fifoshift = S5PV210_UFSTAT_TXSHIFT, .tx_fifofull = S5PV210_UFSTAT_TXFULL,
};
static const struct s3c2410_uartcfg cfg = { .has_fracval = 1 };
static struct uart_state state;
static struct device dev;
static struct tty_struct tty;
static const size_t nregs = ARRAY_SIZE(exynos9810_uart_context_regs);

static irqreturn_t deliver(void)
{
	irqreturn_t ret;

	assert(irq_requested && !irq_depth && !irq_dead);
	ret = s3c64xx_serial_handle_irq(80, &uart);
	note_interrupt(ret);
	entries++;
	if (ret == IRQ_HANDLED)
		claimed++;
	assert(!lock_depth);
	return ret;
}

static void fresh(void)
{
	size_t i;

	memset(mmio, 0, sizeof(mmio));
	memset(&state, 0, sizeof(state));
	memset(&tty, 0, sizeof(tty));
	memset(&dev, 0, sizeof(dev));
	uart = (struct s3c24xx_uart_port){ .info = &info, .clk = &pclk, .baudclk = &baudclk, .cfg = &cfg };
	uart.port.dev = &dev;
	uart.port.state = &state;
	uart.port.fifosize = 256;
	uart.port.irq = 80;
	uart.min_dma_size = 256;
	state.pm_state = -1;	/* UART_PM_STATE_UNDEFINED */
	state.port.tty = &tty;
	dev.uart = &uart;
	pclk = baudclk = (struct clk){ 0 };
	mmio_ops = rx_n = rx_head = tx_n = tx_sent = requests = 0;
	nlines = nerr = nwarn = rx_delivered = tx_stopped_flag = 0;
	startup_failures = baudclk_retries = unlocked_writes = tty_gets = 0;
	irq_count = irqs_unhandled = max_unhandled = entries = claimed = 0;
	irq_dead = irq_requested = irq_wake = false;
	irq_depth = request_fail = 0;
	uintp_stuck = 0;
	stuck_reg = lost_reg = -1;
	cts_hold = false;
	lock_depth = 0;
	jiffies = 0;
	pm_suspend_target_state = PM_SUSPEND_MEM;
	for (i = 0; i < nregs; i++)
		mmio[exynos9810_uart_context_regs[i]] = 0x10 + i;
	mmio[S3C2410_UFCON] |= S3C2410_UFCON_FIFOMODE;
	mmio[S3C64XX_UINTM] = 0xf;
}

/* an open BT tty, as after the HAL's open */
static void opened(void)
{
	fresh();
	assert(uart_open(&uart.port) == 0);
	assert(irq_requested && uart.pm_clocks_on && pclk.on == 1 && baudclk.on == 1);
	assert(mmio[S3C64XX_UINTM] == 0xe);
}

static void queue_tx(unsigned int n)
{
	struct kfifo4k *f = &state.port.xmit_fifo;

	while (n--)
		f->buf[f->in++ % 4096] = 'b';
}

/* deep: the UART loses its registers; a reset-window latch */
static void deep_reset(u32 latch)
{
	size_t i;

	for (i = 0; i < nregs; i++)
		mmio[exynos9810_uart_context_regs[i]] = 0;
	mmio[S3C64XX_UINTM] = 0;
	mmio[S3C64XX_UINTP] = mmio[S3C64XX_UINTSP] = latch;
	rx_n = tx_n = 0;
}

static void deliver_all(void)
{
	unsigned int guard = 0;

	while (mmio[S3C64XX_UINTP] && irq_requested && !irq_depth && !irq_dead) {
		deliver();
		assert(++guard < 300000);
	}
}

int main(void)
{
	unsigned int cases = 0, i, n, sent;
	unsigned int before;

	/*
	 * 1. normal traffic with the real RX drain and TX paths, worst case:
	 * every RX burst is followed by an RX timeout entry whose bytes the
	 * burst's entry already read, every TX burst ends with a TX-empty
	 * entry (nothing to send: TX stopped, claimed) and a stale TXD entry
	 * after the mask, and start_tx runs with nothing queued. 320 000
	 * entries: genirq never disables the line, at most half unclaimed.
	 */
	opened();
	for (n = 0; entries < 320000; n++) {
		unsigned int burst = 1 + n % 250;

		hw_rx(burst);
		hw_event(S3C64XX_UINTM_RXD_MSK);		/* trigger or timeout */
		before = rx_delivered;
		assert(deliver() == IRQ_HANDLED && rx_delivered == before + burst && !rx_n);
		hw_event(S3C64XX_UINTM_RXD_MSK);		/* a timeout, FIFO already empty */
		assert(deliver() == IRQ_NONE);

		if (n % 3 == 0) {
			unsigned long flags;

			queue_tx(1 + n % 700);
			uart_port_lock_irqsave(&uart.port, &flags);
			s3c24xx_serial_start_tx(&uart.port);	/* unmasks TX */
			uart_port_unlock_irqrestore(&uart.port, flags);
			assert(!(mmio[S3C64XX_UINTM] & S3C64XX_UINTM_TXD_MSK));
			while (uart.tx_enabled) {
				while (tx_n)
					hw_tick();
				hw_event(S3C64XX_UINTM_TXD_MSK);	/* TX FIFO at trigger */
				assert(deliver() == IRQ_HANDLED);	/* bytes, or TX stopped */
			}
			assert(mmio[S3C64XX_UINTM] & S3C64XX_UINTM_TXD_MSK);
			mmio[S3C64XX_UINTP] |= S3C64XX_UINTM_TXD_MSK;	/* latched before the mask */
			assert(deliver() == IRQ_NONE && !mmio[S3C64XX_UINTP]);
		}
		if (n % 5 == 0) {
			unsigned long flags;

			/* start_tx with nothing queued (uart_start, resume) */
			uart_port_lock_irqsave(&uart.port, &flags);
			s3c24xx_serial_start_tx(&uart.port);
			uart_port_unlock_irqrestore(&uart.port, flags);
			hw_event(S3C64XX_UINTM_TXD_MSK);
			assert(deliver() == IRQ_HANDLED && !uart.tx_enabled);
		}
	}
	assert(!irq_dead && max_unhandled <= 50000 && max_unhandled > 30000);
	while (tx_n)
		hw_tick();
	assert(tx_sent == state.port.xmit_fifo.in && rx_delivered > 1000000);
	cases++;

	/* 2. a stuck RXD (write 1 does not clear it), FIFO empty: genirq disables it */
	opened();
	uintp_stuck = S3C64XX_UINTM_RXD_MSK;
	hw_event(S3C64XX_UINTM_RXD_MSK);
	deliver_all();
	assert(irq_dead && entries == 100000 && !claimed);
	cases++;

	/* 3. a stuck TXD with TX on and nothing to send: one claim (TX stop), then unclaimed */
	opened();
	{
		unsigned long flags;

		queue_tx(1);
		uart_port_lock_irqsave(&uart.port, &flags);
		s3c24xx_serial_start_tx(&uart.port);
		uart_port_unlock_irqrestore(&uart.port, flags);
	}
	uintp_stuck = S3C64XX_UINTM_TXD_MSK;
	hw_event(S3C64XX_UINTM_TXD_MSK);
	deliver_all();
	assert(irq_dead && entries == 100000 && claimed == 1);	/* the byte and TX stop */
	cases++;

	/* 4. a stuck RXD with bytes behind it is served, never unclaimed */
	opened();
	for (i = 0; i < 1000; i++) {
		hw_rx(10);
		hw_event(S3C64XX_UINTM_RXD_MSK);
		assert(deliver() == IRQ_HANDLED);
	}
	assert(rx_delivered == 10000 && !irqs_unhandled);
	cases++;

	/*
	 * 5. startup (1a): a UINTP bit that will not clear under UINTM 0xf,
	 * or a mask that does not read back, fails the port with -EIO and no
	 * request_irq; a bit that clears on the second try is fine.
	 */
	{
		static const u32 bits[] = { S3C64XX_UINTM_RXD_MSK, S3C64XX_UINTM_TXD_MSK,
					    S3C64XX_UINTM_ERR_MSK, BIT(3) };

		for (i = 0; i < ARRAY_SIZE(bits); i++) {
			fresh();
			mmio[S3C64XX_UINTP] = bits[i];
			uintp_stuck = bits[i];
			assert(uart_open(&uart.port) == -EIO);
			assert(!requests && !irq_requested && nerr == 1);
			assert(find("does not clear under UINTM"));
		}
		fresh();
		stuck_reg = S3C64XX_UINTM;
		mmio[S3C64XX_UINTM] = 0;
		assert(uart_open(&uart.port) == -EIO && !requests);
		fresh();
		mmio[S3C64XX_UINTP] = S3C64XX_UINTM_ERR_MSK;
		assert(uart_open(&uart.port) == 0 && requests == 1 && !nerr);
	}
	cases++;

	/*
	 * 6. guards (2): before serial core's first pm ON, and after a pm ON
	 * whose clock failed, no callback touches the UART; serial core's
	 * resume order (pm ON, set_mctrl(0), startup) fails the port cleanly.
	 */
	{
		struct ktermios t = { .c_cflag = CS8 | CREAD };
		unsigned long flags;
		int c;

		for (c = 0; c < 3; c++) {
			fresh();
			if (c == 1)
				pclk.fail = true;
			if (c == 2)
				baudclk.fail = true;
			if (c)
				uart_change_pm(&state, UART_PM_STATE_ON);
			assert(!uart.pm_clocks_on && !pclk.on && !baudclk.on);
			uart_port_lock_irqsave(&uart.port, &flags);
			s3c24xx_serial_set_mctrl(&uart.port, TIOCM_RTS);
			s3c24xx_serial_stop_tx(&uart.port);
			queue_tx(5);
			s3c24xx_serial_start_tx(&uart.port);
			s3c24xx_serial_stop_rx(&uart.port);
			assert(s3c24xx_serial_get_mctrl(&uart.port) == (TIOCM_CAR | TIOCM_DSR));
			uart_port_unlock_irqrestore(&uart.port, flags);
			s3c24xx_serial_break_ctl(&uart.port, 1);
			assert(s3c24xx_serial_tx_empty(&uart.port) == TIOCSER_TEMT);
			s3c24xx_serial_set_termios(&uart.port, &t, NULL);
			irq_requested = true;
			assert(s3c64xx_serial_handle_irq(80, &uart) == IRQ_NONE);
			irq_requested = false;
			assert(s3c64xx_serial_startup(&uart.port) == -EIO && !requests);
			assert(!mmio_ops && !uart.tx_enabled);
			uart_change_pm(&state, UART_PM_STATE_OFF);	/* no clock underflow */
			assert(!pclk.on && !baudclk.on);
		}
		/* serial core's resume of a port shut down at suspend, pm ON fails */
		opened();
		assert(uart_suspend_port(&s3c24xx_uart_drv, &uart.port) == 0);
		assert(!pclk.on && !uart.pm_clocks_on);
		assert(exynos9810_uart_suspend_noirq(&dev) == 0);
		deep_reset(0);
		assert(s3c24xx_serial_resume_noirq(&dev) == 0);	/* own clocks: fine */
		pclk.fail = true;
		mmio_ops = 0;
		assert(s3c24xx_serial_resume(&dev) == 0);
		assert(startup_failures == 1 && !irq_requested && !mmio_ops);
		assert(tty.flags & (1UL << TTY_IO_ERROR));
		assert(find("UART clocks failed to enable") && find("UART startup without its clocks"));
		pclk.fail = false;
		/* the HAL's reopen works */
		uart_change_pm(&state, UART_PM_STATE_OFF);
		assert(uart_open(&uart.port) == 0 && irq_requested);
		/* a baud clock that failed at probe is taken at pm ON */
		fresh();
		uart.baudclk = ERR_PTR(-EINVAL);
		uart_change_pm(&state, UART_PM_STATE_ON);
		assert(baudclk_retries == 1 && uart.pm_clocks_on && uart.baudclk == &baudclk);
		uart_change_pm(&state, UART_PM_STATE_OFF);
		assert(!pclk.on && !baudclk.on);
		/* a restore still pending: clocks on, still no access */
		opened();
		queue_tx(300);
		uart_port_lock_irqsave(&uart.port, &flags);
		s3c24xx_serial_start_tx(&uart.port);
		uart_port_unlock_irqrestore(&uart.port, flags);
		assert(uart.tx_enabled && uart.rx_enabled);
		uart.context_saved = true;
		mmio_ops = 0;
		uart_port_lock_irqsave(&uart.port, &flags);
		s3c24xx_serial_set_mctrl(&uart.port, 0);
		s3c24xx_serial_start_tx(&uart.port);
		s3c24xx_serial_stop_tx(&uart.port);
		s3c24xx_serial_stop_rx(&uart.port);
		assert(s3c24xx_serial_get_mctrl(&uart.port) == (TIOCM_CAR | TIOCM_DSR));
		uart_port_unlock_irqrestore(&uart.port, flags);
		s3c24xx_serial_break_ctl(&uart.port, 1);
		assert(s3c24xx_serial_tx_empty(&uart.port) == TIOCSER_TEMT);
		s3c24xx_serial_set_termios(&uart.port, &t, NULL);
		assert(s3c64xx_serial_handle_irq(80, &uart) == IRQ_NONE && !mmio_ops);
		assert(!uart.tx_enabled && !uart.rx_enabled);
		uart_hangup_close(&uart.port);
		assert(!mmio_ops && !irq_requested && !pclk.on && !baudclk.on);
	}
	cases++;

	/*
	 * 7. a wake-enabled (live) tty whose restore fails in resume_noirq
	 * and in resume (3): the IRQ is disabled before IRQ delivery resumes,
	 * the retry writes only under port->lock with it disabled, every
	 * source ends masked, the tty gets -EIO and a hangup, the hangup
	 * shuts the port down, and the reopen works.
	 */
	opened();
	dev.may_wakeup = true;
	assert(s3c24xx_serial_suspend(&dev) == 0 && irq_wake && uart.tx_parked);
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	deep_reset(S3C64XX_UINTM_ERR_MSK);
	stuck_reg = S3C2410_UBRDIV;
	assert(s3c24xx_serial_resume_noirq(&dev) == -EIO);
	assert(irq_depth == 1 && uart.irq_parked && mmio[S3C64XX_UINTM] == 0xf);
	unlocked_writes = 0;
	assert(s3c24xx_serial_resume(&dev) == -EIO);
	assert(!unlocked_writes && irq_depth == 1 && !irq_wake);
	assert(mmio[S3C64XX_UINTM] == 0xf && !uart.tx_parked);
	assert((tty.flags & (1UL << TTY_IO_ERROR)) && tty.hangups == 1 && !tty_gets);
	assert(find("tty hung up"));
	mmio_ops = 0;
	{
		unsigned long flags;

		queue_tx(3);
		uart_port_lock_irqsave(&uart.port, &flags);
		s3c24xx_serial_start_tx(&uart.port);
		uart_port_unlock_irqrestore(&uart.port, flags);
		assert(!mmio_ops && !uart.tx_enabled);
	}
	uart_hangup_close(&uart.port);			/* the hangup work, then close */
	assert(!irq_requested && !uart.irq_parked && !pclk.on && !mmio_ops);
	stuck_reg = -1;
	assert(uart_open(&uart.port) == 0 && irq_requested && !irq_depth);
	assert(!uart.context_saved && mmio[S3C2410_UBRDIV] == 0x11);
	cases++;

	/* 8. the same, the resume's retry works: IRQ enabled again, RX kept, no hangup */
	opened();
	dev.may_wakeup = true;
	assert(s3c24xx_serial_suspend(&dev) == 0);
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	deep_reset(S3C64XX_UINTM_ERR_MSK | BIT(3));
	stuck_reg = S3C2410_UBRDIV;
	assert(s3c24xx_serial_resume_noirq(&dev) == -EIO && irq_depth == 1);
	stuck_reg = -1;
	hw_rx(4);
	mmio[S3C64XX_UINTP] |= S3C64XX_UINTM_RXD_MSK;	/* the wake data */
	unlocked_writes = 0;
	assert(s3c24xx_serial_resume(&dev) == 0);
	assert(!unlocked_writes && !irq_depth && !uart.irq_parked && !tty.hangups);
	assert(mmio[S3C64XX_UINTM] == 0xe && mmio[S3C64XX_UINTP] == S3C64XX_UINTM_RXD_MSK);
	assert(deliver() == IRQ_HANDLED && rx_delivered == 4);
	cases++;

	/* 9. live tty, the clocks fail in resume_noirq and resume: no access, failed */
	opened();
	dev.may_wakeup = true;
	assert(s3c24xx_serial_suspend(&dev) == 0);
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	deep_reset(S3C64XX_UINTM_ERR_MSK);
	baudclk.fail = true;
	mmio_ops = 0;
	assert(s3c24xx_serial_resume_noirq(&dev) == -EIO && irq_depth == 1);
	assert(s3c24xx_serial_resume(&dev) == -EIO && irq_depth == 1);
	assert(tty.hangups == 1 && !mmio_ops);
	baudclk.fail = false;
	cases++;

	/*
	 * 10. deep TX drain (4): a live tty with bytes in the FIFO and more in
	 * the buffer. Suspend stops feeding the FIFO and waits for it to
	 * empty; start_tx and a stale TXD entry do nothing while parked; the
	 * resume sends the rest. No byte is lost.
	 */
	opened();
	dev.may_wakeup = true;
	queue_tx(1000);
	{
		unsigned long flags;

		uart_port_lock_irqsave(&uart.port, &flags);
		s3c24xx_serial_start_tx(&uart.port);
		uart_port_unlock_irqrestore(&uart.port, flags);
	}
	hw_event(S3C64XX_UINTM_TXD_MSK);
	assert(deliver() == IRQ_HANDLED && tx_n == 256);	/* FIFO full, 744 left */
	mmio[S3C64XX_UINTP] |= S3C64XX_UINTM_TXD_MSK;	/* latched, not yet served */
	assert(s3c24xx_serial_suspend(&dev) == 0);
	assert(uart.tx_parked && !uart.tx_enabled && !tx_n && tx_sent == 256 && !nwarn);
	assert(mmio[S3C64XX_UINTM] & S3C64XX_UINTM_TXD_MSK);
	hw_rx(2);
	mmio[S3C64XX_UINTP] |= S3C64XX_UINTM_RXD_MSK;
	assert(deliver() == IRQ_HANDLED && !tx_n);		/* RX served, TX parked */
	{
		unsigned long flags;

		uart_port_lock_irqsave(&uart.port, &flags);
		s3c24xx_serial_start_tx(&uart.port);
		uart_port_unlock_irqrestore(&uart.port, flags);
		assert(!uart.tx_enabled);
	}
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	deep_reset(0);
	assert(s3c24xx_serial_resume_noirq(&dev) == 0);
	assert(s3c24xx_serial_resume(&dev) == 0 && !uart.tx_parked && uart.tx_enabled);
	sent = 0;
	while (uart.tx_enabled) {
		while (tx_n)
			hw_tick();
		hw_event(S3C64XX_UINTM_TXD_MSK);
		assert(deliver() == IRQ_HANDLED);
		assert(++sent < 100);
	}
	while (tx_n)
		hw_tick();
	assert(tx_sent == 1000);
	cases++;

	/* 11. the peer holds CTS: bounded wait, one line, suspend goes on */
	opened();
	dev.may_wakeup = true;
	queue_tx(100);
	{
		unsigned long flags;

		uart_port_lock_irqsave(&uart.port, &flags);
		s3c24xx_serial_start_tx(&uart.port);
		uart_port_unlock_irqrestore(&uart.port, flags);
	}
	hw_event(S3C64XX_UINTM_TXD_MSK);
	assert(deliver() == IRQ_HANDLED && tx_n == 100);
	cts_hold = true;
	assert(s3c24xx_serial_suspend(&dev) == 0);
	assert(nwarn == 1 && find("TX FIFO not empty before deep suspend (UFSTAT 0x640000)"));
	assert(jiffies >= 25 && jiffies <= 27);
	cases++;

	/* 12. s2idle: no park; a port shut down at suspend: drained by serial core */
	opened();
	dev.may_wakeup = true;
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	queue_tx(10);
	{
		unsigned long flags;

		uart_port_lock_irqsave(&uart.port, &flags);
		s3c24xx_serial_start_tx(&uart.port);
		uart_port_unlock_irqrestore(&uart.port, flags);
	}
	assert(s3c24xx_serial_suspend(&dev) == 0 && !uart.tx_parked && uart.tx_enabled);
	opened();
	assert(s3c24xx_serial_suspend(&dev) == 0 && !uart.tx_parked && !irq_requested);
	cases++;

	/*
	 * 13. a live tty with a restore still pending at resume whose
	 * resume_noirq did not run (or ran before a later abort): resume
	 * disables the IRQ itself for the retry, and enables it after.
	 */
	opened();
	dev.may_wakeup = true;
	assert(s3c24xx_serial_suspend(&dev) == 0);
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	deep_reset(0);
	unlocked_writes = 0;
	stuck_reg = S3C2410_UBRDIV;
	assert(s3c24xx_serial_resume(&dev) == -EIO);
	assert(irq_depth == 1 && uart.irq_parked && !unlocked_writes && tty.hangups == 1);
	stuck_reg = -1;
	opened();
	dev.may_wakeup = true;
	assert(s3c24xx_serial_suspend(&dev) == 0);
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	deep_reset(0);
	unlocked_writes = 0;
	assert(s3c24xx_serial_resume(&dev) == 0);
	assert(!irq_depth && !uart.irq_parked && !unlocked_writes && !tty.hangups);
	assert(mmio[S3C2410_UBRDIV] == 0x11 && mmio[S3C64XX_UINTM] == 0xe);
	cases++;

	/*
	 * 14. a live tty whose context held (s2idle-like) but whose IRQ mask
	 * write was lost: the failed restore masks every source.
	 */
	opened();
	dev.may_wakeup = true;
	assert(s3c24xx_serial_suspend(&dev) == 0);
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	mmio[S3C64XX_UINTM] = 0;
	lost_reg = S3C64XX_UINTM;
	assert(s3c24xx_serial_resume_noirq(&dev) == -EIO);
	assert(mmio[S3C64XX_UINTM] == 0xf && irq_depth == 1 && lost_reg == -1);
	cases++;

	printf("Exynos9810 UART ops/IRQ/resume: %u cases passed\n", cases);
	return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    binary = Path(tmp) / "uart-ops"
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra",
                    "-Werror", "-Wno-unused-function", "-Wno-unused-parameter",
                    "-Wno-unused-but-set-variable", "-Wno-sign-compare",
                    "-x", "c", "-", "-o", str(binary)],
                   input=test, text=True, check=True)
    subprocess.run([binary], check=True)
