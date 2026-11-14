#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Hard guard G1 of the crownlte sensor hub port (Documentation/crownlte/
# sensors-s1.md, section "Hard guards"): 6.12 never updates the BCM47752
# hub firmware. Fails the build if the sensor hub tree contains any symbol
# of a firmware update, download or flash path, or a register write helper.
#
# Usage: crownlte-shub-guard.sh <s1|s2> <drivers/sensorhub dir>
#   s1: additionally no character device at all (no ttyBCM, no bbd_*) and
#       no RAM patch file in the tree.
#   s2 (Documentation/crownlte/sensors-s2.md): additionally no kernel file
#       I/O (G7), none of the 4.9 optional patch/debug/injection char
#       devices (G3), and exactly one RAM patch file,
#       brcm/bbdpl/q_os/bbd_patch_file_crown.h (G2 pins its bytes at boot).
set -eu

mode=$1
dir=$2
fail=0

forbidden='update_mcu_bin|forced_to_download|ssp_dl|bootloader|request_firmware|request_firmware_direct|firmware_request_nowarn|mcu_update|bbd_urgent_patch|bcm_filsafe_reset_CPU|bcm_reg32Iwrite|RegWrite'

hits=$(grep -rnwE "$forbidden" "$dir" --include='*.[ch]' --include=Makefile \
	--include=Kconfig || true)
if [ -n "$hits" ]; then
	echo "crownlte-shub-guard: forbidden hub firmware update symbol(s):" >&2
	echo "$hits" >&2
	fail=1
fi

if [ "$mode" = s1 ]; then
	hits=$(grep -rnwE 'misc_register|register_chrdev|register_chrdev_region|alloc_chrdev_region|cdev_add|cdev_device_add' \
		"$dir" --include='*.[ch]' || true)
	if [ -n "$hits" ]; then
		echo "crownlte-shub-guard: S1 registers no character device:" >&2
		echo "$hits" >&2
		fail=1
	fi
	hits=$(find "$dir" -name 'bbd_patch_file*' -print)
	if [ -n "$hits" ]; then
		echo "crownlte-shub-guard: S1 carries no RAM patch:" >&2
		echo "$hits" >&2
		fail=1
	fi
fi

if [ "$mode" = s2 ]; then
	hits=$(grep -rnwE 'filp_open|filp_close|vfs_read|vfs_write|kernel_read|kernel_write|kernel_read_file|kernel_read_file_from_path|set_fs|get_fs|KERNEL_DS|bbd_reliable|bbd_sio|bbd_ssi_spi_debug_write|ssp_data_injection' 		"$dir" --include='*.[ch]' || true)
	if [ -n "$hits" ]; then
		echo "crownlte-shub-guard: S2 has no kernel file I/O and no injection/debug char device:" >&2
		echo "$hits" >&2
		fail=1
	fi
	hits=$(find "$dir" -name 'bbd_patch_file*' ! -path '*/brcm/bbdpl/q_os/bbd_patch_file_crown.h' -print)
	if [ -n "$hits" ]; then
		echo "crownlte-shub-guard: S2 carries only bbdpl/q_os/bbd_patch_file_crown.h:" >&2
		echo "$hits" >&2
		fail=1
	fi
fi

exit $fail
