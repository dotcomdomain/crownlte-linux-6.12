#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Mutation check for tools/testing/crownlte/modem-abi-check.py: each mutant
# (of a copy of the driver sources, or of the trial DTB) must make it FAIL.
# Usage: modem-abi-mutants.sh <k49> <tree> <m0.dtb> <dtc> <workdir>
set -u
K49=$1; SRC=$2; DTB=$3; DTC=$4; W=$5
CHK=$SRC/tools/testing/crownlte/modem-abi-check.py
mkdir -p "$W"

fresh() {
	rm -rf "$W/tree"; mkdir -p "$W/tree/drivers/misc"
	cp -r "$SRC/drivers/misc/modem_v1" "$SRC/drivers/misc/mcu_ipc" "$W/tree/drivers/misc/"
	cp "$DTB" "$W/m.dtb"
}
run() { python3 -I "$CHK" --k49 "$K49" --tree "$W/tree" --dtb "$W/m.dtb" --dtc "$DTC" > "$W/run.log" 2>&1; }

fresh; run || { echo "baseline FAILS"; cat "$W/run.log"; exit 1; }
echo "baseline: $(tail -1 "$W/run.log")"

M=drivers/misc/modem_v1
SRCMUT=(
"ioctl-number|$M/include/modem_ioctl.h|s/_IO\('o', 0x40\)/_IO('o', 0x41)/"
"modem-state-order|$M/include/modem_ioctl.h|s/\tSTATE_BOOTING,\n\tSTATE_ONLINE,/\tSTATE_ONLINE,\n\tSTATE_BOOTING,/"
"firmware-field-size|$M/include/modem_ioctl.h|s/\t__u32 len;\n\} __attribute__\(\(packed\)\);/\tunsigned long long len;\n} __attribute__((packed));/"
"sec-req-unpacked|$M/include/modem_ioctl.h|s/\t__u32 dummy;\n\} __attribute__\(\(packed\)\);/\t__u32 dummy;\n\tchar extra;\n};/"
"panic-back|$M/modem_io_device.c|s/\t\treturn 0;\n\t\}\n\n\tcase IOCTL_MODEM_PROTOCOL_SUSPEND:/\t\tpanic(\"x\");\n\t\treturn 0;\n\t}\n\n\tcase IOCTL_MODEM_PROTOCOL_SUSPEND:/"
"file-write|$M/modem_utils.c|s/void set_wakeup_packet_log\(bool enable\)\n\{\n/void set_wakeup_packet_log(bool enable)\n{\n\tfilp_open(\"x\", 0, 0);\n/"
"payload-print|$M/link_device_shmem.c|s/\t\t\tdev_kfree_skb_any\(skb\);\n/\t\t\tprint_hex_dump(KERN_ERR, \"\", 0, 16, 1, skb->data, skb->len, 0);\n\t\t\tdev_kfree_skb_any(skb);\n/"
"composite-module|$M/Makefile|s/modem_ctrl_ss310ap\.o/modem_ctrl.o/g"
"sysfs-name|$M/modem_main.c|s/DEVICE_ATTR_WO\(do_cp_crash\)/DEVICE_ATTR_WO(do_crash)/"
"param-name|$M/modem_ctrl_ss310ap.c|s/module_param\(ds_detect, int, 0664\)/module_param(ds_det, int, 0664)/"
"driver-name|$M/modem_main.c|s/\.name = \"mif_sipc5\"/.name = \"mif_shmem\"/"
"mcu-block-io|drivers/misc/mcu_ipc/shm_ipc.c|s/bool shm_is_probed\(void\)\n\{\n/bool shm_is_probed(void)\n{\n\tsubmit_bio(0);\n/"
"p1-cp-upload-text|$M/modem_io_device.c|s/current->comm, len\);/current->comm, len, info);/;s/\(%zu bytes\)\\\\n/(%zu bytes) %s\\\\n/"
"p1-bad-msg-bytes|$M/link_device_shmem.c|s/BAD MSG \(header bytes not logged\)\\\\n\",\n\t\tld->name, arrow\(RX\), ld->mc->name\);/BAD MSG: %02x\\\\n\",\n\t\tld->name, arrow(RX), ld->mc->name, hdr[0]);/"
"p1-bootlog-text|$M/link_device_shmem.c|s/mif_info\(\"CP boot log: %u bytes \(text not logged\)\\\\n\", size\);/mif_info(\"CP boot log: %s\\\\n\", (char *)base);/"
"p1-hex-header|$M/link_device_shmem.c|s/(\t\tmif_err\(\"%s: ERR! %s BAD CFG)/\t\tmif_err(\"%*ph\\\\n\", 4, hdr);\n\$1/"
"p1-char-header|$M/link_device_shmem.c|s/BAD CFG \(in:%d out:%d rest:%d\)\\\\n\",\n\t\t\tld->name, dev->name, in, out, rest\);/BAD CFG %c (in:%d out:%d rest:%d)\\\\n\",\n\t\t\tld->name, dev->name, cfg, in, out, rest);/"
"p1-clk-readback|$M/link_device_shmem.c|s/mif_info\(\"PARSER_VERSION: CT0\\\\n\"\);/mif_info(\"PARSER_VERSION: %s\\\\n\", clk_tb->parser_version);/"
"p1-clk-count-readback|$M/link_device_shmem.c|s/mif_info\(\"TOTAL_TABLE_COUNT: %d\\\\n\", 4\);/mif_info(\"TOTAL_TABLE_COUNT: %d\\\\n\", clk_tb->total_table_count);/"
"p1-mem-tag-text|drivers/misc/mcu_ipc/shm_ipc.c|s/version byte 0x%02x\\\\n\",\n\t\t\t \(tmp >> 24\) & 0xff\);/tag %s\\\\n\",\n\t\t\t (char *)\&tmp);/"
"p1-crash-reason-not-literal|$M/link_device_shmem.c|s/\"forced crash is called by ioctl command\"/ld->crash_text/"
"p1-format-count|$M/modem_io_device.c|s/task_tgid_nr\(current\), len\);/task_tgid_nr(current));/"
"p1-comm-ioctl-refusal|$M/modem_io_device.c|s/ioctl 0x%x by pid %d refused: %s\\\\n\", iod->name, cmd,\n\t\t\ttask_tgid_nr\(current\)/ioctl 0x%x by %s refused: %s\\\\n\", iod->name, cmd,\n\t\t\tcurrent->comm/"
"p1-comm-open|$M/modem_io_device.c|s/by pid %d\\\\n\",\n\t\tiod->name, atomic_read\(&iod->opened\), task_tgid_nr\(current\)\);/by %s\\\\n\",\n\t\tiod->name, atomic_read(\&iod->opened), current->comm);/"
"p1-comm-cp-upload|$M/modem_io_device.c|s/CP_UPLOAD by pid %d:/CP_UPLOAD by %s:/;s/\t\t\tiod->name, task_tgid_nr\(current\), len\);/\t\t\tiod->name, current->comm, len);/"
"p1-get-task-comm|$M/modem_io_device.c|s/by pid %d refused: %s\\\\n\", iod->name, cmd,\n\t\t\ttask_tgid_nr\(current\)/by %s refused: %s\\\\n\", iod->name, cmd,\n\t\t\tget_task_comm(tc, current)/"
"p1-netdev-name|$M/modem_io_device.c|s/(\tmif_err\(\"%s \(opened %d\) by pid %d\\\\n\",\n\t\t)iod->name,/\$1ndev->name,/"
)
DTMUT=(
"dt-ds-det-pos|s/sbi_ds_det_pos = <0x0e>;/sbi_ds_det_pos = <0x0f>;/"
"dt-iodev-name|s/iod,name = \"umts_rfs0\";/iod,name = \"umts_rfs1\";/"
"dt-reg|s/reg = <0x00 0x10000 0x00>;\n\t\tcompatible = \"sec_modem,modem_pdata\";/reg = <0x00 0x20000 0x00>;\n\t\tcompatible = \"sec_modem,modem_pdata\";/"
"dt-irq|s/interrupts = <0x00 0x4a 0x04 0x00 0x1b8 0x04>;/interrupts = <0x00 0x4b 0x04 0x00 0x1b8 0x04>;/"
"dt-undocumented-prop|s/samsung,crownlte-cp-readonly;/samsung,crownlte-cp-readonly;\n\t\tsamsung,surprise;/"
"dt-dl-buffers|s/iod,dl_num_buffers = <0x200>;/iod,dl_num_buffers = <0x100>;/"
)
n=0; caught=0
for m in "${SRCMUT[@]}"; do
	name=${m%%|*}; r=${m#*|}; f=${r%%|*}; e=${r#*|}
	n=$((n + 1)); fresh
	cp "$W/tree/$f" "$W/orig"
	perl -0pi -e "$e" "$W/tree/$f"
	if cmp -s "$W/orig" "$W/tree/$f"; then echo "MUTANT $name: NOT APPLIED"; continue; fi
	if run; then echo "MUTANT $name: SURVIVED"; else caught=$((caught + 1)); echo "MUTANT $name: caught ($(tail -1 "$W/run.log"))"; fi
done
for m in "${DTMUT[@]}"; do
	name=${m%%|*}; e=${m#*|}
	n=$((n + 1)); fresh
	"$DTC" -q -I dtb -O dts -o "$W/m.dts" "$DTB"
	cp "$W/m.dts" "$W/orig"
	perl -0pi -e "$e" "$W/m.dts"
	if cmp -s "$W/orig" "$W/m.dts"; then echo "MUTANT $name: NOT APPLIED"; continue; fi
	"$DTC" -q -I dts -O dtb -o "$W/m.dtb" "$W/m.dts" || { echo "MUTANT $name: dtc failed"; continue; }
	if run; then echo "MUTANT $name: SURVIVED"; else caught=$((caught + 1)); echo "MUTANT $name: caught ($(tail -1 "$W/run.log"))"; fi
done
echo "modem-abi-mutants: $caught/$n caught"
[ $caught -eq $n ]
