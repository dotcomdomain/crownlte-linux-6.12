#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Host-side model check of the crownlte trial panic route.
# Usage: run.sh [kernel source tree] (default: the tree containing this file)
#
# 1. cuts the three marked regions out of
#    drivers/soc/samsung/exynos9810-diagnostic-restart.c unchanged, in file
#    order: the reset claim and the panic-in-progress check, the ordinary
#    and emergency reset (diagnostic_restart_final), the trial route;
# 2. builds model.c against it and runs every interleaving of each scenario
#    plus the sequential store checks: must PASS;
# 3. builds every mutant from mutants.py: each must be killed;
# 4. builds the runner's control mutants (no compile, crash, plain exit,
#    hang): each must end in ERROR, never count as killed.
#
# A run is classified only from the model's own exit protocol (model.c):
#   PASS      exit 0 and last line "MODEL-RESULT: PASS";
#   CHECK     exit 3 (MODEL_CHECK_FAILED), last line "MODEL-RESULT: CHECK
#             FAILED" and a VIOLATION / UNIT FAIL / VACUOUS line: an
#             invariant or sequential check failed;
#   ERROR     anything else: build failure, crash or signal, timeout
#             (MODEL_TIMEOUT seconds, default 900), model error (exit 2),
#             any other exit code or a missing result line.
# A mutant is killed only by CHECK. Exit 0 only if the real code is PASS,
# every mutant is killed, no mutant ends in ERROR and every control ends in
# ERROR.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
tree=${1:-$(cd "$here/../../.." && pwd)}
src=$tree/drivers/soc/samsung/exynos9810-diagnostic-restart.c
CC=${CC:-cc}
TMO=${MODEL_TIMEOUT:-900}
CTL_TMO=10
work=$(mktemp -d "${TMPDIR:-/tmp}/panic-route-model.XXXXXX")
trap 'rm -rf -- "$work"' EXIT

# each region: after the comment block naming "route-model: begin", up to
# the next "route-model: end" line; exactly three, none left open
awk '
	/route-model: begin/ { if (state) exit 3; state = 1; next }
	state == 1 && /^ \*\/$/ { state = 2; n++; next }
	/route-model: end/ { if (state != 2) exit 3; state = 0 }
	state == 2 { print }
	END { if (state || n != 3) exit 3 }
' "$src" > "$work/region.inc" || { echo "want exactly 3 model regions in $src"; exit 2; }
echo "regions: $(wc -l < "$work/region.inc") lines from $src"

build() {	# build <region file> <binary>
	rm -rf -- "$work/b"
	mkdir -p "$work/b"
	cp "$here/model.c" "$work/b/model.c"
	cp "$1" "$work/b/region.inc"
	$CC -std=gnu11 -O1 -U_FORTIFY_SOURCE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Wno-clobbered \
		-o "$2" "$work/b/model.c"
}

# classify <timeout> <output file> <binary> [VAR=value]: sets $cls to
# PASS, CHECK or ERROR(<why>)
classify() {
	tmo=$1 out=$2 bin=$3 && shift 3
	set +e
	env "$@" timeout -k 5 "$tmo" "$bin" > "$out" 2>&1
	rc=$?
	set -e
	last=$(tail -n 1 "$out")
	if [ $rc -eq 0 ] && [ "$last" = "MODEL-RESULT: PASS" ]; then
		cls=PASS
	elif [ $rc -eq 3 ] && [ "$last" = "MODEL-RESULT: CHECK FAILED" ] &&
	     grep -qE '^(VIOLATION|UNIT FAIL|VACUOUS)' "$out"; then
		cls=CHECK
	elif [ $rc -eq 124 ] || [ $rc -eq 137 ]; then
		cls="ERROR(timeout ${tmo}s)"
	elif [ $rc -gt 128 ]; then
		cls="ERROR(signal $((rc - 128)))"
	else
		cls="ERROR(exit $rc, last line: $last)"
	fi
}

build "$work/region.inc" "$work/model"
echo "== real code"
classify "$TMO" "$work/real.out" "$work/model"
grep -E '^(ok |FAIL|PASS|VIOLATION|UNIT FAIL|VACUOUS)' "$work/real.out" || true
case $cls in
PASS) echo "real code: PASS" ;;
CHECK) echo "REAL CODE FAILED a check"; exit 1 ;;
*) echo "REAL CODE: $cls"; tail -n 5 "$work/real.out"; exit 2 ;;
esac

echo "== mutants"
python3 "$here/mutants.py" "$work/region.inc" "$work/m" > "$work/mutants.txt"
total=0 killed=0 survived=0 errors=0 ctl_total=0 ctl_ok=0
tab=$(printf '\t')
while IFS="$tab" read -r kind name desc; do
	if [ "$kind" = control ]; then
		ctl_total=$((ctl_total + 1))
		if ! build "$work/m/$name.inc" "$work/m/$name" 2> "$work/m/$name.cc"; then
			cls="ERROR(does not compile)"
		else
			classify "$CTL_TMO" "$work/m/$name.out" "$work/m/$name"
		fi
		case $cls in
		ERROR*) ctl_ok=$((ctl_ok + 1)); echo "control  $name ($desc): $cls, as required" ;;
		*) echo "CONTROL BROKEN $name ($desc): $cls, want ERROR" ;;
		esac
		continue
	fi
	total=$((total + 1))
	if ! build "$work/m/$name.inc" "$work/m/$name" 2> "$work/m/$name.cc"; then
		errors=$((errors + 1))
		echo "ERROR    $name ($desc): does not compile"
		sed 's/^/    /' "$work/m/$name.cc" | head -n 20
		continue
	fi
	# interleavings alone, for the report (units may also kill it)
	classify "$TMO" "$work/m/$name.sc" "$work/m/$name" MODEL_SKIP_UNITS=1
	case $cls in
	PASS) sc="scenarios: survived" ;;
	CHECK) sc="scenarios: killed" ;;
	*) sc="scenarios: $cls" ;;
	esac
	classify "$TMO" "$work/m/$name.out" "$work/m/$name"
	case $sc in
	*ERROR*)	# the scenario-only run must not hide an error either
		case $cls in CHECK|PASS) cls="ERROR(scenario-only run)" ;; esac ;;
	esac
	case $cls in
	CHECK)
		killed=$((killed + 1))
		echo "killed   $name ($desc) [$sc]: $(grep -m1 -E '^(VIOLATION|UNIT FAIL|VACUOUS)' "$work/m/$name.out")"
		;;
	PASS)
		survived=$((survived + 1))
		echo "SURVIVED $name ($desc) [$sc]"
		;;
	*)
		errors=$((errors + 1))
		echo "ERROR    $name ($desc) [$sc]: $cls"
		tail -n 3 "$work/m/$name.out" | sed 's/^/    /'
		;;
	esac
done < "$work/mutants.txt"
echo "mutants: $killed of $total killed, $survived survived, $errors ERROR;" \
	"controls: $ctl_ok of $ctl_total ended in ERROR as required"
test "$total" -gt 0 && test "$killed" -eq "$total" && test "$errors" -eq 0 &&
	test "$ctl_total" -gt 0 && test "$ctl_ok" -eq "$ctl_total"
