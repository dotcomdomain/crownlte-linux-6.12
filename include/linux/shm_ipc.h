/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2014 Samsung Electronics Co.Ltd
 * http://www.samsung.com
 *
 * Shared memory driver (crownlte 6.12 port, drivers/misc/mcu_ipc/shm_ipc.c)
 */

#ifndef SHMEM_IPC_H
#define SHMEM_IPC_H

#include <linux/types.h>

/*
 * The legacy IPC map (modem_v1 struct shmem_4mb_phys_map, which SBD shares)
 * needs an IPC window of at least this size; shm_ipc refuses smaller ones
 * (shm_ipc_map.h SHM_MAP_IPC_MIN_SIZE) and link_device_shmem.c checks the
 * struct against it.
 */
#define SHM_IPC_LEGACY_MAP_SIZE	0x400000u

unsigned long shm_get_phys_base(void);
unsigned int shm_get_phys_size(void);
unsigned int shm_get_boot_size(void);
unsigned int shm_get_ipc_rgn_offset(void);
unsigned int shm_get_ipc_rgn_size(void);
unsigned int shm_get_zmb_size(void);
unsigned int shm_get_vss_base(void);
unsigned int shm_get_vss_size(void);
unsigned int shm_get_vparam_base(void);
unsigned int shm_get_vparam_size(void);
unsigned int shm_get_cp_size(void);
int shm_get_security_param2(unsigned long mode, u32 bl_size, unsigned long *param);
int shm_get_security_param3(unsigned long mode, u32 main_size, unsigned long *param);
void __iomem *shm_get_boot_region(void);
void shm_release_boot_region(void);
bool shm_boot_region_mapped(void);
void __iomem *shm_get_ipc_region(void);
void __iomem *shm_get_zmb_region(void);
void __iomem *shm_zmb_base(void);
void __iomem *shm_get_vss_region(void);
void shm_release_regions(void);
int shm_get_use_cp_memory_map_flag(void);
bool shm_is_probed(void);

#endif
