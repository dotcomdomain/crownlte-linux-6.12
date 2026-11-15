/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte hw5 owner gate G-NFC-BL: the command-1-only bootloader session
 * filter of crownlte-sec-nfc.c (Documentation/crownlte/hardware-5.md
 * section 12). It forwards only the exact packet the same vendor HAL sends
 * at every NFC start on 4.9 and blocks every update, erase and write
 * command the HAL knows; what command 1 does inside the bootloader is not
 * known (its 7-byte parameter is undocumented).
 *
 * Pure code without kernel API: the host test
 * tools/testing/crownlte/sec-nfc-bl-test.c compiles this same file.
 *
 * Bootloader packet, as the vendor HAL nfc_nci_sec.so builds it
 * (__send_to_bootloader, header and parameter in one write()):
 *   byte 0     type (0 command, 1 data) | 0x80 toggle (alternates per packet)
 *   byte 1     command (1 get bootloader info, 2 enter update,
 *              4 sector update, 5 update complete)
 *   bytes 2-3  parameter length, little endian (<= 256)
 *   bytes 4..  parameter
 *
 * With G-NFC-BL alone, one packet is forwarded per bootloader session:
 * command 1 with its 7-byte parameter, the HAL's cold-reset boot parameter
 * (a .bss buffer the HAL never writes: seven zero bytes), toggle bit either
 * way, and only before the session deadline. Every other write refuses and
 * latches until the next SET_MODE.
 */
#ifndef CROWNLTE_SEC_NFC_BL_H
#define CROWNLTE_SEC_NFC_BL_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8;
#endif

#define SEC_NFC_BL_HDR_LEN	4
#define SEC_NFC_BL_TOGGLE	0x80
#define SEC_NFC_BL_TYPE_CMD	0x00
#define SEC_NFC_BL_CMD_INFO	0x01
#define SEC_NFC_BL_INFO_PARAM	7
#define SEC_NFC_BL_INFO_LEN	(SEC_NFC_BL_HDR_LEN + SEC_NFC_BL_INFO_PARAM)
/*
 * a command 1 whose I2C transfer failed may be sent again: at most 3 sends
 * per session, each one bus transfer attempt (the driver turns the
 * adapter's arbitration-loss retries off for it). A failed attempt may
 * still have delivered part or all of the packet.
 */
#define SEC_NFC_BL_INFO_TRIES	3

enum sec_nfc_bl_verdict {
	SEC_NFC_BL_FORWARD = 0,		/* to the chip */
	SEC_NFC_BL_REFUSE_LATCHED,	/* an earlier refusal or timeout, until SET_MODE */
	SEC_NFC_BL_REFUSE_LENGTH,	/* not 11 bytes: fragment, other packet, oversized, unreadable */
	SEC_NFC_BL_REFUSE_TYPE,		/* byte 0 not "command" (toggle bit ignored) */
	SEC_NFC_BL_REFUSE_CMD,		/* command 2, 4, 5 or unknown */
	SEC_NFC_BL_REFUSE_PLEN,		/* parameter length field not 7 */
	SEC_NFC_BL_REFUSE_PARAM,	/* parameter not the HAL's seven zero bytes */
	SEC_NFC_BL_REFUSE_AGAIN,	/* command 1 already delivered in this session */
	SEC_NFC_BL_REFUSE_EXPIRED,	/* the session deadline passed (R3-S2) */
};

struct sec_nfc_bl {
	bool active;		/* bootloader mode entered with G-NFC-BL only */
	bool latched;		/* refused or timed out: every write refused */
	bool info_done;		/* command 1 delivered (or its transfers used up) */
	unsigned int info_tries;
};

static inline const char *sec_nfc_bl_why(enum sec_nfc_bl_verdict v)
{
	switch (v) {
	case SEC_NFC_BL_FORWARD:	return "forwarded";
	case SEC_NFC_BL_REFUSE_LATCHED:	return "session already refused";
	case SEC_NFC_BL_REFUSE_LENGTH:	return "length not 11 (fragment, data or other command)";
	case SEC_NFC_BL_REFUSE_TYPE:	return "not a command packet";
	case SEC_NFC_BL_REFUSE_CMD:	return "command other than 1 (get info)";
	case SEC_NFC_BL_REFUSE_PLEN:	return "parameter length not 7";
	case SEC_NFC_BL_REFUSE_PARAM:	return "parameter not zero";
	case SEC_NFC_BL_REFUSE_AGAIN:	return "second command 1";
	case SEC_NFC_BL_REFUSE_EXPIRED:	return "session deadline passed";
	}
	return "?";
}

/* the packet grammar alone: exactly the HAL's command 1? p is read only when count is 11 */
static inline enum sec_nfc_bl_verdict sec_nfc_bl_shape(const u8 *p, size_t count)
{
	unsigned int i;

	if (count != SEC_NFC_BL_INFO_LEN)
		return SEC_NFC_BL_REFUSE_LENGTH;
	if ((p[0] & ~SEC_NFC_BL_TOGGLE) != SEC_NFC_BL_TYPE_CMD)
		return SEC_NFC_BL_REFUSE_TYPE;
	if (p[1] != SEC_NFC_BL_CMD_INFO)
		return SEC_NFC_BL_REFUSE_CMD;
	if (p[2] != SEC_NFC_BL_INFO_PARAM || p[3] != 0)
		return SEC_NFC_BL_REFUSE_PLEN;
	for (i = SEC_NFC_BL_HDR_LEN; i < SEC_NFC_BL_INFO_LEN; i++)
		if (p[i])
			return SEC_NFC_BL_REFUSE_PARAM;
	return SEC_NFC_BL_FORWARD;
}

/* SET_MODE bootloader succeeded with G-NFC-BL only */
static inline void sec_nfc_bl_start(struct sec_nfc_bl *s)
{
	s->active = true;
	s->latched = false;
	s->info_done = false;
	s->info_tries = 0;
}

/* the chip left bootloader mode (any mode change or power off) */
static inline void sec_nfc_bl_end(struct sec_nfc_bl *s)
{
	s->active = false;
}

/* the session timed out: ends it, and writes stay refused until SET_MODE */
static inline void sec_nfc_bl_expire(struct sec_nfc_bl *s)
{
	s->active = false;
	s->latched = true;
}

/* a SET_MODE request, open or close: clears the latch */
static inline void sec_nfc_bl_mode_request(struct sec_nfc_bl *s)
{
	s->latched = false;
}

/* a session or a latch is in force: every write goes through sec_nfc_bl_write() */
static inline bool sec_nfc_bl_filtering(const struct sec_nfc_bl *s)
{
	return s->active || s->latched;
}

/*
 * One write() while filtering, judged after the buffer was copied (the copy
 * may sleep). count is the size the caller asked for; pass count 0 for a
 * buffer that could not be read. expired: the session deadline has passed
 * now; nothing is forwarded after it, whatever the packet. A refusal ends
 * the session and latches; the caller then forces the chip to normal mode
 * (unless the verdict is REFUSE_LATCHED: that was done by the first one).
 */
static inline enum sec_nfc_bl_verdict sec_nfc_bl_write(struct sec_nfc_bl *s,
							 const u8 *p, size_t count,
							 bool expired)
{
	enum sec_nfc_bl_verdict v;

	if (s->latched)
		return SEC_NFC_BL_REFUSE_LATCHED;
	if (!s->active)
		return SEC_NFC_BL_FORWARD;
	if (expired)
		v = SEC_NFC_BL_REFUSE_EXPIRED;
	else
		v = sec_nfc_bl_shape(p, count);
	if (v == SEC_NFC_BL_FORWARD && s->info_done)
		v = SEC_NFC_BL_REFUSE_AGAIN;
	if (v != SEC_NFC_BL_FORWARD) {
		s->active = false;
		s->latched = true;
	}
	return v;
}

/*
 * R4: the driver rechecks the deadline with read_mutex and the bus lock held,
 * right before the transfer; past it nothing is sent and the write ends as
 * an expired one (refused, latched; the caller forces normal mode after
 * releasing both locks).
 */
static inline enum sec_nfc_bl_verdict sec_nfc_bl_send_expired(struct sec_nfc_bl *s)
{
	s->active = false;
	s->latched = true;
	return SEC_NFC_BL_REFUSE_EXPIRED;
}

/* the outcome of a forwarded command 1: complete, or the I2C transfer failed */
static inline void sec_nfc_bl_sent(struct sec_nfc_bl *s, bool complete)
{
	if (complete || ++s->info_tries >= SEC_NFC_BL_INFO_TRIES)
		s->info_done = true;
}

#endif /* CROWNLTE_SEC_NFC_BL_H */
