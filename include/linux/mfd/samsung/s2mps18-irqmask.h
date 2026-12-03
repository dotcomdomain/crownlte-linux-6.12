/* SPDX-License-Identifier: GPL-2.0 */
/*
 * S2MPS18 interrupt-mask read-back (int16-sleepu-r8), pure: host-tested by
 * tools/testing/crownlte/s2mps18-irqmask-test.sh.
 *
 * Not every mask register implements all eight bits. On the crownlte S2MPS18
 * (chip id 0x09) a write of 0xff reads back 0x07 from TOP INTSRC_MASK (0x02)
 * and 0x7f from PMIC INT6M (0x0c); the other INTxM read back what was
 * written (int16-sleepu r2..r7: "IRQ mask TOP[0x02] <= 0xff failed (-5, read
 * back 0x07)", "IRQ mask PMIC[0x0c] <= 0xff failed (-5, read back 0x7f)").
 * 4.9 (s2mps18_irq.c) writes 0xff to INT1M..INT7M and INTSRC_MASK without
 * reading them back, then writes INTSRC_MASK = (read back) & ~PMIC = 0x06;
 * the value 6.12 found there at probe is that 0x06.
 *
 * A write is confirmed when every implemented bit reads back as written and
 * every unimplemented bit reads 0 (as observed); anything else fails closed.
 */
#ifndef _LINUX_MFD_S2MPS18_IRQMASK_H
#define _LINUX_MFD_S2MPS18_IRQMASK_H

/* implemented bits of an S2MPS18 interrupt-mask register (top: TOP block) */
static inline unsigned char s2mps18_irqmask_bits(int top, unsigned char reg)
{
	if (top)
		return reg == 0x02 ? 0x07 : 0x00;	/* INTSRC_MASK: bits 2..0 */
	if (reg == 0x0c)
		return 0x7f;				/* INT6M: bits 6..0 */
	if (reg >= 0x07 && reg <= 0x0d)
		return 0xff;				/* INT1M..INT5M, INT7M */
	return 0x00;					/* not a mask register */
}

/* 1 if read-back @rb confirms the write of @val to mask register @reg */
static inline int s2mps18_irqmask_readback_ok(int top, unsigned char reg,
					      unsigned char val, unsigned char rb)
{
	unsigned char bits = s2mps18_irqmask_bits(top, reg);

	if (!bits)
		return 0;
	return (rb & bits) == (val & bits) && !(rb & (unsigned char)~bits);
}
#endif
