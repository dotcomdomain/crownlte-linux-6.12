#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""MM0a DT and pack check (mm0a brief section 6; fix rounds 1 and 2).

Build stage (DTBs only; ends in PARTIAL):
  mm0a-dt-check.py --trial T.dtb --ref R.dtb --i14check /mnt/ssd/int14-tools/i14check.py \\
      --dtc <O>/scripts/dtc/dtc [--config <O>/.config] [--dts-dir <tree>/arch/arm64/boot/dts/exynos]
Pack stage (the only way to PASS):
      ... --record <D>/record.json --recovery <pack>/recovery.img
  (T and R are then the DTBs mm0a-build-record.py wrote to <D>.)

DT checks (on a bounded raw FDT parse; a malformed DTB is a FAIL, never a hang):
- the node set is the reference's plus exactly /pd-survey; every property of every common
  node is byte-identical (only the root /model may differ); the memory reservation block
  is identical (S11);
- the phandle-aware tree() diff of i14check.py shows only /pd-survey's six properties;
- /model is the brief's string; /pd-survey has exactly its six properties and its PMU
  phandle resolves to /soc@0/system-controller@14060000 with the right compatible and
  reg and no clocks/resets/hwlocks/power-domains;
- the UFS node has crownlte,read-only-diagnostic; no ref_clk / ref-clk-freq string.
Pack checks (S10), against the build record (mm0a-build-record.py) and the recovery.img:
- the record comes from this tree's mm0a-build-record.py (tool sha256); its guard commit
  is in PINNED_GUARDS and its survey driver blob in PINNED_SURVEY_BLOBS (pinned in that
  file, changed only by commit, no command-line override); no tracked changes; the build
  dir's source is the tree; the Image's embedded config equals the build .config;
- from recovery.img: the boot image's kernel part (the shim loader) holds exactly one
  arm64 Image header; the Image there has the record's sha256; its embedded config
  (extracted here) has the record's sha256 and the required options; it holds the pinned
  guard marker and the survey marker; exactly one valid FDT outside the Image, with the
  record's trial DTB sha256, and that extracted DTB is the one the DT checks compare.
Last line: PASS (exit 0), PARTIAL (exit 3: no failure, pack checks not run) or FAIL (n) (exit 1).
"""
import argparse, glob, hashlib, importlib.util, json, os, struct, sys, tempfile

sys.dont_write_bytecode = True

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
SURVEY_PROPS = sorted(k.rsplit("/", 1)[1] for k in SURVEY_TREE)
FDT_MAX = 2 << 20
HERE = os.path.dirname(os.path.abspath(__file__))
BR_PATH = os.path.join(HERE, "mm0a-build-record.py")
_spec = importlib.util.spec_from_file_location("mm0a_build_record", BR_PATH)
BR = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(BR)

bad = 0


def report(ok, what):
    global bad
    print("%s  %s" % ("PASS" if ok else "FAIL", what))
    bad += not ok
    return ok


def sha(b):
    return hashlib.sha256(b).hexdigest()


class DTBError(Exception):
    pass


def fdt_bytes(d):
    """Bounded raw FDT parse (S14): every offset and length checked against the declared
    and actual sizes. Returns ({path: {prop: bytes}}, {phandle: path}, memreserve bytes)."""
    if len(d) < 40:
        raise DTBError("shorter than an FDT header")
    magic, tot, off_st, off_str, off_rsv, ver, _lcv, _cpu, sz_str, sz_st = struct.unpack(">10I", d[:40])
    if magic != 0xd00dfeed:
        raise DTBError("bad magic")
    if not 40 <= tot <= len(d) or ver < 17:
        raise DTBError("totalsize %d (file %d) or version %d" % (tot, len(d), ver))
    if not (40 <= off_rsv and off_rsv % 8 == 0 and off_rsv + 16 <= tot and off_st % 4 == 0
            and off_st >= 40 and off_st + sz_st <= tot and off_str >= 40 and off_str + sz_str <= tot):
        raise DTBError("block offsets/sizes outside the blob")
    rsv, p, limit = b"", off_rsv, (off_st if off_st > off_rsv else tot)
    for _ in range(4096):
        if p + 16 > limit:
            raise DTBError("memory reservation block not terminated")
        ent = d[p:p + 16]
        rsv += ent
        p += 16
        if ent == b"\0" * 16:
            break
    else:
        raise DTBError("memory reservation block too long")

    def string(o):
        if o >= sz_str:
            raise DTBError("property name offset outside the strings block")
        e = d.find(b"\0", off_str + o, off_str + sz_str)
        if e < 0:
            raise DTBError("unterminated property name")
        return d[off_str + o:e].decode("ascii", "replace")

    end, p, stack, nodes, ph = off_st + sz_st, off_st, [], {}, {}
    while True:
        if p + 4 > end:
            raise DTBError("structure block ends without FDT_END")
        tok, = struct.unpack(">I", d[p:p + 4])
        p += 4
        if tok == 1:
            e = d.find(b"\0", p, end)
            if e < 0 or len(stack) > 64:
                raise DTBError("bad node name or nesting")
            stack.append(d[p:e].decode("ascii", "replace"))
            p = (e + 4) & ~3
            path = "/" + "/".join(stack[1:])
            if path in nodes:
                raise DTBError("duplicate node %s" % path)
            nodes[path] = {}
        elif tok == 2:
            if not stack:
                raise DTBError("FDT_END_NODE without a node")
            stack.pop()
        elif tok == 3:
            if not stack or p + 8 > end:
                raise DTBError("property outside a node")
            ln, no = struct.unpack(">II", d[p:p + 8])
            p += 8
            if p + ln > end:
                raise DTBError("property value outside the structure block")
            cur = "/" + "/".join(stack[1:])
            name = string(no)
            nodes[cur][name] = d[p:p + ln]
            if name == "phandle" and ln == 4:
                ph[struct.unpack(">I", d[p:p + 4])[0]] = cur
            p = (p + ln + 3) & ~3
        elif tok == 4:
            continue
        elif tok == 9:
            if stack:
                raise DTBError("FDT_END inside a node")
            break
        else:
            raise DTBError("bad token %d" % tok)
    if "/" not in nodes:
        raise DTBError("no root node")
    return nodes, ph, rsv


def strs(v):
    return v.rstrip(b"\0").decode("ascii", "replace").split("\0") if v is not None else None


def find_all(buf, needle, lo=0, hi=None, cap=4096):
    out, i = [], buf.find(needle, lo, hi)
    while i >= 0 and len(out) < cap:
        out.append(i)
        i = buf.find(needle, i + 1, hi)
    return out


def check_pack(record, recovery, trial, ref):
    """S10. Returns the DTB extracted from recovery.img (bytes) or None."""
    try:
        rec = json.load(open(record))
    except (OSError, ValueError) as e:
        report(False, "record %s unreadable: %s" % (record, e))
        return None
    need = ("tool", "tool_sha256", "head", "tracked_changes", "guard_commit", "survey_driver_blob",
            "tree", "build_dir_source", "image_sha256", "image_size", "ikconfig_sha256",
            "config_sha256", "trial_dtb_sha256", "ref_dtb_sha256")
    if not report(isinstance(rec, dict) and all(k in rec for k in need), "record has every field"):
        return None
    print("record %s  %s (HEAD %s)" % (sha(open(record, "rb").read()), record, rec["head"]))
    report(rec["tool"] == "mm0a-build-record" and rec["tool_sha256"] == sha(open(BR_PATH, "rb").read()),
           "record made by this tree's mm0a-build-record.py")
    g = rec["guard_commit"]
    report(g in BR.PINNED_GUARDS, "guard commit %s is a pinned approved guard (pinned: %s)"
           % (g, sorted(BR.PINNED_GUARDS) or "none yet"))
    report(rec["survey_driver_blob"] in BR.PINNED_SURVEY_BLOBS,
           "survey driver blob %s is a pinned reviewed one" % rec["survey_driver_blob"])
    report(rec["tracked_changes"] == [], "tree had no tracked changes when built")
    report(rec["build_dir_source"] == rec["tree"], "build dir source is the tree")
    report(rec["ikconfig_sha256"] is not None and rec["ikconfig_sha256"] == rec["config_sha256"],
           "Image's embedded config == build .config")
    report(sha(open(trial, "rb").read()) == rec["trial_dtb_sha256"], "--trial is the record's trial DTB")
    report(sha(open(ref, "rb").read()) == rec["ref_dtb_sha256"], "--ref is the record's reference DTB")

    r = open(recovery, "rb").read()
    print("recovery %s  %s" % (sha(r), recovery))
    if not report(len(r) >= 2048 and r[:8] == b"ANDROID!", "recovery.img is an Android boot image"):
        return None
    ks, page = struct.unpack_from("<I", r, 8)[0], struct.unpack_from("<I", r, 36)[0]
    if not report(page in (2048, 4096) and 0 < ks and page + ks <= len(r),
                  "kernel part (shim loader) %d bytes at page %d inside the image" % (ks, page)):
        return None
    L = r[page:page + ks]
    hdr = [p - 0x38 for p in find_all(L, b"ARM\x64", 0x38)]
    if not report(len(hdr) == 1, "exactly one arm64 Image header in the loader (%s)" % hdr[:4]):
        return None
    s0, n = hdr[0], rec["image_size"]
    img = L[s0:s0 + n]
    report(len(img) == n and sha(img) == rec["image_sha256"],
           "Image extracted at loader+%d (%d bytes) == record %s" % (s0, n, rec["image_sha256"][:16]))
    ik = BR.ikconfig(img)
    report(ik is not None and sha(ik) == rec["ikconfig_sha256"], "extracted Image's embedded config == record")
    lines = (ik or b"").decode("ascii", "replace").splitlines()
    for line in BR.REQUIRED_CONFIG:
        report(line in lines, "extracted Image config: %s" % line)
    report(BR.GUARD_MARKER.encode() in img, "extracted Image holds the guard marker %r" % BR.GUARD_MARKER)
    report(BR.SURVEY_MARKER.encode() in img, "extracted Image holds the survey marker %r" % BR.SURVEY_MARKER)
    found = []
    for p in find_all(L, b"\xd0\x0d\xfe\xed"):
        if s0 <= p < s0 + n or p + 40 > len(L):
            continue
        tot = struct.unpack_from(">I", L, p + 4)[0]
        if tot > FDT_MAX or p + tot > len(L):
            continue
        try:
            fdt_bytes(L[p:p + tot])
            found.append((p, L[p:p + tot]))
        except DTBError:
            pass
    if not report(len(found) == 1, "exactly one valid FDT in the loader outside the Image (%s)"
                  % [p for p, _ in found][:4]):
        return None
    dtb = found[0][1]
    report(sha(dtb) == rec["trial_dtb_sha256"], "DTB extracted at loader+%d == record trial DTB %s"
           % (found[0][0], rec["trial_dtb_sha256"][:16]))
    print("binding: HEAD %s guard %s survey blob %s Image %s DTB %s"
          % (rec["head"], g, rec["survey_driver_blob"], sha(img), sha(dtb)))
    return dtb


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--trial", required=True)
    ap.add_argument("--ref", required=True)
    ap.add_argument("--i14check", required=True)
    ap.add_argument("--dtc", required=True)
    ap.add_argument("--config")
    ap.add_argument("--dts-dir")
    ap.add_argument("--record")
    ap.add_argument("--recovery")
    a = ap.parse_args()

    print("trial    %s  %s" % (sha(open(a.trial, "rb").read()), a.trial))
    print("ref      %s  %s" % (sha(open(a.ref, "rb").read()), a.ref))
    pack = bool(a.record and a.recovery)
    tmp = tempfile.TemporaryDirectory()
    cmp_dtb = a.trial
    if pack:
        dtb = check_pack(a.record, a.recovery, a.trial, a.ref)
        if dtb is not None:
            cmp_dtb = os.path.join(tmp.name, "extracted.dtb")
            open(cmp_dtb, "wb").write(dtb)
    elif a.record or a.recovery:
        report(False, "--record and --recovery go together")

    try:
        tn, tph, rsv_t = fdt_bytes(open(cmp_dtb, "rb").read())
        rn, _rph, rsv_r = fdt_bytes(open(a.ref, "rb").read())
    except DTBError as e:
        report(False, "malformed DTB: %s" % e)
        print("mm0a-dt-check: FAIL (%d)" % bad)
        return 1
    traw = open(cmp_dtb, "rb").read()
    added, removed = sorted(set(tn) - set(rn)), sorted(set(rn) - set(tn))
    report(added == ["/pd-survey"] and not removed,
           "raw node set: reference + exactly /pd-survey (added %s, removed %s)" % (added[:8], removed[:8]))
    vdiff = sorted("%s:%s" % (nd, pr) for nd in set(tn) & set(rn) for pr in set(tn[nd]) | set(rn[nd])
                   if (nd, pr) != ("/", "model") and tn[nd].get(pr) != rn[nd].get(pr))
    report(not vdiff, "every common-node property byte-identical except /model%s"
           % ("" if not vdiff else ": differ %s" % vdiff[:8]))
    report(rsv_t == rsv_r, "memory reservation block identical")

    ns = {}
    exec(compile(open(a.i14check).read().split("\nP = ")[0], a.i14check, "exec"), ns)
    ns["B"], ns["DTC"] = "", a.dtc
    t, r = ns["tree"](cmp_dtb[:-4]), ns["tree"](a.ref[:-4])
    d = {k: (r.get(k), t.get(k)) for k in set(t) | set(r) if t.get(k) != r.get(k)}
    print("tree diff (ref -> trial), %d properties:" % len(d))
    for k in sorted(d):
        print("   %s: %s -> %s" % (k, d[k][0], d[k][1]))
    report(d == {k: (None, v) for k, v in SURVEY_TREE.items()},
           "item 3: only property difference is /pd-survey with exactly its six properties")

    tm = strs(tn["/"].get("model"))
    print("trial /model: %s" % tm)
    print("ref   /model: %s" % strs(rn["/"].get("model")))
    report(tm == [MODEL], "item 4: trial /model is the brief's string")
    sv = tn.get("/pd-survey", {})
    report(sorted(sv) == SURVEY_PROPS, "raw /pd-survey property set: %s" % sorted(sv))
    ph = sv.get("samsung,pmu-syscon", b"")
    tgt = tph.get(struct.unpack(">I", ph)[0]) if len(ph) == 4 else None
    report(tgt == PMU_PATH, "item 5: samsung,pmu-syscon resolves to %s" % tgt)
    pn = tn.get(tgt or "", {})
    report(strs(pn.get("compatible")) == ["samsung,exynos9810-pmu", "samsung,exynos7-pmu", "syscon"],
           "item 5: target compatible = %s" % strs(pn.get("compatible")))
    parent = tn.get((tgt or "/").rsplit("/", 1)[0] or "/", {})
    ac = struct.unpack(">I", parent["#address-cells"])[0] if len(parent.get("#address-cells", b"")) == 4 else 2
    sc = struct.unpack(">I", parent["#size-cells"])[0] if len(parent.get("#size-cells", b"")) == 4 else 1
    reg = pn.get("reg", b"")
    cells = struct.unpack(">%dI" % (len(reg) // 4), reg[:len(reg) // 4 * 4])
    base = size = None
    if len(cells) == ac + sc and len(reg) % 4 == 0:
        base = sum(c << (32 * (ac - 1 - i)) for i, c in enumerate(cells[:ac]))
        size = sum(c << (32 * (sc - 1 - i)) for i, c in enumerate(cells[ac:]))
    report(base == 0x14060000 and size == 0x10000, "item 5: target reg -> %s+%s" % (base, size))
    for prop in ("clocks", "resets", "hwlocks", "power-domains"):
        report(bool(pn) and prop not in pn, "item 5: target has no %s" % prop)
    report(strs(pn.get("status")) in (None, ["okay"]), "item 5: target status %s" % strs(pn.get("status")))
    ufs = [x for x in tn if x.endswith("ufs@11120000")]
    report(len(ufs) == 1 and "crownlte,read-only-diagnostic" in tn[ufs[0]],
           "item 6: UFS node %s has crownlte,read-only-diagnostic" % ufs)
    for s in (b"ref_clk", b"ref-clk-freq"):
        report(s not in traw, "item 6: no %r string in the DTB" % s.decode())
    if a.config:
        cfg = open(a.config).read().splitlines()
        for line in BR.REQUIRED_CONFIG:
            report(line in cfg, "item 6 config: %s" % line)
    if a.dts_dir:
        users = sorted(os.path.basename(f) for f in glob.glob(os.path.join(a.dts_dir, "*.dts*"))
                       if "exynos9810-crownlte-mm0a-survey.dtsi" in open(f, errors="replace").read())
        report(users == ["exynos9810-crownlte-romram-v23a-int16-mm0a.dts"],
               "only the mm0a trial DTS includes the survey dtsi: %s" % users)

    if bad:
        print("mm0a-dt-check: FAIL (%d)" % bad)
        return 1
    if not pack:
        print("NOT RUN: pack checks (--record, --recovery)")
        print("mm0a-dt-check: PARTIAL (build-stage checks passed; pack checks not run)")
        return 3
    print("mm0a-dt-check: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
