#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Mutation check for tools/testing/crownlte/modem-shm-map-test.c: every mutant
# of drivers/misc/mcu_ipc/shm_ipc_map.h must make the test FAIL.
# Usage: modem-shm-map-mutants.sh [tree] [workdir]
set -u
SRC=${1:-$(git rev-parse --show-toplevel)}
W=${2:-$(mktemp -d)}
mkdir -p "$W/inc"
H=$SRC/drivers/misc/mcu_ipc/shm_ipc_map.h
T=$SRC/tools/testing/crownlte/modem-shm-map-test.c
CC=${CC:-cc}

build_run() { # rc of the test on $W/inc/shm_ipc_map.h (0 PASS)
	$CC -O1 -Wall -Werror -I"$W/inc" "$T" -o "$W/t" 2>"$W/cc.log" || { echo BUILD; return 2; }
	"$W/t" 20000 > "$W/run.log" 2>&1
}

cp "$H" "$W/inc/shm_ipc_map.h"
build_run
rc=$?
[ $rc -eq 0 ] || { echo "baseline FAILS (rc $rc)"; cat "$W/run.log" "$W/cc.log"; exit 1; }
echo "baseline: $(tail -1 "$W/run.log")"

# name|perl substitution on shm_ipc_map.h (must change the file). Not listed:
# dropping "start >= base" in shm_range_in() is equivalent (the unsigned
# start - base then wraps above any size, so the next clause refuses it).
MUT=(
'count-bound-off-by-one|s/tab->ext_bin_count > EXTERN_BIN_MAX_COUNT\)/tab->ext_bin_count >= EXTERN_BIN_MAX_COUNT)/'
'count-zero-allowed|s/tab->ext_bin_count == 0 \|\| //'
'contiguity-skips-bin-1|s/for \(i = 1; i < total_bin; i\+\+\)/for (i = 2; i < total_bin; i++)/'
'contiguity-dropped|s/v->check = SHM_MAP_CONTIG;\n\t\t\tv->bin = i;\n\t\t\treturn 0;/;/'
'range-exact-fit-refused|s/len <= size - \(start - base\)/len < size - (start - base)/'
'range-start-unbounded|s/start >= base && start - base <= size &&/start >= base \&\&/'
'ipc-unchecked|s/\tcase SHM_BIN_IPC:\n//'
'vss-unchecked|s/\tcase SHM_BIN_VSS:\n//'
'vpa-unchecked|s/\tcase SHM_BIN_VPA:\n//'
'zmc-unchecked|s/\tcase SHM_BIN_ZMC:\n//'
'known-bins-in-log-ok|s/if \(!in_modem\)\n\t\t\t\tv->check = SHM_MAP_OUTSIDE_MODEM;/if (!in_modem \&\& !in_log)\n\t\t\t\tv->check = SHM_MAP_OUTSIDE_MODEM;/'
'log-in-modem-ok|s/else if \(!in_log\)/else if (!in_log \&\& !in_modem)/'
'log-unchecked|s/case SHM_BIN_LOG:\n.*?\t\t\tbreak;\n//s'
'log-nomap-ignored|s/int in_log = lim->log_size && lim->log_nomap &&/int in_log = lim->log_size \&\&/'
'log-nomap-check-dropped|s/else if \(!lim->log_nomap\)\n\t\t\t\tv->check = SHM_MAP_LOG_NOT_NOMAP;\n//'
'unknown-ignored-as-49|s/if \(!in_modem && !in_log\)\n\t\t\t\tv->check = SHM_MAP_OTHER_OUTSIDE;/;/'
'unknown-modem-only|s/if \(!in_modem && !in_log\)\n\t\t\t\tv->check = SHM_MAP_OTHER_OUTSIDE;/if (!in_modem)\n\t\t\t\tv->check = SHM_MAP_OTHER_OUTSIDE;/'
'tag-byte-order|s/\(\(tag >> 16\) & 0xff\) == \(unsigned char\)name\[0\]/(tag \& 0xff) == (unsigned char)name[0]/'
'tag-two-bytes|s/ &&\n\t       \(tag & 0xff\) == \(unsigned char\)name\[2\];/;/'
'verdict-bin-wrong|s/\t\tv->bin = i;\n\t\tv->kind/\t\tv->bin = 0;\n\t\tv->kind/'
'start-not-offset|s/unsigned long long start = lim->modem_base \+ tab->sExtBin\[i\].ext_bin_addr;/unsigned long long start = tab->sExtBin[i].ext_bin_addr;/'
'last-bin-unchecked|s/for \(i = 0; i < total_bin; i\+\+\) \{\n\t\tunsigned long long start/for (i = 0; i + 1 < total_bin; i++) {\n\t\tunsigned long long start/'
# R6: the MEM decoder, the extraction and the effective-window check
'mem-no-offset|s/unsigned int v = table_id_ver \+ 0x30;/unsigned int v = table_id_ver;/'
'mem-version-top-byte|s/\*version = v & 0xff;/*version = (v >> 24) \& 0xff;/'
'mem-two-letters|s/ \|\|\n\t    \(\(v >> 8\) & 0xff\) != .M.\)/)/'
'extract-vss-to-vparam|s/w->vss_size = b->ext_bin_size;/w->vparam_size = b->ext_bin_size;/'
'extract-zmc-off-from-size|s/w->zmb_off = b->ext_bin_addr;/w->zmb_off = b->ext_bin_size;/'
'extract-first-ipc-wins|s/\t\tcase SHM_BIN_IPC:\n\t\t\tw->ipc_off/\t\tcase SHM_BIN_IPC:\n\t\t\tif (w->ipc_size)\n\t\t\t\tbreak;\n\t\t\tw->ipc_off/'
'extract-dram-ignored|s/w->cp_size = tab->dram_size;/w->cp_size = 0x07900000;/'
'win-ipc-small-dropped|s/\tif \(w->ipc_size < SHM_MAP_IPC_MIN_SIZE\)\n\t\treturn SHM_WIN_IPC_SMALL;\n//'
'win-ipc-min-off-by-one|s/if \(w->ipc_size < SHM_MAP_IPC_MIN_SIZE\)/if (w->ipc_size <= SHM_MAP_IPC_MIN_SIZE)/'
'win-zmb-unchecked|s/\tif \(!shm_range_in\(0, t_size, w->zmb_off, w->zmb_size\)\)\n\t\treturn SHM_WIN_ZMB_OUTSIDE;\n//'
'win-cp-unchecked|s/\tif \(w->cp_size > t_size\)\n\t\treturn SHM_WIN_CP_OUTSIDE;\n//'
'win-vss-unchecked|s/\tif \(!shm_range_in\(0, t_size, w->cp_size, w->vss_size\)\)\n\t\treturn SHM_WIN_VSS_OUTSIDE;\n//'
'win-vparam-no-zmb|s/ \+ w->ipc_size \+\n\t\t     w->zmb_size;/ + w->ipc_size;/'
'win-vparam-size-ignored|s/vparam_off, w->vparam_size\)\)/vparam_off, 0))/'
# R7 (S18): ZMB right after IPC, in 64-bit arithmetic
'zmb-after-ipc-dropped|s/\tif \(\(unsigned long long\)w->ipc_off \+ w->ipc_size != w->zmb_off\)\n\t\treturn SHM_WIN_ZMB_NOT_AFTER_IPC;\n//'
'zmb-after-ipc-32bit|s/if \(\(unsigned long long\)w->ipc_off \+ w->ipc_size != w->zmb_off\)/if (w->ipc_off + w->ipc_size != w->zmb_off)/'
'zmb-after-ipc-overlap-ok|s/\+ w->ipc_size != w->zmb_off\)/+ w->ipc_size > w->zmb_off + 0x1000ull)/'
)
# R6 (Sol R1 S8): a mutant counts as caught only if it builds and the test
# then fails its checks (exit status 1); a build error is reported, not a kill.
caught=0; total=0; broken=0
for m in "${MUT[@]}"; do
	name=${m%%|*}; sub=${m#*|}
	total=$((total + 1))
	perl -0pe "$sub" "$H" > "$W/inc/shm_ipc_map.h"
	if cmp -s "$H" "$W/inc/shm_ipc_map.h"; then
		echo "mutant $name: DID NOT APPLY"
		continue
	fi
	build_run > /dev/null
	rc=$?
	if [ $rc -eq 1 ] && grep -q "^modem-shm-map-test: FAIL " "$W/run.log"; then
		caught=$((caught + 1)); echo "mutant $name: caught"
	elif [ $rc -eq 2 ]; then
		broken=$((broken + 1)); echo "mutant $name: DOES NOT BUILD (not counted)"
	else
		echo "mutant $name: SURVIVED (rc $rc)"
	fi
done
cp "$H" "$W/inc/shm_ipc_map.h"
echo "modem-shm-map-mutants: $caught/$total caught"
[ $caught -eq $total ]
