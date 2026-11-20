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

# approved UFS query-guard commits -> the marker string their Image must contain, in priority order
# (the record names the first one that is an ancestor of HEAD). crownlte-ufs-query-guard was approved
# with HEAD 6f98cf1a5 (Image 2a87dff9...); its kernel code is identical to 19b844229 (later commits are
# model/docs only). The marker is a guard format string compiled into that Image: the boot-time
# `ufs diag guard self-test: PASS` line prints only after the UFS probes, never in a held MM0a run.
GUARD_MARKER = "ufs diag guard: refused query: function"
PINNED_GUARDS = {
    "6f98cf1a5c045007e357b375a314b2c6c17d61c2": GUARD_MARKER,    # approved crownlte-ufs-query-guard HEAD
    "19b844229dc36d5eb1222adfbc0de8ba448f45c4": GUARD_MARKER,    # its kernel code commit
}
# reviewed exynos9810-pd-survey.c blobs (git rev-parse <commit>:drivers/soc/samsung/exynos9810-pd-survey.c)
PINNED_SURVEY_BLOBS = {
    "45646d26ecbe7226a4245ab03bd50b689131be75": "fix round 1 (40985447b, disable_delayed_work_sync)",
}
SURVEY_MARKER = "mmpd-survey: pmu-target ok node="
# reviewed ROM-RAM shim builds for the MM0a pack (R4 S15): sha256 of the flat loadable image (the boot
# kernel part) -> {"elf": sha256 of shim-out/uniLoader.o, "config": sha256 of shim-out/.config}.
# Empty until the MM0a pack's shim is built and reviewed; no pack passes before. It cannot be
# filled earlier: every loader build embeds its build date (shim Makefile: VER_TAG = git short hash
# + BUILD_DATE, and pack-rom-ram.py does not set BUILD_DATE), so only the pack's own loader can be
# pinned.
PINNED_SHIMS = {}
# the approved shim source (brief section 7 and pack-rom-ram.py): the shim commit -> the sha256 of
# the shim config the packer copies to shim-out/.config. Checked against the pack's shim-src git
# HEAD and shim-out/.config.
PINNED_SHIM_SOURCES = {
    "bbea9590ba9bf57c673cee723e4e6817c08cdea7":
        {"config_sha256": "f2b33db7002e1ec28417ec5b9e12a839c61fac0b2e5d0391f7fe12b1cc9cd4e9"},
}
# approved initramfs images (R4 S16): sha256 -> (size, name)
PINNED_RAMDISKS = {
    "2ff23fe1a0b7983ebd17c5b71cbd54d76b655937f75928f7c0cf86aa26a80a37": (404127, "rom-ram build-60"),
}
# the packer's parent recovery image (pack-rom-ram.py PARENT; R4 S20): sha256 -> name
PINNED_PARENTS = {
    "a8198be0edb624a1a609538d4dab6e67ca47ca702dedf3e455e16ba5b009d8da": "acpm-q-parent-delayed-ufs-recovery.img",
}
RAMDISK_DEFAULT = "/mnt/ssd/host-builds/kernel-upgrade/rom-ram/build-60/diagnostic-initramfs.cpio.gz"
RECORD_TYPES = {
    "tool": str, "tool_sha256": str, "created_utc": str, "tree": str, "head": str, "tracked_changes": list,
    "guard_commit": (str, type(None)), "survey_driver_blob": str, "build_dir": str, "build_dir_source": str,
    "image_sha256": str, "image_size": int, "ikconfig_sha256": (str, type(None)), "config_sha256": str,
    "trial_dtb": str, "trial_dtb_sha256": str, "ref_dtb": str, "ref_dtb_sha256": str,
    "ramdisk_sha256": str, "ramdisk_size": int,
}


def record_type_errors(rec):
    """R4 S19: the field types a record must have (bool is not an int; list entries are str)."""
    err = []
    for k, t in RECORD_TYPES.items():
        if k not in rec:
            continue
        v = rec[k]
        if isinstance(v, bool) or not isinstance(v, t) or (isinstance(v, list) and not all(isinstance(x, str) for x in v)):
            err.append("%s is %s" % (k, type(v).__name__))
    return err


# R4 S16: the handoff model. ramdisk_handler_patch_dtb() of the shim (drivers/ramdisk-handler.c,
# main/boot-fdt.c), compiled on the host against the shim's own lib/libfdt.
HANDOFF_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "libfdt.h"
/* the shim's libfdt calls its arch string routines (arch/aarch64/memcpy.S); same contract */
void *__optimized_memmove(void *d, const void *s, size_t n) { return memmove(d, s, n); }
void *__optimized_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
static char in[4 << 20];
int main(int argc, char **argv)
{
	if (argc != 6) return 64;
	unsigned long size = strtoul(argv[3], 0, 0);
	uint64_t entry = strtoull(argv[4], 0, 0), rsize = strtoull(argv[5], 0, 0);
	FILE *f = fopen(argv[1], "rb");
	if (!f || size == 0 || size > (64ul << 20)) return 65;
	size_t n = fread(in, 1, sizeof(in), f);
	fclose(f);
	if (n == 0 || n == sizeof(in)) return 66;
	char *buf = calloc(1, size);            /* fdt_buf is static: zeroed */
	if (!buf) return 67;
	int ret = fdt_open_into(in, buf, (int)size);
	if (ret < 0) { printf("fdt_open_into %d %s", ret, fdt_strerror(ret)); return 2; }
	int off = fdt_path_offset(buf, "/chosen");
	if (off < 0) { printf("/chosen %d %s", off, fdt_strerror(off)); return 3; }
	ret = fdt_setprop_u64(buf, off, "linux,initrd-start", entry);
	if (ret < 0) { printf("linux,initrd-start %d %s", ret, fdt_strerror(ret)); return 4; }
	ret = fdt_setprop_u64(buf, off, "linux,initrd-end", entry + rsize);
	if (ret < 0) { printf("linux,initrd-end %d %s", ret, fdt_strerror(ret)); return 5; }
	f = fopen(argv[2], "wb");
	if (!f || fwrite(buf, 1, size, f) != size) return 68;
	fclose(f);
	printf("ok, totalsize %u", fdt_totalsize(buf));
	return 0;
}
"""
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
    ap.add_argument("--ramdisk", default=RAMDISK_DEFAULT, help="the initramfs the pack will embed (R4 S16)")
    a = ap.parse_args()
    tree, bd = os.path.realpath(a.tree), os.path.realpath(a.build_dir)
    head = git(tree, "rev-parse", "HEAD").stdout.strip()
    st = git(tree, "status", "--porcelain", "--untracked-files=no")
    guard = next((c for c in PINNED_GUARDS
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
        "ramdisk_sha256": sha(open(a.ramdisk, "rb").read()), "ramdisk_size": os.path.getsize(a.ramdisk),
    }
    path = os.path.join(a.out_dir, "record.json")
    with open(path, "w") as f:
        json.dump(rec, f, indent=1, sort_keys=True)
    for k in ("head", "tracked_changes", "guard_commit", "survey_driver_blob", "image_sha256",
              "ikconfig_sha256", "config_sha256", "trial_dtb_sha256", "ref_dtb_sha256", "ramdisk_sha256",
              "ramdisk_size"):
        print("%-20s %s" % (k, rec[k]))
    print("record %s  %s" % (sha(open(path, "rb").read()), path))
    return 0


if __name__ == "__main__":
    sys.exit(main())
