#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""MM0a DT check (mm0a brief section 6 items 1, 3, 4, 5 and the DT part of 6).

Usage:
  mm0a-dt-check.py --trial T.dtb --ref R.dtb --i14check /mnt/ssd/int14-tools/i14check.py \
      --dtc <O>/scripts/dtc/dtc [--extracted E.dtb] [--config <O>/.config] [--dts-dir <tree>/arch/arm64/boot/dts/exynos]

- sha256 of both DTBs (and, with --extracted, that the DTB taken from the packed
  recovery.img equals the built trial DTB: item 2; that DTB is then the one compared);
- phandle-aware tree compare with i14check.py's tree(): the only difference allowed
  is the /pd-survey node with exactly its six properties (item 3);
- /model, which tree() skips, asserted separately on a raw FDT parse (item 4);
- the node samsung,pmu-syscon points to, resolved on the raw FDT by phandle:
  compatible, reg, no clocks/resets/hwlocks, not disabled (item 5);
- item 6, DT part: UFS node has crownlte,read-only-diagnostic; no ref_clk /
  ref-clk-freq string in the DTB; with --config, the Image config options;
- with --dts-dir, no DTS other than the mm0a trial includes the survey dtsi.
Prints PASS/FAIL per check and "mm0a-dt-check: PASS" or "FAIL (n)"; exit 0 only on PASS.
"""
import argparse, glob, hashlib, os, struct, sys

MODEL = ("Samsung Note9 ROM-in-RAM v23a integration 16 trial mm0a (int14 r6 trial + "
         "read-only PMU power-domain survey; all owner gates as int14 r6 trial)")
PMU_PATH = "/soc@0/system-controller@14060000"
SURVEY_TREE = {
    "/pd-survey/compatible": '"crownlte,exynos9810-pd-survey"',
    "/pd-survey/samsung,pmu-syscon": "<%s>" % PMU_PATH,
    "/pd-survey/crownlte,survey-first-ms": "<0x3a98>",
    "/pd-survey/crownlte,survey-period-ms": "<0x3a98>",
    "/pd-survey/crownlte,survey-count": "<0x08>",
    "/pd-survey/status": '"okay"',
}

bad = 0


def report(ok, what):
    global bad
    print("%s  %s" % ("PASS" if ok else "FAIL", what))
    bad += not ok
    return ok


def sha(p):
    return hashlib.sha256(open(p, "rb").read()).hexdigest()


def fdt(path):
    """Raw FDT parse: {node path: {prop: bytes}}, {phandle: node path}."""
    d = open(path, "rb").read()
    magic, _tot, off_st, off_str = struct.unpack(">4I", d[:16])
    if magic != 0xd00dfeed:
        raise SystemExit("%s: not a DTB" % path)

    def string(o):
        e = d.index(b"\0", off_str + o)
        return d[off_str + o:e].decode()

    p, stack, nodes, ph = off_st, [], {}, {}
    while True:
        tok, = struct.unpack(">I", d[p:p + 4])
        p += 4
        if tok == 1:
            e = d.index(b"\0", p)
            stack.append(d[p:e].decode())
            p = (e + 4) & ~3
            nodes["/" + "/".join(stack[1:])] = {}
        elif tok == 2:
            stack.pop()
        elif tok == 3:
            ln, no = struct.unpack(">II", d[p:p + 8])
            p += 8
            cur = "/" + "/".join(stack[1:])
            nodes[cur][string(no)] = d[p:p + ln]
            if string(no) == "phandle":
                ph[struct.unpack(">I", d[p:p + 4])[0]] = cur
            p = (p + ln + 3) & ~3
        elif tok == 4:
            continue
        elif tok == 9:
            break
        else:
            raise SystemExit("%s: bad FDT token %d" % (path, tok))
    return nodes, ph, d


def strs(v):
    return v.rstrip(b"\0").decode().split("\0") if v is not None else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--trial", required=True)
    ap.add_argument("--ref", required=True)
    ap.add_argument("--i14check", required=True)
    ap.add_argument("--dtc", required=True)
    ap.add_argument("--extracted")
    ap.add_argument("--config")
    ap.add_argument("--dts-dir")
    a = ap.parse_args()

    print("trial    %s  %s" % (sha(a.trial), a.trial))
    print("ref      %s  %s" % (sha(a.ref), a.ref))
    cmp_dtb = a.trial
    if a.extracted:
        print("packed   %s  %s" % (sha(a.extracted), a.extracted))
        report(sha(a.extracted) == sha(a.trial), "item 2: DTB extracted from the pack == built trial DTB")
        cmp_dtb = a.extracted
    else:
        print("SKIP  item 2: no packed recovery.img yet (pack is made later)")

    ns = {}
    src = open(a.i14check).read().split("\nP = ")[0]
    exec(compile(src, a.i14check, "exec"), ns)
    ns["B"] = ""
    ns["DTC"] = a.dtc
    tree = ns["tree"]
    t, r = tree(cmp_dtb[:-4]), tree(a.ref[:-4])
    d = {k: (r.get(k), t.get(k)) for k in set(t) | set(r) if t.get(k) != r.get(k)}
    print("tree diff (ref -> trial), %d properties:" % len(d))
    for k in sorted(d):
        print("   %s: %s -> %s" % (k, d[k][0], d[k][1]))
    want = {k: (None, v) for k, v in SURVEY_TREE.items()}
    report(d == want, "item 3: only difference is /pd-survey with exactly its six properties")

    tn, tph, traw = fdt(cmp_dtb)
    rn, _rph, rraw = fdt(a.ref)
    tm = strs(tn["/"].get("model"))
    rm = strs(rn["/"].get("model"))
    print("trial /model: %s" % tm)
    print("ref   /model: %s" % rm)
    report(tm == [MODEL], "item 4: trial /model is the brief's string")

    sv = tn.get("/pd-survey", {})
    report(sorted(sv) == sorted(["compatible", "samsung,pmu-syscon", "crownlte,survey-first-ms",
                                 "crownlte,survey-period-ms", "crownlte,survey-count", "status"]),
           "raw /pd-survey property set: %s" % sorted(sv))
    ok = len(sv.get("samsung,pmu-syscon", b"")) == 4
    tgt = tph.get(struct.unpack(">I", sv["samsung,pmu-syscon"])[0]) if ok else None
    print("samsung,pmu-syscon -> %s" % tgt)
    report(tgt == PMU_PATH, "item 5: phandle resolves to %s" % PMU_PATH)
    pn = tn.get(tgt or "", {})
    report(strs(pn.get("compatible")) == ["samsung,exynos9810-pmu", "samsung,exynos7-pmu", "syscon"],
           "item 5: target compatible = %s" % strs(pn.get("compatible")))
    parent = (tgt or "/").rsplit("/", 1)[0] or "/"
    ac = struct.unpack(">I", tn[parent]["#address-cells"])[0] if "#address-cells" in tn.get(parent, {}) else 2
    sc = struct.unpack(">I", tn[parent]["#size-cells"])[0] if "#size-cells" in tn.get(parent, {}) else 1
    reg = pn.get("reg", b"")
    cells = struct.unpack(">%dI" % (len(reg) // 4), reg) if reg else ()
    base = size = None
    if len(cells) == ac + sc:
        base = sum(c << (32 * (ac - 1 - i)) for i, c in enumerate(cells[:ac]))
        size = sum(c << (32 * (sc - 1 - i)) for i, c in enumerate(cells[ac:]))
    report(base == 0x14060000 and size == 0x10000,
           "item 5: target reg = %s (address-cells %d, size-cells %d) -> 0x%x+0x%x"
           % ([hex(c) for c in cells], ac, sc, base or 0, size or 0))
    for prop in ("clocks", "resets", "hwlocks", "power-domains"):
        report(prop not in pn, "item 5: target has no %s" % prop)
    report(strs(pn.get("status")) in (None, ["okay"]), "item 5: target status %s" % strs(pn.get("status")))
    for prop in ("power-domains", "wakeup-source", "interrupts", "clocks", "resets"):
        report(prop not in sv, "survey node has no %s" % prop)

    ufs = [n for n in tn if n.endswith("ufs@11120000")]
    report(len(ufs) == 1 and "crownlte,read-only-diagnostic" in tn[ufs[0]],
           "item 6: UFS node %s has crownlte,read-only-diagnostic" % ufs)
    for s in (b"ref_clk", b"ref-clk-freq"):
        report(s not in traw, "item 6: no %r string in the trial DTB" % s.decode())

    if a.config:
        cfg = open(a.config).read().splitlines()
        for line in ("CONFIG_SCSI_UFS_CROWNLTE_DIAGNOSTIC_RO=y", "# CONFIG_SCSI_UFS_BSG is not set",
                     "# CONFIG_CHR_DEV_SG is not set", "CONFIG_EXYNOS9810_PD_SURVEY=y"):
            report(line in cfg, "item 6 config: %s" % line)
        print("NOTE  item 6 config: the UFS query-guard option is checked on the merged pack build")

    if a.dts_dir:
        users = sorted(os.path.basename(f) for f in glob.glob(os.path.join(a.dts_dir, "*.dts*"))
                       if "exynos9810-crownlte-mm0a-survey.dtsi" in open(f, errors="replace").read())
        report(users == ["exynos9810-crownlte-romram-v23a-int16-mm0a.dts"],
               "only the mm0a trial DTS includes the survey dtsi: %s" % users)

    print("mm0a-dt-check: %s" % ("PASS" if not bad else "FAIL (%d)" % bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
