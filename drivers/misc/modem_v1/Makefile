# SPDX-License-Identifier: GPL-2.0
# crownlte modem_v1 (6.12 port). modem_ctrl_ss310ap.o stays a separate
# built-in object: /sys/module/modem_ctrl_ss310ap/parameters/ds_detect.

ccflags-y += -I$(src) -DCONFIG_OPTION_REGION=\"\"

obj-$(CONFIG_SEC_MODEM_SS310AP) += modem_main.o modem_variation.o \
	modem_io_device.o modem_utils.o modem_gate.o modem_notifier.o \
	link_device_shmem.o link_device_memory_snapshot.o \
	link_device_memory_flow_control.o link_device_memory_debug.o \
	link_device_memory_sbd.o modem_ctrl_ss310ap.o
