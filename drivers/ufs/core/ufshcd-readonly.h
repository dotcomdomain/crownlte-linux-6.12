/* SPDX-License-Identifier: GPL-2.0 */
#ifndef UFSHCD_READONLY_DIAGNOSTIC_H
#define UFSHCD_READONLY_DIAGNOSTIC_H

/* Pure command policy shared with the offline fault fixture. Unknowns fail. */
static inline int ufshcd_read_only_command(const unsigned char *cdb,
					 unsigned int length, int data_out)
{
	if (!cdb || !length || length > 16 || data_out || cdb[length - 1])
		return 0;
	switch (cdb[0]) {
	case 0x00: /* TEST UNIT READY */
	case 0x03: /* REQUEST SENSE */
	case 0x08: /* READ(6) */
	case 0x12: /* INQUIRY */
	case 0x1a: /* MODE SENSE(6) */
		return length == 6;
	case 0x25: /* READ CAPACITY(10) */
	case 0x28: /* READ(10) */
	case 0x5a: /* MODE SENSE(10) */
		return length == 10;
	case 0xa0: /* REPORT LUNS */
	case 0xa8: /* READ(12) */
		return length == 12;
	case 0x88: /* READ(16) */
		return length == 16;
	case 0x9e: /* SERVICE ACTION IN(16): READ CAPACITY only */
		return length == 16 && cdb[1] == 0x10;
	case 0x1b: /* UFS/standard device activation only, no stop/eject. */
		return length == 6 && !(cdb[1] & ~1U) && !cdb[2] && !cdb[3] &&
			(cdb[4] == 1 || cdb[4] == 0x10);
	default:
		return 0;
	}
}

/* System suspend sends the six-byte, no-data POWERDOWN form. */
static inline int ufshcd_read_only_pm_powerdown(const unsigned char *cdb,
					       unsigned int length, int system_pm,
					       int device_wlun, int pm_req, int no_data)
{
	return system_pm && device_wlun && pm_req && no_data &&
	       length == 6 && cdb[0] == 0x1b && !cdb[1] && !cdb[2] &&
	       !cdb[3] && cdb[4] == 0x30 && !cdb[5];
}

/*
 * int16-sleepu-r4: SYNCHRONIZE CACHE(10) 0x35 and SYNCHRONIZE CACHE(16) 0x91
 * exactly as sd builds them (sd_sync_cache() and sd_setup_flush_cmnd(): every
 * byte after the opcode 0 = the whole medium, no IMMED, group 0, control 0)
 * and with no data transfer. A cache flush makes the device write, so the
 * guard never sends it; it completes it locally with GOOD instead: under this
 * guard no host write ever reached the device (every write-like command is
 * rejected above before submission), so the device cache holds no host data
 * to flush, and sd's system suspend and shutdown must not fail on it (r3:
 * "Synchronize Cache(10) failed" -> scsi_bus_suspend -5 aborted every
 * suspend). Any other SYNCHRONIZE CACHE form, and anything with data, is
 * not matched here and stays rejected. Returns 1 to complete locally.
 */
static inline int ufshcd_read_only_local_good(const unsigned char *cdb,
					      unsigned int length, int no_data)
{
	unsigned int i;

	if (!cdb || !no_data)
		return 0;
	if (!((cdb[0] == 0x35 && length == 10) || (cdb[0] == 0x91 && length == 16)))
		return 0;
	for (i = 1; i < length; i++)
		if (cdb[i])
			return 0;
	return 1;
}

/*
 * Query guard (Documentation/crownlte/ufs-query-guard.md): the device-
 * management UPIU policy, applied to the bytes ufshcd_issue_dev_cmd() is
 * about to send. Allowed: NOP OUT; QUERY REQUEST standard reads (READ
 * DESCRIPTOR/ATTRIBUTE/FLAG); and four volatile writes the stock 4.9 kernel
 * also sends on every init, device level only (index 0, selector 0):
 *   WRITE ATTRIBUTE bActiveICCLevel (03h)        Read / Volatile
 *   WRITE ATTRIBUTE wExceptionEventControl (0Dh) Read / Volatile
 *   SET FLAG fDeviceInit (01h)                   Read / Set only
 *   SET or CLEAR FLAG fBackgroundOpsEn (04h)     Read / Volatile
 * (UFS 2.1 access properties, see the doc). Everything else is refused:
 * every WRITE DESCRIPTOR, every other attribute write (bMaxNumOfRTT 0Ch,
 * bRefClkFreq 0Ah, dSecondsPassed 0Fh, bConfigDescrLock 0Bh, bBootLunEn 00h,
 * ...), every other flag (fPermanentWPEn, fPowerOnWPEn, fPurgeEnable, ...),
 * TOGGLE FLAG, query NOP, a read opcode with a write function or the
 * reverse, vendor query functions, and any other transaction (COMMAND UPIUs
 * such as advanced RPMB). Unknowns fail. Returns 1 when the UPIU may be sent.
 */
static inline int ufshcd_read_only_devman(unsigned int transaction,
					  unsigned int function,
					  unsigned int opcode, unsigned int idn,
					  unsigned int index, unsigned int selector)
{
	if (transaction == 0x00)	/* NOP OUT */
		return 1;
	if (transaction != 0x16)	/* QUERY REQUEST */
		return 0;
	switch (opcode) {
	case 0x01: /* READ DESCRIPTOR */
	case 0x03: /* READ ATTRIBUTE */
	case 0x05: /* READ FLAG */
		return function == 0x01;	/* standard read request */
	case 0x04: /* WRITE ATTRIBUTE */
		if (function != 0x81 || index || selector)
			return 0;
		return idn == 0x03 || idn == 0x0d;
	case 0x06: /* SET FLAG */
		if (function != 0x81 || index || selector)
			return 0;
		return idn == 0x01 || idn == 0x04;
	case 0x07: /* CLEAR FLAG */
		if (function != 0x81 || index || selector)
			return 0;
		return idn == 0x04;
	default: /* NOP, WRITE DESCRIPTOR, TOGGLE FLAG, reserved, vendor */
		return 0;
	}
}
#endif
