// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2010 Samsung Electronics.
 *
 * Modem and link type dispatch (crownlte 6.12 port of 4.9 K49
 * drivers/misc/modem_v1/modem_variation.c). 4.9 kept a table of dummy
 * initialisers for every modem/link it knew; crownlte has exactly one CP
 * (SEC_SS310AP, DT mif,modem_type = <10>) on one link (LINKDEV_SHMEM, DT
 * mif,link_types = <512>), every other value is refused.
 */

#include "modem_variation.h"

int call_modem_init_func(struct modem_ctl *mc, struct modem_data *pdata)
{
	if (pdata->modem_type == SEC_SS310AP)
		return MODEM_INIT_CALL(ss310ap)(mc, pdata);
	mif_err("modem_type %d not supported (SS310AP only)\n", pdata->modem_type);
	return -EOPNOTSUPP;
}

struct link_device *call_link_init_func(struct platform_device *pdev,
					enum modem_link link_type)
{
	if (link_type == LINKDEV_SHMEM)
		return LINK_INIT_CALL(shmem)(pdev);
	mif_err("link type %d not supported (SHMEM only)\n", link_type);
	return NULL;
}
