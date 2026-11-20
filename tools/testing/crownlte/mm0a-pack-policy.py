# SPDX-License-Identifier: GPL-2.0
"""MM0a pack-time pins (final fix round, Sol S21).

The pins decided at pack time live here, not in mm0a-build-record.py: the build record carries the
sha256 of the recorder (its tool_sha256), so a pin added there after the record was made would
invalidate that record. This file's sha256 is NOT part of the build record; mm0a-dt-check.py
reports it with every pack check, and it changes only by a reviewed commit (no command-line
override). Build-time pins (the approved guard, the reviewed survey driver, the initramfs, the
required config) stay in mm0a-build-record.py and are bound into the record.
"""

# reviewed ROM-RAM shim builds for the MM0a pack (R4 S15): sha256 of the flat loadable image (the boot
# kernel part) -> {"elf": sha256 of shim-out/uniLoader.o, "config": sha256 of shim-out/.config}.
# Empty until the MM0a pack's shim is built and reviewed; no pack passes before. It cannot be filled
# earlier: every loader build embeds its build date (shim Makefile: VER_TAG = git short hash +
# BUILD_DATE, and pack-rom-ram.py does not set BUILD_DATE), so only the pack's own loader can be pinned.
PINNED_SHIMS = {}

# the approved shim source (brief section 7 and pack-rom-ram.py): the shim commit -> the sha256 of the
# shim config the packer copies to shim-out/.config. Checked against the pack's shim-src git HEAD and
# shim-out/.config.
PINNED_SHIM_SOURCES = {
    "bbea9590ba9bf57c673cee723e4e6817c08cdea7":
        {"config_sha256": "f2b33db7002e1ec28417ec5b9e12a839c61fac0b2e5d0391f7fe12b1cc9cd4e9"},
}

# the packer's parent recovery image (pack-rom-ram.py PARENT; R4 S20): sha256 -> name
PINNED_PARENTS = {
    "a8198be0edb624a1a609538d4dab6e67ca47ca702dedf3e455e16ba5b009d8da": "acpm-q-parent-delayed-ufs-recovery.img",
}
