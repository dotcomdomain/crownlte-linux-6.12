#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Mutation check for tools/testing/crownlte/modem-gate-test.c: every mutant
# of drivers/misc/modem_v1/modem_gate.c must make the test FAIL.
# Usage: modem-gate-mutants.sh [tree] [workdir]
set -u
SRC=${1:-$(git rev-parse --show-toplevel)}
W=${2:-$(mktemp -d)}
mkdir -p "$W"
D=$SRC/drivers/misc/modem_v1
T=$SRC/tools/testing/crownlte/modem-gate-test.c
CC=${CC:-cc}

build_run() { # gate.c -> rc of the test (0 PASS)
	$CC -O1 -Wall -Werror -I"$W/inc" -I"$D" "$T" "$1" -o "$W/t" 2>"$W/cc.log" || { echo BUILD; return 2; }
	"$W/t" > "$W/run.log" 2>&1
}

# the test resolves "modem_gate.h" from -I$W/inc first (mutated copy dir)
mkdir -p "$W/inc"
cp "$D/modem_gate.h" "$W/inc/"

build_run "$D/modem_gate.c"
rc=$?
[ $rc -eq 0 ] || { echo "baseline FAILS (rc $rc)"; cat "$W/run.log" "$W/cc.log"; exit 1; }
echo "baseline: $(tail -1 "$W/run.log")"

# name|perl substitution on modem_gate.c (must change the file)
MUT=(
'xmit-ignores-secured|s/return g->secured \? MG_REFUSE_SECURED : MG_ALLOW;/return MG_ALLOW;/'
'reinit-error-releases|s/else if \(mode == CP_BOOT_RE_INIT && smc_ret == 0\)/else if (mode == CP_BOOT_RE_INIT)/'
'mode0-secures-only-on-success|s/g->secured = true;\t\/\* whatever EL3 answered \*\//g->secured = smc_ret == 0;/'
'mode0-never-secures|s/g->secured = true;\t\/\* whatever EL3 answered \*\//;/'
'readonly-ignored|s/g->armed = dt_gcp && !dt_readonly;/g->armed = dt_gcp;/'
'power-rule-dropped|s/return g->cp_powered \? MG_ALLOW : MG_REFUSE_NOT_POWERED;/return MG_ALLOW;/'
'closed-gate-allows|s/return g->armed \? MG_ALLOW : MG_REFUSE_CLOSED;/return MG_ALLOW;/'
'cp-upload-not-log-only|s/case IOCTL_MODEM_CP_UPLOAD:\n\t\treturn MG_LOG_ONLY;/case IOCTL_MODEM_CP_UPLOAD:\n\t\treturn MG_ALLOW;/'
'dump-start-allowed|s/\tcase IOCTL_MODEM_DUMP_START:\n//'
'shmem-dump-allowed|s/\tcase IOCTL_SHMEM_FULL_DUMP:\n//'
'xmit-dump-mode-allowed|s/if \(fw_mode != 0\)/if (0)/'
'errno-zero|s/return \(v == MG_ALLOW \|\| v == MG_LOG_ONLY\) \? 0 : -EPERM;/return 0;/'
'failed-xmit-allowed|s/\tif \(g->cp_failed\)\n\t\treturn MG_REFUSE_CP_FAILED;\n\treturn g->secured/\treturn g->secured/'
'failed-sec-allowed|s/\t\treturn g->cp_failed \? MG_REFUSE_CP_FAILED : MG_ALLOW;\n\tcase CP_BOOT_MODE_DUMP:/\t\treturn MG_ALLOW;\n\tcase CP_BOOT_MODE_DUMP:/'
'failed-sec-other-mode-allowed|s/\t\treturn g->cp_failed \? MG_REFUSE_CP_FAILED : MG_ALLOW;\n\t\}/\t\treturn MG_ALLOW;\n\t}/'
'failed-ioctl-allowed|s/\treturn g->cp_failed \? MG_REFUSE_CP_FAILED : MG_ALLOW;\n\}\n\nstatic enum mg_verdict needs_power/\treturn MG_ALLOW;\n}\n\nstatic enum mg_verdict needs_power/'
'failed-needs-power-allowed|s/\tif \(g->cp_failed\)\n\t\treturn MG_REFUSE_CP_FAILED;\n\treturn g->cp_powered/\treturn g->cp_powered/'
'partial-not-stopped|s/return g->armed && \(g->cp_powered \|\| g->cp_partial\);/return g->armed \&\& g->cp_powered;/'
'running-includes-partial|s/return g->armed && g->cp_powered;\n\}\n\nbool mg_cp_stop_needed/return g->armed \&\& (g->cp_powered || g->cp_partial);\n}\n\nbool mg_cp_stop_needed/'
'powered-after-failure|s/if \(g->armed && !g->cp_failed\) \{\n\t\tg->cp_powered = true;/if (g->armed) {\n\t\tg->cp_powered = true;/'
'powered-keeps-partial|s/\t\tg->cp_powered = true;\n\t\tg->cp_partial = false;/\t\tg->cp_powered = true;/'
'init-failure-ignored|s/\t\tg->cp_failed = true;/\t\t;/'
'failure-after-power-latches|s/if \(g->armed && !g->cp_powered\)\n\t\tg->cp_failed = true;/if (g->armed)\n\t\tg->cp_failed = true;/'
'begin-on-closed-gate|s/if \(g->armed && !g->cp_failed\)\n\t\tg->cp_partial = true;/g->cp_partial = true;/'
'stopped-keeps-powered|s/\tif \(g->armed\) \{\n\t\tg->cp_powered = false;\n\t\tg->cp_partial = false;\n\t\}/\tif (g->armed) {\n\t\tg->cp_partial = false;\n\t}/'
'stopped-keeps-partial|s/\tif \(g->armed\) \{\n\t\tg->cp_powered = false;\n\t\tg->cp_partial = false;\n\t\}/\tif (g->armed) {\n\t\tg->cp_powered = false;\n\t}/'
'stopped-clears-failed|s/\t\tg->cp_powered = false;\n\t\tg->cp_partial = false;\n/\t\tg->cp_powered = false;\n\t\tg->cp_partial = false;\n\t\tg->cp_failed = false;\n/'
'stopped-clears-secured|s/\t\tg->cp_powered = false;\n\t\tg->cp_partial = false;\n/\t\tg->cp_powered = false;\n\t\tg->cp_partial = false;\n\t\tg->secured = false;\n/'
'stop-failed-not-latched|s/\t\tg->cp_partial = true;\n\t\tg->cp_failed = true;\n\t\}/\t\tg->cp_partial = true;\n\t}/'
'stop-failed-keeps-running|s/\t\tg->cp_powered = false;\n\t\tg->cp_partial = true;/\t\tg->cp_partial = true;/'
'stop-failed-not-possibly-powered|s/\t\tg->cp_partial = true;\n\t\tg->cp_failed = true;/\t\tg->cp_partial = false;\n\t\tg->cp_failed = true;/'
'stop-failed-on-unpowered|s/if \(g->armed && \(g->cp_powered \|\| g->cp_partial\)\) \{/if (g->armed) {/'
'off-refused-after-failure|s/\tcase IOCTL_MODEM_OFF:\n\t\treturn g->armed \? MG_ALLOW : MG_REFUSE_CLOSED;\n//'
'closed-gate-powers|s/if \(g->armed && !g->cp_failed\) \{\n\t\tg->cp_powered = true;/if (!g->cp_failed) {\n\t\tg->cp_powered = true;/'
'ram-logging-allowed|s/\tcase CP_BOOT_REQ_CP_RAM_LOGGING:\n//'
'dump-boot-mode-allowed|s/\tcase CP_BOOT_MODE_DUMP:\n//'
'no-unmap-before-mode0|s/return mode == CP_BOOT_MODE_NORMAL;/return false;/'
'hw-allowed-closed|s/bool mg_hw_allowed\(const struct modem_gate \*g\)\n\{\n\treturn g->armed;/bool mg_hw_allowed(const struct modem_gate *g)\n{\n\treturn true;/'
'stop-needed-unpowered|s/return g->armed && g->cp_powered;/return g->armed;/'
)

n=0; caught=0
for m in "${MUT[@]}"; do
	name=${m%%|*}; expr=${m#*|}
	n=$((n + 1))
	cp "$D/modem_gate.c" "$W/mut.c"
	perl -0pi -e "$expr" "$W/mut.c"
	if cmp -s "$D/modem_gate.c" "$W/mut.c"; then
		echo "MUTANT $name: NOT APPLIED"; continue
	fi
	# the mutant includes "modem_gate.h"/"include/modem_ioctl.h" relative to $D
	cp "$W/mut.c" "$D/.modem_gate_mut.c"
	build_run "$D/.modem_gate_mut.c"
	rc=$?
	rm -f "$D/.modem_gate_mut.c"
	# R7 (Sol R2 S17): caught only on the test's own failure (exit 1 and its
	# FAIL line); a build error (2) is reported and not counted
	if [ $rc -eq 1 ] && grep -q "^modem-gate-test: FAIL " "$W/run.log"; then
		caught=$((caught + 1)); echo "MUTANT $name: caught ($(tail -1 "$W/run.log" 2>/dev/null))"
	elif [ $rc -eq 2 ]; then
		echo "MUTANT $name: DOES NOT BUILD (not counted)"
	else
		echo "MUTANT $name: SURVIVED (rc $rc)"
	fi
done
echo "modem-gate-mutants: $caught/$n caught"
[ $caught -eq $n ]
