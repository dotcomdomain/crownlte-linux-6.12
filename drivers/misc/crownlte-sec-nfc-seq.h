/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte hw7: the S3NRN82 normal-mode sequence of crownlte-sec-nfc.c as
 * pure C (no kernel API), shared with the host test
 * tools/testing/crownlte/sec-nfc-seq-test.sh.
 * Documentation/crownlte/hardware-7.md section 2.
 *
 * What 4.9 + the vendor HAL do before the first NCI write (the chip NACKs
 * its I2C address while it sleeps):
 *  - 4.9 sec_nfc_set_mode(1): VEN off, FIRM low, 20 ms, VEN on (FIRM low at
 *    the rise = normal boot), clock request armed, 10 ms;
 *  - HAL device_set_mode(1) marks the chip asleep (nfc_nci_sec.so 0xd640);
 *    every NCI send goes through device_wakeup() (0xd740): ioctl
 *    SEC_NFC_WAKEUP = FIRM high (FIRM is the wake pin in normal mode, 4.9
 *    pdata->wake = pdata->firm), then OSI_delay(WAKEUP_DELAY) = 20 ms
 *    (libnfc-sec-vendor.conf; 10 ms default), then the write;
 *  - after SLEEP_TIMEOUT (1000 ms) idle, device_sleep(): ioctl SEC_NFC_SLEEP
 *    = FIRM low;
 *  - sec_nfc_set_mode(0): VEN off, FIRM low.
 *
 * sec_nfc_seq_check() validates a recorded timeline against these rules.
 */
#ifndef CROWNLTE_SEC_NFC_SEQ_H
#define CROWNLTE_SEC_NFC_SEQ_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint32_t u32;
#endif

#define SEC_NFC_SEQ_VEN_OFF_MS	20	/* 4.9 SEC_NFC_VEN_WAIT_TIME before the rise */
#define SEC_NFC_SEQ_BOOT_MS	10	/* 4.9 SEC_NFC_VEN_WAIT_TIME / 2 after it */
#define SEC_NFC_SEQ_WAKE_MS	20	/* HAL WAKEUP_DELAY (libnfc-sec-vendor.conf) */
#define SEC_NFC_SEQ_MAX		16

enum sec_nfc_seq_op {
	SEC_NFC_SEQ_VEN_ON,
	SEC_NFC_SEQ_VEN_OFF,
	SEC_NFC_SEQ_FIRM_HIGH,
	SEC_NFC_SEQ_FIRM_LOW,
	SEC_NFC_SEQ_NCI,	/* an NCI write to the chip */
};

struct sec_nfc_seq_ev {
	u8 op;
	u32 ms;			/* since the start of the timeline */
};

enum sec_nfc_seq_err {
	SEC_NFC_SEQ_OK = 0,
	SEC_NFC_SEQ_E_START,		/* does not start with VEN off */
	SEC_NFC_SEQ_E_RISE_FIRM,	/* VEN rise with FIRM high: bootloader boot */
	SEC_NFC_SEQ_E_RISE_SHORT,	/* VEN rise after < 20 ms off */
	SEC_NFC_SEQ_E_WAKE_EARLY,	/* wake (FIRM high) < 10 ms after the VEN rise */
	SEC_NFC_SEQ_E_NCI_OFF,		/* NCI write with VEN off */
	SEC_NFC_SEQ_E_NCI_ASLEEP,	/* NCI write with FIRM (wake) low */
	SEC_NFC_SEQ_E_NCI_EARLY,	/* NCI write < 20 ms after the wake */
	SEC_NFC_SEQ_E_END,		/* not left VEN off and FIRM low */
	SEC_NFC_SEQ_E_ORDER,		/* time goes backwards / too many events */
};

static inline const char *sec_nfc_seq_why(int e)
{
	switch (e) {
	case SEC_NFC_SEQ_OK:		return "ok";
	case SEC_NFC_SEQ_E_START:	return "not started from VEN off";
	case SEC_NFC_SEQ_E_RISE_FIRM:	return "VEN rise with FIRM high";
	case SEC_NFC_SEQ_E_RISE_SHORT:	return "VEN off < 20 ms before the rise";
	case SEC_NFC_SEQ_E_WAKE_EARLY:	return "wake < 10 ms after the VEN rise";
	case SEC_NFC_SEQ_E_NCI_OFF:	return "NCI with VEN off";
	case SEC_NFC_SEQ_E_NCI_ASLEEP:	return "NCI with the chip asleep (FIRM low)";
	case SEC_NFC_SEQ_E_NCI_EARLY:	return "NCI < 20 ms after the wake";
	case SEC_NFC_SEQ_E_END:		return "not left VEN off / FIRM low";
	case SEC_NFC_SEQ_E_ORDER:	return "bad timeline";
	}
	return "?";
}

/*
 * 0 if the timeline follows 4.9 + HAL, else an error code; *at gets the
 * index of the offending event (n for the end state).
 */
static inline int sec_nfc_seq_check(const struct sec_nfc_seq_ev *e, int n, int *at)
{
	bool ven = false, firm = false;
	u32 t_off = 0, t_on = 0, t_wake = 0, last = 0;
	int i;

	*at = 0;
	if (n <= 0 || n > SEC_NFC_SEQ_MAX)
		return SEC_NFC_SEQ_E_ORDER;
	if (e[0].op != SEC_NFC_SEQ_VEN_OFF)
		return SEC_NFC_SEQ_E_START;
	for (i = 0; i < n; i++) {
		u32 t = e[i].ms;

		*at = i;
		if (t < last)
			return SEC_NFC_SEQ_E_ORDER;
		last = t;
		switch (e[i].op) {
		case SEC_NFC_SEQ_VEN_OFF:
			if (ven || i == 0)
				t_off = t;
			ven = false;
			break;
		case SEC_NFC_SEQ_VEN_ON:
			if (ven)
				break;
			if (firm)
				return SEC_NFC_SEQ_E_RISE_FIRM;
			if (t - t_off < SEC_NFC_SEQ_VEN_OFF_MS)
				return SEC_NFC_SEQ_E_RISE_SHORT;
			ven = true;
			t_on = t;
			break;
		case SEC_NFC_SEQ_FIRM_HIGH:
			if (ven && !firm && t - t_on < SEC_NFC_SEQ_BOOT_MS)
				return SEC_NFC_SEQ_E_WAKE_EARLY;
			if (!firm)
				t_wake = t;
			firm = true;
			break;
		case SEC_NFC_SEQ_FIRM_LOW:
			firm = false;
			break;
		case SEC_NFC_SEQ_NCI:
			if (!ven)
				return SEC_NFC_SEQ_E_NCI_OFF;
			if (!firm)
				return SEC_NFC_SEQ_E_NCI_ASLEEP;
			if (t - t_wake < SEC_NFC_SEQ_WAKE_MS)
				return SEC_NFC_SEQ_E_NCI_EARLY;
			break;
		default:
			return SEC_NFC_SEQ_E_ORDER;
		}
	}
	*at = n;
	if (ven || firm)
		return SEC_NFC_SEQ_E_END;
	return SEC_NFC_SEQ_OK;
}

/*
 * The firmware version in a CORE_INIT_RSP (NCI 1.0): the vendor HAL takes
 * the first 3 of the last 4 payload bytes (manufacturer specific info,
 * nfc_nci_sec.so 0x13c88-0x13cd8). 4.9 on this phone: "... 45 00 51 02".
 * 0, or -1 if @rsp (@n bytes incl. the 3-byte header) is not a successful
 * CORE_INIT_RSP of consistent length.
 */
static inline int sec_nfc_init_fw_version(const u8 *rsp, int n, u8 v[3])
{
	if (n < 3 + 1 + 4 || rsp[0] != 0x40 || rsp[1] != 0x01 || rsp[2] != n - 3 ||
	    rsp[3] != 0x00)
		return -1;
	v[0] = rsp[n - 4];
	v[1] = rsp[n - 3];
	v[2] = rsp[n - 2];
	return 0;
}

/* the vendor image's version (sec_s3nrn82_firmware.bin header 0x10-0x12) */
static const u8 sec_nfc_image_version[3] = { 0x45, 0x00, 0x51 };

/* the owner's G-NFC-BL rule: all three bytes equal */
static inline bool sec_nfc_fw_exact(const u8 chip[3], const u8 img[3])
{
	return chip[0] == img[0] && chip[1] == img[1] && chip[2] == img[2];
}

/*
 * hw7 r1 (Sol R1-S1): the vendor HAL's check_update for the firmware image
 * (nfc_nci_sec.so nfc_hal_get_update_image() 0x128a0-0x12974, image type 1,
 * FW_UPDATE_MODE 0): byte 0 compared, byte 1 masked (the csel at 0x12930),
 * byte 2 compared (only byte 2: the firmware-version length is three, so
 * tail byte 3 is excluded); any difference -> the HAL updates the chip.
 * True = equal for the HAL: no update expected.
 */
static inline bool sec_nfc_fw_hal_equal(const u8 chip[3], const u8 img[3])
{
	return chip[0] == img[0] && chip[2] == img[2];
}

#endif /* CROWNLTE_SEC_NFC_SEQ_H */
