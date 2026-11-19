#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Build and run tools/testing/crownlte/modem-sbd-layout-test.c against the real
# SBD layout code (link_device_memory_sbd.c: sbd_layout_check, desc_alloc,
# buff_alloc; include/sbd.h: the region constants and descriptor structs),
# then check that every mutant of that code fails it (fix round 6, Sol R1 S1).
# A mutant counts only if it builds and the test then fails its checks.
# Usage: modem-sbd-layout-test.sh [tree] [workdir]   (exit 0 = PASS, all caught)
set -u
SRC=${1:-$(git rev-parse --show-toplevel)}
W=${2:-$(mktemp -d)}
D=$SRC/drivers/misc/modem_v1
T=$SRC/tools/testing/crownlte/modem-sbd-layout-test.c
CC=${CC:-cc}
mkdir -p "$W"

gen() { # $1 = link_device_memory_sbd.c to extract from
	{
	cat <<'EOF'
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
#define __packed __attribute__((packed))
#define SZ_1K 0x400
#define SZ_64K 0x10000
#define U16_MAX 0xffff
#define mif_err(...) do { } while (0)
EOF
	# MAX_LINK_CHANNELS, ULDL and RDWR from modem_v1.h, the regions and structs from sbd.h
	perl -ne 'print if /^#define\s+MAX_LINK_CHANNELS\b/' "$D/modem_v1.h"
	perl -0ne 'print "$1\n" while /(enum direction \{.*?\n\};|enum read_write \{.*?\n\};)/sg' "$D/modem_v1.h"
	perl -ne 'print if /^#define\s+(CMD_DESC_RGN|CTRL_RGN|CMD_RGN|DESC_RGN|BUFF_RGN)_\w+\s/' "$D/include/sbd.h"
	perl -0ne 'print "$1\n" while /(struct __packed (?:sbd_rb_desc|sbd_rb_channel|sbd_global_desc) \{.*?\n\};)/sg' "$D/include/sbd.h"
	cat <<'EOF'
struct sbd_link_attr { unsigned int rb_len[ULDL]; unsigned int buff_size[ULDL]; bool zerocopy; };
struct sbd_link_device {
	u8 *shmem; unsigned int shmem_size;
	unsigned int desc_alloc_offset, buff_alloc_offset;
	unsigned int num_channels;
	struct sbd_link_attr link_attr[MAX_LINK_CHANNELS];
};
EOF
	perl -0ne 'print "$1\n\n" while /(static (?:void|u8|int) \*?(?:init_desc_alloc|desc_alloc|init_buff_alloc|buff_alloc|sbd_layout_check)\([^;{]*\)\s*\{.*?\n\})/sg' "$1"
	} > "$W/sbd_layout_gen.h"
	for f in 'int sbd_layout_check(' 'void \*desc_alloc(' 'u8 \*buff_alloc(' 'void init_desc_alloc(' \
		 'void init_buff_alloc(' 'struct __packed sbd_global_desc' 'define DESC_RGN_SIZE' 'ULDL = 2' 'RDWR = 2'; do
		grep -q "$f" "$W/sbd_layout_gen.h" || { echo "extraction failed: $f"; return 2; }
	done
}

build_run() { # $1 = source file; rc 0 PASS, 1 FAIL, 2 build/extraction error
	gen "$1" || return 2
	$CC -O1 -Wall -Werror -I"$W" "$T" -o "$W/t" 2>"$W/cc.log" || { echo BUILD; return 2; }
	"$W/t" > "$W/run.log" 2>&1
}

build_run "$D/link_device_memory_sbd.c"
rc=$?
[ $rc -eq 0 ] || { echo "baseline FAILS (rc $rc)"; cat "$W/run.log" "$W/cc.log" 2>/dev/null; exit 1; }
base=$(tail -1 "$W/run.log")
echo "baseline: $base"

MUT=(
'desc-unbounded|s/\tif \(sl->shmem_size < DESC_RGN_OFFSET \+ DESC_RGN_SIZE \|\|\n\t    sl->desc_alloc_offset > DESC_RGN_OFFSET \+ DESC_RGN_SIZE \|\|\n\t    size > DESC_RGN_OFFSET \+ DESC_RGN_SIZE - sl->desc_alloc_offset\)\n\t\treturn NULL;\n//'
'desc-window-unbounded|s/\tif \(sl->shmem_size < DESC_RGN_OFFSET \+ DESC_RGN_SIZE \|\|\n\t    sl->desc_alloc_offset/\tif (sl->desc_alloc_offset/'
'check-small-window-dropped|s/if \(sl->shmem_size < BUFF_RGN_OFFSET \|\| desc_need/if (desc_need/'
'buff-unbounded|s/\tif \(sl->buff_alloc_offset > sl->shmem_size \|\|\n\t    size > sl->shmem_size - sl->buff_alloc_offset\)\n\t\treturn NULL;\n//'
'buff-wraps|s/size > sl->shmem_size - sl->buff_alloc_offset\)/sl->buff_alloc_offset + size > sl->shmem_size)/'
'check-desc-dropped|s/ \|\| desc_need > DESC_RGN_SIZE \|\|/ ||/'
'check-buff-dropped|s/ \|\|\n\t    buff_need > sl->shmem_size - BUFF_RGN_OFFSET\)/)/'
'check-buff-off-by-one|s/buff_need > sl->shmem_size - BUFF_RGN_OFFSET\)/buff_need >= sl->shmem_size - BUFF_RGN_OFFSET)/'
# R7: the u16 descriptor rule and the zero-copy DL slot rule (S16). The 32-bit
# product mutant is gone: with both factors below 2^16 it is equivalent.
'u16-len-dropped|s/if \(sl->link_attr\[i\].rb_len\[dir\] > U16_MAX \|\|\n\t\t\t    sl->link_attr\[i\].buff_size\[dir\] > U16_MAX\) \{/if (sl->link_attr[i].buff_size[dir] > U16_MAX) {/'
'u16-size-dropped|s/if \(sl->link_attr\[i\].rb_len\[dir\] > U16_MAX \|\|\n\t\t\t    sl->link_attr\[i\].buff_size\[dir\] > U16_MAX\) \{/if (sl->link_attr[i].rb_len[dir] > U16_MAX) {/'
'u16-off-by-one|s/buff_size\[dir\] > U16_MAX\) \{/buff_size[dir] >= U16_MAX) {/'
'zc-rule-dropped|s/sl->link_attr\[i\].buff_size\[dir\] < sizeof\(u64\)\) \{/0) {/'
'zc-rule-7|s/buff_size\[dir\] < sizeof\(u64\)\) \{/buff_size[dir] < 7) {/'
'zc-rule-both-dirs|s/if \(dir == DL && sl->link_attr\[i\].zerocopy &&/if (sl->link_attr[i].zerocopy \&\&/'
'zc-rule-any-ring|s/if \(dir == DL && sl->link_attr\[i\].zerocopy &&/if (dir == DL \&\&/'
'zc-len-rule-dropped|s/\t\t\t    sl->link_attr\[i\].rb_len\[dir\] < 2\) \{/\t\t\t    0) {/'
'zc-len-1-ok|s/sl->link_attr\[i\].rb_len\[dir\] < 2\) \{/sl->link_attr[i].rb_len[dir] < 1) {/'
'zc-len-any-dir|s/if \(dir == DL && sl->link_attr\[i\].zerocopy &&\n\t\t\t    sl->link_attr\[i\].rb_len\[dir\] < 2\)/if (sl->link_attr[i].zerocopy \&\&\n\t\t\t    sl->link_attr[i].rb_len[dir] < 2)/'
'check-one-vector|s/desc_need \+= 2ULL \* sizeof/desc_need += 1ULL * sizeof/'
'check-no-rbps|s/ \+\n\t\t\t\(u64\)sizeof\(u16\) \* ULDL \* RDWR \* sl->num_channels;/;/'
'check-ul-only|s/for \(dir = 0; dir < ULDL; dir\+\+\)/for (dir = 0; dir < 1; dir++)/'
'check-channel-limit-dropped|s/\tif \(sl->num_channels > MAX_LINK_CHANNELS\) \{\n.*?\n\t\treturn -EINVAL;\n\t\}\n//s'
)
caught=0; total=0
for m in "${MUT[@]}"; do
	name=${m%%|*}; sub=${m#*|}
	total=$((total + 1))
	perl -0pe "$sub" "$D/link_device_memory_sbd.c" > "$W/mutant.c"
	if cmp -s "$D/link_device_memory_sbd.c" "$W/mutant.c"; then
		echo "mutant $name: DID NOT APPLY"; continue
	fi
	build_run "$W/mutant.c" > /dev/null
	rc=$?
	if [ $rc -eq 1 ] && grep -q "^modem-sbd-layout-test: FAIL " "$W/run.log"; then
		caught=$((caught + 1)); echo "mutant $name: caught"
	elif [ $rc -eq 2 ]; then
		echo "mutant $name: DOES NOT BUILD (not counted)"
	else
		echo "mutant $name: SURVIVED (rc $rc)"
	fi
done
rm -f "$W/mutant.c"
gen "$D/link_device_memory_sbd.c"
echo "$base"
echo "modem-sbd-layout-mutants: $caught/$total caught"
[ $caught -eq $total ]
