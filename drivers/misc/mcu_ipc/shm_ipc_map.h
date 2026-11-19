/* SPDX-License-Identifier: GPL-2.0 */
/*
 * CP memory map table check for drivers/misc/mcu_ipc/shm_ipc.c (crownlte
 * 6.12 port, Documentation/crownlte/modem-1.md section 4.1). Plain C, no
 * kernel headers: tools/testing/crownlte/modem-shm-map-test.c compiles this
 * file unchanged.
 *
 * The table is left in the first CP memory page (TOC + 0xa0) by the CP boot
 * of a previous boot. 4.9 (K49 drivers/misc/mcu_ipc/shm_ipc.c:395-415)
 * checked only the bin count (1..5) and that every bin starts where the
 * previous one ends. That check is kept here unchanged (same 32-bit
 * arithmetic), and the port adds where each bin may lie:
 *  - IPC, VSS, VPA, ZMC (the windows the port maps or derives, and hands to
 *    the CP): wholly inside the modem_if no-map reservation;
 *  - LOG (CP RAM logging, never mapped: owner decision D10): wholly inside
 *    the cp_ram_logging reservation, which must exist and be no-map (4.9
 *    kept it as a separate reservation right after modem_if);
 *  - any other tag (4.9 ignores it; so does the port, it is never mapped):
 *    wholly inside one of the two no-map reservations, else the table is
 *    refused (fail closed).
 * The dram_size and the derived windows are checked by shm_probe().
 * A verdict names the failing bin and check; no CP memory bytes are kept.
 */
#ifndef SHM_IPC_MAP_H
#define SHM_IPC_MAP_H

#define EXTERN_BIN_MAX_COUNT		5

struct extern_mem_bin_info_tag {
	unsigned int	ext_bin_tag;		/* Tag */
	unsigned int	ext_bin_addr;		/* Offset address */
	unsigned int	ext_bin_size;		/* binary size */
};

struct cp_reserved_map_table {
	unsigned int	table_id_ver;		/* MEMn */
	unsigned int	dram_size;		/* dram size */
	unsigned int	ext_mem_size;		/* extern mem size */
	unsigned int	ext_bin_count;		/* extern mem size */
	struct extern_mem_bin_info_tag sExtBin[EXTERN_BIN_MAX_COUNT];
	unsigned int	end_flag_not_used;	/* Memory guard for CP boot code */
};

enum shm_bin_kind {
	SHM_BIN_IPC,
	SHM_BIN_VSS,
	SHM_BIN_VPA,
	SHM_BIN_ZMC,
	SHM_BIN_LOG,
	SHM_BIN_OTHER,
};

enum shm_map_check {
	SHM_MAP_PASS,
	SHM_MAP_COUNT,		/* bin count 0 or > EXTERN_BIN_MAX_COUNT (4.9) */
	SHM_MAP_CONTIG,		/* bin does not start where the previous ends (4.9) */
	SHM_MAP_OUTSIDE_MODEM,	/* IPC/VSS/VPA/ZMC not wholly inside modem_if */
	SHM_MAP_LOG_NO_RESERVATION, /* LOG bin, no cp_ram_logging reservation */
	SHM_MAP_LOG_NOT_NOMAP,	/* LOG bin, cp_ram_logging is not no-map */
	SHM_MAP_LOG_OUTSIDE,	/* LOG bin not wholly inside cp_ram_logging */
	SHM_MAP_OTHER_OUTSIDE,	/* unknown tag outside both no-map reservations */
};

/* The reservations, physical. modem_if is checked no-map by the caller. */
struct shm_map_limits {
	unsigned long long modem_base, modem_size;
	unsigned long long log_base, log_size;	/* log_size 0: no reservation */
	int log_nomap;
};

struct shm_map_verdict {
	enum shm_map_check check;
	unsigned int bin;		/* the failing bin (CONTIG: the later one) */
	enum shm_bin_kind kind;		/* its kind (COUNT, CONTIG: not set) */
};

/*
 * 4.9: tmp = ntohl(tag); strncmp((char *)&tmp + 1, "IPC", 3). The bytes of
 * tmp are the tag's big-endian bytes on either CPU endianness, so bytes 1..3
 * are bits 23..16, 15..8 and 7..0 of the tag value.
 */
static inline int shm_bin_tag_is(unsigned int tag, const char *name)
{
	return ((tag >> 16) & 0xff) == (unsigned char)name[0] &&
	       ((tag >> 8) & 0xff) == (unsigned char)name[1] &&
	       (tag & 0xff) == (unsigned char)name[2];
}

static inline enum shm_bin_kind shm_bin_kind(unsigned int tag)
{
	if (shm_bin_tag_is(tag, "IPC"))
		return SHM_BIN_IPC;
	if (shm_bin_tag_is(tag, "VSS"))
		return SHM_BIN_VSS;
	if (shm_bin_tag_is(tag, "VPA"))
		return SHM_BIN_VPA;
	if (shm_bin_tag_is(tag, "ZMC"))
		return SHM_BIN_ZMC;
	if (shm_bin_tag_is(tag, "LOG"))
		return SHM_BIN_LOG;
	return SHM_BIN_OTHER;
}

/* [start, start + len) wholly inside [base, base + size); 64-bit, no wrap */
static inline int shm_range_in(unsigned long long base, unsigned long long size,
			       unsigned long long start, unsigned long long len)
{
	return start >= base && start - base <= size &&
	       len <= size - (start - base);
}

/* 1: PASS, 0: FAIL with *v naming the bin and the check (4.9 return values) */
static inline int shm_verify_map(const struct cp_reserved_map_table *tab,
				 const struct shm_map_limits *lim,
				 struct shm_map_verdict *v)
{
	unsigned int total_bin = tab->ext_bin_count;
	unsigned int i;

	v->check = SHM_MAP_PASS;
	v->bin = 0;
	v->kind = SHM_BIN_OTHER;

	/* 4.9, unchanged */
	if (tab->ext_bin_count == 0 || tab->ext_bin_count > EXTERN_BIN_MAX_COUNT) {
		v->check = SHM_MAP_COUNT;
		return 0;
	}
	for (i = 1; i < total_bin; i++) {
		if (tab->sExtBin[i - 1].ext_bin_addr + tab->sExtBin[i - 1].ext_bin_size
				!= tab->sExtBin[i].ext_bin_addr) {
			v->check = SHM_MAP_CONTIG;
			v->bin = i;
			return 0;
		}
	}

	/* port: where each bin may lie */
	for (i = 0; i < total_bin; i++) {
		unsigned long long start = lim->modem_base + tab->sExtBin[i].ext_bin_addr;
		unsigned long long len = tab->sExtBin[i].ext_bin_size;
		int in_modem = shm_range_in(lim->modem_base, lim->modem_size, start, len);
		int in_log = lim->log_size && lim->log_nomap &&
			     shm_range_in(lim->log_base, lim->log_size, start, len);

		v->bin = i;
		v->kind = shm_bin_kind(tab->sExtBin[i].ext_bin_tag);
		switch (v->kind) {
		case SHM_BIN_IPC:
		case SHM_BIN_VSS:
		case SHM_BIN_VPA:
		case SHM_BIN_ZMC:
			if (!in_modem)
				v->check = SHM_MAP_OUTSIDE_MODEM;
			break;
		case SHM_BIN_LOG:
			if (!lim->log_size)
				v->check = SHM_MAP_LOG_NO_RESERVATION;
			else if (!lim->log_nomap)
				v->check = SHM_MAP_LOG_NOT_NOMAP;
			else if (!in_log)
				v->check = SHM_MAP_LOG_OUTSIDE;
			break;
		default:
			if (!in_modem && !in_log)
				v->check = SHM_MAP_OTHER_OUTSIDE;
			break;
		}
		if (v->check != SHM_MAP_PASS)
			return 0;
	}
	v->bin = 0;
	v->kind = SHM_BIN_OTHER;
	return 1;
}

#endif
