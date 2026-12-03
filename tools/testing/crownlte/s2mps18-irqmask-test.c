// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of include/linux/mfd/samsung/s2mps18-irqmask.h (int16-sleepu-r8):
 * the hardware read-backs seen on the phone confirm, every mismatch on an
 * implemented bit and every set unimplemented bit fails, non-mask registers
 * always fail, and for every register x value x read-back the predicate
 * equals its definition. Also: every value the ACPM policy allows
 * (acpm_mfd_irq_mask_write_ok(): INTSRC_MASK 0xff/0xfe, INT2M 0xff/0xfb,
 * INT1M..INT7M 0xff) is confirmable by exactly one read-back.
 */
#include <stdio.h>
#include "s2mps18-irqmask.h"

static int checks, fails;
#define T(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void)
{
	unsigned int reg, val, rb, n;

	/* the phone (r2..r7) */
	T(s2mps18_irqmask_readback_ok(1, 0x02, 0xff, 0x07));
	T(s2mps18_irqmask_readback_ok(1, 0x02, 0xfe, 0x06));
	T(s2mps18_irqmask_readback_ok(0, 0x0c, 0xff, 0x7f));
	T(s2mps18_irqmask_readback_ok(0, 0x07, 0xff, 0xff));
	T(s2mps18_irqmask_readback_ok(0, 0x08, 0xfb, 0xfb));
	T(s2mps18_irqmask_readback_ok(0, 0x0d, 0xff, 0xff));
	/* failures */
	T(!s2mps18_irqmask_readback_ok(1, 0x02, 0xff, 0x05));	/* bit 1 not set */
	T(!s2mps18_irqmask_readback_ok(1, 0x02, 0xff, 0x0f));	/* bit 3 reads 1 */
	T(!s2mps18_irqmask_readback_ok(1, 0x02, 0xfe, 0x07));	/* PMIC still masked */
	T(!s2mps18_irqmask_readback_ok(1, 0x02, 0xff, 0xff));	/* unimplemented bits read 1 */
	T(!s2mps18_irqmask_readback_ok(0, 0x0c, 0xff, 0xff));
	T(!s2mps18_irqmask_readback_ok(0, 0x0c, 0xff, 0x3f));
	T(!s2mps18_irqmask_readback_ok(0, 0x08, 0xfb, 0xff));	/* RTCA0 not unmasked */
	T(!s2mps18_irqmask_readback_ok(0, 0x07, 0xff, 0x7f));
	/* not mask registers */
	T(!s2mps18_irqmask_readback_ok(1, 0x01, 0xff, 0xff));
	T(!s2mps18_irqmask_readback_ok(0, 0x06, 0xff, 0xff));
	T(!s2mps18_irqmask_readback_ok(0, 0x0e, 0xff, 0xff));
	T(!s2mps18_irqmask_readback_ok(0, 0x10, 0x00, 0x00));
	T(s2mps18_irqmask_bits(1, 0x02) == 0x07 && s2mps18_irqmask_bits(0, 0x0c) == 0x7f &&
	  s2mps18_irqmask_bits(0, 0x0b) == 0xff && s2mps18_irqmask_bits(0, 0x0d) == 0xff);
	/* exhaustive: equals the definition */
	for (int top = 0; top < 2; top++)
		for (reg = 0; reg < 256; reg++) {
			unsigned char b = s2mps18_irqmask_bits(top, (unsigned char)reg);

			for (val = 0; val < 256; val++)
				for (rb = 0; rb < 256; rb += 1) {
					int want = b && (rb & b) == (val & b) && !(rb & (unsigned char)~b);

					if (s2mps18_irqmask_readback_ok(top, (unsigned char)reg, (unsigned char)val,
									(unsigned char)rb) != want) {
						T(0);
						goto out;
					}
				}
		}
	checks++;
out:
	/* every policy-allowed write has exactly one confirming read-back */
	{
		static const struct { int top; unsigned char reg, val; } pol[] = {
			{1, 0x02, 0xff}, {1, 0x02, 0xfe}, {0, 0x08, 0xff}, {0, 0x08, 0xfb},
			{0, 0x07, 0xff}, {0, 0x09, 0xff}, {0, 0x0a, 0xff}, {0, 0x0b, 0xff},
			{0, 0x0c, 0xff}, {0, 0x0d, 0xff},
		};
		for (unsigned int i = 0; i < sizeof(pol) / sizeof(pol[0]); i++) {
			for (n = 0, rb = 0; rb < 256; rb++)
				n += s2mps18_irqmask_readback_ok(pol[i].top, pol[i].reg, pol[i].val, (unsigned char)rb);
			T(n == 1);
		}
	}
	printf("s2mps18-irqmask-test: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
