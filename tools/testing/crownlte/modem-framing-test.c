// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of the modem_v1 SIPC5 framing and the shared-memory ring
 * arithmetic: the real drivers/misc/modem_v1/include/sipc5.h and
 * include/circ_queue.h inline functions, and the real sipc5_build_config()/
 * sipc5_build_header() extracted from modem_io_device.c by
 * modem-framing-test.sh (framing_gen.h). Exit 0 = PASS.
 *
 *  F1 random frames (channel, length, alignment, max_tx_size): the header
 *     the AP builds parses back to the same channel, length, padding,
 *     multi-frame id/more bit, and the CP-side reader (sipc5_get_*) agrees;
 *  F2 ring write/read round trip at every wrap position, space/usage
 *     invariants, new-pointer arithmetic, validity checks;
 *  F3 the RX bounds rule of rxq_read(): a frame longer than the bytes in
 *     the ring is rejected.
 */
#include "framing_gen.h"

static unsigned long checks, fails;

#define CHECK(cond, ...) do {					\
	checks++;						\
	if (!(cond)) {						\
		fails++;					\
		if (fails < 40) {				\
			printf("FAIL %s:%d: ", __func__, __LINE__);	\
			printf(__VA_ARGS__);			\
			printf("\n");				\
		}						\
	}							\
} while (0)

static unsigned int rnd(void) { return (unsigned int)rand(); }

static void f1_frames(void)
{
	static const unsigned int chans[] = {
		SIPC5_CH_ID_FMT_0, SIPC5_CH_ID_FMT_1, SIPC5_CH_ID_RFS_0,
		SIPC5_CH_ID_BOOT_0, SIPC5_CH_ID_DUMP_0, SIPC_CH_ID_CS_VT_DATA,
		SIPC_CH_ID_CASS, 25, 28,
	};
	static const unsigned int mtu[] = { 0, 2048, 4096, 65535 };
	u8 buf[8 + 65536 + 16];
	int n;

	for (n = 0; n < 200000; n++) {
		struct io_device iod = { 0 };
		struct link_device ld = { 0 };
		unsigned int count, tx_bytes, remains, hdr, len, pad, info_start;
		u8 cfg;

		iod.id = chans[rnd() % (sizeof(chans) / sizeof(chans[0]))];
		iod.format = (sipc5_fmt_ch(iod.id) ? IPC_FMT :
			      sipc5_rfs_ch(iod.id) ? IPC_RFS :
			      sipc5_boot_ch(iod.id) ? IPC_BOOT :
			      sipc5_dump_ch(iod.id) ? IPC_DUMP : IPC_RAW);
		iod.max_tx_size = mtu[rnd() % 4];
		iod.info_id = rnd() & 0x7f;
		ld.aligned = rnd() & 1;
		info_start = iod.info_id;
		count = 1 + rnd() % 8192;
		/* misc_write: one frame carries at most max_tx_size - header */
		cfg = sipc5_build_config(&iod, &ld, count);
		CHECK(cfg != 0, "no cfg for format %d", iod.format);
		hdr = sipc5_get_hdr_len(&cfg);
		tx_bytes = iod.max_tx_size ?
			(count + hdr > iod.max_tx_size ? iod.max_tx_size - hdr : count) : count;
		remains = count - tx_bytes;
		CHECK(hdr == ((iod.max_tx_size && count + SIPC5_MIN_HEADER_SIZE > iod.max_tx_size) ?
			      SIPC5_HEADER_SIZE_WITH_CTL_FLD : SIPC5_MIN_HEADER_SIZE),
		      "hdr %u count %u mtu %u", hdr, count, iod.max_tx_size);

		memset(buf, 0xa5, sizeof(buf));
		sipc5_build_header(&iod, buf, cfg, tx_bytes, remains);
		CHECK(sipc5_start_valid(buf), "start");
		CHECK(sipc5_get_ch(buf) == iod.id, "ch %u", sipc5_get_ch(buf));
		CHECK(sipc5_get_hdr_len(buf) == hdr, "hdr len");
		len = sipc5_get_frame_len(buf);
		CHECK(len == hdr + tx_bytes, "frame len %u want %u", len, hdr + tx_bytes);
		pad = sipc5_get_total_len(buf) - len;
		CHECK(pad == (ld.aligned ? (8 - (len & 7)) % 8 : 0),
		      "pad %u len %u aligned %d", pad, len, ld.aligned);
		CHECK((len + pad) % (ld.aligned ? 8 : 1) == 0, "alignment");
		CHECK(sipc5_padding_exist(buf) == !!ld.aligned, "padding bit");
		if (hdr == SIPC5_HEADER_SIZE_WITH_CTL_FLD) {
			u8 ctrl = sipc5_get_ctrl(buf);

			CHECK(sipc5_multi_frame(buf), "multi bit");
			CHECK(!!(ctrl & 0x80) == (remains > 0), "more bit");
			CHECK((ctrl & 0x7f) == ((info_start + 1) & 0x7f),
			      "info id %u", ctrl & 0x7f);
		} else {
			CHECK(!sipc5_multi_frame(buf) && !sipc5_ext_len(buf), "single");
		}
	}
}

static void f2_ring(void)
{
	u8 ring[4096], src[4096], dst[4096];
	int n;

	for (n = 0; n < 200000; n++) {
		unsigned int qsize = 8 + rnd() % 4000;
		unsigned int in = rnd() % qsize, out = rnd() % qsize;
		unsigned int space = circ_get_space(qsize, in, out);
		unsigned int usage = circ_get_usage(qsize, in, out);
		unsigned int len, i, np;

		CHECK(circ_valid(qsize, in, out), "valid");
		CHECK(!circ_valid(qsize, qsize, out) && !circ_valid(qsize, in, qsize),
		      "invalid pointers accepted");
		CHECK(space + usage == qsize - 1, "space %u usage %u qsize %u",
		      space, usage, qsize);
		CHECK(circ_empty(in, out) == (usage == 0), "empty");
		CHECK(circ_full(qsize, in, out) == (space == 0), "full");

		len = rnd() % qsize;
		np = circ_new_ptr(qsize, in, len);
		CHECK(np == (in + len) % qsize, "new ptr");
		CHECK(circ_get_usage(qsize, np, in) == len % qsize, "usage after write");

		for (i = 0; i < len; i++)
			src[i] = (u8)rnd();
		memset(ring, 0, sizeof(ring));
		circ_write(ring, src, qsize, in, len);
		memset(dst, 0x5a, sizeof(dst));
		circ_read(dst, ring, qsize, in, len);
		CHECK(!memcmp(src, dst, len), "round trip qsize %u in %u len %u",
		      qsize, in, len);
		for (i = 0; i < len; i++)
			CHECK(ring[(in + i) % qsize] == src[i], "byte %u placed", i);
	}
}

/* rxq_read(): "if (unlikely(len > rest)) goto bad_msg" */
static void f3_bounds(void)
{
	u8 frm[8] = { SIPC5_START_MASK, SIPC5_CH_ID_FMT_0, 0, 0 };
	unsigned int rest, b;

	/* rxq_read() "BAD CFG": only 0b11111xxx starts a frame */
	for (b = 0; b < 256; b++) {
		u8 c = (u8)b;

		CHECK(sipc5_start_valid(&c) == ((b & 0xf8) == 0xf8), "start byte %#x", b);
	}

	for (rest = 0; rest < 300; rest++) {
		unsigned int flen = (rest * 7) % 600 + 4;

		frm[2] = flen & 0xff;
		frm[3] = flen >> 8;
		CHECK((sipc5_get_total_len(frm) > rest) == (flen > rest), "bounds");
	}
}

int main(void)
{
	srand(424242);
	f1_frames();
	f2_ring();
	f3_bounds();
	if (fails) {
		printf("modem-framing-test: FAIL %lu of %lu checks\n", fails, checks);
		return 1;
	}
	printf("modem-framing-test: PASS %lu checks\n", checks);
	return 0;
}
