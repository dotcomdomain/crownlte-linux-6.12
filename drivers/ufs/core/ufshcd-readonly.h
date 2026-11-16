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

/*
 * crownlte TEE R1 (Documentation/crownlte/tee-r1.md): the only SECURITY
 * PROTOCOL commands the guard passes, for the read-only RPMB relay
 * (drivers/ufs/host/crownlte-srpmb-ro.c). Checked independently of the
 * relay's own policy, on the command about to be issued:
 *  - the target is the RPMB well-known LU (SCSI LUN 0xC144),
 *  - the relay tagged the command (@relay_tagged: SCMD_CROWNLTE_RPMB_RO,
 *    which no user-space path can set),
 *  - the 12-byte CDB is UFS security protocol 0xEC, specific 0x0001, no
 *    INC_512, transfer length = the data buffer length, control 0,
 *  - OUT (0xB5): data-out of exactly one 512-byte frame whose request type,
 *    read from the scatterlist that will be DMAed (@out_frame_req, -1 when
 *    unavailable), is Authenticated Data Read 0x0004,
 *  - IN (0xA2): data-in of 512..16384 bytes in whole frames.
 * Key programming (0x0001), counter read (0x0002), authenticated write
 * (0x0003), result read (0x0005), configuration (0x0006) and every other
 * frame, length, LU or untagged command stay rejected.
 */
#define UFSHCD_RO_RPMB_SCSI_WLUN	0xC144ULL
#define UFSHCD_RO_RPMB_FRAME		512U
#define UFSHCD_RO_RPMB_MAX_IN		(32U * UFSHCD_RO_RPMB_FRAME)
#define UFSHCD_RO_RPMB_AUTH_READ	0x0004

enum ufshcd_ro_dir {
	UFSHCD_RO_DIR_NONE,
	UFSHCD_RO_DIR_IN,
	UFSHCD_RO_DIR_OUT,
	UFSHCD_RO_DIR_BIDI,
};

static inline int ufshcd_rpmb_read_command(const unsigned char *cdb,
					   unsigned int length,
					   enum ufshcd_ro_dir dir,
					   unsigned long long lun,
					   unsigned int bufflen,
					   int relay_tagged, int out_frame_req)
{
	unsigned int t;

	if (!cdb || length != 12 || !relay_tagged ||
	    lun != UFSHCD_RO_RPMB_SCSI_WLUN)
		return 0;
	if (cdb[1] != 0xec || cdb[2] != 0x00 || cdb[3] != 0x01 || cdb[4] ||
	    cdb[5] || cdb[10] || cdb[11])
		return 0;
	t = (unsigned int)cdb[6] << 24 | (unsigned int)cdb[7] << 16 |
	    (unsigned int)cdb[8] << 8 | cdb[9];
	if (t != bufflen)
		return 0;
	switch (cdb[0]) {
	case 0xb5: /* SECURITY PROTOCOL OUT */
		return dir == UFSHCD_RO_DIR_OUT && t == UFSHCD_RO_RPMB_FRAME &&
			out_frame_req == UFSHCD_RO_RPMB_AUTH_READ;
	case 0xa2: /* SECURITY PROTOCOL IN */
		return dir == UFSHCD_RO_DIR_IN && t >= UFSHCD_RO_RPMB_FRAME &&
			t <= UFSHCD_RO_RPMB_MAX_IN && !(t % UFSHCD_RO_RPMB_FRAME);
	default:
		return 0;
	}
}
#endif
