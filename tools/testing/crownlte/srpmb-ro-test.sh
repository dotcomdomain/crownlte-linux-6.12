#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Host test of the TEE R1 read-only RPMB relay policy
# (drivers/ufs/host/crownlte-srpmb-ro-policy.h) and the UFS guard's RPMB read
# exception (drivers/ufs/core/ufshcd-readonly.h), plus mutants: each mutant
# weakens one rule and must make the test fail.
# Usage: tools/testing/crownlte/srpmb-ro-test.sh   (from the kernel tree)
set -u
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
P=drivers/ufs/host/crownlte-srpmb-ro-policy.h
G=drivers/ufs/core/ufshcd-readonly.h
T=tools/testing/crownlte/srpmb-ro-test.c

gcc -std=gnu11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -g \
	-Idrivers/ufs/host -Idrivers/ufs/core -o "$t/t" $T || exit 1
"$t/t" || exit 1

caught=0; total=0; bad=0
# m <name> <file P|G> <old> <new>
m() {
	total=$((total + 1))
	rm -rf "$t/m"; mkdir -p "$t/m/host" "$t/m/core"
	cp $P "$t/m/host/"; cp $G "$t/m/core/"
	local f
	if [ "$2" = P ]; then f="$t/m/host/$(basename $P)"; else f="$t/m/core/$(basename $G)"; fi
	if ! python3 -I - "$f" "$3" "$4" <<'EOF'
import sys
p, old, new = sys.argv[1:4]
s = open(p).read()
if s.count(old) != 1:
    sys.exit("anchor count %d: %s" % (s.count(old), old))
open(p, "w").write(s.replace(old, new))
EOF
	then echo "MUT $1: NOT APPLIED"; bad=$((bad + 1)); return; fi
	if ! gcc -std=gnu11 -O2 -w -I"$t/m/host" -I"$t/m/core" -o "$t/mt" $T 2> "$t/mcc"; then
		echo "MUT $1: does not compile"; bad=$((bad + 1)); return
	fi
	if "$t/mt" > "$t/mlog" 2>&1; then
		echo "MUT $1: NOT caught"; bad=$((bad + 1))
	else
		caught=$((caught + 1))
		echo "MUT $1: caught ($(grep -c '^FAIL' "$t/mlog") FAIL lines; $(grep -m1 '^FAIL' "$t/mlog" | cut -c1-80))"
	fi
}
m relay-serves-auth-write P '	case SRPMB_RO_REQ_AUTH_WRITE:
		return SRPMB_RO_REFUSE_FRAME_WRITE;' '	case SRPMB_RO_REQ_AUTH_WRITE:
		return SRPMB_RO_SERVE_READ;'
m relay-serves-key-program P '	case SRPMB_RO_REQ_KEY_PROGRAM:
		return SRPMB_RO_REFUSE_FRAME_KEY;' '	case SRPMB_RO_REQ_KEY_PROGRAM:
		return SRPMB_RO_SERVE_READ;'
m relay-serves-counter-frame P '	case SRPMB_RO_REQ_READ_COUNTER:
		return SRPMB_RO_REFUSE_FRAME_COUNTER;' '	case SRPMB_RO_REQ_READ_COUNTER:
		return SRPMB_RO_SERVE_READ;'
m relay-serves-result-read P '	case SRPMB_RO_REQ_RESULT_READ:
		return SRPMB_RO_REFUSE_FRAME_RESULT;' '	case SRPMB_RO_REQ_RESULT_READ:
		return SRPMB_RO_SERVE_READ;'
m relay-serves-dev-config P '	case SRPMB_RO_REQ_DEV_CONFIG:
		return SRPMB_RO_REFUSE_FRAME_CONFIG;' '	case SRPMB_RO_REQ_DEV_CONFIG:
		return SRPMB_RO_SERVE_READ;'
m relay-serves-other-frames P '	default:
		return SRPMB_RO_REFUSE_FRAME_OTHER;' '	default:
		return SRPMB_RO_SERVE_READ;'
m relay-ignores-frame-type P '	switch (srpmb_ro_frame(frame).req) {' '	switch (SRPMB_RO_REQ_AUTH_READ) {'
m relay-serves-wsm-write P '	if (type == SRPMB_RO_WSM_WRITE_DATA)
		return SRPMB_RO_REFUSE_WSM_WRITE;' '	if (type == SRPMB_RO_WSM_WRITE_DATA)
		type = SRPMB_RO_WSM_READ_DATA;'
m relay-serves-wsm-counter P '	if (type == SRPMB_RO_WSM_GET_WRITE_COUNTER)
		return SRPMB_RO_REFUSE_WSM_COUNTER;' '	if (type == SRPMB_RO_WSM_GET_WRITE_COUNTER)
		type = SRPMB_RO_WSM_READ_DATA;'
m relay-serves-unknown-type P '	if (type != SRPMB_RO_WSM_READ_DATA)
		return SRPMB_RO_REFUSE_WSM_UNKNOWN;' ''
m relay-no-max-len P 'data_len > SRPMB_RO_MAX_READ_LEN ||' ''
m relay-no-frame-multiple P '	    data_len % SRPMB_RO_FRAME_SIZE)' '	    0)'
m relay-no-min-len P 'if (data_len < SRPMB_RO_FRAME_SIZE ||' 'if (0 ||'
m relay-req-offset-508 P '	fi.req = srpmb_ro_be16(frame + 510);' '	fi.req = srpmb_ro_be16(frame + 508);'
m relay-req-little-endian P '	return (u16)(((u16)p[0] << 8) | p[1]);' '	return (u16)(((u16)p[1] << 8) | p[0]);'
m relay-counter-status-passed P '		return SRPMB_RO_ST_COUNTER_OUT_ERROR;' '		return SRPMB_RO_ST_PASSED;'
m relay-frame-status-zero P '		return SRPMB_RO_ST_READ_OUT_ERROR;
	case SRPMB_RO_REFUSE_WSM_UNKNOWN:' '		return 0;
	case SRPMB_RO_REFUSE_WSM_UNKNOWN:'
m guard-no-frame-check G '			out_frame_req == UFSHCD_RO_RPMB_AUTH_READ;' '			1;'
m guard-no-lun-check G '	if (!cdb || length != 12 || !relay_tagged ||
	    lun != UFSHCD_RO_RPMB_SCSI_WLUN)' '	if (!cdb || length != 12 || !relay_tagged)'
m guard-no-tag-check G '	if (!cdb || length != 12 || !relay_tagged ||' '	if (!cdb || length != 12 ||'
m guard-no-protocol-check G 'if (cdb[1] != 0xec || ' 'if ('
m guard-no-bufflen-check G '	if (t != bufflen)
		return 0;' ''
m guard-out-any-length G 'return dir == UFSHCD_RO_DIR_OUT && t == UFSHCD_RO_RPMB_FRAME &&' 'return dir == UFSHCD_RO_DIR_OUT &&'
m guard-in-no-max G '			t <= UFSHCD_RO_RPMB_MAX_IN && !(t % UFSHCD_RO_RPMB_FRAME);' '			!(t % UFSHCD_RO_RPMB_FRAME);'
m guard-out-no-dir G 'return dir == UFSHCD_RO_DIR_OUT && t == UFSHCD_RO_RPMB_FRAME &&' 'return t == UFSHCD_RO_RPMB_FRAME &&'
m guard-in-no-dir G 'return dir == UFSHCD_RO_DIR_IN && t >= UFSHCD_RO_RPMB_FRAME &&' 'return t >= UFSHCD_RO_RPMB_FRAME &&'
m guard-control-byte G 'cdb[5] || cdb[10] || cdb[11])' 'cdb[5] || cdb[10])'
m guard-takes-sec-prot-in-ro-list G '	case 0x9e: /* SERVICE ACTION IN(16): READ CAPACITY only */' '	case 0xb5: case 0xa2: return 1;
	case 0x9e: /* SERVICE ACTION IN(16): READ CAPACITY only */'
m cdb-wrong-spec P '	cdb[3] = (u8)SRPMB_RO_SECU_SPEC;' '	cdb[3] = 0;'
echo "mutants: $caught/$total caught"
[ $bad -eq 0 ] && [ $caught -eq $total ]
