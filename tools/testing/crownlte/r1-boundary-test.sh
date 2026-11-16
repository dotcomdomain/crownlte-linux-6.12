#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# TEE R1 sticky STOP enforcement windows (Sol review R3-S3/S4/S5, R4-S6):
# compiles the REAL log_eol()/log_char() (logging.c), the NQ submission path
# notif_queue_full/push(), nq_notifications_flush(_nolock)(),
# nq_session_notify(_r1)(), nq_session_state_update() (nq.c),
# iwp_cmd()/iwp_open_session() (iwp.c) and mcp_cmd_to_string(),
# mcp_cmd_r1_guarded(), mcp_notify_r1(), mcp_cmd(), mcp_notify() (mcp.c),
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

build() {	# build <dir with logging.c nq.c iwp.c mcp.c> <out binary>
	local s=$1 o=$2
	{ ex "$s/logging.c" 'static inline void log_eol('; ex "$s/logging.c" 'static inline void log_char('; } > "$s/r1-logging.inc"
	{ ex "$s/nq.c" 'void nq_session_state_update('; ex "$s/nq.c" 'static inline bool notif_queue_full(';
	  ex "$s/nq.c" 'static inline void notif_queue_push('; ex "$s/nq.c" 'static inline bool nq_notifications_flush_nolock(';
	  ex "$s/nq.c" 'bool nq_notifications_flush(void)'; ex "$s/nq.c" 'int nq_session_notify_r1(';
	  ex "$s/nq.c" 'int nq_session_notify(struct nq_session *session, u32 id, u32 payload)'; } > "$s/r1-nq.inc"
	{ ex "$s/iwp.c" 'static int iwp_cmd('; ex "$s/iwp.c" 'int iwp_open_session('; } > "$s/r1-iwp.inc"
	{ ex "$s/mcp.c" 'static const char *mcp_cmd_to_string('; ex "$s/mcp.c" 'static bool mcp_cmd_r1_guarded(';
	  ex "$s/mcp.c" 'static int mcp_notify_r1('; ex "$s/mcp.c" 'static int mcp_cmd(';
	  ex "$s/mcp.c" 'int mcp_notify(struct mcp_session *session)'; } > "$s/r1-mcp.inc"
	for f in r1-logging.inc r1-nq.inc r1-iwp.inc r1-mcp.inc; do
		[ -s "$s/$f" ] || { echo "extraction failed: $f"; return 2; }
	done
	gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter \
		-fsanitize=address,undefined -fno-sanitize-recover=all \
		-I"$s" -I$D -o "$o" $D/tests/r1-boundary-fixture.c 2> "$s/cc.log" || { cat "$s/cc.log"; return 2; }
}

mkdir "$T/ok"
cp $D/logging.c $D/nq.c $D/iwp.c $D/mcp.c "$T/ok/"
build "$T/ok" "$T/t" || exit 1
"$T/t" || exit 1

caught=0; total=0; bad=0
m() {	# m <name> <file> <old> <new> [<old2> <new2>]
	total=$((total + 1))
	rm -rf "$T/m"; mkdir "$T/m"; cp $D/logging.c $D/nq.c $D/iwp.c $D/mcp.c "$T/m/"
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
# (iwp-no-open-ta-check and iwp-check-after-notify are equivalent since R4-S6:
#  the NQ admission check refuses the same open; the iwp_cmd() check is an
#  earlier, clearer refusal and stays. S6 below removes the NQ check instead.)
m iwp-checks-every-command iwp.c '	if (id == SID_OPEN_TA && mc_r1_stop_check("iwp-open-ta"))' '	if (mc_r1_stop_check("iwp-open-ta"))'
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
# S6: NQ admission
m nq-no-admission-check nq.c '	if (r1_start && mc_r1_stop_admit_begin("nq-start-notification", &r1_flags)) {' '	if ((void)r1_flags, 0) {' '	if (r1_start)
		mc_r1_stop_admit_end(r1_flags);

	if (queued || ret) {' '	if (queued || ret) {'
m nq-check-before-lock nq.c '	mutex_lock(&l_ctx.notifications_mutex);
	if (r1_start && mc_r1_stop_admit_begin("nq-start-notification", &r1_flags)) {
		mutex_unlock(&l_ctx.notifications_mutex);
		return -EPERM;
	}' '	if (r1_start && mc_r1_stop_admit_begin("nq-start-notification", &r1_flags))
		return -EPERM;
	if (r1_start)
		mc_r1_stop_admit_end(r1_flags);
	mutex_lock(&l_ctx.notifications_mutex);' '	if (r1_start)
		mc_r1_stop_admit_end(r1_flags);

	if (queued || ret) {' '	if (queued || ret) {'
m nq-sleep-under-latch-lock nq.c '	if (r1_start)
		mc_r1_stop_admit_end(r1_flags);

	if (queued || ret) {' '	if (queued)
		nq_session_state_update(session, NQ_NOTIF_QUEUED);
	if (r1_start)
		mc_r1_stop_admit_end(r1_flags);

	if (queued || ret) {'
# (nq-no-inflight-count is replaced by nq-publish-uncounted below, R5-S1)
m nq-overflow-forgets-flag nq.c '			session->r1_start = r1_start;
' ''
m iwp-not-marked-start iwp.c '				   iwp_session->slot, id == SID_OPEN_TA);' '				   iwp_session->slot, false);'
m mcp-not-marked-start mcp.c '	ret = mcp_notify_r1(&l_ctx.mcp_session, mcp_cmd_r1_guarded(cmd_id));' '	ret = mcp_notify_r1(&l_ctx.mcp_session, false);'
m mcp-notify-r1-drops-flag mcp.c '	return nq_session_notify_r1(&session->nq_session, session->sid, 0,
				    r1_start);' '	return nq_session_notify_r1(&session->nq_session, session->sid, 0,
				    false);'
# R5-S1: in-flight observation and publication in one latch-lock section
m nq-publish-outside-latch-lock nq.c '			notif_queue_push(session->id, session->payload);
			mc_r1_stop_publish_end(r1_flags, session->id, late);' '			mc_r1_stop_publish_end(r1_flags, session->id, late);
			notif_queue_push(session->id, session->payload);'
m nq-publish-uncounted nq.c '		if (session->r1_start) {' '		if (0) {'
echo "mutants: $caught/$total caught"
[ $bad -eq 0 ] && [ $caught -eq $total ]
