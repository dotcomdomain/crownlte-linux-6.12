// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of drivers/misc/crownlte-sec-nfc-poll.h (int14 r6): the vendor
 * HAL's read thread against the driver's poll() and read().
 *
 * Model of nfc_nci_sec.so read_thread() (decompiled from the shipped
 * vendor library, sha256 14c19ad4...): loop { select() on the device and
 * the closer pipe, no timeout; select() returns as soon as the device mask
 * has a readable bit (EPOLLIN, EPOLLRDNORM, EPOLLRDBAND, EPOLLHUP or
 * EPOLLERR, as the kernel's POLLIN_SET); if readable, device_read(): up to
 * 3 read() attempts 2 ms apart, one "Read error" log line when they fail }.
 * Driver read(): -ENODEV while the chip is off, the message once the
 * interrupt raised the count. A select() with nothing readable blocks
 * until an event: the HAL's close (closer pipe), or the chip interrupt.
 */
#include <stdio.h>
#include <string.h>

#include "crownlte-sec-nfc-poll.h"

#define POLLIN_SET	(EPOLLRDNORM | EPOLLRDBAND | EPOLLIN | EPOLLHUP | EPOLLERR)

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; \
	printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* the 4.9 mask while off: (unsigned int)-ENODEV, the regression this fixes */
static unsigned int mask_49(bool off, bool pending)
{
	if (off)
		return (unsigned int)-19;
	return pending ? (EPOLLIN | EPOLLRDNORM) : 0;
}

struct run { long reads, log_lines, messages, wakeups; bool exited; };

/*
 * @mask: the driver's poll() under test. Events over @ms milliseconds of
 * HAL life: the chip is off until @on_at (-1: never), a message arrives at
 * @msg_at (needs the chip on), the HAL closes at @close_at. Each select()
 * that returns at once costs the 3 read() attempts (6 ms of OSI_delay).
 */
static struct run hal(unsigned int (*mask)(bool, bool), long ms, long on_at, long msg_at,
		      long close_at)
{
	struct run r = { 0 };
	long t = 0;
	bool pending = false;

	while (t < ms) {
		bool off = on_at < 0 || t < on_at;
		unsigned int m;

		if (t >= close_at) {
			r.exited = true;		/* closer pipe: read_thread ends */
			break;
		}
		if (!off && msg_at >= 0 && t >= msg_at && !r.messages)
			pending = true;
		m = mask(off, pending);
		if (!(m & POLLIN_SET)) {
			/* select() sleeps until the next event */
			long next = close_at;

			if (off && on_at >= 0 && on_at > t && on_at < next)
				next = on_at;
			if (!off && msg_at > t && msg_at < next && !r.messages)
				next = msg_at;
			if (next >= ms)
				break;
			r.wakeups++;
			t = next;
			continue;
		}
		/* device_read(): up to 3 attempts */
		if (off) {
			r.reads += 3;
			r.log_lines++;
			t += 6;
		} else if (pending) {
			r.reads++;
			r.messages++;
			pending = false;
			t += 1;
		} else {
			t += 1;
		}
	}
	return r;
}

int main(void)
{
	struct run r;

	/* the mask itself */
	CHECK(sec_nfc_poll_mask(true, false) == 0);
	CHECK(sec_nfc_poll_mask(true, true) == 0);
	CHECK(sec_nfc_poll_mask(false, false) == 0);
	CHECK(sec_nfc_poll_mask(false, true) == (EPOLLIN | EPOLLRDNORM));
	CHECK(!(sec_nfc_poll_mask(true, false) & POLLIN_SET));

	/* int14-r5 2026-11-16: SET_MODE bootloader refused, chip off, 7 min */
	r = hal(sec_nfc_poll_mask, 420000, -1, -1, 420000);
	printf("refused bootloader, chip off for 420 s: %ld reads, %ld log lines\n",
	       r.reads, r.log_lines);
	CHECK(r.reads == 0 && r.log_lines == 0);
	r = hal(mask_49, 420000, -1, -1, 420000);
	printf("  with 4.9's mask (the bug): %ld reads, %ld log lines\n", r.reads, r.log_lines);
	CHECK(r.log_lines > 60000);			/* it spins: the regression is real */

	/* the HAL closes while the chip is off: the read thread ends, no read */
	r = hal(sec_nfc_poll_mask, 10000, -1, -1, 2000);
	CHECK(r.exited && r.reads == 0);

	/* chip powered later (SET_MODE normal), then a message: read once */
	r = hal(sec_nfc_poll_mask, 10000, 1000, 1500, 9000);
	printf("chip on at 1 s, message at 1.5 s: %ld reads, %ld messages, %ld log lines\n",
	       r.reads, r.messages, r.log_lines);
	CHECK(r.messages == 1 && r.reads == 1 && r.log_lines == 0 && r.exited);

	/* chip on, no message: no read at all */
	r = hal(sec_nfc_poll_mask, 10000, 0, -1, 9000);
	CHECK(r.reads == 0 && r.exited);

	printf("sec-nfc-poll-test: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
