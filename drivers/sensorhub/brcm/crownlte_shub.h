/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte BCM47752 sensor hub, stage S1 (kernel only: no lhd, no RAM patch).
 * See Documentation/crownlte/sensors-s1.md.
 */
#ifndef __CROWNLTE_SHUB_H
#define __CROWNLTE_SHUB_H

#include <linux/mutex.h>
#include <linux/types.h>

struct gpio_desc;
struct spi_device;

/*
 * SSI frame bytes, from 4.9 bbdpl/bcm_gps_spi.h and bcm_gps_regs.c
 * bcm_reg32Iread(): 0x80 = debug mode, half duplex, write (command packet
 * that loads the HSI indirect-access registers); 0xa0 = debug mode, read.
 */
#define SHUB_SSI_DBG_SETUP		0x80
#define SHUB_SSI_DBG_READ		0xa0
#define SHUB_SSI_DBG_CMD_OFFSET		0x24	/* register offset the host writes from */
#define SHUB_SSI_DBG_CMD_LEN		5	/* 4 address bytes + access type */
#define SHUB_SSI_AHB_READ		0x02	/* AHB read transaction */
#define SHUB_SSI_SETUP_LEN		8
#define SHUB_SSI_READ_LEN		12
#define SHUB_SSI_BUF_LEN		16

/* 4.9 bbd.h; the four blocks bcm_spi_open() dumps on every ttyBCM open */
#define SHUB_HSI_RNGDMA_RX_BASE_ADDR	0x40104040
#define SHUB_HSI_RNGDMA_TX_BASE_ADDR	0x40104060
#define SHUB_HSI_CTRL			0x40104090
#define SHUB_HSI_ADL_ABR_CONTROL	0x401040a0
#define SHUB_HSI_WORDS			4

struct shub_ssi {
	struct spi_device *spi;
	struct gpio_desc *mcu_req;	/* output, AP -> hub wake request */
	struct gpio_desc *mcu_resp;	/* input, hub awake */
	struct mutex lock;
	u8 *tx;				/* SHUB_SSI_BUF_LEN, kzalloc */
	u8 *rx;
	unsigned int frames;		/* SPI transactions sent */
	unsigned int refused;		/* frames refused by the allowlist (G4/G5) */
};

int shub_ssi_init(struct shub_ssi *ssi, struct spi_device *spi,
		  struct gpio_desc *mcu_req, struct gpio_desc *mcu_resp);
int shub_ssi_reg32_iread(struct shub_ssi *ssi, u32 base, u32 echo[SHUB_HSI_WORDS],
			 u32 val[SHUB_HSI_WORDS]);
int shub_ssi_hello(struct shub_ssi *ssi, unsigned int *count);
void shub_ssi_bye(struct shub_ssi *ssi);

#endif /* __CROWNLTE_SHUB_H */
