/* SPDX-License-Identifier: GPL-2.0 */
/*
 * modem_v1 user ABI (crownlte 6.12 port). Byte-identical to 4.9 K49
 * drivers/misc/modem_v1/modem_prj.h:74-128 (ioctl numbers), :147-158
 * (enum modem_state), :165-180 (struct modem_firmware, struct
 * modem_sec_req). Kept in its own header so the host tests compile it
 * (tools/testing/crownlte/modem-abi-test.c). Do not change any value.
 */

#ifndef __MODEM_IOCTL_H__
#define __MODEM_IOCTL_H__

#include <linux/ioctl.h>
#include <linux/types.h>

#define IOCTL_MODEM_ON			_IO('o', 0x19)
#define IOCTL_MODEM_OFF			_IO('o', 0x20)
#define IOCTL_MODEM_RESET		_IO('o', 0x21)
#define IOCTL_MODEM_BOOT_ON		_IO('o', 0x22)
#define IOCTL_MODEM_BOOT_OFF		_IO('o', 0x23)
#define IOCTL_MODEM_BOOT_DONE		_IO('o', 0x24)

#define IOCTL_MODEM_PROTOCOL_SUSPEND	_IO('o', 0x25)
#define IOCTL_MODEM_PROTOCOL_RESUME	_IO('o', 0x26)

#define IOCTL_MODEM_STATUS		_IO('o', 0x27)

#define IOCTL_MODEM_DL_START		_IO('o', 0x28)
#define IOCTL_MODEM_FW_UPDATE		_IO('o', 0x29)

#define IOCTL_MODEM_NET_SUSPEND		_IO('o', 0x30)
#define IOCTL_MODEM_NET_RESUME		_IO('o', 0x31)

#define IOCTL_MODEM_DUMP_START		_IO('o', 0x32)
#define IOCTL_MODEM_DUMP_UPDATE		_IO('o', 0x33)
#define IOCTL_MODEM_FORCE_CRASH_EXIT	_IO('o', 0x34)
#define IOCTL_MODEM_CP_UPLOAD		_IO('o', 0x35)

#define IOCTL_LINK_CONNECTED		_IO('o', 0x33)
#define IOCTL_MODEM_SET_TX_LINK		_IO('o', 0x37)

#define IOCTL_MODEM_RAMDUMP_START	_IO('o', 0xCE)
#define IOCTL_MODEM_RAMDUMP_STOP	_IO('o', 0xCF)

#define IOCTL_MODEM_XMIT_BOOT		_IO('o', 0x40)
#define IOCTL_MODEM_GET_SHMEM_INFO	_IO('o', 0x41)
#define IOCTL_DPRAM_INIT_STATUS		_IO('o', 0x43)

#define IOCTL_LINK_DEVICE_RESET		_IO('o', 0x44)

#define IOCTL_MODEM_GET_SHMEM_SRINFO	_IO('o', 0x45)
#define IOCTL_MODEM_SET_SHMEM_SRINFO	_IO('o', 0x46)
#define IOCTL_MODEM_GET_CP_BOOTLOG	_IO('o', 0x47)
#define IOCTL_MODEM_CLR_CP_BOOTLOG	_IO('o', 0x48)

/* ioctl command for IPC Logger */
#define IOCTL_MIF_LOG_DUMP		_IO('o', 0x51)
#define IOCTL_MIF_DPRAM_DUMP		_IO('o', 0x52)

#define IOCTL_SECURITY_REQ		_IO('o', 0x53)	/* Request smc_call */
#define IOCTL_SHMEM_FULL_DUMP		_IO('o', 0x54)	/* For shmem dump */
#define IOCTL_MODEM_CRASH_REASON	_IO('o', 0x55)	/* Get Crash Reason */
#define IOCTL_MODEM_AIRPLANE_MODE	_IO('o', 0x56)	/* Set Airplane mode on/off */
#define IOCTL_VSS_FULL_DUMP		_IO('o', 0x57)	/* For vss dump */
#define IOCTL_ACPM_FULL_DUMP		_IO('o', 0x58)  /* for acpm memory dump */
#define IOCTL_CPLOG_FULL_DUMP		_IO('o', 0x59)  /* for cplog memory dump */

/* Does modem ctl structure will use state ? or status defined below ?*/
enum modem_state {
	STATE_OFFLINE,
	STATE_CRASH_RESET,	/* silent reset */
	STATE_CRASH_EXIT,	/* cp ramdump */
	STATE_BOOTING,
	STATE_ONLINE,
	STATE_NV_REBUILDING,	/* <= rebuilding start */
	STATE_LOADER_DONE,
	STATE_SIM_ATTACH,
	STATE_SIM_DETACH,
	STATE_CRASH_WATCHDOG,	/* cp watchdog crash */
};

struct modem_firmware {
	unsigned long long binary;
	__u32 size;
	__u32 m_offset;
	__u32 b_offset;
	__u32 mode;
	__u32 len;
} __attribute__((packed));

struct modem_sec_req {
	__u32 mode;
	__u32 size_boot;
	__u32 size_main;
	__u32 dummy;
} __attribute__((packed));

enum cp_boot_mode {
	CP_BOOT_MODE_NORMAL,
	CP_BOOT_MODE_DUMP,
	CP_BOOT_RE_INIT,
	CP_BOOT_REQ_CP_RAM_LOGGING = 5,
	MAX_CP_BOOT_MODE
};

/* struct crash_reason (IOCTL_MODEM_CRASH_REASON), 4.9 link_device_memory.h */
#define CRASH_REASON_SIZE	512
struct crash_reason {
	__u32 owner;
	char string[CRASH_REASON_SIZE];
};

/* IOCTL_MODEM_FW_UPDATE, 4.9 include/sipc5.h:255-259 */
struct std_dload_info {
	__u32 size;
	__u32 mtu;
	__u32 num_frames;
} __attribute__((packed));

/* IOCTL_MODEM_GET/SET_SHMEM_SRINFO, 4.9 link_device_shmem.c */
struct shmem_srinfo {
	unsigned int size;
	char buf[0];
};

#define CP_CRASH_INFO_SIZE	512
#define CP_CRASH_TAG		"CP Crash "

#endif
