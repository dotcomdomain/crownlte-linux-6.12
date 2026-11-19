// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of ufshcd_read_only_devman() in drivers/ufs/core/ufshcd-readonly.h
 * (Documentation/crownlte/ufs-query-guard.md): the device-management UPIU
 * policy of the query guard. An independent oracle lists what may be sent;
 * every QUERY REQUEST (function x opcode x idn, index and selector from a
 * boundary set) and every other transaction code is compared with it.
 * Prints the allowed writes. Exit 0 and "ufs-query-guard-test: PASS" only
 * if nothing differs; exit 1 and "ufs-query-guard-test: FAIL" otherwise.
 *
 * Limits: the oracle is written separately but repeats the policy's literals
 * (IDNs, opcodes, functions), so it catches coding slips, not a wrong reading
 * of the UFS spec; nor does it test the kernel's submission path.
 */
#include <stdio.h>
#include <stdlib.h>

#include "ufshcd-readonly.h"

static int oracle(unsigned int tc, unsigned int fn, unsigned int op,
		  unsigned int idn, unsigned int ix, unsigned int sel)
{
	if (tc == 0x00)				/* NOP OUT */
		return 1;
	if (tc != 0x16)
		return 0;
	if (op == 0x01 || op == 0x03 || op == 0x05)	/* reads */
		return fn == 0x01;
	if (fn != 0x81 || ix || sel)
		return 0;
	if (op == 0x04 && idn == 0x03) return 1;	/* bActiveICCLevel */
	if (op == 0x04 && idn == 0x0d) return 1;	/* wExceptionEventControl */
	if (op == 0x06 && idn == 0x01) return 1;	/* fDeviceInit */
	if (op == 0x06 && idn == 0x04) return 1;	/* fBackgroundOpsEn */
	if (op == 0x07 && idn == 0x04) return 1;	/* fBackgroundOpsEn */
	return 0;
}

static const char *opname(unsigned int op)
{
	switch (op) {
	case 0x02: return "WRITE_DESC";
	case 0x04: return "WRITE_ATTR";
	case 0x06: return "SET_FLAG";
	case 0x07: return "CLEAR_FLAG";
	case 0x08: return "TOGGLE_FLAG";
	default: return "?";
	}
}

int main(void)
{
	static const unsigned int bnd[] = { 0, 1, 0x80, 0xff };
	const unsigned int nb = sizeof(bnd) / sizeof(bnd[0]);
	unsigned long long checks = 0, fails = 0, allowed_writes = 0, allowed_reads = 0;
	unsigned int tc, fn, op, idn, i, s;

	/* every transaction code with a sample of query fields */
	for (tc = 0; tc < 256; tc++)
		for (op = 0; op < 16; op++)
			for (idn = 0; idn < 16; idn++) {
				int got = !!ufshcd_read_only_devman(tc, tc == 0x16 ? 0x81 : 0, op, idn, 0, 0);
				int want = oracle(tc, tc == 0x16 ? 0x81 : 0, op, idn, 0, 0);

				checks++;
				if (got != want && fails++ < 20)
					printf("FAIL tc %02x op %02x idn %02x: got %d want %d\n",
					       tc, op, idn, got, want);
			}

	/* every QUERY REQUEST function x opcode x idn, boundary index/selector */
	for (fn = 0; fn < 256; fn++)
		for (op = 0; op < 256; op++)
			for (idn = 0; idn < 256; idn++)
				for (i = 0; i < nb; i++)
					for (s = 0; s < nb; s++) {
						int got = !!ufshcd_read_only_devman(0x16, fn, op, idn, bnd[i], bnd[s]);
						int want = oracle(0x16, fn, op, idn, bnd[i], bnd[s]);

						checks++;
						if (got != want && fails++ < 20)
							printf("FAIL fn %02x op %02x idn %02x ix %02x sel %02x: got %d want %d\n",
							       fn, op, idn, bnd[i], bnd[s], got, want);
						if (!got)
							continue;
						if (op == 0x01 || op == 0x03 || op == 0x05) {
							allowed_reads++;
						} else {
							allowed_writes++;
							printf("allowed write: function %02x %s (%02x) idn %02x index %02x selector %02x\n",
							       fn, opname(op), op, idn, bnd[i], bnd[s]);
						}
					}

	/* the named refusals of the doc, spelled out */
	{
		static const unsigned int refused[][2] = {
			{ 0x04, 0x0c },	/* bMaxNumOfRTT */
			{ 0x04, 0x0a },	/* bRefClkFreq */
			{ 0x04, 0x0f },	/* dSecondsPassed */
			{ 0x04, 0x0b },	/* bConfigDescrLock */
			{ 0x04, 0x00 },	/* bBootLunEn */
			{ 0x04, 0x30 },	/* qTimestamp */
			{ 0x06, 0x02 },	/* fPermanentWPEn */
			{ 0x06, 0x03 },	/* fPowerOnWPEn */
			{ 0x06, 0x06 },	/* fPurgeEnable */
			{ 0x06, 0x0e },	/* fWriteBoosterEn */
			{ 0x07, 0x01 },	/* CLEAR fDeviceInit */
			{ 0x08, 0x04 },	/* TOGGLE fBackgroundOpsEn */
			{ 0x02, 0x01 },	/* WRITE_DESC CONFIGURATION */
			{ 0x00, 0x00 },	/* query NOP */
		};
		for (i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
			checks++;
			if (ufshcd_read_only_devman(0x16, 0x81, refused[i][0], refused[i][1], 0, 0)) {
				fails++;
				printf("FAIL named refusal op %02x idn %02x allowed\n",
				       refused[i][0], refused[i][1]);
			}
		}
		/* advanced RPMB and any SCSI COMMAND UPIU */
		checks++;
		if (ufshcd_read_only_devman(0x01, 0, 0, 0, 0, 0)) {
			fails++;
			printf("FAIL COMMAND UPIU allowed\n");
		}
	}

	checks++;
	if (allowed_writes != 5) {
		fails++;
		printf("FAIL %llu allowed writes, want 5\n", allowed_writes);
	}
	checks++;
	if (allowed_reads != 3ULL * 256 * nb * nb) {
		fails++;
		printf("FAIL %llu allowed reads, want %u\n", allowed_reads, 3 * 256 * nb * nb);
	}

	printf("ufs-query-guard-test: %s (%llu checks, %llu failures, %llu allowed writes, %llu allowed reads)\n",
	       fails ? "FAIL" : "PASS", checks, fails, allowed_writes, allowed_reads);
	return fails ? 1 : 0;
}
