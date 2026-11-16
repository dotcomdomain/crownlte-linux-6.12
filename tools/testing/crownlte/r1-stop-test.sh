#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Host test of the TEE R1 sticky STOP latch (drivers/gud/gud-exynos9810/
# MobiCoreDriver/r1_stop.h, Sol review R2-S3), plus mutants: each weakens
# one rule and must fail.
# Usage: tools/testing/crownlte/r1-stop-test.sh   (from the kernel tree)
set -u
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
D=drivers/gud/gud-exynos9810/MobiCoreDriver
H=$D/r1_stop.h
T=$D/tests/r1-stop-fixture.c
gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
	-I$D -o "$t/t" $T || exit 1
"$t/t" || exit 1

caught=0; total=0; bad=0
m() {
	total=$((total + 1))
	rm -rf "$t/m"; mkdir "$t/m"; cp $H "$t/m/"
	if ! python3 -I - "$t/m/r1_stop.h" "$2" "$3" <<'PYEOF'
import sys
p, old, new = sys.argv[1:4]
s = open(p).read()
if s.count(old) != 1:
    sys.exit("anchor count %d: %s" % (s.count(old), old))
open(p, "w").write(s.replace(old, new))
PYEOF
	then echo "MUT $1: NOT APPLIED"; bad=$((bad + 1)); return; fi
	if ! gcc -std=gnu11 -O1 -g -w -fsanitize=address,undefined -fno-sanitize-recover=all \
		-I"$t/m" -o "$t/mt" $T 2> "$t/mcc"; then
		echo "MUT $1: does not compile"; bad=$((bad + 1)); return
	fi
	if "$t/mt" > "$t/mlog" 2>&1; then
		echo "MUT $1: NOT caught"; bad=$((bad + 1))
	else
		caught=$((caught + 1))
		echo "MUT $1: caught ($(grep -c '^FAIL' "$t/mlog") FAIL lines; $(grep -m1 -E '^FAIL|ERROR: AddressSanitizer' "$t/mlog" | cut -c1-80))"
	fi
}
m relatch-overwrites '	if (s->latched)
		return false;
	s->latched = true;' '	s->latched = true;'
m latch-ignores-armed '	if (!s->armed)
		return false;
	s->triggers++;' '	s->triggers++;'
# (refuse-ignores-armed is equivalent: an unarmed latch can never be latched;
# the armed test in mc_r1_stop_refuses() is defence in depth.)
m refuse-without-latch '	if (!s->armed || !s->latched)
		return false;
	s->refused++;' '	if (!s->armed)
		return false;
	s->refused++;'
m inflight-without-latch '	if (!s->armed || !s->latched)
		return false;
	s->inflight++;' '	if (!s->armed)
		return false;
	s->inflight++;'
m one-shot-unlatch '	s->refused++;
	return true;' '	s->refused++;
	s->latched = s->refused < 5000;
	return true;'
m drop-check-magic '	"check magic fail",
' ''
m drop-cryptomanager '	"error in CryptoManager F/W",
' ''
m no-carry '	sc->have_carry = cut;' '	sc->have_carry = false;'
m carry-any-source '	if (sc->have_carry && sc->source == source) {' '	if (sc->have_carry) {'
m carry-too-short '#define MC_R1_STOP_CARRY	31' '#define MC_R1_STOP_CARRY	8'
m carry-on-line-end '	sc->have_carry = cut;' '	sc->have_carry = true;'
m reason-not-first '	snprintf(s->reason, sizeof(s->reason), "%s: %s", what, detail);' '	snprintf(s->reason, sizeof(s->reason), "%s", detail);'
echo "mutants: $caught/$total caught"
[ $bad -eq 0 ] && [ $caught -eq $total ]
