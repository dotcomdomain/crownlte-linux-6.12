// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte hw5: the one owner of the PCAL6524 GPIO expander at 0x22 on
 * hsi2c@10930000 (Documentation/crownlte/hardware-5.md).
 *
 * The expander drives BT_REG_ON (P0_7), NFC FIRM (P1_1), NFC VEN (P1_3), the
 * wireless charging enable and the DP switch, among others. Until hw5 the
 * Bluetooth driver was its only writer and carried the safety logic below
 * for P0_7; it moved here unchanged in substance and generalised from "bit 7
 * of port 0" to an allowlist of pins (DT samsung,exp-pins), so Bluetooth and
 * NFC are consumers of one owner and there is no second writer:
 *  - no gpiochip: nothing else (userspace included) can drive a pin;
 *  - a consumer claims each pin it drives, exclusively, by name;
 *  - the only writes are output port N and configuration port N of a
 *    claimed pin, one bit, read-modify-write, each read back;
 *  - before and after every write every readable register is re-read and
 *    compared with the probe baseline (expected output/configuration for
 *    the ports), and every allowlisted output pin must read the level it
 *    drives; any failed read or difference latches the expander "unsafe"
 *    (no further writes until reboot);
 *  - write transfer errors are rate-limited: one per 10 min is tolerated,
 *    the next one holds every write back for 30 s doubling to 5 min (never
 *    a per-boot end); the pin of a failed transfer is "uncertain" until a
 *    later validated read or write settles it;
 *  - at probe nothing is written; an allowlisted pin with inverted input
 *    polarity, an open-drain port or (as an output) a level that differs from
 *    its output is refused (that pin only).
 */

#include <linux/bitops.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>

#include <soc/samsung/crownlte_backoff.h>
#include <soc/samsung/crownlte_pcal6524.h>

/* PCAL6524 registers (4.9 include/linux/i2c/pcal6524.h + NXP datasheet) */
#define PCAL_IN0		0x00
#define PCAL_OUT0		0x04
#define PCAL_POL0		0x08
#define PCAL_CFG0		0x0c	/* 1 = input */
#define PCAL_OUT_CFG		0x5c	/* bit n: port n open-drain */
#define PCAL_NPORTS		3
#define PCAL_NPINS		24

#define EXP_XFER_ERR_BURST		1
#define EXP_XFER_ERR_WINDOW_MS		600000
#define EXP_XFER_ERR_BACKOFF_MS		30000
#define EXP_XFER_ERR_BACKOFF_MAX_MS	300000

struct pcal_dump_group {
	const char *name;
	u8 reg;
	u8 n;
	bool volatile_reg;	/* changes on its own: not compared */
};

/*
 * Every readable PCAL6524 register (interrupt clear 0x68-0x6a is write-only
 * and skipped). Reads have no side effects except that reading the input
 * ports clears a pending expander interrupt, which nothing uses on 6.12.
 * All of them answered on hardware (B1-read, 2026-11-07). Every one is
 * mandatory: a failed read is a transfer error.
 */
static const struct pcal_dump_group pcal_groups[] = {
	{ "in",		0x00, 3, true },
	{ "out",	0x04, 3, false },
	{ "pol",	0x08, 3, false },
	{ "cfg",	0x0c, 3, false },
	{ "drv",	0x40, 6, false },
	{ "latch",	0x48, 3, false },
	{ "pull_en",	0x4c, 3, false },
	{ "pull_sel",	0x50, 3, false },
	{ "int_mask",	0x54, 3, false },
	{ "int_stat",	0x58, 3, true },
	{ "out_cfg",	0x5c, 1, false },
	{ "int_edge",	0x60, 6, false },
	{ "in_stat",	0x6c, 3, true },
	{ "out_indcfg",	0x70, 3, false },
	{ "debounce",	0x74, 3, false },
};
#define PCAL_DUMP_BYTES		49	/* sum of pcal_groups[].n */
#define PCAL_LAST_BASE_GROUP	3	/* first dump line ends with "cfg" */

struct pcal_dump {
	bool valid;
	int err;
	int err_reg;		/* register whose read failed, -1: none */
	u8 v[PCAL_DUMP_BYTES];
};

struct crownlte_exp {
	struct device *dev;
	struct i2c_client *client;
	struct mutex lock;		/* every access */
	bool unsafe;			/* latched: never write again */
	unsigned int write_errors;
	struct crownlte_backoff xfer_rl;
	struct pcal_dump baseline;	/* at probe */
	u8 out[PCAL_NPORTS], cfg[PCAL_NPORTS];	/* expected */
	u8 uncertain[PCAL_NPORTS];	/* a write may or may not have landed */
	u8 allowed[PCAL_NPORTS];
	u8 refused[PCAL_NPORTS];
	const char *pin_name[PCAL_NPINS];
	const char *claim[PCAL_NPINS];
};

static struct i2c_driver crownlte_exp_driver;
/* the one expander's owner state, published at the end of its probe */
static struct crownlte_exp *crownlte_exp_owner;

#define PORT(pin)	((pin) / 8)
#define PBIT(pin)	BIT((pin) % 8)

static const char *pin_label(struct crownlte_exp *e, unsigned int pin)
{
	return pin < PCAL_NPINS && e->pin_name[pin] ? e->pin_name[pin] : "?";
}

static int pcal_read(struct crownlte_exp *e, u8 reg, u8 *val)
{
	int ret = i2c_smbus_read_byte_data(e->client, reg);

	if (ret < 0)
		return ret;
	*val = ret;
	return 0;
}

static int pcal_dump_read(struct crownlte_exp *e, struct pcal_dump *d)
{
	unsigned int g, i, k = 0;
	bool all_same = true;
	int ret;

	memset(d, 0, sizeof(*d));
	d->err_reg = -1;
	for (g = 0; g < ARRAY_SIZE(pcal_groups); g++) {
		for (i = 0; i < pcal_groups[g].n; i++, k++) {
			ret = pcal_read(e, pcal_groups[g].reg + i, &d->v[k]);
			if (ret) {
				d->err = ret;
				d->err_reg = pcal_groups[g].reg + i;
				return ret;
			}
			if (k && d->v[k] != d->v[0])
				all_same = false;
		}
	}
	/* a stuck bus reads one constant; a live PCAL6524 never does */
	if (all_same) {
		d->err = -EIO;
		return -EIO;
	}
	d->valid = true;
	return 0;
}

static void pcal_dump_print(struct crownlte_exp *e, const char *tag,
			    const struct pcal_dump *d)
{
	char line[256];
	unsigned int g, i, k = 0;
	int n = 0;

	if (!d->valid) {
		if (!d->err)
			dev_info(e->dev, "%s exp dump not taken\n", tag);
		else if (d->err_reg >= 0)
			dev_info(e->dev, "%s exp dump failed: reg 0x%02x read error %d\n",
				 tag, d->err_reg, d->err);
		else
			dev_info(e->dev, "%s exp dump failed: %d (all registers read one value)\n",
				 tag, d->err);
		return;
	}
	for (g = 0; g < ARRAY_SIZE(pcal_groups); g++) {
		n += scnprintf(line + n, sizeof(line) - n, " %s=",
			       pcal_groups[g].name);
		for (i = 0; i < pcal_groups[g].n; i++, k++)
			n += scnprintf(line + n, sizeof(line) - n,
				       "%s%02x", i ? "," : "", d->v[k]);
		if (g == PCAL_LAST_BASE_GROUP || g == ARRAY_SIZE(pcal_groups) - 1) {
			dev_info(e->dev, "%s exp%s\n", tag, line);
			n = 0;
		}
	}
}

static int pcal_dump_index(u8 reg)
{
	unsigned int g, k = 0;

	for (g = 0; g < ARRAY_SIZE(pcal_groups); g++) {
		if (reg >= pcal_groups[g].reg &&
		    reg < pcal_groups[g].reg + pcal_groups[g].n)
			return k + reg - pcal_groups[g].reg;
		k += pcal_groups[g].n;
	}
	return 0;
}

static u8 pcal_dump_reg(const struct pcal_dump *d, u8 reg)
{
	return d->v[pcal_dump_index(reg)];
}

static void exp_set_unsafe(struct crownlte_exp *e, const char *why, int err)
{
	if (!e->unsafe)
		dev_err(e->dev, "expander UNSAFE (%s, %d): no further expander writes until reboot\n",
			why, err);
	e->unsafe = true;
}

/*
 * Compare a dump with what the expander must hold: the probe baseline for
 * every non-volatile register, the expected value for the output and
 * configuration ports (uncertain bits ignored). Prints each difference.
 */
static int pcal_dump_compare(struct crownlte_exp *e, const char *tag,
			     const struct pcal_dump *d)
{
	unsigned int g, i, k = 0, p;
	int diffs = 0;

	for (g = 0; g < ARRAY_SIZE(pcal_groups); g++) {
		for (i = 0; i < pcal_groups[g].n; i++, k++) {
			u8 ref = e->baseline.v[k], mask = 0xff;

			if (pcal_groups[g].volatile_reg)
				continue;
			for (p = 0; p < PCAL_NPORTS; p++) {
				if (k == pcal_dump_index(PCAL_OUT0 + p)) {
					ref = e->out[p];
					mask = ~e->uncertain[p];
				}
				if (k == pcal_dump_index(PCAL_CFG0 + p)) {
					ref = e->cfg[p];
					mask = ~e->uncertain[p];
				}
			}
			if ((d->v[k] ^ ref) & mask) {
				dev_err(e->dev, "%s exp CHANGED %s[%u] expected=%02x now=%02x%s\n",
					tag, pcal_groups[g].name, i, ref, d->v[k],
					mask != 0xff ? " (uncertain bits ignored)" : "");
				diffs++;
			}
		}
	}
	return diffs;
}

/*
 * The mandatory check before and after every write: our driver bound,
 * every register readable, every non-volatile register as expected, and
 * every allowlisted output pin (uncertain ones too) at the level its output
 * latch drives. Any
 * failure latches unsafe. @tag: print the dump; failures always print it.
 */
static int exp_validate(struct crownlte_exp *e, const char *tag, struct pcal_dump *d)
{
	const char *t = tag ?: "expander check:";
	unsigned int pin;
	int ret, diffs;

	memset(d, 0, sizeof(*d));
	if (e->unsafe) {
		dev_err(e->dev, "%s expander is latched unsafe, not touching it\n", t);
		return -EIO;
	}
	if (!e->baseline.valid) {
		exp_set_unsafe(e, "no valid probe baseline", -ENODATA);
		return -EIO;
	}
	ret = pcal_dump_read(e, d);
	if (tag || ret)
		pcal_dump_print(e, t, d);
	if (ret) {
		exp_set_unsafe(e, "register read failed", ret);
		return ret;
	}
	diffs = pcal_dump_compare(e, t, d);
	for (pin = 0; pin < PCAL_NPINS; pin++) {
		u8 p = PORT(pin), b = PBIT(pin);
		u8 in = pcal_dump_reg(d, PCAL_IN0 + p);
		u8 out = pcal_dump_reg(d, PCAL_OUT0 + p);
		u8 cfg = pcal_dump_reg(d, PCAL_CFG0 + p);

		/*
		 * The physical level against the actual output latch of the
		 * dump, uncertain pins included (hw5 r1 S2): a write that may
		 * or may not have landed changes which level is expected, not
		 * whether the pin follows its latch.
		 */
		if (!(e->allowed[p] & b) || (e->refused[p] & b) || (cfg & b))
			continue;
		if ((in ^ out) & b) {
			dev_err(e->dev, "%s P%u_%u (%s) driven %d but reads %d\n",
				t, p, pin % 8, pin_label(e, pin), !!(out & b), !!(in & b));
			diffs++;
		}
	}
	if (diffs) {
		if (!tag)
			pcal_dump_print(e, t, d);
		exp_set_unsafe(e, "registers differ from the baseline", -EIO);
		return -EIO;
	}
	return 0;
}

/*
 * Write @reg = @val, which differs from @old only in @bit, and read it back.
 * A readback that fails or differs latches unsafe. A failed write transfer
 * returns the I2C error with *@xfer set.
 */
static int exp_write_bit(struct crownlte_exp *e, u8 reg, u8 bit, u8 old, u8 val,
			 bool *xfer)
{
	u8 rb;
	int ret;

	*xfer = false;
	if ((old ^ val) & ~bit) {
		exp_set_unsafe(e, "internal: write would change more than one bit", -EINVAL);
		return -EINVAL;
	}
	if (old == val)
		return 0;
	ret = i2c_smbus_write_byte_data(e->client, reg, val);
	if (ret) {
		dev_err(e->dev, "write reg 0x%02x %02x->%02x failed: %d\n",
			reg, old, val, ret);
		*xfer = true;
		return ret;
	}
	ret = pcal_read(e, reg, &rb);
	if (ret) {
		exp_set_unsafe(e, "readback failed", ret);
		return ret;
	}
	if (rb != val) {
		dev_err(e->dev, "reg 0x%02x wrote %02x, reads %02x\n", reg, val, rb);
		exp_set_unsafe(e, "readback differs", -EIO);
		return -EIO;
	}
	return 0;
}

static bool exp_pin_ok(struct crownlte_exp *e, unsigned int pin)
{
	return pin < PCAL_NPINS && (e->allowed[PORT(pin)] & PBIT(pin)) &&
	       !(e->refused[PORT(pin)] & PBIT(pin));
}

/*
 * crownlte_exp_set() - drive one claimed pin: @level is the output level,
 * @dir also makes it an output (else the direction is kept), @tag prints
 * the before/after dumps with this prefix (self-tests), @pre_write(@ctx)
 * is called (lock held) right before the first register write.
 *
 * Validates first (no write at all if that fails), marks the pin uncertain,
 * writes output port then configuration port (as the 4.9 pcal6524 driver
 * did), validates again. Only a validated result clears "uncertain".
 * No rollback writes. Return: 0, -EBUSY (writes held back after transfer
 * errors), -EPERM (pin not claimed/allowed), -EIO (unsafe) or an I2C error.
 */
int crownlte_exp_set(struct crownlte_exp *e, unsigned int pin, bool level,
		     enum crownlte_exp_dir dir, const char *tag,
		     void (*pre_write)(void *ctx), void *ctx)
{
	char pre[64], post[64];
	struct pcal_dump d;
	unsigned long long left;
	bool xfer = false, engaged;
	u8 p, b, out, cfg, want_out, want_cfg;
	int ret;

	if (!exp_pin_ok(e, pin) || !e->claim[pin])
		return -EPERM;
	p = PORT(pin);
	b = PBIT(pin);
	if (tag) {
		snprintf(pre, sizeof(pre), "%s before %s=%d", tag, pin_label(e, pin), level);
		snprintf(post, sizeof(post), "%s after %s=%d", tag, pin_label(e, pin), level);
	}
	mutex_lock(&e->lock);
	left = crownlte_backoff_left(&e->xfer_rl, ktime_get_boottime_ns() / NSEC_PER_MSEC);
	if (left) {
		dev_err_ratelimited(e->dev, "writes held back after write transfer errors: %llu s left (%s)\n",
				    (left + 999) / 1000, pin_label(e, pin));
		ret = -EBUSY;
		goto out;
	}
	ret = exp_validate(e, tag ? pre : NULL, &d);
	if (ret)
		goto out;
	out = pcal_dump_reg(&d, PCAL_OUT0 + p);
	cfg = pcal_dump_reg(&d, PCAL_CFG0 + p);
	want_out = level ? out | b : out & ~b;
	want_cfg = dir == CROWNLTE_EXP_DIR_OUTPUT ? cfg & ~b : cfg;

	if (want_out != out || want_cfg != cfg) {
		e->uncertain[p] |= b;
		if (pre_write)
			pre_write(ctx);
		ret = exp_write_bit(e, PCAL_OUT0 + p, b, out, want_out, &xfer);
		if (!ret)
			ret = exp_write_bit(e, PCAL_CFG0 + p, b, cfg, want_cfg, &xfer);
		if (ret) {
			if (xfer) {
				e->write_errors++;
				left = crownlte_backoff_take(&e->xfer_rl,
							     ktime_get_boottime_ns() / NSEC_PER_MSEC,
							     &engaged);
				if (engaged)
					dev_err(e->dev, "%u write transfer errors this boot, more than %d in %d s: writes held back for %llu s\n",
						e->write_errors, EXP_XFER_ERR_BURST,
						EXP_XFER_ERR_WINDOW_MS / 1000, left / 1000);
				if (!e->unsafe)
					exp_validate(e, "after failed write", &d);
			}
			goto out;
		}
		e->out[p] = want_out;
		e->cfg[p] = want_cfg;
		e->uncertain[p] &= ~b;
		ret = exp_validate(e, tag ? post : NULL, &d);
		if (ret)
			goto out;
	}
	/*
	 * Nothing written (the pre-write validation above read the actual
	 * latch and checked the pin level against it, uncertain or not), or
	 * written and validated: the pin is settled.
	 */
	e->out[p] = want_out;
	e->cfg[p] = want_cfg;
	e->uncertain[p] &= ~b;
out:
	mutex_unlock(&e->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(crownlte_exp_set);

/* the current input level of a pin (input port read only) */
int crownlte_exp_read_level(struct crownlte_exp *e, unsigned int pin, bool *level)
{
	u8 v;
	int ret;

	if (pin >= PCAL_NPINS)
		return -EINVAL;
	mutex_lock(&e->lock);
	ret = pcal_read(e, PCAL_IN0 + PORT(pin), &v);
	mutex_unlock(&e->lock);
	if (!ret)
		*level = !!(v & PBIT(pin));
	return ret;
}
EXPORT_SYMBOL_GPL(crownlte_exp_read_level);

/* read-only validation; with @tag the probe and the current dumps are printed */
int crownlte_exp_check(struct crownlte_exp *e, const char *tag)
{
	struct pcal_dump d;
	char t[64];
	int ret;

	mutex_lock(&e->lock);
	if (tag) {
		dev_info(e->dev, "%s expander %s addr 0x%02x baseline=%s unsafe=%d write_errors=%u\n",
			 tag, dev_name(&e->client->dev), e->client->addr,
			 e->baseline.valid ? "ok" : "MISSING", e->unsafe, e->write_errors);
		snprintf(t, sizeof(t), "%s probe", tag);
		pcal_dump_print(e, t, &e->baseline);
		snprintf(t, sizeof(t), "%s now", tag);
	}
	ret = exp_validate(e, tag ? t : NULL, &d);
	mutex_unlock(&e->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(crownlte_exp_check);

void crownlte_exp_pin_info(struct crownlte_exp *e, unsigned int pin,
			   struct crownlte_exp_pin_info *info)
{
	u8 p = PORT(pin), b = PBIT(pin);

	memset(info, 0, sizeof(*info));
	if (pin >= PCAL_NPINS) {
		info->refused = true;
		return;
	}
	mutex_lock(&e->lock);
	info->unsafe = e->unsafe;
	info->refused = !exp_pin_ok(e, pin);
	info->usable = !info->unsafe && !info->refused;
	info->uncertain = !!(e->uncertain[p] & b);
	info->output = !(e->cfg[p] & b);
	info->out = !!(e->out[p] & b);
	info->in_at_probe = e->baseline.valid &&
			    (pcal_dump_reg(&e->baseline, PCAL_IN0 + p) & b);
	mutex_unlock(&e->lock);
}
EXPORT_SYMBOL_GPL(crownlte_exp_pin_info);

int crownlte_exp_claim(struct crownlte_exp *e, unsigned int pin, const char *who)
{
	int ret = 0;

	if (pin >= PCAL_NPINS || !(e->allowed[PORT(pin)] & PBIT(pin))) {
		dev_err(e->dev, "%s: pin %u is not allowlisted\n", who, pin);
		return -EPERM;
	}
	mutex_lock(&e->lock);
	if (e->claim[pin] && strcmp(e->claim[pin], who)) {
		dev_err(e->dev, "%s: pin P%u_%u (%s) already claimed by %s\n",
			who, PORT(pin), pin % 8, pin_label(e, pin), e->claim[pin]);
		ret = -EBUSY;
	} else {
		e->claim[pin] = who;
	}
	mutex_unlock(&e->lock);
	if (!ret)
		dev_info(e->dev, "P%u_%u (%s) claimed by %s%s\n", PORT(pin), pin % 8,
			 pin_label(e, pin), who,
			 exp_pin_ok(e, pin) ? "" : " (pin refused at probe: no writes)");
	return ret;
}
EXPORT_SYMBOL_GPL(crownlte_exp_claim);

const char *crownlte_exp_name(struct crownlte_exp *e)
{
	return dev_name(&e->client->dev);
}
EXPORT_SYMBOL_GPL(crownlte_exp_name);

static void exp_put_client(void *data)
{
	put_device(data);
}

/* the owner of the expander referenced by @prop; -EPROBE_DEFER until bound */
struct crownlte_exp *devm_crownlte_exp_get(struct device *dev, const char *prop)
{
	struct device_node *np;
	struct i2c_client *client;
	struct crownlte_exp *e;
	int ret;

	np = of_parse_phandle(dev->of_node, prop, 0);
	if (!np)
		return ERR_PTR(-EINVAL);
	client = of_find_i2c_device_by_node(np);
	of_node_put(np);
	if (!client)
		return ERR_PTR(-EPROBE_DEFER);
	ret = devm_add_action_or_reset(dev, exp_put_client, &client->dev);
	if (ret)
		return ERR_PTR(ret);
	/*
	 * No device_lock() here (a consumer probe must not take the
	 * supplier's lock): dev.driver is set before the owner's probe runs,
	 * the owner publishes its state last (smp_store_release() below).
	 */
	if (READ_ONCE(client->dev.driver) != &crownlte_exp_driver.driver) {
		if (READ_ONCE(client->dev.driver)) {
			dev_err(dev, "expander %s is bound to another driver, not the owner\n",
				dev_name(&client->dev));
			return ERR_PTR(-EBUSY);
		}
		return ERR_PTR(-EPROBE_DEFER);
	}
	e = smp_load_acquire(&crownlte_exp_owner);
	if (!e || e->client != client)
		return ERR_PTR(-EPROBE_DEFER);
	if (!device_link_add(dev, &client->dev, DL_FLAG_AUTOREMOVE_CONSUMER))
		dev_warn(dev, "no device link to the expander owner\n");
	return e;
}
EXPORT_SYMBOL_GPL(devm_crownlte_exp_get);

static int crownlte_exp_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct crownlte_exp *e;
	u32 pins[PCAL_NPINS];
	const char *names[PCAL_NPINS];
	int n, nn, i;
	u8 pol, ocfg;

	e = devm_kzalloc(dev, sizeof(*e), GFP_KERNEL);
	if (!e)
		return -ENOMEM;
	e->dev = dev;
	e->client = client;
	mutex_init(&e->lock);
	e->xfer_rl = (struct crownlte_backoff)
		CROWNLTE_BACKOFF_INIT(EXP_XFER_ERR_BURST, EXP_XFER_ERR_WINDOW_MS,
				      EXP_XFER_ERR_BACKOFF_MS, EXP_XFER_ERR_BACKOFF_MAX_MS);

	n = of_property_read_variable_u32_array(dev->of_node, "samsung,exp-pins",
						pins, 1, PCAL_NPINS);
	if (n < 0)
		return dev_err_probe(dev, n, "samsung,exp-pins\n");
	nn = of_property_read_string_array(dev->of_node, "samsung,exp-pin-names",
					   names, PCAL_NPINS);
	for (i = 0; i < n; i++) {
		if (pins[i] >= PCAL_NPINS)
			return dev_err_probe(dev, -EINVAL, "pin %u\n", pins[i]);
		e->allowed[PORT(pins[i])] |= PBIT(pins[i]);
		e->pin_name[pins[i]] = i < nn ? names[i] : NULL;
	}

	/* read-only baseline; nothing is written at probe */
	if (pcal_dump_read(e, &e->baseline)) {
		if (e->baseline.err_reg >= 0)
			dev_err(dev, "reg 0x%02x unreadable (%d): no complete baseline, no writes\n",
				e->baseline.err_reg, e->baseline.err);
		else
			dev_err(dev, "reads one constant value (%d): no baseline, no writes\n",
				e->baseline.err);
		e->baseline.valid = false;
		exp_set_unsafe(e, "baseline incomplete at probe", e->baseline.err);
	} else {
		pcal_dump_print(e, "probe", &e->baseline);
		for (i = 0; i < PCAL_NPORTS; i++) {
			e->out[i] = pcal_dump_reg(&e->baseline, PCAL_OUT0 + i);
			e->cfg[i] = pcal_dump_reg(&e->baseline, PCAL_CFG0 + i);
		}
		ocfg = pcal_dump_reg(&e->baseline, PCAL_OUT_CFG);
		for (i = 0; i < PCAL_NPINS; i++) {
			u8 p = PORT(i), b = PBIT(i);
			u8 in = pcal_dump_reg(&e->baseline, PCAL_IN0 + p);
			const char *why = NULL;

			if (!(e->allowed[p] & b))
				continue;
			pol = pcal_dump_reg(&e->baseline, PCAL_POL0 + p);
			if (pol & b)
				why = "input polarity inverted";
			else if (ocfg & BIT(p))
				why = "port open-drain";
			else if (!(e->cfg[p] & b) && ((e->out[p] ^ in) & b))
				why = "driven level differs from the pin level";
			if (why) {
				e->refused[p] |= b;
				dev_err(dev, "P%u_%u (%s) refused at probe: %s\n", p, i % 8,
					pin_label(e, i), why);
			} else {
				dev_info(dev, "P%u_%u (%s) at probe: %s, out=%d, level=%d\n",
					 p, i % 8, pin_label(e, i),
					 (e->cfg[p] & b) ? "input" : "output",
					 !!(e->out[p] & b), !!(in & b));
			}
		}
	}
	i2c_set_clientdata(client, e);
	if (cmpxchg_release(&crownlte_exp_owner, NULL, e))
		return dev_err_probe(dev, -EBUSY, "a second PCAL6524 owner instance\n");
	dev_info(dev, "PCAL6524 owner: %d allowlisted pins, %s\n", n,
		 e->unsafe ? "UNSAFE (no writes)" : "baseline taken, nothing written");
	return 0;
}

static const struct of_device_id crownlte_exp_of_match[] = {
	{ .compatible = "samsung,crownlte-pcal6524" },
	{ }
};
MODULE_DEVICE_TABLE(of, crownlte_exp_of_match);

static struct i2c_driver crownlte_exp_driver = {
	.driver = {
		.name = "crownlte-pcal6524",
		.of_match_table = crownlte_exp_of_match,
		.suppress_bind_attrs = true,
	},
	.probe = crownlte_exp_probe,
};
module_i2c_driver(crownlte_exp_driver);

MODULE_DESCRIPTION("crownlte PCAL6524 expander owner (BT_REG_ON, NFC VEN/FIRM)");
MODULE_LICENSE("GPL");
