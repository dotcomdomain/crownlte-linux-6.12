/* SPDX-License-Identifier: GPL-2.0 */
/* Host test of the crownlte S2 ttyBCM TX policy (bbd_rpc_lh.c, Sol R1 #3b). Run shub-tlf-test.sh. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <sys/types.h>

#define pr_debug(...) do { } while (0)
#define pr_info(...) do { } while (0)
#define pr_warn(...) do { } while (0)
#define pr_err(...) do { } while (0)
#define pr_err_ratelimited(fmt, ...) printf("    refuse: " fmt, ##__VA_ARGS__)
#define WARN_ON(x) (x)
#define EXPORT_SYMBOL(x)
#define __maybe_unused __attribute__((unused))
#define kzalloc(n, f) calloc(1, n)
#define kfree free
#define GFP_KERNEL 0
#define EPERM 1

ssize_t bbd_sensor_write(const char *buf, size_t size) { return size; }
void bcm_on_packet_received(void *p, unsigned char *d, unsigned int s) { }
static bool match_ret;
bool bbd_sensor_req_match(const unsigned char *p, size_t n) { return match_ret; }
static int dlw_ret;
int bbd_dlw_account(const unsigned char *p, size_t n, const char **why)
{
	*why = "dlw stub refuses, len";
	return dlw_ret;
}
struct bbd_tl_filter;

#include "bbd_rpc_lh_test.c"

static int fails;

static void check(const char *name, int got_ref, size_t got_out, int want_ref, size_t want_out)
{
	int ok = got_ref == want_ref && got_out == want_out;

	printf("%s %s (refused %d, out %zu)\n", ok ? "PASS" : "FAIL", name, got_ref, got_out);
	fails += !ok;
}

/* build an escaped frame: seq, payload, flags (+details) */
static size_t frame(unsigned char *o, unsigned char seq, unsigned short flags,
		    const unsigned char *det, int ndet, const unsigned char *pl, int n, int bad_crc)
{
	unsigned char m[4096], crc = 0;
	size_t k = 0, i, w = 0;

	m[k++] = seq;
	m[k++] = n & 0xff;
	m[k++] = flags & 0xff;
	for (i = 0; i < (size_t)ndet; i++)
		m[k++] = det[i];
	if (n)
		memcpy(m + k, pl, n);
	k += n;
	crc = crc_calc_many(&crc, &m[1], k - 1);
	crc = ((crc & 0x0F) << 4) | ((crc & 0xF0) >> 4);
	m[k++] = crc ^ (bad_crc ? 0x5a : 0);
	o[w++] = 0xB0; o[w++] = 0x00;
	for (i = 0; i < k; i++) {
		if (m[i] == 0xB0) { o[w++] = 0xB0; o[w++] = 0x03; }
		else if (m[i] == 0x11) { o[w++] = 0xB0; o[w++] = 0x04; }
		else if (m[i] == 0x13) { o[w++] = 0xB0; o[w++] = 0x05; }
		else o[w++] = m[i];
	}
	o[w++] = 0xB0; o[w++] = 0x01;
	return w;
}

int main(void)
{
	struct bbd_tl_filter *f = bbd_tl_filter_alloc();
	unsigned char out[16384], in[8192];
	size_t n, o;
	int r;
	/* 4.9 bcm477x_rpc_get_version(): ROM GetVersion, stream payload after the SSI control byte */
	static const unsigned char getver[] = { 0xB0, 0x00, 0x00, 0x02, 0x80, 0x03, 0x00, 0x00, 0x00, 0x01, 0xB1, 0xB0, 0x01 };
	unsigned char autob[32];

	bbd_tl_filter_reset(f);
	r = bbd_tl_filter_tx(f, getver, sizeof(getver), out, &o);
	check("4.9 GetVersion internal frame forwarded verbatim", r, o, 0, sizeof(getver));
	if (memcmp(out, getver, sizeof(getver)))
		printf("FAIL bytes differ\n"), fails++;

	memcpy(in, getver, sizeof(getver)); in[9] ^= 0x02;	/* payload byte: crc no longer matches */
	r = bbd_tl_filter_tx(f, in, sizeof(getver), out, &o);
	check("bad crc refused", r, o, 1, 0);

	memset(autob, 0x80, sizeof(autob));
	r = bbd_tl_filter_tx(f, autob, sizeof(autob), out, &o);
	check("autobaud bytes pass", r, o, 0, 32);

	in[0] = 0x55;
	r = bbd_tl_filter_tx(f, in, 1, out, &o);
	check("garbage byte refused", r, o, 1, 0);

	{
		unsigned char pl[] = { 0x05, 0x04, 0xAA, 0xB0, 0x11, 0x13 };
		n = frame(in, 1, 0, NULL, 0, pl, sizeof(pl), 0);
		r = bbd_tl_filter_tx(f, in, n, out, &o);
		check("rpc id 5 with escaped bytes forwarded", r, o, 0, n);
		/* split across two writes */
		r = bbd_tl_filter_tx(f, in, 5, out, &o);
		check("split frame part 1 held", r, o, 0, 0);
		if (bbd_tl_filter_pending(f) != 5) printf("FAIL pending %zu\n", bbd_tl_filter_pending(f)), fails++;
		r = bbd_tl_filter_tx(f, in + 5, n - 5, out, &o);
		check("split frame part 2 forwarded", r, o, 0, n);
	}
	{
		unsigned char pl[] = { 0x21, 0x01, 0x00 };	/* id 33 SensorResponse */
		n = frame(in, 2, 0, NULL, 0, pl, sizeof(pl), 0);
		r = bbd_tl_filter_tx(f, in, n, out, &o);
		check("rpc id 33 (chip->host) refused", r, o, 1, 0);
	}
	{
		unsigned char pl[] = { 0x80, 0x40, 0x01, 0x00 };	/* id 64 */
		n = frame(in, 3, 0, NULL, 0, pl, sizeof(pl), 0);
		r = bbd_tl_filter_tx(f, in, n, out, &o);
		check("rpc id 64 refused", r, o, 1, 0);
	}
	{
		unsigned char pl[] = { 0x20, 0x03, 0x01, 0x00, 0x42 };	/* id 32 SensorRequest */
		n = frame(in, 4, 0, NULL, 0, pl, sizeof(pl), 0);
		match_ret = false;
		r = bbd_tl_filter_tx(f, in, n, out, &o);
		check("sensor request not queued by the kernel refused", r, o, 1, 0);
		match_ret = true;
		r = bbd_tl_filter_tx(f, in, n, out, &o);
		check("sensor request queued by the kernel forwarded", r, o, 0, n);
	}
	{
		unsigned char pl[20], det[] = { 0x01, 0x00 };	/* FLAG_EXTENDED -> INTERNAL */
		memset(pl, 0x7e, sizeof(pl));
		n = frame(in, 5, 0x80, det, 2, pl, sizeof(pl), 0);
		dlw_ret = -EPERM;
		r = bbd_tl_filter_tx(f, in, n, out, &o);
		check("20-byte internal packet outside the window refused", r, o, 1, 0);
		dlw_ret = 0;
		r = bbd_tl_filter_tx(f, in, n, out, &o);
		check("20-byte internal packet inside the window forwarded", r, o, 0, n);
	}
	{
		unsigned char pl[] = { 0x01, 0x00 }, det[] = { 0x04, 0x00 };	/* extended bit 10: unknown */
		n = frame(in, 6, 0x80, det, 2, pl, sizeof(pl), 0);
		r = bbd_tl_filter_tx(f, in, n, out, &o);
		check("unknown transport flag refused", r, o, 1, 0);
	}
	{
		unsigned char pl[] = { 0x05, 0x09, 0x01 };	/* rpc longer than packet */
		n = frame(in, 7, 0, NULL, 0, pl, sizeof(pl), 0);
		r = bbd_tl_filter_tx(f, in, n, out, &o);
		check("truncated rpc refused", r, o, 1, 0);
	}
	{
		unsigned char ack[1] = { 0 };	/* pure ack: flag PACKET_ACK, no payload */
		n = frame(in, 8, 0x01, ack, 1, NULL, 0, 0);
		r = bbd_tl_filter_tx(f, in, n, out, &o);
		check("pure ack frame forwarded", r, o, 0, n);
	}
	{
		unsigned char big[2200];
		memset(big, 0x05, sizeof(big));
		in[0] = 0xB0; in[1] = 0x00;
		memcpy(in + 2, big, sizeof(big));
		in[2 + sizeof(big)] = 0xB0; in[3 + sizeof(big)] = 0x01;
		r = bbd_tl_filter_tx(f, in, 4 + sizeof(big), out, &o);
		check("oversized frame refused", r, o, 1, 0);
	}
	printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
	return fails != 0;
}
