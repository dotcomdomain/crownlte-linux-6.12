/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte sec-nfc: the poll() result (int14 r6), host-testable
 * (tools/testing/crownlte/sec-nfc-poll-test.c).
 *
 * The vendor HAL (nfc_nci_sec.so read_thread()) blocks in select() on
 * /dev/sec-nfc and its closer pipe, without a timeout, and calls
 * device_read() whenever select() reports the device readable; select()
 * counts EPOLLERR and EPOLLHUP as readable. 4.9 returned -ENODEV cast to a
 * mask while the chip was off (EPOLLIN among its bits), and so did this
 * driver as EPOLLERR: with the chip off (a SET_MODE bootloader refused by
 * the closed gates G-NFC-FW and G-NFC-BL), the HAL's read thread spun on
 * read() = -ENODEV, about 1300 log lines a second (int14-r5, 2026-11-16).
 * With the chip off nothing can be read: report nothing ready, so the HAL
 * waits in select() until it closes the device (its closer pipe) or the
 * chip, powered again by a later SET_MODE, raises its interrupt.
 */
#ifndef CROWNLTE_SEC_NFC_POLL_H
#define CROWNLTE_SEC_NFC_POLL_H

#ifdef __KERNEL__
#include <linux/poll.h>
#include <linux/types.h>
#define SEC_NFC_POLL_T	__poll_t
#else
#include <stdbool.h>
#include <sys/epoll.h>
#define SEC_NFC_POLL_T	unsigned int
#endif

/* @off: the chip is off (mode OFF); @pending: a message is ready to read */
static inline SEC_NFC_POLL_T sec_nfc_poll_mask(bool off, bool pending)
{
	if (off)
		return 0;
	return pending ? (EPOLLIN | EPOLLRDNORM) : 0;
}

#endif
