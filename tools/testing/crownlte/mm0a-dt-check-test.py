#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Host tests of mm0a-dt-check.py's pack stage (fix round 2, Sol R2 S10) and its DT checks
on Sol's mutated DTBs (S11, S14).

  mm0a-dt-check-test.py --dtc <O>/scripts/dtc/dtc --i14check /mnt/ssd/int14-tools/i14check.py
      [--real-record <D>/record.json --real-image <O>/arch/arm64/boot/Image] [--real-pack <pack dir>]

The pack cases build a synthetic Image (arm64 header, the markers, an IKCONFIG block), a
synthetic shim ELF laid out as the ROM-RAM shim's linker script (uniLoader.o: .text,
.kernel, .dtb, .ramdisk, the kernel/dtb/ramdisk/kernel_size/ramdisk_size symbols), a
recovery.img as pack-rom-ram.py writes it (kernel part = the shim's flat image, id = SHA1 of
the parts, SEANDROIDENFORCE) and a record. Fix round 3 P2 cases: decoy Images, a header past
EOF, regions past the image or overlapping, symbol/section disagreement, a loader that is
not the shim's flat image, a bad id, no trailer, an oversized dtb region. With --real-pack
(default: the int16-sleepu-r12 pack), the shim view of a real recovery.img and its
shim-out/uniLoader.o must give exactly the Image and DTB of its manifest. A positive case needs an approved guard, so it pins a test guard *inside this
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


BASE = 0x87000000
al4k = lambda v: (v + 4095) // 4096 * 4096


def shim(img, dtb, ramdisk=b"RAMDISK!" * 8, rodata=b"", sym=None, sec=None):
    """A synthetic uniLoader.o and its flat image, laid out as shim-src/arch/aarch64/linker.lds.S:
    .text, then .kernel/.dtb/.ramdisk each 4 KiB aligned, then rodata. sym/sec override symbol
    values / section (addr, size) to build broken shims."""
    text = b"\x1f\x20\x03\xd5" * 64                     # nops
    k0 = al4k(len(text))
    d0 = al4k(k0 + len(img))
    r0 = al4k(d0 + len(dtb))
    flat = bytearray(r0 + len(ramdisk))
    flat[:len(text)] = text
    flat[k0:k0 + len(img)] = img
    flat[d0:d0 + len(dtb)] = dtb
    flat[r0:r0 + len(ramdisk)] = ramdisk
    flat = bytes(flat) + rodata
    secs = {".text": (BASE, len(text)), ".kernel": (BASE + k0, len(img)), ".dtb": (BASE + d0, len(dtb)),
            ".ramdisk": (BASE + r0, len(ramdisk))}
    secs.update(sec or {})
    syms = {"kernel": BASE + k0, "dtb": BASE + d0, "ramdisk": BASE + r0, "kernel_size": len(img),
            "ramdisk_size": len(ramdisk)}
    syms.update(sym or {})
    names = [".text", ".kernel", ".dtb", ".ramdisk", ".symtab", ".strtab", ".shstrtab"]
    shstr = b"\0" + b"".join(n.encode() + b"\0" for n in names)
    noff = lambda n: shstr.index(n.encode() + b"\0")
    order = ["kernel", "dtb", "ramdisk", "kernel_size", "ramdisk_size"]
    strtab = b"\0" + b"".join(n.encode() + b"\0" for n in order)
    symtab = bytes(24)
    for n in order:
        ndx = {"kernel": 2, "dtb": 3, "ramdisk": 4}.get(n, 0xfff1)
        symtab += struct.pack("<IBBHQQ", strtab.index(n.encode() + b"\0"), 0x10, 0, ndx, syms[n], 0)
    data_off = 0x1000
    o_sym = data_off + len(flat)
    o_str = o_sym + len(symtab)
    o_shs = o_str + len(strtab)
    shoff = (o_shs + len(shstr) + 7) // 8 * 8
    sh = [bytes(64)]
    for n in names[:4]:
        a, s = secs[n]
        sh.append(struct.pack("<IIQQQQIIQQ", noff(n), 1, 6, a, data_off + a - BASE, s, 0, 0, 16, 0))
    sh.append(struct.pack("<IIQQQQIIQQ", noff(".symtab"), 2, 0, 0, o_sym, len(symtab), 6, 1, 8, 24))
    sh.append(struct.pack("<IIQQQQIIQQ", noff(".strtab"), 3, 0, 0, o_str, len(strtab), 0, 0, 1, 0))
    sh.append(struct.pack("<IIQQQQIIQQ", noff(".shstrtab"), 3, 0, 0, o_shs, len(shstr), 0, 0, 1, 0))
    ehdr = b"\x7fELF\x02\x01\x01" + bytes(9) + struct.pack(
        "<HHIQQQIHHHHHH", 2, 183, 1, BASE, 64, shoff, 0, 64, 56, 1, 64, len(sh), 7)
    phdr = struct.pack("<IIQQQQQQ", 1, 7, data_off, BASE, BASE, len(flat), len(flat) + 0x1000, 0x10000)
    elf = ehdr + phdr
    elf += bytes(data_off - len(elf)) + flat + symtab + strtab + shstr
    elf += bytes(shoff - len(elf)) + b"".join(sh)
    return elf, flat


def recovery(loader, dt_part=b"", ks=None, bad_id=False, no_trailer=False, tail=b""):
    """A boot image as pack-rom-ram.py writes it: header page, kernel part = the shim's flat
    image, a 20-byte ramdisk part, no second, the sboot dt part, id = SHA1 of the parts,
    SEANDROIDENFORCE, zero padding."""
    page = 2048
    al = lambda v: (v + page - 1) // page * page
    rd = b"r" * 20
    h = bytearray(page)
    h[:8] = b"ANDROID!"
    struct.pack_into("<9I", h, 8, len(loader) if ks is None else ks, 0x10008000, len(rd), 0x11000000, 0, 0,
                     0x10000100, page, len(dt_part))
    d = hashlib.sha1()
    for p in (loader, rd, b"", dt_part):
        if p is not dt_part or dt_part:
            d.update(p)
            d.update(struct.pack("<I", len(p)))
    h[576:608] = (bytes(20) if bad_id else d.digest()) + bytes(12)
    body = b"".join(p + bytes(al(len(p)) - len(p)) for p in (loader, rd, dt_part))
    body += b"" if no_trailer else b"SEANDROIDENFORCE"
    return bytes(h) + body + tail + bytes(4096)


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
    ap.add_argument("--real-pack", default="/mnt/ssd/host-builds/kernel-upgrade/rom-ram/pack-romram-int16-sleepu-r12")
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

    def pack(name, img, dtb, rec, expect_rc, want, pin=PIN, trial_file=P + ".dtb", sk=None, rk=None):
        """sk: shim() overrides; rk: recovery() overrides; the boot dt part holds the reference
        DTB (sboot's DT image is not what the shim loads; its FDT must not count as a copy)."""
        def go():
            elf, flat = shim(img, dtb, **(sk or {}))
            open(f(name + ".elf"), "wb").write(elf)
            kw = dict(dt_part=ref)
            kw.update(rk or {})
            if callable(kw.get("loader")):
                flat = kw.pop("loader")(flat)
            open(f(name + ".img"), "wb").write(recovery(flat, **kw))
            json.dump(rec, open(f(name + ".json"), "w"))
            return run(common + ["--trial", f(trial_file), "--record", f(name + ".json"),
                                 "--recovery", f(name + ".img"), "--shim-elf", f(name + ".elf")], pin)
        cases.append((name, expect_rc, want, go))

    img = image()
    pack("pack: everything consistent, test guard pinned in-process", img, trial, record(img, trial, ref), 0,
         ["mm0a-dt-check: PASS", "PASS  boot kernel part", "PASS  the only valid FDT in the loader"])
    pack("pack: same, real pin list (no approved guard yet)", img, trial, record(img, trial, ref), 1,
         ["FAIL  guard commit testguard is a pinned approved guard"], pin=None)
    noguard = image(markers=False, extra=load().BR.SURVEY_MARKER.encode())
    pack("pack: Sol binding-guardless (pre-guard commit e98ad47f0, survey string as guard marker)", noguard, trial,
         record(noguard, trial, ref, guard_commit="e98ad47f0"), 1,
         ["FAIL  guard commit e98ad47f0 is a pinned approved guard", "FAIL  extracted Image holds the guard marker"],
         pin=None)
    pack("pack: Sol binding-negative (no guard marker in the Image even with a pinned guard)", noguard, trial,
         record(noguard, trial, ref), 1, ["FAIL  extracted Image holds the guard marker"])
    other = img[:-1] + b"\x01"
    pack("pack: the shim's Image differs from the record", other, trial, record(img, trial, ref), 1,
         ["FAIL  the shim's Image"])
    pack("pack: the shim's DTB differs (extra empty node)", img, blobs["dt-empty-node"],
         record(img, trial, ref), 1, ["FAIL  the shim's DTB == record", "FAIL  raw node set"])
    pack("pack: a second DTB in the loader (rodata)", img, trial, record(img, trial, ref), 1,
         ["FAIL  the only valid FDT in the loader outside the Image is the shim's"], sk={"rodata": trial})
    two = image(extra=bytes(0x38) + b"ARM\x64")
    pack("pack: a second arm64 Image header inside the Image", two, trial, record(two, trial, ref), 1,
         ["FAIL  the only arm64 Image header in recovery.img is the shim's"])
    # fix round 3 P2: the shim's own view, not a signature search
    pack("R3 P2: decoy Image at another offset (loader rodata)", img, trial, record(img, trial, ref), 1,
         ["FAIL  the only arm64 Image header in recovery.img is the shim's"], sk={"rodata": bytes(64) + img})
    pack("R3 P2: decoy Image after the boot parts (outside the loader)", img, trial, record(img, trial, ref), 1,
         ["FAIL  the only arm64 Image header in recovery.img is the shim's",
          "FAIL  SEANDROIDENFORCE right after the parts, zeros to the end"], rk={"tail": img})
    pack("R3 P2: record-matching decoy elsewhere, the shim loads another Image", other, trial,
         record(img, trial, ref), 1, ["FAIL  the only arm64 Image header in recovery.img is the shim's"],
         sk={"rodata": bytes(64) + img})
    pack("R3 P2: boot header kernel size points past EOF", img, trial, record(img, trial, ref), 1,
         ["FAIL  boot parts"], rk={"ks": 1 << 30})
    pack("R3 P2: shim kernel_size runs past the flat image", img, trial, record(img, trial, ref), 1,
         ["FAIL  every shim region inside the flat image"],
         sk={"sym": {"kernel_size": 1 << 28}, "sec": {".kernel": (BASE + 4096, 1 << 28)}})
    pack("R3 P2: overlapping regions (.dtb inside .kernel)", img, trial, record(img, trial, ref), 1,
         ["FAIL  shim regions do not overlap"],
         sk={"sym": {"dtb": BASE + 4096 + 64}, "sec": {".dtb": (BASE + 4096 + 64, len(trial))}})
    pack("R3 P2: symbol disagrees with its section", img, trial, record(img, trial, ref), 1,
         ["FAIL  symbols == their sections"], sk={"sym": {"kernel_size": len(img) - 8}})
    pack("R3 P2: loader in recovery.img is not the shim ELF's flat image", img, trial, record(img, trial, ref), 1,
         ["FAIL  boot kernel part"], rk={"loader": lambda fl: fl[:-1] + bytes([fl[-1] ^ 1])})
    pack("R3 P2: boot header id is not the SHA1 of the parts", img, trial, record(img, trial, ref), 1,
         ["FAIL  boot header id"], rk={"bad_id": True})
    pack("R3 P2: no SEANDROIDENFORCE after the parts", img, trial, record(img, trial, ref), 1,
         ["FAIL  SEANDROIDENFORCE"], rk={"no_trailer": True})
    pack("R3 P2: the shim's dtb region is larger than its FDT", img, trial + bytes(64), record(img, trial, ref), 1,
         ["FAIL  the shim's dtb region is one FDT of exactly its size"])
    weak = CONFIG.replace("CONFIG_EXYNOS9810_PD_SURVEY=y", "# CONFIG_EXYNOS9810_PD_SURVEY is not set")
    wimg = image(config=weak)
    pack("pack: Image config lacks the survey option", wimg, trial, record(wimg, trial, ref, config=weak), 1,
         ["FAIL  extracted Image config: CONFIG_EXYNOS9810_PD_SURVEY=y"])
    pack("pack: record config differs from the Image's", img, trial,
         record(img, trial, ref, config_sha256="0" * 64), 1, ["FAIL  Image's embedded config == build .config"])
    pack("pack: record from another tool version", img, trial, record(img, trial, ref, tool_sha256="0" * 64), 1,
         ["FAIL  record made by this tree's mm0a-build-record.py"])
    pack("pack: tree had tracked changes", img, trial, record(img, trial, ref, tracked_changes=[" M x.c"]), 1,
         ["FAIL  tree had no tracked changes"])
    pack("pack: unpinned survey driver blob", img, trial, record(img, trial, ref, survey_driver_blob="0" * 40), 1,
         ["FAIL  survey driver blob"])
    bphy = blobs["broken-phy"]
    pack("pack: consistent record, but the packed DTB has the broken PHY phandle (Sol S11)", img, bphy,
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
            elf, flat = shim(rimg, rt)
            open(f("real.elf"), "wb").write(elf)
            open(f("real.img"), "wb").write(recovery(flat, dt_part=rr))
            rc, out = run(["--i14check", a.i14check, "--dtc", a.dtc, "--ref", os.path.join(d, rec["ref_dtb"]),
                           "--trial", os.path.join(d, rec["trial_dtb"]), "--record", a.real_record,
                           "--recovery", f("real.img"), "--shim-elf", f("real.elf")])
            fails = [l for l in out.splitlines() if l.startswith("FAIL")]
            allowed = ["FAIL  guard commit None is a pinned approved guard", "FAIL  extracted Image holds the guard marker"]
            if rec["tracked_changes"]:      # a record made from a dirty tree (during development)
                allowed.append("FAIL  tree had no tracked changes")
                out += "\nnote: the record was made with tracked changes; that FAIL is expected here\n"
            extra = [l for l in fails if not l.startswith(tuple(allowed))]
            return (rc if not extra and len(fails) == len(allowed) else 99), out
        cases.append(("pack: the real build's record and Image (fails only for the missing guard)", 1,
                      ["guard commit None"], real))

    if a.real_pack and os.path.exists(os.path.join(a.real_pack, "shim-out", "uniLoader.o")):
        def real_shim():
            """The shim view on a real ROM-RAM pack (recovery.img + its shim-out/uniLoader.o)
            gives exactly the Image and DTB its manifest records, and every check passes."""
            m = load()
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                img, dtb = m.shim_view(open(os.path.join(a.real_pack, "recovery.img"), "rb").read(),
                                       open(os.path.join(a.real_pack, "shim-out", "uniLoader.o"), "rb").read())
            man = json.load(open(os.path.join(a.real_pack, "manifest.json")))
            ok = (m.bad == 0 and img is not None and sha(img) == man["Image_sha256"]
                  and sha(dtb) == man["dtb_sha256"])
            return (0 if ok else 1), out.getvalue() + "\nImage %s DTB %s; manifest %s %s\n" % (
                img and sha(img), dtb and sha(dtb), man["Image_sha256"], man["dtb_sha256"])
        cases.append(("R3 P2: shim view of the real pack %s == its manifest" % os.path.basename(a.real_pack), 0,
                      ["PASS  boot kernel part", "PASS  boot header id"], real_shim))
    else:
        print("skip  real pack shim view: %s not present" % a.real_pack)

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
