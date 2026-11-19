#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Host tests of mm0a-dt-check.py's pack stage (fix round 2, Sol R2 S10) and its DT checks
on Sol's mutated DTBs (S11, S14).

  mm0a-dt-check-test.py --dtc <O>/scripts/dtc/dtc --i14check /mnt/ssd/int14-tools/i14check.py
      [--real-record <D>/record.json --real-image <O>/arch/arm64/boot/Image]

The pack cases build a synthetic Image (arm64 header, the markers, an IKCONFIG block), a
synthetic recovery.img (Android boot header, a loader holding the Image and the DTB) and a
record. A positive case needs an approved guard, so it pins a test guard *inside this
process* only; the tool itself has no override. With --real-record, the real build's record
and Image in a synthetic recovery.img must FAIL only for the missing approved guard.
"""
import argparse, contextlib, gzip, hashlib, importlib.util, io, json, lzma, os, struct, sys, tempfile

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
FX = os.path.join(HERE, "mm0a-fixtures")
P = "exynos9810-crownlte-romram-v23a-int16-mm0a"
sha = lambda b: hashlib.sha256(b).hexdigest()


def load():
    spec = importlib.util.spec_from_file_location("mm0a_dt_check", os.path.join(HERE, "mm0a-dt-check.py"))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


def run(argv, pin=None):
    m = load()
    if pin:
        m.BR.PINNED_GUARDS = dict(pin)
    out = io.StringIO()
    sys.argv = ["mm0a-dt-check.py"] + argv
    with contextlib.redirect_stdout(out):
        rc = m.main()
    return rc, out.getvalue()


CONFIG = "\n".join(["CONFIG_IKCONFIG=y"] + list(load().BR.REQUIRED_CONFIG)) + "\n"


def image(markers=True, config=CONFIG, extra=b""):
    hdr = bytearray(64)
    hdr[0x38:0x3c] = b"ARM\x64"
    br = load().BR
    body = (br.SURVEY_MARKER.encode() + b"\0" + br.GUARD_MARKER.encode() + b"\0") if markers else b"x" * 60
    ik = b"IKCFG_ST" + gzip.compress(config.encode()) + b"IKCFG_ED"
    return bytes(hdr) + body + bytes(1000) + ik + bytes(1000) + extra


def recovery(img, dtbs):
    loader = bytes(4096) + img + bytes(512)
    for d in dtbs:
        loader += d + bytes(256)
    loader += b"RAMDISK" * 10
    h = bytearray(2048)
    h[:8] = b"ANDROID!"
    struct.pack_into("<I", h, 8, len(loader))
    struct.pack_into("<I", h, 36, 2048)
    return bytes(h) + loader + bytes(-len(loader) % 2048)


def record(img, trial, ref, config=CONFIG, **over):
    br = load().BR
    rec = {"tool": "mm0a-build-record", "tool_sha256": sha(open(os.path.join(HERE, "mm0a-build-record.py"), "rb").read()),
           "head": "test", "tracked_changes": [], "guard_commit": "testguard",
           "survey_driver_blob": sorted(br.PINNED_SURVEY_BLOBS)[0], "tree": "/t", "build_dir_source": "/t",
           "image_sha256": sha(img), "image_size": len(img), "ikconfig_sha256": sha(config.encode()),
           "config_sha256": sha(config.encode()), "trial_dtb_sha256": sha(trial), "ref_dtb_sha256": sha(ref)}
    rec.update(over)
    return rec


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dtc", required=True)
    ap.add_argument("--i14check", required=True)
    ap.add_argument("--real-record")
    ap.add_argument("--real-image")
    a = ap.parse_args()
    t = tempfile.TemporaryDirectory()
    f = lambda n: os.path.join(t.name, n)
    blobs = {}
    for n in (P, P + "-ref", "dt-empty-node", "broken-phy", "bad-reserve-offset"):
        blobs[n] = lzma.open(os.path.join(FX, n + ".dtb.xz")).read()
        open(f(n + ".dtb"), "wb").write(blobs[n])
    trial, ref = blobs[P], blobs[P + "-ref"]
    common = ["--i14check", a.i14check, "--dtc", a.dtc, "--ref", f(P + "-ref.dtb")]
    PIN = {"testguard": "test"}
    cases = []

    def pack(name, img, dtbs, rec, expect_rc, want, pin=PIN, trial_file=P + ".dtb"):
        def go():
            open(f(name + ".img"), "wb").write(recovery(img, dtbs))
            json.dump(rec, open(f(name + ".json"), "w"))
            return run(common + ["--trial", f(trial_file), "--record", f(name + ".json"),
                                 "--recovery", f(name + ".img")], pin)
        cases.append((name, expect_rc, want, go))

    img = image()
    pack("pack: everything consistent, test guard pinned in-process", img, [trial], record(img, trial, ref), 0,
         ["mm0a-dt-check: PASS"])
    pack("pack: same, real pin list (no approved guard yet)", img, [trial], record(img, trial, ref), 1,
         ["FAIL  guard commit testguard is a pinned approved guard"], pin=None)
    noguard = image(markers=False, extra=load().BR.SURVEY_MARKER.encode())
    pack("pack: Sol binding-guardless (pre-guard commit e98ad47f0, survey string as guard marker)", noguard, [trial],
         record(noguard, trial, ref, guard_commit="e98ad47f0"), 1,
         ["FAIL  guard commit e98ad47f0 is a pinned approved guard", "FAIL  extracted Image holds the guard marker"],
         pin=None)
    pack("pack: Sol binding-negative (no guard marker in the Image even with a pinned guard)", noguard, [trial],
         record(noguard, trial, ref), 1, ["FAIL  extracted Image holds the guard marker"])
    other = img[:-1] + b"\x01"
    pack("pack: Image in recovery.img differs from the record", other, [trial], record(img, trial, ref), 1,
         ["FAIL  Image extracted at loader+"])
    pack("pack: DTB in recovery.img differs (extra empty node)", img, [blobs["dt-empty-node"]],
         record(img, trial, ref), 1, ["FAIL  DTB extracted at loader+", "FAIL  raw node set"])
    pack("pack: two DTBs in the loader", img, [trial, trial], record(img, trial, ref), 1,
         ["FAIL  exactly one valid FDT in the loader outside the Image"])
    two = image(extra=bytes(0x38) + b"ARM\x64")
    pack("pack: two arm64 Image headers", two, [trial], record(two, trial, ref), 1,
         ["FAIL  exactly one arm64 Image header"])
    weak = CONFIG.replace("CONFIG_EXYNOS9810_PD_SURVEY=y", "# CONFIG_EXYNOS9810_PD_SURVEY is not set")
    wimg = image(config=weak)
    pack("pack: Image config lacks the survey option", wimg, [trial], record(wimg, trial, ref, config=weak), 1,
         ["FAIL  extracted Image config: CONFIG_EXYNOS9810_PD_SURVEY=y"])
    pack("pack: record config differs from the Image's", img, [trial],
         record(img, trial, ref, config_sha256="0" * 64), 1, ["FAIL  Image's embedded config == build .config"])
    pack("pack: record from another tool version", img, [trial], record(img, trial, ref, tool_sha256="0" * 64), 1,
         ["FAIL  record made by this tree's mm0a-build-record.py"])
    pack("pack: tree had tracked changes", img, [trial], record(img, trial, ref, tracked_changes=[" M x.c"]), 1,
         ["FAIL  tree had no tracked changes"])
    pack("pack: unpinned survey driver blob", img, [trial], record(img, trial, ref, survey_driver_blob="0" * 40), 1,
         ["FAIL  survey driver blob"])
    bphy = blobs["broken-phy"]
    pack("pack: consistent record, but the packed DTB has the broken PHY phandle (Sol S11)", img, [bphy],
         record(img, bphy, ref), 1, ["FAIL  every common-node property byte-identical except /model"],
         trial_file="broken-phy.dtb")

    def dt(name, trial_file, want):
        cases.append((name, 1, want, lambda: run(common + ["--trial", f(trial_file)])))
    dt("DT: Sol broken-phy.dtb (only the PHY phandle changed)", "broken-phy.dtb",
       ["differ ['/soc@0/phy@11100000:phandle']"])
    dt("DT: Sol bad-reserve-offset.dtb (no hang)", "bad-reserve-offset.dtb", ["FAIL  malformed DTB"])
    dt("DT: Sol R1 dt-empty-node.dtb", "dt-empty-node.dtb", ["FAIL  raw node set"])
    cases.append(("DT: genuine trial DTB, build stage only", 3, ["mm0a-dt-check: PARTIAL"],
                  lambda: run(common + ["--trial", f(P + ".dtb")])))

    if a.real_record and a.real_image:
        def real():
            rec = json.load(open(a.real_record))
            rimg = open(a.real_image, "rb").read()
            d = os.path.dirname(a.real_record)
            rt, rr = open(os.path.join(d, rec["trial_dtb"]), "rb").read(), open(os.path.join(d, rec["ref_dtb"]), "rb").read()
            open(f("real.img"), "wb").write(recovery(rimg, [rt]))
            rc, out = run(["--i14check", a.i14check, "--dtc", a.dtc, "--ref", os.path.join(d, rec["ref_dtb"]),
                           "--trial", os.path.join(d, rec["trial_dtb"]), "--record", a.real_record,
                           "--recovery", f("real.img")])
            fails = [l for l in out.splitlines() if l.startswith("FAIL")]
            allowed = ["FAIL  guard commit None is a pinned approved guard", "FAIL  extracted Image holds the guard marker"]
            if rec["tracked_changes"]:      # a record made from a dirty tree (during development)
                allowed.append("FAIL  tree had no tracked changes")
                out += "\nnote: the record was made with tracked changes; that FAIL is expected here\n"
            extra = [l for l in fails if not l.startswith(tuple(allowed))]
            return (rc if not extra and len(fails) == len(allowed) else 99), out
        cases.append(("pack: the real build's record and Image (fails only for the missing guard)", 1,
                      ["guard commit None"], real))

    bad = 0
    for name, exp, want, go in cases:
        rc, out = go()
        miss = [w for w in want if w not in out]
        ok = rc == exp and not miss
        print("%s  %-92s rc=%d" % ("ok  " if ok else "BAD ", name, rc))
        if not ok:
            print("      want rc %d, missing %s\n      %s" % (exp, miss, out.replace("\n", "\n      ")))
        bad += not ok
    print("mm0a-dt-check-test: %d cases, %d bad: %s" % (len(cases), bad, "PASS" if not bad else "FAIL"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
