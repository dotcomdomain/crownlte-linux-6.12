// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of the crownlte TEE R1 read-only RPMB relay policy
 * (drivers/ufs/host/crownlte-srpmb-ro-policy.h) and of the independent UFS
 * guard exception (drivers/ufs/core/ufshcd-readonly.h,
 * ufshcd_rpmb_read_command()), both used verbatim.
 *
 *  1. every WSM request type (0..16, 0xffffffff) x every frame request type
 *     (0x0000..0xffff) at a valid read length: only type 3 + 0x0004 served;
 *  2. length boundaries for type 3 + 0x0004 (0, 1, 511, 512, 513, ..., 16384,
 *     16896, 32768, 0xffffffff);
 *  3. refusal status codes (the 4.9 code for the same failure) and names;
 *  4. frame field offsets (type 510-511, count 506-507, address 504-505 BE);
 *  5. end to end: what the relay would send for a served request passes the
 *     guard; nothing is sent for a refused request;
 *  6. the guard alone: every byte of the 12-byte CDB set to every value,
 *     LUN, tag, direction, buffer length and OUT payload frame type: only
 *     the exact read shapes pass; the normal read-only list still refuses
 *     SECURITY PROTOCOL;
 *  7. 2M random (type, length, frame) requests: served implies type 3,
 *     frame 0x0004, length 512..16384 in frames.
 * Any FAIL line makes the exit status non-zero.
 *
 * Usage: tools/testing/crownlte/srpmb-ro-test.sh (from the kernel tree)
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "crownlte-srpmb-ro-policy.h"
#include "ufshcd-readonly.h"

static unsigned long checks, fails;

#define CHECK(cond, ...) do {						\
	checks++;							\
	if (!(cond)) {							\
		fails++;						\
		if (fails <= 40) {					\
			printf("FAIL %s:%d: ", __func__, __LINE__);	\
			printf(__VA_ARGS__);				\
			printf("\n");					\
		}							\
	}								\
} while (0)

#define WLUN 0xC144ULL

static void mkframe(u8 *f, u16 req, u16 addr, u16 count)
{
	memset(f, 0xa5, SRPMB_RO_FRAME_SIZE);	/* stuff, MAC, data, nonce: noise */
	f[504] = addr >> 8;
	f[505] = addr;
	f[506] = count >> 8;
	f[507] = count;
	f[508] = 0;
	f[509] = 0;
	f[510] = req >> 8;
	f[511] = req;
}

static int valid_len(uint32_t len)
{
	return len >= 512 && len <= 16384 && len % 512 == 0;
}

/* what the guard sees for the relay's OUT and IN of a served request */
static int guard_out(const u8 *frame)
{
	u8 cdb[12];

	srpmb_ro_cdb(cdb, 1, SRPMB_RO_FRAME_SIZE);
	return ufshcd_rpmb_read_command(cdb, 12, UFSHCD_RO_DIR_OUT, WLUN,
					SRPMB_RO_FRAME_SIZE, 1,
					srpmb_ro_be16(frame + 510));
}

static int guard_in(uint32_t len)
{
	u8 cdb[12];

	srpmb_ro_cdb(cdb, 0, len);
	return ufshcd_rpmb_read_command(cdb, 12, UFSHCD_RO_DIR_IN, WLUN, len, 1, -1);
}

/*
 * Model of srpmb_ro_work(): the decision and, for a served read, the SCSI
 * commands the relay issues (each must pass the guard). Returns the status
 * written back; *n_out / *n_in count commands issued.
 */
static uint32_t relay_model(uint32_t type, uint32_t len, const u8 *wsm_frame,
			    int *n_out, int *n_in)
{
	u8 copy[SRPMB_RO_FRAME_SIZE];
	enum srpmb_ro_decision d;

	*n_out = *n_in = 0;
	memcpy(copy, wsm_frame, sizeof(copy));
	d = srpmb_ro_classify(type, len, copy);
	if (d != SRPMB_RO_SERVE_READ)
		return srpmb_ro_refusal_status(d);
	/* srpmb_ro_send_read_request(): re-check of the copy */
	if (srpmb_ro_frame(copy).req != SRPMB_RO_REQ_AUTH_READ)
		return SRPMB_RO_ST_READ_OUT_ERROR;
	(*n_out)++;
	if (!guard_out(copy))
		return SRPMB_RO_ST_READ_OUT_ERROR;
	(*n_in)++;
	if (!guard_in(len))
		return SRPMB_RO_ST_READ_IN_ERROR;
	return SRPMB_RO_ST_PASSED;
}

static enum srpmb_ro_decision expected(uint32_t type, uint32_t len, u16 req)
{
	if (type == 1)
		return SRPMB_RO_REFUSE_WSM_COUNTER;
	if (type == 2)
		return SRPMB_RO_REFUSE_WSM_WRITE;
	if (type != 3)
		return SRPMB_RO_REFUSE_WSM_UNKNOWN;
	if (!valid_len(len))
		return SRPMB_RO_REFUSE_READ_LEN;
	switch (req) {
	case 4: return SRPMB_RO_SERVE_READ;
	case 1: return SRPMB_RO_REFUSE_FRAME_KEY;
	case 2: return SRPMB_RO_REFUSE_FRAME_COUNTER;
	case 3: return SRPMB_RO_REFUSE_FRAME_WRITE;
	case 5: return SRPMB_RO_REFUSE_FRAME_RESULT;
	case 6: return SRPMB_RO_REFUSE_FRAME_CONFIG;
	default: return SRPMB_RO_REFUSE_FRAME_OTHER;
	}
}

static uint32_t expected_status(enum srpmb_ro_decision d)
{
	switch (d) {
	case SRPMB_RO_SERVE_READ: return 0xBABA;
	case SRPMB_RO_REFUSE_WSM_COUNTER: return 0x602;
	case SRPMB_RO_REFUSE_WSM_WRITE: return 0x605;
	case SRPMB_RO_REFUSE_WSM_UNKNOWN: return 0x60B;
	case SRPMB_RO_REFUSE_READ_LEN: return 0x608;
	default: return 0x609;
	}
}

static void test_types_x_frames(void)
{
	static const uint32_t types[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 16,
					  0x100, 0x80000003, 0xffffffff };
	unsigned int ti, served = 0;
	u8 f[SRPMB_RO_FRAME_SIZE];

	for (ti = 0; ti < sizeof(types) / sizeof(types[0]); ti++) {
		uint32_t req;

		for (req = 0; req <= 0xffff; req++) {
			uint32_t len = 512 * (1 + req % 32);
			enum srpmb_ro_decision d, e;
			int n_out, n_in;
			uint32_t st;

			mkframe(f, req, req ^ 0x1234, 1 + req % 32);
			d = srpmb_ro_classify(types[ti], len, f);
			e = expected(types[ti], len, req);
			CHECK(d == e, "type %u frame 0x%04x len %u: decision %d, want %d",
			      types[ti], req, len, d, e);
			st = relay_model(types[ti], len, f, &n_out, &n_in);
			CHECK(st == expected_status(e),
			      "type %u frame 0x%04x: status 0x%x, want 0x%x",
			      types[ti], req, st, expected_status(e));
			if (e == SRPMB_RO_SERVE_READ) {
				served++;
				CHECK(n_out == 1 && n_in == 1,
				      "served read issued %d OUT %d IN", n_out, n_in);
			} else {
				CHECK(n_out == 0 && n_in == 0,
				      "refused type %u frame 0x%04x issued %d OUT %d IN",
				      types[ti], req, n_out, n_in);
			}
		}
	}
	CHECK(served == 1, "served %u (type, frame) pairs, want exactly 1", served);
	printf("types x frames: %u checks so far, %u served pair\n",
	       (unsigned int)checks, served);
}

static void test_lengths(void)
{
	static const uint32_t lens[] = { 0, 1, 2, 256, 510, 511, 512, 513, 1023,
		1024, 1025, 1536, 4096, 8192, 15872, 16383, 16384, 16385, 16896,
		17408, 32256, 32768, 32769, 65536, 0x7fffffff, 0x80000000,
		0xfffffe00, 0xffffffff };
	unsigned int i;
	u8 f[SRPMB_RO_FRAME_SIZE];

	mkframe(f, 4, 0x10, 1);
	for (i = 0; i < sizeof(lens) / sizeof(lens[0]); i++) {
		enum srpmb_ro_decision d = srpmb_ro_classify(3, lens[i], f);
		int n_out, n_in;

		CHECK((d == SRPMB_RO_SERVE_READ) == valid_len(lens[i]),
		      "read len %u: decision %d", lens[i], d);
		if (!valid_len(lens[i]))
			CHECK(d == SRPMB_RO_REFUSE_READ_LEN && relay_model(3, lens[i], f,
			      &n_out, &n_in) == 0x608 && !n_out && !n_in,
			      "bad len %u not refused as READ_LEN", lens[i]);
		/* a bad length on a write or counter request is still that refusal */
		CHECK(srpmb_ro_classify(2, lens[i], f) == SRPMB_RO_REFUSE_WSM_WRITE,
		      "type 2 len %u", lens[i]);
		CHECK(srpmb_ro_classify(1, lens[i], f) == SRPMB_RO_REFUSE_WSM_COUNTER,
		      "type 1 len %u", lens[i]);
	}
	for (i = 512; i <= 16384; i += 512)
		CHECK(guard_in(i), "guard refuses IN %u", i);
}

static void test_status_names(void)
{
	int d;

	for (d = 0; d < SRPMB_RO_NR_DECISIONS; d++) {
		const char *n = srpmb_ro_decision_name(d);

		CHECK(n && strcmp(n, "?"), "decision %d has no name", d);
		if (d)
			CHECK(srpmb_ro_refusal_status(d) == expected_status(d) &&
			      srpmb_ro_refusal_status(d) != SRPMB_RO_ST_PASSED &&
			      srpmb_ro_refusal_status(d) != SRPMB_RO_ST_IN_PROGRESS &&
			      srpmb_ro_refusal_status(d) != 0,
			      "decision %d status 0x%x", d, srpmb_ro_refusal_status(d));
	}
	CHECK(srpmb_ro_refusal_status(SRPMB_RO_NR_DECISIONS) == 0x60B,
	      "out of range decision status");
}

static void test_frame_fields(void)
{
	u8 f[SRPMB_RO_FRAME_SIZE];
	struct srpmb_ro_frame_info fi;
	int i;

	memset(f, 0, sizeof(f));
	for (i = 0; i < 512; i++)
		f[i] = i * 7 + 3;
	fi = srpmb_ro_frame(f);
	CHECK(fi.req == (f[510] << 8 | f[511]), "req field");
	CHECK(fi.count == (f[506] << 8 | f[507]), "count field");
	CHECK(fi.addr == (f[504] << 8 | f[505]), "addr field");
	/* byte order: 0x0400 (little-endian 0x0004) is not a read */
	mkframe(f, 0x0400, 0, 1);
	CHECK(srpmb_ro_classify(3, 512, f) == SRPMB_RO_REFUSE_FRAME_OTHER,
	      "little-endian 0x0004 accepted");
	/* the result field (508-509) is not the request field */
	mkframe(f, 3, 0, 1);
	f[508] = 0;
	f[509] = 4;
	CHECK(srpmb_ro_classify(3, 512, f) == SRPMB_RO_REFUSE_FRAME_WRITE,
	      "result field taken as request");
	/* frame 0x0004 at the start of the 512 bytes only (4.9 swap order) */
	mkframe(f, 3, 0, 1);
	f[0] = 0;
	f[1] = 4;
	CHECK(srpmb_ro_classify(3, 512, f) == SRPMB_RO_REFUSE_FRAME_WRITE,
	      "byte 0-1 taken as request");
}

static void test_guard(void)
{
	u8 good[12], cdb[12];
	int out, b, v;

	for (out = 0; out <= 1; out++) {
		uint32_t len = out ? 512 : 1024;
		enum ufshcd_ro_dir dir = out ? UFSHCD_RO_DIR_OUT : UFSHCD_RO_DIR_IN;
		int req = out ? 4 : -1;

		srpmb_ro_cdb(good, out, len);
		CHECK(ufshcd_rpmb_read_command(good, 12, dir, WLUN, len, 1, req),
		      "good %s refused", out ? "OUT" : "IN");
		/* the normal read-only list never takes SECURITY PROTOCOL */
		CHECK(!ufshcd_read_only_command(good, 12, out),
		      "read-only list takes %02x", good[0]);
		CHECK(!ufshcd_read_only_command(good, 12, 0),
		      "read-only list takes %02x as data-in", good[0]);
		/* every CDB byte, every value */
		for (b = 0; b < 12; b++) {
			for (v = 0; v < 256; v++) {
				uint32_t t;
				int ok;

				memcpy(cdb, good, 12);
				if (cdb[b] == v)
					continue;
				cdb[b] = v;
				t = (uint32_t)cdb[6] << 24 | cdb[7] << 16 | cdb[8] << 8 | cdb[9];
				/* length bytes: let the buffer follow the CDB */
				ok = ufshcd_rpmb_read_command(cdb, 12, dir, WLUN,
							      b >= 6 && b <= 9 ? t : len, 1, req);
				if (out)
					CHECK(!ok, "OUT cdb[%d]=%02x passed", b, v);
				else if (b >= 6 && b <= 9)
					CHECK(ok == valid_len(t), "IN len %u: %d", t, ok);
				else
					CHECK(!ok, "IN cdb[%d]=%02x passed", b, v);
			}
		}
		/* cdb length, LUN, tag, direction, buffer length */
		for (v = 0; v <= 16; v++)
			if (v != 12)
				CHECK(!ufshcd_rpmb_read_command(good, v, dir, WLUN, len, 1, req),
				      "cmd_len %d passed", v);
		{
			static const unsigned long long luns[] = { 0, 1, 2, 7, 0xC150,
				0xC101, 0xC144 | 0x10000, 0xC4, 0x44, 0xC145, 0xC143 };
			unsigned int i;

			for (i = 0; i < sizeof(luns) / sizeof(luns[0]); i++)
				CHECK(!ufshcd_rpmb_read_command(good, 12, dir, luns[i], len, 1, req),
				      "lun %llx passed", luns[i]);
		}
		CHECK(!ufshcd_rpmb_read_command(good, 12, dir, WLUN, len, 0, req),
		      "untagged %s passed", out ? "OUT" : "IN");
		CHECK(!ufshcd_rpmb_read_command(NULL, 12, dir, WLUN, len, 1, req),
		      "NULL cdb passed");
		for (v = UFSHCD_RO_DIR_NONE; v <= UFSHCD_RO_DIR_BIDI; v++)
			if ((enum ufshcd_ro_dir)v != dir)
				CHECK(!ufshcd_rpmb_read_command(good, 12, v, WLUN, len, 1, req),
				      "%s with dir %d passed", out ? "OUT" : "IN", v);
		CHECK(!ufshcd_rpmb_read_command(good, 12, dir, WLUN, len + 512, 1, req),
		      "buffer longer than CDB passed");
		CHECK(!ufshcd_rpmb_read_command(good, 12, dir, WLUN, len - 1, 1, req),
		      "buffer shorter than CDB passed");
	}
	/* OUT payload frame type: only 0x0004 */
	srpmb_ro_cdb(good, 1, 512);
	for (v = -1; v <= 0xffff; v++)
		CHECK(ufshcd_rpmb_read_command(good, 12, UFSHCD_RO_DIR_OUT, WLUN, 512, 1, v)
		      == (v == 4), "OUT frame %d", v);
	/* OUT of more than one frame (a 4.9 WRITE_DATA shape) */
	for (v = 1024; v <= 32768; v += 512) {
		srpmb_ro_cdb(cdb, 1, v);
		CHECK(!ufshcd_rpmb_read_command(cdb, 12, UFSHCD_RO_DIR_OUT, WLUN, v, 1, 4),
		      "OUT of %d bytes passed", v);
	}
	/* IN beyond 16 KiB */
	srpmb_ro_cdb(cdb, 0, 16896);
	CHECK(!ufshcd_rpmb_read_command(cdb, 12, UFSHCD_RO_DIR_IN, WLUN, 16896, 1, -1),
	      "IN 16896 passed");
}

static uint64_t rng = 0x9e3779b97f4a7c15ULL;

static uint32_t rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return (uint32_t)(rng >> 16);
}

static void test_random(void)
{
	u8 f[SRPMB_RO_FRAME_SIZE];
	unsigned long i, served = 0;

	for (i = 0; i < 2000000; i++) {
		uint32_t type = rnd() % 8 == 0 ? rnd() : rnd() % 5;
		uint32_t len = rnd() % 4 == 0 ? rnd() : 512 * (rnd() % 70);
		u16 req = rnd() % 3 == 0 ? (u16)rnd() : rnd() % 8;
		int n_out, n_in;
		unsigned int j;
		uint32_t st;

		for (j = 0; j < SRPMB_RO_FRAME_SIZE; j++)
			f[j] = rnd();
		f[510] = req >> 8;
		f[511] = req;
		st = relay_model(type, len, f, &n_out, &n_in);
		if (n_out || n_in || st == SRPMB_RO_ST_PASSED) {
			served++;
			CHECK(type == 3 && req == 4 && valid_len(len) && n_out == 1 &&
			      n_in == 1 && st == SRPMB_RO_ST_PASSED,
			      "random: type %u len %u frame 0x%04x served", type, len, req);
		} else {
			CHECK(st == expected_status(expected(type, len, req)),
			      "random: type %u len %u frame 0x%04x status 0x%x",
			      type, len, req, st);
		}
	}
	printf("random: 2000000 requests, %lu served\n", served);
}

int main(void)
{
	test_types_x_frames();
	test_lengths();
	test_status_names();
	test_frame_fields();
	test_guard();
	test_random();
	printf("%s: %lu checks, %lu FAIL\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
