#!/usr/bin/env python3
"""
Recover the 4.9 table-mode dimming dump of this panel from several ramoops
captures (bit errors differ per capture): init_dimming_mtp's MTP offsets
(print_mtp_offset), the GAMMA_CENTER table (decimal, print_tpout_center)
and the gamma[lum] maptbl rows (hex, print_gamma_table). Majority vote per
line over every well-formed occurrence. Output: JSON on stdout.
"""
import collections
import glob
import json
import re
import sys

TP = ["VT", "V0", "V1", "V7", "V11", "V23", "V35", "V51", "V87", "V151", "V203", "V255"]
mtp = collections.defaultdict(collections.Counter)
center = collections.defaultdict(collections.Counter)
hexrow = collections.defaultdict(collections.Counter)

PFX = re.compile(r"^<6>\[\s*\d+\.\d+\]\s+\[\d:\s+swapper/0:\s+1\]\s(.*)$")

for f in sorted(glob.glob(sys.argv[1] + "/*.bin")):
    data = open(f, "rb").read().decode("latin-1")
    pend_c = []
    blk = None
    for line in data.split("\n"):
        line = line.rstrip("\r")
        # attribution: centre tables belong to the next "using_lut panel_bl-N
        # done"; gamma rows follow "panel_bl-N gamma_table initialized"
        if "using_lut panel_bl-" in line and " done" in line:
            if line.split("panel_bl-")[1][:1] == "0":
                for k, v in pend_c:
                    center[k][v] += 1
            pend_c = []
        if "gamma_table initialized" in line and "panel_bl-" in line:
            blk = line.split("panel_bl-")[1][:1]
        elif "init_dimming_mtp" in line or "GAMMA_CENTER_START" in line:
            blk = None
        m = PFX.match(line)
        if not m:
            continue
        body = m.group(1).rstrip()
        t = body.split()
        if len(t) == 4 and t[0] in TP and all(x.lstrip("-").isdigit() for x in t[1:]):
            mtp[t[0]][tuple(int(x) for x in t[1:])] += 1
            continue
        if len(t) == 37 and all(x.isdigit() for x in t):
            pend_c.append((int(t[0]), tuple(int(x) for x in t[1:])))
            continue
        g = re.match(r"^gamma\[\s*(\d+)\] : ((?:[0-9A-F]{2} ){34})$", body + " ")
        if g and blk == "0":
            hexrow[int(g.group(1))][tuple(int(x, 16) for x in g.group(2).split())] += 1


def best(c):
    (v, n), = c.most_common(1)
    total = sum(c.values())
    return list(v), n, total


out = {"mtp": {}, "center": {}, "gamma": {}, "votes": {}}
for k in TP:
    if k in mtp:
        v, n, t = best(mtp[k])
        out["mtp"][k] = v
        out["votes"]["mtp " + k] = [n, t]
for k in sorted(center):
    v, n, t = best(center[k])
    out["center"][str(k)] = v
    out["votes"]["center %d" % k] = [n, t]
for k in sorted(hexrow):
    v, n, t = best(hexrow[k])
    out["gamma"][str(k)] = v
    out["votes"]["gamma %d" % k] = [n, t]
json.dump(out, sys.stdout, indent=0)
