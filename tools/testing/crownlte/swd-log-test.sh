#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Host test of the SWd log ring reader (drivers/gud/gud-exynos9810/
# MobiCoreDriver/logging_reader.h, TEE R1 Sol R1-S1) against a hostile
# secure world, plus mutants: each weakens one rule and must fail.
# Usage: tools/testing/crownlte/swd-log-test.sh   (from the kernel tree)
set -u
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
D=drivers/gud/gud-exynos9810/MobiCoreDriver
H=$D/logging_reader.h
T=$D/tests/log-reader-fixture.c
gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
	-I$D -o "$t/t" $T || exit 1
"$t/t" || exit 1

caught=0; total=0; bad=0
m() {
	total=$((total + 1))
	rm -rf "$t/m"; mkdir "$t/m"; cp $H "$t/m/"
	if ! python3 -I - "$t/m/logging_reader.h" "$2" "$3" <<'PYEOF'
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
		echo "MUT $1: caught ($(grep -c '^FAIL' "$t/mlog") FAIL lines$(grep -q 'AddressSanitizer' "$t/mlog" && echo ', ASan'); $(grep -m1 -E '^FAIL|ERROR: AddressSanitizer' "$t/mlog" | cut -c1-80))"
	fi
}
m wrap-refetches-length '		tail = mc_log_advance(tail, length);' '		tail = mc_log_advance(tail, MC_LOG_FETCH32(&tb->length));'
m loop-refetches-head '	while (tail != head && budget) {' '	while (tail != MC_LOG_FETCH32(&tb->head) && budget) {'
m no-length-max '	return length >= MC_LOG_MSG && length <= max &&' '	return length >= MC_LOG_MSG &&'
m no-length-min '	return length >= MC_LOG_MSG && length <= max &&' '	return length <= max &&'
m no-head-range '	       !(head % MC_LOG_MSG) && head <= length - MC_LOG_MSG &&' '	       !(head % MC_LOG_MSG) &&'
m no-head-align '	       !(head % MC_LOG_MSG) && head <= length - MC_LOG_MSG &&' '	       head <= length - MC_LOG_MSG &&'
m no-tail-range '	       !(tail % MC_LOG_MSG) && tail <= length - MC_LOG_MSG;' '	       !(tail % MC_LOG_MSG);'
m no-tail-align '	       !(tail % MC_LOG_MSG) && tail <= length - MC_LOG_MSG;' '	       tail <= length - MC_LOG_MSG;'
m wrap-at-length '	if (tail > length - MC_LOG_MSG)' '	if (tail >= length)'
m no-version-check '	if (version != MC_LOG_VERSION)
		return MC_LOG_BAD_VERSION;' ''
m max-is-allocation '	max = alloc - offsetof(struct mc_trace_buf, buff);' '	max = alloc;'
m no-tiny-alloc-check '	if (alloc < offsetof(struct mc_trace_buf, buff) + MC_LOG_MSG)
		return 0;' ''
m tail-moved-on-error '	if (!mc_log_snapshot_ok(length, head, tail, alloc))
		return MC_LOG_BAD_HEADER;' '	if (!mc_log_snapshot_ok(length, head, tail, alloc)) {
		*tail_io = 0;
		return MC_LOG_BAD_HEADER;
	}'
echo "mutants: $caught/$total caught"
[ $bad -eq 0 ] && [ $caught -eq $total ]
