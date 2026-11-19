// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of the SBD shared-memory layout bounds (fix round 6, Sol R1 S1;
 * Documentation/crownlte/modem-1.md section 7): sbd_layout_check(),
 * desc_alloc() and buff_alloc() extracted unchanged from
 * drivers/misc/modem_v1/link_device_memory_sbd.c by modem-sbd-layout-test.sh,
 * with the real region constants and descriptor structs of include/sbd.h.
 * - the phone's DT iodev rings fit the observed 5 MiB IPC window, and do
 *   not fit a 4 MiB one (the shm_ipc minimum covers only the legacy map);
 * - the check equals a simulation of the INIT_START allocation sequence
 *   (setup_desc_rgn, then per channel UL and DL buffers and SBD vectors):
 *   it passes exactly when every allocation succeeds inside its region;
 * - R7 (S16): the u16 ring length and buffer size, 8-byte slots in DL
 *   zero-copy rings;
 * - exact fits, one byte over, 32-bit products that would wrap, too many
 *   channels; the allocators refuse past their region and never wrap.
 */
#include "sbd_layout_gen.h"

static unsigned long checks, fails;

#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; if (fails < 40) { \
	printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static u8 shm[0x500000 + 64];

struct ring { unsigned int len[2], size[2]; bool zc; };

/* the phone's DT iodevs with SBD rings (UL n/size, DL n/size), incl. smd4/ciq0 */
static const struct ring PHONE[] = {
	{ { 16, 16 }, { 2048, 2048 } },		/* umts_cass */
	{ { 16, 32 }, { 4096, 4096 } },		/* umts_ipc0 */
	{ { 16, 32 }, { 4096, 4096 } },		/* umts_ipc1 */
	{ { 16, 512 }, { 2048, 2048 } },	/* umts_rfs0 */
	{ { 32, 64 }, { 2048, 2048 } },		/* umts_csd */
	{ { 16, 16 }, { 2048, 2048 } },		/* umts_router */
	{ { 16, 128 }, { 2048, 2048 } },	/* umts_dm0 */
	{ { 256, 256 }, { 2048, 2048 } },	/* multipdp_hiprio */
	{ { 512, 2048 }, { 2048, 8 }, true },	/* multipdp (zero-copy DL: 8-byte ZMB offsets) */
	{ { 16, 128 }, { 2048, 2048 } },	/* smd4 (not created: region) */
	{ { 16, 128 }, { 2048, 2048 } },	/* umts_ciq0 (not created: region) */
};

static void setup(struct sbd_link_device *sl, unsigned int size, const struct ring *r, unsigned int n)
{
	memset(sl, 0, sizeof(*sl));
	sl->shmem = shm;
	sl->shmem_size = size;
	sl->num_channels = n;
	for (unsigned int i = 0; i < n && i < MAX_LINK_CHANNELS; i++)
		for (int d = 0; d < ULDL; d++) {
			sl->link_attr[i].rb_len[d] = r[i].len[d];
			sl->link_attr[i].buff_size[d] = r[i].size[d];
			sl->link_attr[i].zerocopy = r[i].zc;
		}
}

/* the INIT_START allocation order (init_sbd_link -> init_sbd_ipc) */
static int simulate(struct sbd_link_device *sl)
{
	/* init_sbd_link() clears the whole descriptor region first */
	if (sl->shmem_size < DESC_RGN_OFFSET + DESC_RGN_SIZE)
		return 0;
	sl->desc_alloc_offset = DESC_RGN_OFFSET;
	sl->buff_alloc_offset = BUFF_RGN_OFFSET;
	if (!desc_alloc(sl, sizeof(struct sbd_global_desc)))
		return 0;
	if (!desc_alloc(sl, sizeof(u16) * ULDL * RDWR * sl->num_channels))
		return 0;
	for (unsigned int i = 0; i < sl->num_channels; i++) {
		for (int d = 0; d < ULDL; d++) {
			u32 n = sl->link_attr[i].rb_len[d], s = sl->link_attr[i].buff_size[d];

			/* R7: the u16 descriptor fields; the 8-byte offsets of a DL zero-copy ring */
			if (n > 0xffff || s > 0xffff)
				return 0;
			if (d == DL && sl->link_attr[i].zerocopy && (n < 2 || s < 8))
				return 0;
			u8 *b = buff_alloc(sl, n * s);
			u8 *a1, *a2;

			if (!b || (u64)n * s > 0xffffffffull)
				return 0;
			CHECK(b >= shm + BUFF_RGN_OFFSET && b + n * s <= shm + sl->shmem_size,
			      "buffer outside the window");
			a1 = desc_alloc(sl, n * sizeof(u32));
			a2 = desc_alloc(sl, n * sizeof(u32));
			if (!a1 || !a2)
				return 0;
			CHECK(a2 + n * sizeof(u32) <= shm + DESC_RGN_OFFSET + DESC_RGN_SIZE,
			      "SBD vectors outside the descriptor region");
		}
	}
	return 1;
}

static void expect(const char *name, unsigned int size, const struct ring *r, unsigned int n, int fits)
{
	struct sbd_link_device sl;
	int rc;

	setup(&sl, size, r, n);
	rc = sbd_layout_check(&sl);
	CHECK((rc == 0) == fits, "%s: check %d, expected %s", name, rc, fits ? "fit" : "no fit");
	if (n <= MAX_LINK_CHANNELS) {
		setup(&sl, size, r, n);
		CHECK(simulate(&sl) == (rc == 0), "%s: check %d disagrees with the allocations", name, rc);
	}
}

static unsigned int rnd(void)
{
	return (unsigned int)rand() << 16 ^ (unsigned int)rand();
}

int main(void)
{
	struct ring r[MAX_LINK_CHANNELS + 1];
	struct sbd_link_device sl;
	u64 need = 0;

	expect("phone, 5 MiB", 0x500000, PHONE, 11, 1);
	expect("phone without smd4/ciq0, 5 MiB", 0x500000, PHONE, 9, 1);
	expect("phone, 4 MiB", 0x400000, PHONE, 11, 0);
	expect("phone without smd4/ciq0, 4 MiB", 0x400000, PHONE, 9, 0);
	expect("window below the buffer region", BUFF_RGN_OFFSET - 1, PHONE, 1, 0);
	expect("no channels", BUFF_RGN_OFFSET, PHONE, 0, 1);

	/* buffers: exactly the window, one byte more */
	for (int i = 0; i < 11; i++)
		for (int d = 0; d < ULDL; d++)
			need += (u64)PHONE[i].len[d] * PHONE[i].size[d];
	expect("buffers exactly fill", BUFF_RGN_OFFSET + (unsigned int)need, PHONE, 11, 1);
	expect("buffers one byte over", BUFF_RGN_OFFSET + (unsigned int)need - 1, PHONE, 11, 0);

	/* descriptors: the region is DESC_RGN_SIZE; one ring of n vectors, around the edge */
	unsigned int n0 = (DESC_RGN_SIZE - sizeof(struct sbd_global_desc) - sizeof(u16) * ULDL * RDWR) / 8;

	for (unsigned int n = n0 - 200; n < n0 + 200; n++) {
		r[0] = (struct ring){ { n, 0 }, { 0, 0 } };
		expect("descriptor sweep", 0x500000, r, 1, sizeof(struct sbd_global_desc) +
		       sizeof(u16) * ULDL * RDWR + 8ull * n <= DESC_RGN_SIZE);
	}

	/* a 32-bit product that wraps must not pass */
	r[0] = (struct ring){ { 0x10000, 0 }, { 0x10001, 0 } };
	expect("len * size wraps 32 bits", 0x500000, r, 1, 0);
	r[0] = (struct ring){ { 0xffffffff, 0 }, { 0xffffffff, 0 } };
	expect("maximal ring", 0x500000, r, 1, 0);
	/* few vectors (the descriptors fit), the buffer product wraps to a small size */
	r[0] = (struct ring){ { 2, 0 }, { 0x80000001, 0 } };
	expect("2 x 0x80000001 wraps to 2", 0x500000, r, 1, 0);
	r[0] = (struct ring){ { 0, 0x100 }, { 0, 0x01000001 } };
	expect("DL 0x100 x 0x01000001 wraps to 0x100", 0x500000, r, 1, 0);
	/* more channels than the tables hold; the entries past them read as empty */
	{
		struct { struct sbd_link_device sl; struct sbd_link_attr extra[4]; } big;

		memset(&big, 0, sizeof(big));
		big.sl.shmem = shm;
		big.sl.shmem_size = 0x500000;
		big.sl.num_channels = MAX_LINK_CHANNELS + 1;
		CHECK(sbd_layout_check(&big.sl) == -EINVAL, "too many channels accepted");
	}

	/* R7 (S16): the u16 ring descriptor fields */
	setup(&sl, 0x500000, (struct ring[]){ { { 1, 0 }, { 0xffff, 0 } } }, 1);
	CHECK(sbd_layout_check(&sl) == 0, "buffer size 0xffff refused");
	setup(&sl, 0x500000, (struct ring[]){ { { 1, 0 }, { 0x10000, 0 } } }, 1);
	CHECK(sbd_layout_check(&sl) == -EINVAL, "buffer size 0x10000 accepted");
	setup(&sl, 0x500000, (struct ring[]){ { { 0, 1 }, { 0, 0x10000 } } }, 1);
	CHECK(sbd_layout_check(&sl) == -EINVAL, "DL buffer size 0x10000 accepted");
	setup(&sl, 0x500000, (struct ring[]){ { { 0xffff, 0 }, { 1, 0 } } }, 1);
	CHECK(sbd_layout_check(&sl) == -ENOSPC, "length 0xffff: descriptors, not the u16 rule");
	setup(&sl, 0x500000, (struct ring[]){ { { 0x10000, 0 }, { 0, 0 } } }, 1);
	CHECK(sbd_layout_check(&sl) == -EINVAL, "length 0x10000 accepted");
	setup(&sl, 0x500000, (struct ring[]){ { { 0, 0x10000 }, { 0, 0 } } }, 1);
	CHECK(sbd_layout_check(&sl) == -EINVAL, "DL length 0x10000 accepted");
	/* R7 (S16): a DL zero-copy ring needs 8 bytes per slot (the ZMB offset) */
	setup(&sl, 0x500000, (struct ring[]){ { { 0, 16 }, { 0, 7 }, true } }, 1);
	CHECK(sbd_layout_check(&sl) == -EINVAL, "zero-copy DL 7-byte slots accepted");
	setup(&sl, 0x500000, (struct ring[]){ { { 0, 16 }, { 0, 8 }, true } }, 1);
	CHECK(sbd_layout_check(&sl) == 0, "zero-copy DL 8-byte slots refused");
	/* R8 (S24): a DL zero-copy ring needs 2 slots or more (kfifo, circular queue) */
	setup(&sl, 0x500000, (struct ring[]){ { { 0, 0 }, { 0, 0 }, true } }, 1);
	CHECK(sbd_layout_check(&sl) == -EINVAL, "empty zero-copy DL ring accepted");
	setup(&sl, 0x500000, (struct ring[]){ { { 0, 1 }, { 0, 8 }, true } }, 1);
	CHECK(sbd_layout_check(&sl) == -EINVAL, "one-slot zero-copy DL ring accepted");
	setup(&sl, 0x500000, (struct ring[]){ { { 0, 2 }, { 0, 8 }, true } }, 1);
	CHECK(sbd_layout_check(&sl) == 0, "two-slot zero-copy DL ring refused");
	setup(&sl, 0x500000, (struct ring[]){ { { 1, 1 }, { 8, 8 }, false } }, 1);
	CHECK(sbd_layout_check(&sl) == 0, "one-slot non-zero-copy ring held to the zero-copy rule");
	setup(&sl, 0x500000, (struct ring[]){ { { 0, 2 }, { 0, 8 }, true } }, 1);
	sl.link_attr[0].rb_len[UL] = 1;
	CHECK(sbd_layout_check(&sl) == 0, "one-slot UL ring of a zero-copy channel refused");
	setup(&sl, 0x500000, (struct ring[]){ { { 16, 2 }, { 4, 8 }, true } }, 1);
	CHECK(sbd_layout_check(&sl) == 0, "zero-copy UL ring held to the DL rule");
	setup(&sl, 0x500000, (struct ring[]){ { { 0, 16 }, { 0, 4 }, false } }, 1);
	CHECK(sbd_layout_check(&sl) == 0, "non-zero-copy DL ring held to the zero-copy rule");
	setup(&sl, 0x500000, PHONE, 11);
	sl.link_attr[8].buff_size[DL] = 7;
	CHECK(sbd_layout_check(&sl) == -EINVAL, "phone multipdp with 7-byte DL slots accepted");

	/* the allocators at their ends */
	setup(&sl, 0x500000, PHONE, 0);
	init_desc_alloc(&sl, DESC_RGN_OFFSET);
	init_buff_alloc(&sl, BUFF_RGN_OFFSET);
	CHECK(desc_alloc(&sl, DESC_RGN_SIZE) == shm + DESC_RGN_OFFSET, "desc region exact fit");
	CHECK(!desc_alloc(&sl, 1), "desc past the region");
	CHECK(buff_alloc(&sl, 0x500000 - BUFF_RGN_OFFSET) == shm + BUFF_RGN_OFFSET, "buffers exact fit");
	CHECK(!buff_alloc(&sl, 1), "buffer past the window");
	init_desc_alloc(&sl, DESC_RGN_OFFSET + 8);
	CHECK(!desc_alloc(&sl, (size_t)-4), "desc size wrap");
	init_buff_alloc(&sl, BUFF_RGN_OFFSET + 8);
	CHECK(!buff_alloc(&sl, 0xfffffffc), "buffer size wrap");
	/* a window smaller than the descriptor region: no descriptor at all */
	setup(&sl, DESC_RGN_OFFSET + DESC_RGN_SIZE - 1, PHONE, 0);
	init_desc_alloc(&sl, DESC_RGN_OFFSET);
	CHECK(!desc_alloc(&sl, 16), "descriptor in a window smaller than its region");
	setup(&sl, DESC_RGN_OFFSET + DESC_RGN_SIZE, PHONE, 0);
	init_desc_alloc(&sl, DESC_RGN_OFFSET);
	CHECK(desc_alloc(&sl, 16) == shm + DESC_RGN_OFFSET, "descriptor in a window that just holds the region");

	/* random layouts: the check equals the allocation sequence */
	srand(20261119);
	for (int k = 0; k < 100000; k++) {
		unsigned int n = rnd() % 12, size = rnd() % 3 ? 0x500000 : rnd() % 0x500000;
		struct sbd_link_device t;
		int fits;

		for (unsigned int i = 0; i < n; i++) {
			r[i].zc = rnd() % 4 == 0;
			for (int d = 0; d < ULDL; d++) {
				r[i].len[d] = rnd() % 5 ? rnd() % 1200 : rnd() % 9000;
				r[i].size[d] = rnd() % 5 ? 2048 : rnd() % 7 ? rnd() % 9000 :
					       rnd() % 2 ? rnd() % 12 : 0xfff0 + rnd() % 32;
			}
		}
		setup(&t, size, r, n);
		fits = simulate(&t);
		expect("random", size, r, n, fits);
	}

	if (fails) {
		printf("modem-sbd-layout-test: FAIL %lu of %lu checks\n", fails, checks);
		return 1;
	}
	printf("modem-sbd-layout-test: PASS %lu checks\n", checks);
	return 0;
}
