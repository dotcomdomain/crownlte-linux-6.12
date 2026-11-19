#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Build and run tools/testing/crownlte/modem-framing-test.c against the real
# modem_v1 framing code, then check that every mutant of that code fails it.
# Usage: modem-framing-test.sh [tree] [workdir]   (exit 0 = PASS, all caught)
set -u
SRC=${1:-$(git rev-parse --show-toplevel)}
W=${2:-$(mktemp -d)}
D=$SRC/drivers/misc/modem_v1
T=$SRC/tools/testing/crownlte/modem-framing-test.c
CC=${CC:-cc}
mkdir -p "$W/shim/linux"

# kernel shims: only what sipc5.h / circ_queue.h / the builders need
: > "$W/shim/linux/types.h"
: > "$W/shim/linux/spinlock.h"
# sipc5.h includes "../modem_v1.h": an empty stand-in (__MODEM_V1_H__ is set)
: > "$W/modem_v1.h"

gen() { # $1 = directory holding sipc5.h, circ_queue.h and modem_io_device.c
	local dir=$1
	{
	cat <<'EOF'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
#define unlikely(x) (x)
#define likely(x) (x)
#define BITS_PER_LONG 64
#define __packed __attribute__((packed))
#define mif_info(...) do { } while (0)
typedef int spinlock_t;
typedef int atomic_t;
#define spin_lock(x) do { } while (0)
#define spin_unlock(x) do { } while (0)
#define __MODEM_V1_H__
#define __iomem
static inline u32 ioread32(void *p) { return *(volatile u32 *)p; }
static inline void iowrite32(u32 v, void *p) { *(volatile u32 *)p = v; }
EOF
	# the real enums from modem_v1.h
	perl -0ne 'print "$1\n" while /(enum (?:dev_format|sipc_ch_id) \{.*?\n\};|struct __packed multi_frame_control \{.*?\n\};)/sg' "$D/modem_v1.h"
	cat <<'EOF'
struct io_device { unsigned int id; enum dev_format format; unsigned int max_tx_size;
	u8 info_id; spinlock_t info_id_lock; const char *name; };
struct link_device { bool aligned; };
EOF
	echo "#include \"$dir/sipc5.h\""
	echo "#include \"$dir/circ_queue.h\""
	perl -0ne 'print "$1\n\n" if /(static inline void sipc5_inc_info_id\(.*?\n\})/s;
		    print "$1\n\n" if /(static u8 sipc5_build_config\([^;{]*\)\s*\{.*?\n\})/s;
		    print "$1\n\n" if /(static void sipc5_build_header\([^;{]*\)\s*\{.*?\n\})/s;' \
		"$dir/modem_io_device.c"
	} > "$W/framing_gen.h"
	grep -q "sipc5_build_header" "$W/framing_gen.h" || { echo "extraction failed"; return 2; }
}

run() { # dir -> rc
	gen "$1" || return 2
	$CC -O1 -Wall -Werror -Wno-unused-function -I"$W/shim" -I"$W" "$T" -o "$W/ft" 2>"$W/cc.log" ||
		{ echo "BUILD FAIL"; head -20 "$W/cc.log"; return 2; }
	"$W/ft" > "$W/run.log" 2>&1
}

mkdir -p "$W/base"
cp "$D/include/sipc5.h" "$D/include/circ_queue.h" "$D/modem_io_device.c" "$W/base/"
run "$W/base"; rc=$?
cat "$W/run.log"
[ $rc -eq 0 ] || exit 1

MUT=(
'sipc5.h|padding-word4|s/BITS_PER_LONG \/ 8 - 1/BITS_PER_LONG \/ 16 - 1/'
'sipc5.h|ctl-hdr-size|s/return SIPC5_HEADER_SIZE_WITH_CTL_FLD;/return SIPC5_HEADER_SIZE_WITH_EXT_LEN;/'
'sipc5.h|start-mask|s/== SIPC5_START_MASK;/!= 0;/'
'sipc5.h|padding-ignored|s/pad = sipc5_padding_exist\(frm\) \? sipc5_calc_padding_size\(len\) : 0;/pad = 0;/'
'circ_queue.h|space-off-by-one|s/\(out - in - 1\) : \(qsize \+ out - in - 1\)/(out - in) : (qsize + out - in - 1)/'
'circ_queue.h|newptr-gt|s/while \(np >= qsize\)/while (np > qsize)/'
'circ_queue.h|usage-swap|s/\(in >= out\) \? \(in - out\) : \(qsize - out \+ in\)/(in > out) ? (in - out) : (qsize - out + in)/'
'circ_queue.h|read-split|s/len1 = qsize - out;/len1 = qsize - out - 1;/'
'circ_queue.h|write-wrap-lost|s/memcpy\(dst, \(src \+ space\), \(len - space\)\);/;/'
'circ_queue.h|valid-in|s/if \(unlikely\(in >= qsize\)\)/if (unlikely(in > qsize))/'
'modem_io_device.c|more-bit-inverted|s/ctrl = \(remains > 0\) \? 1 << 7 : 0;/ctrl = (remains > 0) ? 0 : 1 << 7;/'
'modem_io_device.c|multi-threshold|s/\(count \+ SIPC5_MIN_HEADER_SIZE\) > iod->max_tx_size\)/(count) > iod->max_tx_size)/'
'modem_io_device.c|no-padding-cfg|s/\t\tcfg \|= SIPC5_PADDING_EXIST;/\t\t;/'
'modem_io_device.c|len-without-hdr|s/\*sz16 = \(u16\)\(hdr_len \+ tx_bytes\);/*sz16 = (u16)(tx_bytes);/'
'modem_io_device.c|no-info-inc|s/\t\tsipc5_inc_info_id\(iod\);/\t\t;/'
)
n=0; caught=0
for m in "${MUT[@]}"; do
	f=${m%%|*}; rest=${m#*|}; name=${rest%%|*}; expr=${rest#*|}
	n=$((n + 1))
	rm -rf "$W/mut"; cp -r "$W/base" "$W/mut"
	perl -0pi -e "$expr" "$W/mut/$f"
	if cmp -s "$W/base/$f" "$W/mut/$f"; then echo "MUTANT $name: NOT APPLIED"; continue; fi
	run "$W/mut"; rc=$?
	# R7 (Sol R2 S17): caught only on the test's own failure (exit 1 and its
	# FAIL line); an extraction or build error (2) is reported, not counted
	if [ $rc -eq 1 ] && grep -q "^modem-framing-test: FAIL " "$W/run.log"; then
		caught=$((caught + 1)); echo "MUTANT $name: caught ($(tail -1 "$W/run.log"))"
	elif [ $rc -eq 2 ]; then echo "MUTANT $name: DOES NOT BUILD (not counted)"
	else echo "MUTANT $name: SURVIVED (rc $rc)"; fi
done
echo "modem-framing-mutants: $caught/$n caught"
[ $caught -eq $n ]
