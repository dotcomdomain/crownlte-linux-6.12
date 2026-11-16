/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte TEE R1: pure request policy of the read-only RPMB relay
 * (crownlte-srpmb-ro.c). No kernel state, so the host test
 * (tools/testing/crownlte/srpmb-ro-test.c) uses this file verbatim.
 *
 * The secure world (LDFW srpmb_fw, through the Kinibi sec driver) puts a
 * request into the shared buffer (WSM) that 4.9 drivers/scsi/scsi_srpmb.c
 * served: a header { cmd, status_flag, type, data_len, inlen, outlen }
 * followed by JEDEC RPMB frames of 512 bytes in wire (big-endian) order.
 * In a frame the request/response type is the big-endian u16 at bytes
 * 510-511, the block count at 506-507 and the address at 504-505.
 *
 * R1 serves exactly one thing: WSM type 3 (READ_DATA) whose first frame is
 * an Authenticated Data Read request (0x0004) and whose answer length is
 * 512..16384 bytes in whole frames (16 KiB = the 4.9 MAX_BUFFLEN that
 * bounded every 4.9 transfer). Everything else is refused before any SCSI
 * command exists: WSM type 1 (write counter), type 2 (authenticated
 * write), unknown types, bad lengths, and type 3 carrying any other frame
 * (key programming 0x0001, counter read 0x0002, write 0x0003, result read
 * 0x0005, device configuration 0x0006, anything else).
 */
#ifndef CROWNLTE_SRPMB_RO_POLICY_H
#define CROWNLTE_SRPMB_RO_POLICY_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
#endif

#define SRPMB_RO_FRAME_SIZE		512U
#define SRPMB_RO_MAX_READ_LEN		(32U * SRPMB_RO_FRAME_SIZE)
/* 4.9 RPMB_BUF_MAX_SIZE: the frame area of the WSM */
#define SRPMB_RO_WSM_DATA_SIZE		(32U * 1024U)

/* WSM request types (4.9 scsi_srpmb.h) */
#define SRPMB_RO_WSM_GET_WRITE_COUNTER	1U
#define SRPMB_RO_WSM_WRITE_DATA		2U
#define SRPMB_RO_WSM_READ_DATA		3U

/* JEDEC RPMB request types (frame bytes 510-511) */
#define SRPMB_RO_REQ_KEY_PROGRAM	0x0001U
#define SRPMB_RO_REQ_READ_COUNTER	0x0002U
#define SRPMB_RO_REQ_AUTH_WRITE		0x0003U
#define SRPMB_RO_REQ_AUTH_READ		0x0004U
#define SRPMB_RO_REQ_RESULT_READ	0x0005U
#define SRPMB_RO_REQ_DEV_CONFIG		0x0006U

/* WSM status codes (4.9 scsi_srpmb.h) */
#define SRPMB_RO_ST_COUNTER_OUT_ERROR	0x602U	/* WRITE_COUTNER_SECURITY_OUT_ERROR */
#define SRPMB_RO_ST_WRITE_OUT_ERROR	0x605U	/* WRITE_DATA_SECURITY_OUT_ERROR */
#define SRPMB_RO_ST_READ_LEN_ERROR	0x608U	/* READ_LEN_ERROR */
#define SRPMB_RO_ST_READ_OUT_ERROR	0x609U	/* READ_DATA_SECURITY_OUT_ERROR */
#define SRPMB_RO_ST_READ_IN_ERROR	0x60AU	/* READ_DATA_SECURITY_IN_ERROR */
#define SRPMB_RO_ST_INVALID_COMMAND	0x60BU	/* RPMB_INVALID_COMMAND */
#define SRPMB_RO_ST_FAIL_SUSPEND	0x60CU	/* RPMB_FAIL_SUSPEND_STATUS */
#define SRPMB_RO_ST_IN_PROGRESS		0xDCDCU	/* RPMB_IN_PROGRESS */
#define SRPMB_RO_ST_PASSED		0xBABAU	/* RPMB_PASSED */

enum srpmb_ro_decision {
	SRPMB_RO_SERVE_READ = 0,
	SRPMB_RO_REFUSE_WSM_COUNTER,	/* WSM type 1 */
	SRPMB_RO_REFUSE_WSM_WRITE,	/* WSM type 2 */
	SRPMB_RO_REFUSE_WSM_UNKNOWN,	/* WSM type not 1, 2 or 3 */
	SRPMB_RO_REFUSE_READ_LEN,	/* type 3, length not 512..16384 in frames */
	SRPMB_RO_REFUSE_FRAME_KEY,	/* type 3 carrying 0x0001 */
	SRPMB_RO_REFUSE_FRAME_COUNTER,	/* type 3 carrying 0x0002 */
	SRPMB_RO_REFUSE_FRAME_WRITE,	/* type 3 carrying 0x0003 */
	SRPMB_RO_REFUSE_FRAME_RESULT,	/* type 3 carrying 0x0005 */
	SRPMB_RO_REFUSE_FRAME_CONFIG,	/* type 3 carrying 0x0006 */
	SRPMB_RO_REFUSE_FRAME_OTHER,	/* type 3 carrying anything else */
	SRPMB_RO_NR_DECISIONS
};

struct srpmb_ro_frame_info {
	u16 req;	/* bytes 510-511 */
	u16 count;	/* bytes 506-507 */
	u16 addr;	/* bytes 504-505 */
};

static inline u16 srpmb_ro_be16(const u8 *p)
{
	return (u16)(((u16)p[0] << 8) | p[1]);
}

/* @frame: SRPMB_RO_FRAME_SIZE bytes, wire order */
static inline struct srpmb_ro_frame_info srpmb_ro_frame(const u8 *frame)
{
	struct srpmb_ro_frame_info fi;

	fi.req = srpmb_ro_be16(frame + 510);
	fi.count = srpmb_ro_be16(frame + 506);
	fi.addr = srpmb_ro_be16(frame + 504);
	return fi;
}

/*
 * @type, @data_len: one snapshot of the WSM header fields.
 * @frame: a private copy of the first SRPMB_RO_FRAME_SIZE bytes of the WSM
 *         frame area, taken once; the copy is what gets sent.
 */
static inline enum srpmb_ro_decision
srpmb_ro_classify(u32 type, u32 data_len, const u8 *frame)
{
	if (type == SRPMB_RO_WSM_GET_WRITE_COUNTER)
		return SRPMB_RO_REFUSE_WSM_COUNTER;
	if (type == SRPMB_RO_WSM_WRITE_DATA)
		return SRPMB_RO_REFUSE_WSM_WRITE;
	if (type != SRPMB_RO_WSM_READ_DATA)
		return SRPMB_RO_REFUSE_WSM_UNKNOWN;
	if (data_len < SRPMB_RO_FRAME_SIZE || data_len > SRPMB_RO_MAX_READ_LEN ||
	    data_len % SRPMB_RO_FRAME_SIZE)
		return SRPMB_RO_REFUSE_READ_LEN;
	switch (srpmb_ro_frame(frame).req) {
	case SRPMB_RO_REQ_AUTH_READ:
		return SRPMB_RO_SERVE_READ;
	case SRPMB_RO_REQ_KEY_PROGRAM:
		return SRPMB_RO_REFUSE_FRAME_KEY;
	case SRPMB_RO_REQ_READ_COUNTER:
		return SRPMB_RO_REFUSE_FRAME_COUNTER;
	case SRPMB_RO_REQ_AUTH_WRITE:
		return SRPMB_RO_REFUSE_FRAME_WRITE;
	case SRPMB_RO_REQ_RESULT_READ:
		return SRPMB_RO_REFUSE_FRAME_RESULT;
	case SRPMB_RO_REQ_DEV_CONFIG:
		return SRPMB_RO_REFUSE_FRAME_CONFIG;
	default:
		return SRPMB_RO_REFUSE_FRAME_OTHER;
	}
}

/* The WSM status a refusal reports; the 4.9 code for the same failure. */
static inline u32 srpmb_ro_refusal_status(enum srpmb_ro_decision d)
{
	switch (d) {
	case SRPMB_RO_REFUSE_WSM_COUNTER:
		return SRPMB_RO_ST_COUNTER_OUT_ERROR;
	case SRPMB_RO_REFUSE_WSM_WRITE:
		return SRPMB_RO_ST_WRITE_OUT_ERROR;
	case SRPMB_RO_REFUSE_READ_LEN:
		return SRPMB_RO_ST_READ_LEN_ERROR;
	case SRPMB_RO_REFUSE_FRAME_KEY:
	case SRPMB_RO_REFUSE_FRAME_COUNTER:
	case SRPMB_RO_REFUSE_FRAME_WRITE:
	case SRPMB_RO_REFUSE_FRAME_RESULT:
	case SRPMB_RO_REFUSE_FRAME_CONFIG:
	case SRPMB_RO_REFUSE_FRAME_OTHER:
		return SRPMB_RO_ST_READ_OUT_ERROR;
	case SRPMB_RO_REFUSE_WSM_UNKNOWN:
	default:
		return SRPMB_RO_ST_INVALID_COMMAND;
	}
}

/*
 * The 12-byte SECURITY PROTOCOL CDB of 4.9 srpmb_scsi_ioctl(): OUT (0xB5) or
 * IN (0xA2), protocol 0xEC (UFS), specific 0x0001, transfer length @len.
 */
#define SRPMB_RO_SECU_OUT		0xB5U
#define SRPMB_RO_SECU_IN		0xA2U
#define SRPMB_RO_SECU_PROT_UFS		0xECU
#define SRPMB_RO_SECU_SPEC		0x0001U

static inline void srpmb_ro_cdb(u8 *cdb, int out, u32 len)
{
	cdb[0] = out ? SRPMB_RO_SECU_OUT : SRPMB_RO_SECU_IN;
	cdb[1] = SRPMB_RO_SECU_PROT_UFS;
	cdb[2] = (u8)(SRPMB_RO_SECU_SPEC >> 8);
	cdb[3] = (u8)SRPMB_RO_SECU_SPEC;
	cdb[4] = 0;
	cdb[5] = 0;
	cdb[6] = (u8)(len >> 24);
	cdb[7] = (u8)(len >> 16);
	cdb[8] = (u8)(len >> 8);
	cdb[9] = (u8)len;
	cdb[10] = 0;
	cdb[11] = 0;
}

static inline const char *srpmb_ro_decision_name(enum srpmb_ro_decision d)
{
	switch (d) {
	case SRPMB_RO_SERVE_READ:		return "read";
	case SRPMB_RO_REFUSE_WSM_COUNTER:	return "wsm-get-write-counter";
	case SRPMB_RO_REFUSE_WSM_WRITE:		return "wsm-write-data";
	case SRPMB_RO_REFUSE_WSM_UNKNOWN:	return "wsm-unknown-type";
	case SRPMB_RO_REFUSE_READ_LEN:		return "read-bad-length";
	case SRPMB_RO_REFUSE_FRAME_KEY:		return "frame-key-programming";
	case SRPMB_RO_REFUSE_FRAME_COUNTER:	return "frame-counter-read";
	case SRPMB_RO_REFUSE_FRAME_WRITE:	return "frame-auth-write";
	case SRPMB_RO_REFUSE_FRAME_RESULT:	return "frame-result-read";
	case SRPMB_RO_REFUSE_FRAME_CONFIG:	return "frame-dev-config";
	case SRPMB_RO_REFUSE_FRAME_OTHER:	return "frame-other";
	default:				return "?";
	}
}

#endif /* CROWNLTE_SRPMB_RO_POLICY_H */
