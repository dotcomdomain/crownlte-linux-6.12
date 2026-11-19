#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""MM0a build record (fix round 2, Sol R2 S10): what was built, from what, in one file.

  mm0a-build-record.py --tree <kernel tree> --build-dir <O> --out-dir <D> \\
      [--build-dtb /mnt/ssd/int14-tools/romram-src/build-dtb.sh]

Run on the build host right after the build. It records facts; it decides nothing:
the tree HEAD and whether it has tracked changes, the approved guard commit that is an
ancestor of HEAD (from PINNED_GUARDS, or null), the survey driver's git blob, that
<O>/source is the tree, the Image sha256/size, the config embedded in the Image (IKCONFIG,
extracted here in Python) and <O>/.config, and the two DTBs, rebuilt here from the tree's
DTS with the build dir's dtc and written to <D> next to record.json. Prints the record's
sha256 for the pack PROVENANCE.

mm0a-dt-check.py --record ... --recovery ... applies the policy: pinned guard and survey
identities, a clean tree, the config, and the kernel and DTB extracted from recovery.img.

PINNED_GUARDS and PINNED_SURVEY_BLOBS change only by a reviewed commit to this file;
there is no command-line override.
"""
import argparse, hashlib, json, os, subprocess, sys, tempfile, time, zlib

# approved UFS query-guard commit -> the marker string its Image must contain.
# Empty until crownlte-ufs-query-guard is approved: no pack can pass the binding before.
PINNED_GUARDS = {}
GUARD_MARKER = "ufs diag guard self-test:"
# reviewed exynos9810-pd-survey.c blobs (git rev-parse <commit>:drivers/soc/samsung/exynos9810-pd-survey.c)
PINNED_SURVEY_BLOBS = {
    "45646d26ecbe7226a4245ab03bd50b689131be75": "fix round 1 (40985447b, disable_delayed_work_sync)",
}
SURVEY_MARKER = "mmpd-survey: pmu-target ok node="
SURVEY_FILE = "drivers/soc/samsung/exynos9810-pd-survey.c"
DTS = "arch/arm64/boot/dts/exynos/exynos9810-crownlte-romram-v23a-int16-mm0a%s.dts"
REQUIRED_CONFIG = ("CONFIG_SCSI_UFS_CROWNLTE_DIAGNOSTIC_RO=y", "# CONFIG_SCSI_UFS_BSG is not set",
                   "# CONFIG_CHR_DEV_SG is not set", "CONFIG_EXYNOS9810_PD_SURVEY=y")
IKCFG_MAX = 4 << 20


def sha(b):
    return hashlib.sha256(b).hexdigest()


def ikconfig(image):
    """The kernel config embedded by CONFIG_IKCONFIG (IKCFG_ST + gzip + IKCFG_ED), or None."""
    if image.count(b"IKCFG_ST") != 1:
        return None
    i = image.index(b"IKCFG_ST") + 8
    d = zlib.decompressobj(31)
    try:
        out = d.decompress(image[i:i + IKCFG_MAX], IKCFG_MAX)
    except zlib.error:
        return None
    return out if d.eof else None


def git(tree, *a):
    return subprocess.run(["git", "-C", tree] + list(a), capture_output=True, text=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tree", required=True)
    ap.add_argument("--build-dir", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--build-dtb", default="/mnt/ssd/int14-tools/romram-src/build-dtb.sh")
    a = ap.parse_args()
    tree, bd = os.path.realpath(a.tree), os.path.realpath(a.build_dir)
    head = git(tree, "rev-parse", "HEAD").stdout.strip()
    st = git(tree, "status", "--porcelain", "--untracked-files=no")
    guard = next((c for c in sorted(PINNED_GUARDS)
                  if git(tree, "merge-base", "--is-ancestor", c, "HEAD").returncode == 0), None)
    blob = git(tree, "rev-parse", "HEAD:" + SURVEY_FILE).stdout.strip()
    img = open(os.path.join(bd, "arch/arm64/boot/Image"), "rb").read()
    cfg = open(os.path.join(bd, ".config"), "rb").read()
    ik = ikconfig(img)
    os.makedirs(a.out_dir, exist_ok=True)
    dtbs = {}
    for tag, suf in (("trial", ""), ("ref", "-ref")):
        out = os.path.join(a.out_dir, os.path.basename(DTS % suf)[:-4] + ".dtb")
        r = subprocess.run(["bash", a.build_dtb, os.path.join(tree, DTS % suf), out],
                           env=dict(os.environ, KSRC=tree, KO=bd), capture_output=True, text=True)
        if r.returncode:
            sys.exit("DTB build failed for %s:\n%s" % (tag, r.stderr[-2000:]))
        dtbs[tag] = (os.path.basename(out), sha(open(out, "rb").read()))
    rec = {
        "tool": "mm0a-build-record",
        "tool_sha256": sha(open(os.path.abspath(__file__), "rb").read()),
        "created_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "tree": tree, "head": head, "tracked_changes": st.stdout.splitlines() if st.returncode == 0 else ["git error"],
        "guard_commit": guard,
        "survey_driver_blob": blob,
        "build_dir": bd, "build_dir_source": os.path.realpath(os.path.join(bd, "source")),
        "image_sha256": sha(img), "image_size": len(img),
        "ikconfig_sha256": sha(ik) if ik is not None else None,
        "config_sha256": sha(cfg),
        "trial_dtb": dtbs["trial"][0], "trial_dtb_sha256": dtbs["trial"][1],
        "ref_dtb": dtbs["ref"][0], "ref_dtb_sha256": dtbs["ref"][1],
    }
    path = os.path.join(a.out_dir, "record.json")
    with open(path, "w") as f:
        json.dump(rec, f, indent=1, sort_keys=True)
    for k in ("head", "tracked_changes", "guard_commit", "survey_driver_blob", "image_sha256",
              "ikconfig_sha256", "config_sha256", "trial_dtb_sha256", "ref_dtb_sha256"):
        print("%-20s %s" % (k, rec[k]))
    print("record %s  %s" % (sha(open(path, "rb").read()), path))
    return 0


if __name__ == "__main__":
    sys.exit(main())
