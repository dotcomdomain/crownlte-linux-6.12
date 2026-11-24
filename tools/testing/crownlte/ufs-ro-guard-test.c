// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of drivers/ufs/core/ufshcd-readonly.h (int16-sleepu-r4): the
 * read-only guard's opcode policy. Every CDB is classified as
 *   PASS  - ufshcd_read_only_command(): sent to the device,
 *   LOCAL - ufshcd_read_only_local_good(): completed here with GOOD, not sent,
 *   REJECT - DATA_PROTECT, not sent,
 * in that queuecommand order (LOCAL first). The separate system-PM SSU
 * POWERDOWN policy gets the caller's PM, W-LUN and no-data predicates.
 * Checks: the exact PASS set (unchanged from before r4), the exact LOCAL set
 * (SYNCHRONIZE CACHE 10/16 in sd's all-zero form, no data), PASS and LOCAL
 * disjoint, every single-bit change of a LOCAL CDB rejected, data or a
 * wrong length rejected, and a random sweep. Prints the opcode table.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ufshcd-readonly.h"

static int checks, fails;
#define T(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

enum { REJECT, PASS, LOCAL };

static int classify(const unsigned char *cdb, unsigned int len, int data_out, int no_data)
{
	if (ufshcd_read_only_local_good(cdb, len, no_data))
		return LOCAL;
	if (ufshcd_read_only_command(cdb, len, data_out))
		return PASS;
	return REJECT;
}

/* the pre-r4 PASS set with an all-zero CDB: opcode -> length (0: none) */
static unsigned int pass_len(unsigned char op)
{
	switch (op) {
	case 0x00: case 0x03: case 0x08: case 0x12: case 0x1a: return 6;
	case 0x25: case 0x28: case 0x5a: return 10;
	case 0xa0: case 0xa8: return 12;
	case 0x88: return 16;
	default: return 0;
	}
}

static void test_pm_powerdown(void)
{
	unsigned char cdb[] = { 0x1b, 0, 0, 0, 0x30, 0 };
	unsigned int mask, len, i, bit;

	for (mask = 0; mask < 16; mask++)
		T(ufshcd_read_only_pm_powerdown(cdb, sizeof(cdb),
				mask & 1, mask & 2, mask & 4, mask & 8) == (mask == 15));
	for (len = 0; len <= 16; len++)
		if (len != sizeof(cdb))
			T(!ufshcd_read_only_pm_powerdown(cdb, len, 1, 1, 1, 1));

	/* Reject every single-bit change, including IMMED, START and LOEJ. */
	for (i = 0; i < sizeof(cdb); i++) {
		for (bit = 0; bit < 8; bit++) {
			cdb[i] ^= 1U << bit;
			T(!ufshcd_read_only_pm_powerdown(cdb, sizeof(cdb), 1, 1, 1, 1));
			cdb[i] ^= 1U << bit;
		}
	}
}

int main(void)
{
	unsigned char cdb[16];
	unsigned int op, len, i, b;
	unsigned long n;

	printf("opcode table (all-zero CDB, no data; 1b and 9e need their bytes, below):\n");
	for (op = 0; op < 256; op++) {
		for (len = 1; len <= 16; len++) {
			memset(cdb, 0, sizeof(cdb));
			cdb[0] = (unsigned char)op;
			int c = classify(cdb, len, 0, 1);
			int want = REJECT;

			if (pass_len((unsigned char)op) == len)
				want = PASS;
			if ((op == 0x35 && len == 10) || (op == 0x91 && len == 16))
				want = LOCAL;
			T(c == want);
			if (c != REJECT)
				printf("  %02x len %2u: %s\n", op, len, c == PASS ? "PASS (sent)" : "LOCAL (GOOD, not sent)");
			/* data-out never passes and is never local */
			T(classify(cdb, len, 1, 0) == REJECT);
			/* a data transfer (in) is never local */
			T(classify(cdb, len, 0, 0) != LOCAL);
		}
	}
	/* START STOP UNIT 1b: activation only (START=1 or power condition ACTIVE 0x10, IMMED allowed) */
	for (b = 0; b < 256; b++) {
		memset(cdb, 0, sizeof(cdb));
		cdb[0] = 0x1b;
		cdb[4] = (unsigned char)b;
		T(classify(cdb, 6, 0, 1) == ((b == 1 || b == 0x10) ? PASS : REJECT));
		cdb[1] = 1;
		T(classify(cdb, 6, 0, 1) == ((b == 1 || b == 0x10) ? PASS : REJECT));
	}
	printf("  1b len  6: PASS only with byte4 01 (START) or 10 (ACTIVE), byte1 0 or 1 (IMMED); 30 (POWERDOWN) only through the system-PM exception\n");
	memset(cdb, 0, sizeof(cdb));
	cdb[0] = 0x1b; cdb[4] = 0x30;
	T(classify(cdb, 6, 0, 1) == REJECT);	/* POWERDOWN: not by the table */
	cdb[4] = 0x20;
	T(classify(cdb, 6, 0, 1) == REJECT);	/* SLEEP */
	cdb[4] = 0x00;
	T(classify(cdb, 6, 0, 1) == REJECT);	/* STOP */
	cdb[4] = 0x02;
	T(classify(cdb, 6, 0, 1) == REJECT);	/* LOEJ */
	test_pm_powerdown();
	/* SERVICE ACTION IN(16) 9e: READ CAPACITY(16) only */
	for (b = 0; b < 256; b++) {
		memset(cdb, 0, sizeof(cdb));
		cdb[0] = 0x9e; cdb[1] = (unsigned char)b;
		T(classify(cdb, 16, 0, 0) == (b == 0x10 ? PASS : REJECT));
	}
	printf("  9e len 16: PASS only with byte1 10 (READ CAPACITY(16))\n");

	/* LOCAL: every single-bit change of the sd form is rejected; so are the other lengths */
	for (op = 0; op < 2; op++) {
		unsigned char opc = op ? 0x91 : 0x35;
		unsigned int l = op ? 16 : 10;

		memset(cdb, 0, sizeof(cdb));
		cdb[0] = opc;
		T(classify(cdb, l, 0, 1) == LOCAL);
		T(classify(cdb, l, 0, 0) == REJECT);	/* with a data buffer */
		T(classify(cdb, l, 1, 0) == REJECT);	/* with data out */
		for (i = 1; i < l; i++)
			for (b = 0; b < 8; b++) {
				cdb[i] = (unsigned char)(1u << b);
				T(classify(cdb, l, 0, 1) == REJECT);	/* IMMED, SYNC_NV, LBA, blocks, group, control */
				cdb[i] = 0;
			}
		for (len = 1; len <= 16; len++)
			if (len != l)
				T(classify(cdb, len, 0, 1) == REJECT);
	}
	T(!ufshcd_read_only_local_good(NULL, 10, 1));
	/* WRITE-like and other opcodes of note stay REJECT whatever the length */
	{
		static const unsigned char deny[] = { 0x0a, 0x2a, 0x2e, 0x3b, 0x41, 0x42, 0x04, 0x15, 0x55,
						      0x8a, 0x8e, 0x93, 0xaa, 0xb5, 0xa2, 0x1d, 0x5f, 0x48, 0x35, 0x91 };
		for (i = 0; i < sizeof(deny); i++)
			for (len = 1; len <= 16; len++) {
				memset(cdb, 0, sizeof(cdb));
				cdb[0] = deny[i];
				cdb[len - 1] |= 0;	/* all zero */
				int c = classify(cdb, len, 0, 1);

				if ((deny[i] == 0x35 && len == 10) || (deny[i] == 0x91 && len == 16))
					T(c == LOCAL);
				else
					T(c == REJECT);
				T(classify(cdb, len, 1, 0) == REJECT);
			}
	}
	/* random sweep: invariants */
	srand(12345);
	for (n = 0; n < 3000000UL; n++) {
		unsigned int l = 1 + (unsigned int)(rand() % 16);
		int dout = rand() & 1, nod = rand() & 1, c;

		for (i = 0; i < 16; i++)
			cdb[i] = (rand() % 4) ? 0 : (unsigned char)rand();
		if (rand() % 3 == 0)
			cdb[0] = (rand() & 1) ? 0x35 : 0x91;
		c = classify(cdb, l, dout, nod);
		if (c == LOCAL) {
			T((cdb[0] == 0x35 && l == 10) || (cdb[0] == 0x91 && l == 16));
			T(nod);
			for (i = 1; i < l; i++)
				T(!cdb[i]);
		}
		if (c == PASS) {
			T(!dout && !cdb[l - 1]);
			T(pass_len(cdb[0]) == l || cdb[0] == 0x1b || cdb[0] == 0x9e);
		}
		/* LOCAL and PASS never overlap */
		T(!(ufshcd_read_only_local_good(cdb, l, nod) && ufshcd_read_only_command(cdb, l, dout)));
	}
	printf("ufs-ro-guard-test: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
