#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exynos9810 UART: IRQ work accounting, register guards, live-tty resume, startup read-back.

Extracts the real samsung_tty.c functions (uart_ops callbacks, the s3c64xx
IRQ handler with the real RX drain and TX paths, startup, the pm callback,
the system sleep callbacks) and runs them against a model of the UART (RX and
TX FIFOs, latching UINTP gated by UINTM, write-1-to-clear), its two clocks,
port->lock, the port's IRQ (depth, request/free) and genirq's unhandled-IRQ
detector (kernel/irq/spurious.c note_interrupt(), with no 100 ms reset: the
worst case). Serial core's suspend/resume/pm sequencing is modelled as in
drivers/tty/serial/serial_core.c (Documentation/crownlte/sleep-1.md 21.6, 21.8).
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
usi_src = (root / "drivers/soc/samsung/exynos-usi.c").read_text()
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
    "static bool exynos9810_uart_context_lost(",
    "static bool s3c24xx_serial_hw_ok(",
    "static inline void s3c24xx_set_bit(",
    "static inline void s3c24xx_clear_bit(",
    "static void exynos9810_uart_fail_locked(",
    "static void exynos9810_uart_hangup(",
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
]
names2 = [
    "static irqreturn_t s3c64xx_serial_handle_irq(",
    "static unsigned int __s3c24xx_serial_tx_empty(",
    "static unsigned int s3c24xx_serial_tx_empty(",
    "static unsigned int s3c24xx_serial_get_mctrl(",
    "static void s3c24xx_serial_set_mctrl(",
    "static void s3c24xx_serial_break_ctl(",
    "static void s3c64xx_serial_shutdown(",
    "static void s3c24xx_serial_resetport(struct uart_port *port,\n\t\t\t\t     const struct s3c2410_uartcfg *cfg)\n{",
]


def usi_function(signature):
    start = usi_src.index(signature)
    return usi_src[start:usi_src.index("\n}\n", start) + 3]


usi_defines = "\n".join(line for line in usi_src.splitlines()
                        if line.startswith(("#define USI_OPTION", "#define USI_CON")))
usi_code = usi_defines + "\n" + usi_function("void exynos9810_usi_uart_may_stop(") + \
    usi_function("static int __maybe_unused exynos_usi_suspend_noirq(") + \
    usi_function("static int __maybe_unused exynos_usi_resume_noirq(")

code = "\n".join(function(n) for n in names) + \
    "\n".join(function(n) for n in names2) + startup + "\n".join(function(n) for n in [
    "static int exynos9810_uart_context_clocks_on(",
    "static void exynos9810_uart_pm(",
    "static void s3c24xx_serial_pm(",
    "static void s3c24xx_serial_set_termios(",
    "static bool exynos9810_uart_live(",
    "static int s3c24xx_serial_suspend(",
    "static int exynos9810_uart_suspend_noirq(",
    "static int exynos9810_uart_restore_context(",
    "static void exynos9810_uart_fail_live(",
    "static int exynos9810_uart_resume(",
    "static int s3c24xx_serial_resume(",
    "static int s3c24xx_serial_resume_noirq(",
    "static bool\ns3c24xx_serial_console_txrdy(",
    "static bool\ns3c24xx_port_configured(",
    "static void\ns3c24xx_serial_console_putchar(",
    "static void\ns3c24xx_serial_console_write(",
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
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define NSEC_PER_SEC 1000000000U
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
static bool slept;	/* this cycle went through SYS_SLEEP (the sleep driver) */
static int exynos9810_sleep_deep_slept(void) { return slept; }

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
struct device_driver { const char *name; };
struct device {
	struct s3c24xx_uart_port *uart;
	bool may_wakeup;
	struct device *parent;		/* the USI wrapper (case 17) */
	const struct device_driver *driver;
	void *drvdata;
};
struct uart_port {
	struct device *dev;
	struct uart_state *state;
	unsigned int irq, fifosize, read_status_mask, ignore_status_mask;
	unsigned int flags, status, custom_divisor, mctrl, frame_time;
	unsigned char x_char;
	bool suspended, sysrq;
	struct uart_icount icount;
};
struct ktermios { unsigned int c_cflag, c_iflag; };
struct s3c2410_uartcfg { unsigned long ucon, ufcon, ulcon, uart_flags, clk_sel, has_fracval; };
struct s3c24xx_uart_info {
	int type;
	u32 rx_fifomask, rx_fifoshift, rx_fifofull, tx_fifomask, tx_fifoshift, tx_fifofull;
	unsigned long clksel_mask, ucon_mask;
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
	bool pm_clocks_on, irq_parked, failed;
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
static void enable_irq(unsigned int irq) { (void)irq; assert(irq_depth > 0); irq_depth--; }
static void disable_irq_nosync(unsigned int irq) { (void)irq; assert(0); }	/* other SoCs only */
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
static unsigned int mmio_ops, rx_n, rx_head, tx_n, tx_shift, tx_sent;
static unsigned char rx_fifo[256];
static u32 uintp_stuck;		/* bits a write of 1 does not clear */
static int stuck_reg = -1, lost_reg = -1;
static unsigned int lost_skip;	/* writes to lost_reg that still land before the lost one */

static void hw_check(void) { assert(pclk.on && baudclk.on); mmio_ops++; }
static u32 rd_regl(const struct uart_port *port, unsigned int reg)
{
	(void)port;
	hw_check();
	assert(reg < 64);
	if (reg == S3C2410_UFSTAT)
		return (rx_n >= 256 ? S5PV210_UFSTAT_RXFULL : rx_n) |
		       (tx_n >= 256 ? S5PV210_UFSTAT_TXFULL : tx_n << S5PV210_UFSTAT_TXSHIFT);
	if (reg == S3C2410_UTRSTAT)	/* TXE: the FIFO and the shift register empty */
		return tx_n || tx_shift ? 0 : S3C2410_UTRSTAT_TXE;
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
	if ((int)reg == lost_reg) {	/* one write lost, after lost_skip */
		if (lost_skip) {
			lost_skip--;
		} else {
			lost_reg = -1;
			return;
		}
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
/*
 * one frame time on the line: the shift register finishes its byte and
 * takes the next from the FIFO (fix3: the FIFO can be empty while the
 * transmitter is not)
 */
static void line_frame(void)
{
	if (!pclk.on || !baudclk.on)
		return;
	if (tx_shift) {
		tx_shift = 0;
		tx_sent++;
	}
	if (tx_n) {
		tx_n--;
		tx_shift = 1;
	}
}
/* time passes: one jiffy, 64 frames */
static unsigned long jiffies;
static void hw_tick(void)
{
	unsigned int n;

	for (n = 0; n < 64; n++)
		line_frame();
	jiffies++;
}
static void udelay(unsigned int us) { (void)us; hw_tick(); }

/* messages */
static char lines[32][320];
static unsigned int nlines, nerr, nwarn;
static void dev_msg(unsigned int *count, const char *fmt, ...)
{
	va_list ap;

	/* fix3 (Sol R6-1): never print with port->lock held (a console on the port takes it) */
	assert(!lock_depth);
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
static bool console_port, console_suspend_enabled = true;
static bool uart_console(struct uart_port *p) { (void)p; return console_port; }
/* the console write path */
struct console { int index; };
static struct uart_port *cons_uart;
static int oops_in_progress;
#define cpu_relax() hw_tick()
#define uart_port_trylock_irqsave(p, f) (uart_port_lock_irqsave(p, f), 1)
static void uart_console_write(struct uart_port *p, const char *s, unsigned int n,
			       void (*putchar)(struct uart_port *, unsigned char))
{
	while (n--)
		putchar(p, *s++);
}
static unsigned int baudclk_retries;
static int s3c24xx_serial_enable_baudclk(struct s3c24xx_uart_port *o)
{
	baudclk_retries++;
	if (clk_prepare_enable(&baudclk))
		return -EINVAL;
	o->baudclk = &baudclk;
	return 0;
}
/* set_termios: the HAL's 3 Mbaud on the current baud clock (no source change) */
static const u16 udivslot_table[16];
static unsigned int model_baud = 3000000;
static unsigned int uart_get_baud_rate(struct uart_port *p, struct ktermios *t, const struct ktermios *o, unsigned int a, unsigned int b) { (void)p; (void)t; (void)o; (void)a; assert(model_baud <= b); return model_baud; }
static unsigned int s3c24xx_serial_getclk(struct s3c24xx_uart_port *o, unsigned int b, struct clk **c, u8 *n) { (void)b; *c = o->baudclk; *n = 0; return 0x21; }
static void s3c24xx_serial_setsource(struct uart_port *p, u8 s) { (void)p; (void)s; assert(0); }
/* serial core: frame bits (start, data, parity, stop) in ns at the baud rate */
static void uart_update_timeout(struct uart_port *p, unsigned int c, unsigned int b)
{
	unsigned int bits = 1 + 5 + ((c & CSIZE) >> 4) + (c & PARENB ? 1 : 0) + (c & CSTOPB ? 2 : 1);

	p->frame_time = DIV_ROUND_UP((unsigned long long)bits * NSEC_PER_SEC, b);
}
static struct ktermios model_termios = { .c_cflag = CS8 | CREAD | CRTSCTS };

static int s3c24xx_uart_drv;
static struct s3c24xx_uart_port uart;
static void s3c24xx_serial_tx_chars(struct s3c24xx_uart_port *ourport);
static void uart_change_pm(struct uart_state *state, int level);
static int uart_suspend_port(int *drv, struct uart_port *port);
static int uart_resume_port(int *drv, struct uart_port *port);
static int exynos9810_uart_restore_context(struct s3c24xx_uart_port *ourport);
static int s3c24xx_serial_enable_baudclk(struct s3c24xx_uart_port *ourport);

/* the Exynos9810 USIv2 wrapper (exynos-usi.c): USI_OPTION, its two clocks */
#define __maybe_unused __attribute__((unused))
#define USI_V2_UART 1
#define dev_get_drvdata(d) ((d)->drvdata)
struct clk_bulk_data { int on; };
struct exynos_usi_variant { size_t num_clks; bool sleep_stop_uart; };
struct exynos_usi {
	char *regs;
	struct clk_bulk_data *clks;
	size_t mode;
	bool clkreq_on, uart_may_stop;
	u32 option_restore;
	const struct exynos_usi_variant *data;
};
static struct { struct device_driver driver; } exynos_usi_driver, other_driver;
static u32 usi_mmio[8];
static struct clk_bulk_data usi_clks[2];
static unsigned int usi_writes, usi_configures;
static u32 usi_hold;	/* USI_OPTION bits a write cannot clear (a stop that does not hold) */
static u32 readl(const void *a) { assert(usi_clks[0].on && usi_clks[1].on); return *(const u32 *)a; }
static void writel(u32 v, void *a) { assert(usi_clks[0].on && usi_clks[1].on); usi_writes++; *(u32 *)a = v | usi_hold; }
static int clk_bulk_prepare_enable(int n, struct clk_bulk_data *c) { while (n--) c[n].on++; return 0; }
static void clk_bulk_disable_unprepare(int n, struct clk_bulk_data *c) { while (n--) { assert(c[n].on); c[n].on--; } }
static int exynos_usi_configure(struct exynos_usi *usi);
''' + usi_code + "\n" + r'''
/* exynos_usi_configure() -> exynos_usi_enable(): the USI_OPTION read-modify-write */
static int exynos_usi_configure(struct exynos_usi *usi)
{
	u32 val;

	usi_configures++;
	clk_bulk_prepare_enable(usi->data->num_clks, usi->clks);
	if (usi->clkreq_on) {
		val = readl(usi->regs + USI_OPTION);
		val &= ~USI_OPTION_CLKSTOP_ON;
		val |= USI_OPTION_CLKREQ_ON;
		writel(val, usi->regs + USI_OPTION);
	}
	clk_bulk_disable_unprepare(usi->data->num_clks, usi->clks);
	return 0;
}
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
	/* no_console_suspend: the console stays up, only its RX stops */
	if (!console_suspend_enabled && uart_console(port)) {
		uart_port_lock_irqsave(port, &flags);
		s3c24xx_serial_stop_rx(port);
		uart_port_unlock_irqrestore(port, flags);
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
			if (t->tty)	/* uart_change_line_settings() */
				s3c24xx_serial_set_termios(port, &model_termios, NULL);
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
	if (!ret) {
		/* uart_port_startup(): uart_change_line_settings() */
		s3c24xx_serial_set_termios(port, &model_termios, NULL);
		port->state->port.initialized = true;
	}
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
static const struct s3c2410_uartcfg cfg = {
	.ucon = S5PV210_UCON_DEFAULT, .ufcon = S5PV210_UFCON_DEFAULT, .has_fracval = 1,
};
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
	mmio_ops = rx_n = rx_head = tx_n = tx_shift = tx_sent = requests = 0;
	slept = true;
	console_port = false;
	console_suspend_enabled = true;
	cons_uart = NULL;
	model_baud = 3000000;
	nlines = nerr = nwarn = rx_delivered = tx_stopped_flag = 0;
	startup_failures = baudclk_retries = unlocked_writes = tty_gets = 0;
	irq_count = irqs_unhandled = max_unhandled = entries = claimed = 0;
	irq_dead = irq_requested = irq_wake = false;
	irq_depth = request_fail = 0;
	uintp_stuck = 0;
	stuck_reg = lost_reg = -1;
	lost_skip = 0;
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
	assert(mmio[S3C64XX_UINTM] == 0xe && !uart.failed);
	assert(mmio[S3C2410_UBRDIV] == 0x21 && uart.port.frame_time == 3334);	/* 3 Mbaud 8N1 */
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
	rx_n = tx_n = tx_shift = 0;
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
	while (tx_n || tx_shift)
		hw_tick();
	assert(tx_sent == state.port.xmit_fifo.in && rx_delivered > 1000000);
	assert(!uart.failed && !nerr);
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
	assert(s3c24xx_serial_suspend(&dev) == 0 && irq_wake);
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	deep_reset(S3C64XX_UINTM_ERR_MSK);
	stuck_reg = S3C2410_UBRDIV;
	assert(s3c24xx_serial_resume_noirq(&dev) == -EIO);
	assert(irq_depth == 1 && uart.irq_parked && mmio[S3C64XX_UINTM] == 0xf);
	unlocked_writes = 0;
	assert(s3c24xx_serial_resume(&dev) == -EIO);
	assert(!unlocked_writes && irq_depth == 1 && !irq_wake);
	assert(mmio[S3C64XX_UINTM] == 0xf);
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
	/* fix3: the reopen reinitialises (defaults, read back) and set_termios sets the line */
	assert(uart_open(&uart.port) == 0 && irq_requested && !irq_depth);
	assert(!uart.context_saved && !uart.failed && find("UART reinitialised after a failure"));
	assert(mmio[S3C2410_UBRDIV] == 0x21 && mmio[S3C2410_ULCON] == S3C2410_LCON_CS8);
	assert((mmio[S3C2410_UFCON] & ~S3C2410_UFCON_RESETBOTH) ==
	       (S5PV210_UFCON_DEFAULT | S5PV210_UFCON_RXTRIG8));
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
	 * 10. (simplify, sleep-1.md 21.8) a wake-enabled tty with TX in flight
	 * across deep, as mainline: suspend does not drain it, what the FIFO
	 * holds at SYS_SLEEP is lost, and the transmit buffer's rest goes out
	 * after the resume through the restored TX unmask. Nothing stalls.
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
	assert(deliver() == IRQ_HANDLED && tx_n == 256);	/* FIFO full, 744 in the buffer */
	assert(s3c24xx_serial_suspend(&dev) == 0 && uart.tx_enabled && tx_n == 256);
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	deep_reset(0);						/* the FIFO's 256 bytes */
	assert(s3c24xx_serial_resume_noirq(&dev) == 0);
	assert(!(mmio[S3C64XX_UINTM] & S3C64XX_UINTM_TXD_MSK));
	assert(s3c24xx_serial_resume(&dev) == 0 && uart.tx_enabled && !nerr);
	sent = 0;
	while (uart.tx_enabled) {
		while (tx_n)
			hw_tick();
		hw_event(S3C64XX_UINTM_TXD_MSK);
		assert(deliver() == IRQ_HANDLED);
		assert(++sent < 100);
	}
	while (tx_n || tx_shift)
		hw_tick();
	assert(tx_sent == 1000 - 256);
	cases++;

	/*
	 * 11. a live tty with a restore still pending at resume whose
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
	assert(mmio[S3C2410_UBRDIV] == 0x21 && mmio[S3C64XX_UINTM] == 0xe);
	cases++;

	/*
	 * 12. a live tty whose context held (s2idle-like) but whose IRQ mask
	 * write was lost: the failed restore masks every source. s2idle: a
	 * deep suspend_noirq also clears UCON (wake31-a fix2).
	 */
	opened();
	dev.may_wakeup = true;
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	assert(s3c24xx_serial_suspend(&dev) == 0);
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	mmio[S3C64XX_UINTM] = 0;
	lost_reg = S3C64XX_UINTM;
	assert(s3c24xx_serial_resume_noirq(&dev) == -EIO);
	assert(mmio[S3C64XX_UINTM] == 0xf && irq_depth == 1 && lost_reg == -1);
	pm_suspend_target_state = PM_SUSPEND_MEM;
	cases++;

	/*
	 * 13. (fix3, Sol R6-2) an empty TX FIFO is not an empty transmitter:
	 * tx_empty (serial core's drain) waits for the shift register.
	 */
	opened();
	{
		unsigned long flags;

		queue_tx(3);
		uart_port_lock_irqsave(&uart.port, &flags);
		s3c24xx_serial_start_tx(&uart.port);
		uart_port_unlock_irqrestore(&uart.port, flags);
		hw_event(S3C64XX_UINTM_TXD_MSK);
		assert(deliver() == IRQ_HANDLED && tx_n == 3);
		line_frame();
		line_frame();
		line_frame();
		assert(!tx_n && tx_shift && tx_sent == 2);
		assert(s3c24xx_serial_tx_empty(&uart.port) == 0);
		line_frame();
		assert(!tx_shift && tx_sent == 3);
		assert(s3c24xx_serial_tx_empty(&uart.port) == TIOCSER_TEMT);
	}
	cases++;

	/*
	 * 14. (fix3, Sol R6-3) a console with no_console_suspend keeps its
	 * clocks: it prints in s2idle between the noirq save and restore, and
	 * in a deep cycle until SYS_SLEEP (wake31-a fix3: suspend_noirq leaves
	 * a console's UCON alone); from SYS_SLEEP to the restore it touches
	 * nothing; after the restore it prints again.
	 */
	opened();
	console_port = true;
	console_suspend_enabled = false;
	cons_uart = &uart.port;
	pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
	slept = false;
	assert(s3c24xx_serial_suspend(&dev) == 0 && irq_requested && uart.pm_clocks_on);
	assert(exynos9810_uart_suspend_noirq(&dev) == 0 && uart.context_saved);
	before = tx_n + tx_shift + tx_sent;
	s3c24xx_serial_console_write(NULL, "s2", 2);
	assert(tx_n + tx_shift + tx_sent == before + 2);
	assert(s3c24xx_serial_resume_noirq(&dev) == 0 && !uart.context_saved);
	assert(s3c24xx_serial_resume(&dev) == 0);
	pm_suspend_target_state = PM_SUSPEND_MEM;	/* deep */
	assert(s3c24xx_serial_suspend(&dev) == 0);
	assert(exynos9810_uart_suspend_noirq(&dev) == 0);
	before = tx_n + tx_shift + tx_sent;
	s3c24xx_serial_console_write(NULL, "d1", 2);	/* before .enter */
	assert(tx_n + tx_shift + tx_sent == before + 2);
	slept = true;
	deep_reset(0);
	mmio_ops = 0;
	s3c24xx_serial_console_write(NULL, "lost", 4);
	assert(!mmio_ops);
	assert(s3c24xx_serial_resume_noirq(&dev) == 0 && !uart.context_saved);
	assert(mmio[S3C2410_UCON] == uart.context[5]);
	before = tx_n + tx_shift + tx_sent;
	s3c24xx_serial_console_write(NULL, "d2", 2);
	assert(tx_n + tx_shift + tx_sent == before + 2);
	assert(s3c24xx_serial_resume(&dev) == 0 && !uart.failed && !nerr);
	cases++;

	/*
	 * 15. (fix3, Sol R6-5) set_termios reads the line back: a lost UBRDIV
	 * write fails the port (every source masked, -EIO, hangup, the line
	 * after the lock); the reopen reinitialises and sets the line.
	 */
	opened();
	mmio[S3C2410_UBRDIV] = 0;
	lost_reg = S3C2410_UBRDIV;
	s3c24xx_serial_set_termios(&uart.port, &model_termios, NULL);
	assert(uart.failed && mmio[S3C64XX_UINTM] == 0xf && tty.hangups == 1);
	assert(nerr == 1 && find("UART line setup does not read back (ULCON 0x3 UBRDIV 0x21)"));
	mmio_ops = 0;
	{
		unsigned long flags;

		queue_tx(3);
		uart_port_lock_irqsave(&uart.port, &flags);
		s3c24xx_serial_start_tx(&uart.port);
		uart_port_unlock_irqrestore(&uart.port, flags);
		assert(!mmio_ops);
	}
	uart_hangup_close(&uart.port);
	assert(uart_open(&uart.port) == 0 && !uart.failed && mmio[S3C2410_UBRDIV] == 0x21);
	cases++;

	/*
	 * 16. (simplify, Sol R7) startup reads back what it writes last: a lost
	 * UFCON (the RX trigger), UCON (enable_rx_pio()) or UINTM (the RX
	 * unmask) write fails the open with -EIO: every source masked, the IRQ
	 * freed, the line after the lock. The reopen reinitialises the port;
	 * when that reopen loses its own final UFCON write (the reinit's two
	 * land), it fails too, and the next one works.
	 */
	{
		static const unsigned int lost[] = { S3C2410_UFCON, S3C2410_UCON, S3C64XX_UINTM };
		/* UINTM: clear_pending's and startup's 0xf land, the unmask is lost */
		static const unsigned int skip[] = { 0, 0, 2 };

		for (i = 0; i < ARRAY_SIZE(lost); i++) {
			fresh();
			lost_reg = lost[i];
			lost_skip = skip[i];
			assert(uart_open(&uart.port) == -EIO && lost_reg == -1);
			assert(requests == 1 && !irq_requested && uart.failed && !uart.rx_enabled);
			assert(mmio[S3C64XX_UINTM] == 0xf && !mmio[S3C64XX_UINTP]);
			assert(nerr == 1 && find("do not read back (UFCON written"));
			assert(!state.port.initialized);
			uart_change_pm(&state, UART_PM_STATE_OFF);
			assert(!pclk.on && !baudclk.on);
			if (i == 0) {
				lost_reg = S3C2410_UFCON;
				lost_skip = 2;
				assert(uart_open(&uart.port) == -EIO && lost_reg == -1);
				assert(uart.failed && !irq_requested && nerr == 2);
				uart_change_pm(&state, UART_PM_STATE_OFF);
			}
			assert(uart_open(&uart.port) == 0 && irq_requested && !uart.failed);
			assert(find("UART reinitialised after a failure"));
			assert(mmio[S3C64XX_UINTM] == 0xe && (mmio[S3C2410_UCON] & 0x83) == 0x81);
			assert((mmio[S3C2410_UFCON] & ~S3C2410_UFCON_RESETBOTH) ==
			       (S5PV210_UFCON_DEFAULT | S5PV210_UFCON_RXTRIG8));
			hw_rx(3);
			hw_event(S3C64XX_UINTM_RXD_MSK);
			before = rx_delivered;
			assert(deliver() == IRQ_HANDLED && rx_delivered == before + 3);
		}
		/* a healthy open reads back fine (every case above starts with one) */
		opened();
		assert(!nerr && !uart.failed);
	}
	cases++;

	/*
	 * 17. (wake31-a fix3, Sol R2-1/2) the USI wrapper (the real
	 * exynos_usi_suspend_noirq()) stops a UART block's clock request
	 * (wakeclr-a, sleep-1.md 24.7: USI_OPTION <- 0x4, CLKSTOP_ON alone, as
	 * 4.9's exynos_usi_stop(); one line with the read back; the real
	 * exynos_usi_resume_noirq() puts bit 0 back, so 0x3 again after an
	 * abort or a SYS_SLEEP reset) in a deep suspend only after the
	 * port's suspend_noirq of the same suspend said it may. A console port
	 * in a deep suspend is untouched (UCON, UINTM, no line) and prints, and
	 * its wrapper keeps CLKREQ_ON. A plain port's wrapper is stopped, and a
	 * failed port's too (as in fix2). s2idle stops nothing. A report is
	 * taken once, and a report left by an aborted suspend is replaced by
	 * the port's next suspend_noirq. A parent that is not a USI wrapper is
	 * never written.
	 */
	{
		static const struct exynos_usi_variant usi9810 = { .num_clks = 2, .sleep_stop_uart = true };
		static struct exynos_usi usi, other_usi;
		static struct device usi_dev, other_dev;
		const u32 opt_on = 0x3, opt_stopped = 0x4;	/* 4.9's stop value (24.7; was 0x5) */
		u32 ucon, uintm;

#define USI_OPT usi_mmio[USI_OPTION / 4]
#define USI_SETUP() do { \
	usi = (struct exynos_usi){ .regs = (char *)usi_mmio, .clks = usi_clks, \
		.mode = USI_V2_UART, .clkreq_on = true, .data = &usi9810 }; \
	usi_dev = (struct device){ .driver = &exynos_usi_driver.driver, .drvdata = &usi }; \
	dev.parent = &usi_dev; USI_OPT = opt_on; usi_writes = 0; usi_configures = 0; usi_hold = 0; \
} while (0)

		/* a console port, deep: untouched, prints, wrapper kept */
		opened();
		console_port = true;
		console_suspend_enabled = false;
		cons_uart = &uart.port;
		slept = false;
		USI_SETUP();
		assert(s3c24xx_serial_suspend(&dev) == 0);
		ucon = mmio[S3C2410_UCON];
		uintm = mmio[S3C64XX_UINTM];
		assert(ucon & 0x5);
		assert(exynos9810_uart_suspend_noirq(&dev) == 0 && uart.context_saved);
		assert(mmio[S3C2410_UCON] == ucon && mmio[S3C64XX_UINTM] == uintm);
		assert(!find("UART deep suspend") && !usi.uart_may_stop);
		assert(exynos_usi_suspend_noirq(&usi_dev) == 0);
		assert(USI_OPT == opt_on && !usi_writes && !usi_clks[0].on && !usi_clks[1].on);
		assert(!find("USI deep stop") && !usi.option_restore);
		assert(exynos_usi_resume_noirq(&usi_dev) == 0);
		assert(USI_OPT == opt_on && usi_configures == 1 && usi_writes == 1);
		before = tx_n + tx_shift + tx_sent;
		s3c24xx_serial_console_write(NULL, "c1", 2);
		assert(tx_n + tx_shift + tx_sent == before + 2);
		assert(s3c24xx_serial_resume_noirq(&dev) == 0 && !uart.context_saved);
		assert(s3c24xx_serial_resume(&dev) == 0 && !uart.failed && !nerr);

		/* a plain port, deep: masked and cleared, the wrapper stops; once */
		opened();
		USI_SETUP();
		assert(s3c24xx_serial_suspend(&dev) == 0);
		assert(exynos9810_uart_suspend_noirq(&dev) == 0 && usi.uart_may_stop);
		assert(!(mmio[S3C2410_UCON] & 0x5) && mmio[S3C64XX_UINTM] == 0xf);
		assert(find("UART deep suspend: UCON"));
		assert(exynos_usi_suspend_noirq(&usi_dev) == 0);
		assert(USI_OPT == opt_stopped && usi_writes == 1 && !usi.uart_may_stop);
		assert(find("USI deep stop: USI_OPTION 0x3 -> 0x4 (CLKSTOP_ON only, as 4.9), read back 0x4"));
		assert(usi.option_restore == 0x1);
		assert(!usi_clks[0].on && !usi_clks[1].on);
		/* aborted (no SYS_SLEEP): bit 0 back, then configure: 0x3 */
		assert(exynos_usi_resume_noirq(&usi_dev) == 0);
		assert(USI_OPT == opt_on && usi_configures == 1 && usi_writes == 3 && !usi.option_restore);
		assert(!usi_clks[0].on && !usi_clks[1].on);
		assert(s3c24xx_serial_resume_noirq(&dev) == 0);
		assert(s3c24xx_serial_resume(&dev) == 0 && !uart.failed);
		assert(exynos_usi_suspend_noirq(&usi_dev) == 0 && USI_OPT == opt_on);

		/* SYS_SLEEP reset the block (USI_OPTION 0): resume brings 0x3 back */
		opened();
		USI_SETUP();
		assert(s3c24xx_serial_suspend(&dev) == 0);
		assert(exynos9810_uart_suspend_noirq(&dev) == 0 && usi.uart_may_stop);
		assert(exynos_usi_suspend_noirq(&usi_dev) == 0 && USI_OPT == opt_stopped);
		USI_OPT = 0;
		assert(exynos_usi_resume_noirq(&usi_dev) == 0);
		assert(USI_OPT == opt_on && usi_configures == 1 && !usi.option_restore);
		assert(s3c24xx_serial_resume_noirq(&dev) == 0);
		assert(s3c24xx_serial_resume(&dev) == 0 && !uart.failed);

		/* a stop that does not hold (CLKREQ_ON stays): the line shows the read back */
		opened();
		USI_SETUP();
		usi_hold = 0x2;
		assert(s3c24xx_serial_suspend(&dev) == 0);
		assert(exynos9810_uart_suspend_noirq(&dev) == 0 && usi.uart_may_stop);
		assert(exynos_usi_suspend_noirq(&usi_dev) == 0 && USI_OPT == 0x6);
		assert(find("USI deep stop: USI_OPTION 0x3 -> 0x4 (CLKSTOP_ON only, as 4.9), read back 0x6"));
		usi_hold = 0;
		assert(exynos_usi_resume_noirq(&usi_dev) == 0 && USI_OPT == opt_on);
		assert(s3c24xx_serial_resume_noirq(&dev) == 0);
		assert(s3c24xx_serial_resume(&dev) == 0 && !uart.failed);

		/* bit 0 already clear (4.9's 0x2): nothing to put back, configure only */
		opened();
		USI_SETUP();
		USI_OPT = 0x2;
		assert(s3c24xx_serial_suspend(&dev) == 0);
		assert(exynos9810_uart_suspend_noirq(&dev) == 0 && usi.uart_may_stop);
		assert(exynos_usi_suspend_noirq(&usi_dev) == 0 && USI_OPT == opt_stopped);
		assert(find("USI_OPTION 0x2 -> 0x4") && !usi.option_restore);
		assert(exynos_usi_resume_noirq(&usi_dev) == 0);
		assert(USI_OPT == 0x2 && usi_writes == 2 && usi_configures == 1);
		assert(s3c24xx_serial_resume_noirq(&dev) == 0);
		assert(s3c24xx_serial_resume(&dev) == 0 && !uart.failed);

		/* s2idle: the port reports nothing, the wrapper stops nothing */
		opened();
		USI_SETUP();
		pm_suspend_target_state = PM_SUSPEND_TO_IDLE;
		usi.uart_may_stop = true;	/* left by an earlier aborted suspend */
		assert(s3c24xx_serial_suspend(&dev) == 0);
		assert(exynos9810_uart_suspend_noirq(&dev) == 0 && !usi.uart_may_stop);
		assert(exynos_usi_suspend_noirq(&usi_dev) == 0 && USI_OPT == opt_on && !usi_writes);
		assert(!find("USI deep stop") && !usi.option_restore);
		assert(s3c24xx_serial_resume_noirq(&dev) == 0);
		assert(s3c24xx_serial_resume(&dev) == 0);
		pm_suspend_target_state = PM_SUSPEND_MEM;

		/*
		 * an aborted deep suspend (a later device failed before the
		 * wrapper's suspend_noirq) leaves the report; the console's next
		 * deep suspend_noirq replaces it
		 */
		opened();
		USI_SETUP();
		assert(s3c24xx_serial_suspend(&dev) == 0);
		assert(exynos9810_uart_suspend_noirq(&dev) == 0 && usi.uart_may_stop);
		assert(s3c24xx_serial_resume_noirq(&dev) == 0);	/* the abort */
		assert(s3c24xx_serial_resume(&dev) == 0);
		console_port = true;
		assert(exynos9810_uart_suspend_noirq(&dev) == 0 && !usi.uart_may_stop);
		assert(exynos_usi_suspend_noirq(&usi_dev) == 0 && USI_OPT == opt_on && !usi_writes);
		assert(s3c24xx_serial_resume_noirq(&dev) == 0);
		console_port = false;

		/* a failed port (saves and writes nothing): its wrapper stops, as in fix2 */
		USI_SETUP();
		uart.failed = true;
		ucon = mmio[S3C2410_UCON];
		assert(exynos9810_uart_suspend_noirq(&dev) == 0 && usi.uart_may_stop);
		assert(!uart.context_saved && mmio[S3C2410_UCON] == ucon);
		assert(exynos_usi_suspend_noirq(&usi_dev) == 0 && USI_OPT == opt_stopped);
		uart.failed = false;

		/* a parent that is not a USI wrapper: never written */
		opened();
		other_usi = (struct exynos_usi){ 0 };
		other_dev = (struct device){ .driver = &other_driver.driver, .drvdata = &other_usi };
		dev.parent = &other_dev;
		assert(s3c24xx_serial_suspend(&dev) == 0);
		assert(exynos9810_uart_suspend_noirq(&dev) == 0 && !other_usi.uart_may_stop);
		assert(s3c24xx_serial_resume_noirq(&dev) == 0);
#undef USI_SETUP
#undef USI_OPT
	}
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
