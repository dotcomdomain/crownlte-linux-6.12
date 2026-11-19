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
)
caught=0; total=0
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
	if [ $rc -ne 0 ]; then
		caught=$((caught + 1)); echo "mutant $name: caught (rc $rc)"
	else
		echo "mutant $name: SURVIVED"
	fi
done
cp "$H" "$W/inc/shm_ipc_map.h"
echo "modem-shm-map-mutants: $caught/$total caught"
[ $caught -eq $total ]
