#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# crownlte hw6 r1/r2: source-order checks for the fixes the host model cannot
# see (Documentation/crownlte/hardware-6.md section 1.6): Sol R1 S1 (hw6
# commands take screen_lock before mode_lock), S2 (the suspend decision
# can refuse), S5 (the release-all releases a gesture-held key), S7 (the
# grip fail-safe policy set before the input device and sysfs exist).
# Usage: tools/testing/crownlte/hw6-order-check.sh [touch.c] [grip.c]   (from the kernel tree)
set -eu
TS=${1:-drivers/input/touchscreen/sec_ts_y771.c}
GR=${2:-drivers/input/misc/crownlte-sx9320.c}
exec python3 -I - "$TS" "$GR" <<'PY'
import re, sys
ts, gr = open(sys.argv[1]).read(), open(sys.argv[2]).read()
bad = 0
def fn(src, name):
    m = re.search(r"^static [^\n]*\b" + name + r"\([^)]*\)\n\{\n(.*?)^\}", src, re.S | re.M)
    return m.group(1) if m else ""
def check(ok, what):
    global bad
    print(("ok   " if ok else "FAIL ") + what)
    bad += not ok
ex = fn(ts, "sec_ts_cmd_execute")
a, b = ex.find("mutex_lock(&ts->screen_lock)"), ex.find("mutex_lock(&ts->mode_lock)")
check(0 <= a < b and "if (c->hw6)" in ex[max(0, a - 40):a], "S1: hw6 commands take screen_lock before mode_lock")
lf = fn(ts, "sec_ts_lp_flag")
check("lockdep_assert_held(&ts->screen_lock)" in lf, "S1: the flag commands run under screen_lock")
st, wr = lf.find("e9810_tlp_flags_written(&ts->ic_flags)"), lf.find("sec_ts_sponge_mode(ts, mode)")
check(0 <= st < wr, "R2-S1: the applied flags are stale before the command's sponge write")
ps = fn(ts, "sec_ts_pm_suspend")
check("e9810_tlp_suspend_decide" in ps and "-EBUSY" in ps and "return ret;" in ps, "S2: the suspend can refuse")
check("e9810_gesture_release" in fn(ts, "sec_ts_release_all"), "S5: the release-all releases a held key")
pr = fn(gr, "sx9320_probe")
f, i, s = pr.find("d->fail_grip = of_property_read_bool"), pr.find("input_register_device"), pr.find("device_create_with_groups")
check(0 <= f < i and f < s, "S7: fail_grip from DT before the input device and sysfs")
print("hw6-order-check: %d failures" % bad)
sys.exit(bad != 0)
PY
