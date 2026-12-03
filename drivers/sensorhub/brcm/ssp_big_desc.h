/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte S2 (Sol R8 S4): the MSG2AP_INST_BIG_DATA descriptor (type u8,
 * length u32, addr u32, little-endian as 4.9 memcpy'd them). Pure and
 * host-tested (tools/testing/crownlte/shub-tlf-test.c).
 */
#ifndef SSP_BIG_DESC_H
#define SSP_BIG_DESC_H

#define SSP_BIG_DESC_LEN	9

struct ssp_big_desc {
	unsigned char type;
	unsigned int length;
	unsigned int addr;
};

/*
 * Consumes the whole descriptor at *idx or nothing: 0 and *idx advanced by
 * SSP_BIG_DESC_LEN, or -1 (truncated frame) with *idx unchanged. What the
 * caller then does with it (unknown type, no memory) never moves the cursor.
 */
static inline int ssp_big_desc_take(const char *frame, int len, int *idx,
				    struct ssp_big_desc *d)
{
	if (*idx < 0 || *idx > len || len - *idx < SSP_BIG_DESC_LEN)
		return -1;
	d->type = (unsigned char)frame[*idx];
	memcpy(&d->length, frame + *idx + 1, 4);
	memcpy(&d->addr, frame + *idx + 5, 4);
	*idx += SSP_BIG_DESC_LEN;
	return 0;
}

#endif
