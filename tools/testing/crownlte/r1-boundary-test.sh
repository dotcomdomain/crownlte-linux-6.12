#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# TEE R1 sticky STOP enforcement windows (Sol review R3-S3/S4/S5): compiles
# the REAL log_eol()/log_char() (logging.c), iwp_cmd()/iwp_open_session()
# (iwp.c) and mcp_cmd_to_string()/mcp_cmd_r1_guarded()/mcp_cmd() (mcp.c),
# extracted from the sources, against the stubs in
# MobiCoreDriver/tests/r1-boundary-fixture.c, then runs mutants of those
# sources (each must fail).
# Usage: tools/testing/crownlte/r1-boundary-test.sh   (from the kernel tree)
set -u
D=drivers/gud/gud-exynos9810/MobiCoreDriver
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT

# extract <file> <literal start of the first line> : the function up to its closing "}"
ex() { awk -v start="$2" 'index($0, start) == 1 {p = 1} p {print} p && /^}/ {exit}' "$1"; }

build() {	# build <dir with logging.c iwp.c mcp.c> <out binary>
	local s=$1 o=$2
	{ ex "$s/logging.c" 'static inline void log_eol('; ex "$s/logging.c" 'static inline void log_char('; } > "$s/r1-logging.inc"
	{ ex "$s/iwp.c" 'static int iwp_cmd('; ex "$s/iwp.c" 'int iwp_open_session('; } > "$s/r1-iwp.inc"
	{ ex "$s/mcp.c" 'static const char *mcp_cmd_to_string('; ex "$s/mcp.c" 'static bool mcp_cmd_r1_guarded(';
	  ex "$s/mcp.c" 'static int mcp_cmd('; } > "$s/r1-mcp.inc"
	for f in r1-logging.inc r1-iwp.inc r1-mcp.inc; do
		[ -s "$s/$f" ] || { echo "extraction failed: $f"; return 2; }
	done
	gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter \
		-fsanitize=address,undefined -fno-sanitize-recover=all \
		-I"$s" -I$D -o "$o" $D/tests/r1-boundary-fixture.c 2> "$s/cc.log" || { cat "$s/cc.log"; return 2; }
}

mkdir "$T/ok"
cp $D/logging.c $D/iwp.c $D/mcp.c "$T/ok/"
build "$T/ok" "$T/t" || exit 1
"$T/t" || exit 1

caught=0; total=0; bad=0
m() {	# m <name> <file> <old> <new> [<old2> <new2>]
	total=$((total + 1))
	rm -rf "$T/m"; mkdir "$T/m"; cp $D/logging.c $D/iwp.c $D/mcp.c "$T/m/"
	if ! python3 -I - "$T/m/$2" "$3" "$4" "${5-}" "${6-}" <<'PYEOF'
import sys
p = sys.argv[1]
pairs = [q for q in ((sys.argv[2], sys.argv[3]), (sys.argv[4], sys.argv[5])) if q[0]]
s = open(p).read()
for old, new in pairs:
    if s.count(old) != 1:
        sys.exit("anchor count %d: %s" % (s.count(old), old))
    s = s.replace(old, new)
open(p, "w").write(s)
PYEOF
	then echo "MUT $1: NOT APPLIED"; bad=$((bad + 1)); return; fi
	if ! build "$T/m" "$T/mt" > "$T/mcc" 2>&1; then
		echo "MUT $1: does not compile"; bad=$((bad + 1)); return
	fi
	if "$T/mt" > "$T/mlog" 2>&1; then
		echo "MUT $1: NOT caught"; bad=$((bad + 1))
	else
		caught=$((caught + 1))
		echo "MUT $1: caught ($(grep -c '^FAIL' "$T/mlog") FAIL lines; $(grep -m1 '^FAIL' "$T/mlog" | cut -c1-90))"
	fi
}
# S3: latch after the print (the round-2 order)
m log-latch-after-print logging.c '	log_ctx.cut = false;
	if (r1_hit >= 0)
		crownlte_tee_r1_stop("swd log", mc_r1_stop_patterns[r1_hit]);
' '	log_ctx.cut = false;
' '	log_ctx.line_len = 0;
}' '	log_ctx.line_len = 0;
	if (r1_hit >= 0)
		crownlte_tee_r1_stop("swd log", mc_r1_stop_patterns[r1_hit]);
}'
m log-no-latch logging.c '	log_ctx.cut = false;
	if (r1_hit >= 0)
		crownlte_tee_r1_stop("swd log", mc_r1_stop_patterns[r1_hit]);
' '	log_ctx.cut = false;
	(void)r1_hit;
'
# S4: no IWP check / check for every IWP command
m iwp-no-open-ta-check iwp.c '	if (id == SID_OPEN_TA && mc_r1_stop_check("iwp-open-ta"))
		return -EPERM;
' ''
m iwp-checks-every-command iwp.c '	if (id == SID_OPEN_TA && mc_r1_stop_check("iwp-open-ta"))' '	if (mc_r1_stop_check("iwp-open-ta"))'
m iwp-check-after-notify iwp.c '	if (id == SID_OPEN_TA && mc_r1_stop_check("iwp-open-ta"))
		return -EPERM;
	ret = nq_session_notify(&iwp_session->nq_session, id,
				iwp_session->slot);' '	ret = nq_session_notify(&iwp_session->nq_session, id,
				iwp_session->slot);
	if (id == SID_OPEN_TA && mc_r1_stop_check("iwp-open-ta"))
		return -EPERM;'
# S5: no re-check after queue_lock / re-check after the copy / wrong error
m mcp-no-recheck-after-lock mcp.c '	if (mcp_cmd_r1_guarded(cmd_id) && mc_r1_stop_check(mcp_cmd_to_string(cmd_id))) {
		ret = -EPERM;
		goto out;
	}
' ''
m mcp-recheck-after-copy mcp.c '	if (mcp_cmd_r1_guarded(cmd_id) && mc_r1_stop_check(mcp_cmd_to_string(cmd_id))) {
		ret = -EPERM;
		goto out;
	}

	/* Copy message to MCP buffer */
	memcpy(msg, cmd, sizeof(*msg));' '	/* Copy message to MCP buffer */
	memcpy(msg, cmd, sizeof(*msg));
	if (mcp_cmd_r1_guarded(cmd_id) && mc_r1_stop_check(mcp_cmd_to_string(cmd_id))) {
		ret = -EPERM;
		goto out;
	}'
m mcp-recheck-keeps-enotconn mcp.c '	if (mcp_cmd_r1_guarded(cmd_id) && mc_r1_stop_check(mcp_cmd_to_string(cmd_id))) {
		ret = -EPERM;
		goto out;
	}' '	if (mcp_cmd_r1_guarded(cmd_id) && mc_r1_stop_check(mcp_cmd_to_string(cmd_id)))
		goto out;'
m mcp-no-early-check mcp.c '	if (mcp_cmd_r1_guarded(cmd_id) && mc_r1_stop_check(mcp_cmd_to_string(cmd_id)))
		return -EPERM;' ''
m mcp-classifier-drops-load-token mcp.c '	       cmd_id == MC_MCP_CMD_LOAD_TOKEN;' '	       0;'
m mcp-classifier-adds-close mcp.c '	       cmd_id == MC_MCP_CMD_LOAD_TOKEN;' '	       cmd_id == MC_MCP_CMD_LOAD_TOKEN || cmd_id == MC_MCP_CMD_CLOSE_SESSION;'
echo "mutants: $caught/$total caught"
[ $bad -eq 0 ] && [ $caught -eq $total ]
