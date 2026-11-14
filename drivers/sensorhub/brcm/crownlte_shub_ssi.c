// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte BCM47752 sensor hub: SSI-over-SPI transport, S1 subset.
 *
 * Only the transactions the 4.9 transport performs before any byte of the
 * RAM patch reaches the chip:
 *  - bcm_reg32Iread() (4.9 bbdpl/bcm_gps_regs.c), the indirect AHB register
 *    read that bcm_spi_open() runs for HSI_CTRL, RNGDMA_RX, RNGDMA_TX and
 *    ADL_ABR on every /dev/ttyBCM open: an 8-byte debug-mode command frame
 *    (0x80 0x24 0x05 <addr LE> 0x02 = "AHB read of <addr>") and a 12-byte
 *    debug-mode read frame (0xa0 + 11 zero bytes) per 32-bit word;
 *  - bcm477x_hello()/bcm477x_bye() (4.9 bbdpl/bcm_gps_spi.c), the MCU_REQ /
 *    MCU_RESP wake handshake. No SPI data.
 * There is no stream-mode frame (no /dev/ttyBCM, nothing lhd could send),
 * no register write helper (not even the 4.9 HSI_ERROR_STATUS W1C) and no
 * memory access. Hard guards G4/G5 of the sensor design: shub_ssi_frame()
 * is the only path to spi_sync() and accepts nothing but the two frame
 * shapes above, with the address restricted to the 16 words of the four
 * 4.9 blocks; anything else is refused with a one-time WARN.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/ktime.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "crownlte_shub.h"

static bool shub_ssi_addr_ok(u32 addr)
{
	static const u32 bases[] = {
		SHUB_HSI_CTRL, SHUB_HSI_RNGDMA_RX_BASE_ADDR,
		SHUB_HSI_RNGDMA_TX_BASE_ADDR, SHUB_HSI_ADL_ABR_CONTROL,
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(bases); i++)
		if (addr >= bases[i] && addr < bases[i] + 4 * SHUB_HSI_WORDS &&
		    !(addr & 3))
			return true;
	return false;
}

/* G4/G5 allowlist: exactly the two bcm_reg32Iread() frame shapes. */
static bool shub_ssi_frame_ok(const u8 *tx, int len)
{
	if (len == SHUB_SSI_SETUP_LEN)
		return tx[0] == SHUB_SSI_DBG_SETUP &&
		       tx[1] == SHUB_SSI_DBG_CMD_OFFSET &&
		       tx[2] == SHUB_SSI_DBG_CMD_LEN &&
		       shub_ssi_addr_ok(get_unaligned_le32(&tx[3])) &&
		       tx[7] == SHUB_SSI_AHB_READ;
	if (len == SHUB_SSI_READ_LEN)
		return tx[0] == SHUB_SSI_DBG_READ &&
		       !memchr_inv(&tx[1], 0, SHUB_SSI_READ_LEN - 1);
	return false;
}

/* Caller holds ssi->lock. The only caller of spi_sync() in this driver. */
static int shub_ssi_frame(struct shub_ssi *ssi, int len)
{
	struct spi_transfer xfer = {
		.tx_buf = ssi->tx,
		.rx_buf = ssi->rx,
		.len = len,
		.bits_per_word = 8,	/* 4.9 bcm_spi_sync() is always 8 bpw */
	};
	int ret;

	if (WARN_ON_ONCE(!shub_ssi_frame_ok(ssi->tx, len))) {
		ssi->refused++;
		dev_err(&ssi->spi->dev, "shub: SSI frame refused (len %d, %*ph)\n",
			len, min(len, SHUB_SSI_BUF_LEN), ssi->tx);
		return -EPERM;
	}
	memset(ssi->rx, 0, SHUB_SSI_BUF_LEN);
	ret = spi_sync_transfer(ssi->spi, &xfer, 1);
	ssi->frames++;
	if (ret)
		dev_err(&ssi->spi->dev, "shub: spi_sync error %d (frame %u)\n",
			ret, ssi->frames);
	return ret;
}

int shub_ssi_init(struct shub_ssi *ssi, struct spi_device *spi,
		  struct gpio_desc *mcu_req, struct gpio_desc *mcu_resp)
{
	ssi->spi = spi;
	ssi->mcu_req = mcu_req;
	ssi->mcu_resp = mcu_resp;
	mutex_init(&ssi->lock);
	ssi->tx = devm_kzalloc(&spi->dev, SHUB_SSI_BUF_LEN, GFP_KERNEL);
	ssi->rx = devm_kzalloc(&spi->dev, SHUB_SSI_BUF_LEN, GFP_KERNEL);
	return ssi->tx && ssi->rx ? 0 : -ENOMEM;
}

/*
 * 4.9 bcm_reg32Iread(priv, id, regaddr, regval, 4): per word, the command
 * frame then the read frame; the chip echoes the address in data[1..4] and
 * returns the value in data[5..8] (little endian, rx[0] is the status byte).
 */
int shub_ssi_reg32_iread(struct shub_ssi *ssi, u32 base, u32 echo[SHUB_HSI_WORDS],
			 u32 val[SHUB_HSI_WORDS])
{
	int i, ret = 0;

	mutex_lock(&ssi->lock);
	for (i = 0; i < SHUB_HSI_WORDS; i++) {
		memset(ssi->tx, 0, SHUB_SSI_BUF_LEN);
		ssi->tx[0] = SHUB_SSI_DBG_SETUP;
		ssi->tx[1] = SHUB_SSI_DBG_CMD_OFFSET;
		ssi->tx[2] = SHUB_SSI_DBG_CMD_LEN;
		put_unaligned_le32(base + 4 * i, &ssi->tx[3]);
		ssi->tx[7] = SHUB_SSI_AHB_READ;
		ret = shub_ssi_frame(ssi, SHUB_SSI_SETUP_LEN);
		if (ret)
			break;

		memset(ssi->tx, 0, SHUB_SSI_BUF_LEN);
		ssi->tx[0] = SHUB_SSI_DBG_READ;
		ret = shub_ssi_frame(ssi, SHUB_SSI_READ_LEN);
		if (ret)
			break;
		echo[i] = get_unaligned_le32(&ssi->rx[2]);
		val[i] = get_unaligned_le32(&ssi->rx[6]);
	}
	mutex_unlock(&ssi->lock);
	return ret;
}

/*
 * 4.9 bcm477x_hello(): raise MCU_REQ, poll MCU_RESP about every 1 ms up to
 * MAX_RESP_CHECK_COUNT (100) polls, re-pulsing MCU_REQ every 20 polls; on
 * timeout drop MCU_REQ. Returns 0 (awake) or -ETIMEDOUT, @count = polls.
 */
int shub_ssi_hello(struct shub_ssi *ssi, unsigned int *count)
{
	unsigned int n = 0;
	int ret = 0;

	mutex_lock(&ssi->lock);
	gpiod_set_value_cansleep(ssi->mcu_req, 1);
	while (!gpiod_get_value_cansleep(ssi->mcu_resp)) {
		if (n++ > 100) {
			gpiod_set_value_cansleep(ssi->mcu_req, 0);
			ret = -ETIMEDOUT;
			break;
		}
		usleep_range(1000, 1100);
		if (gpiod_get_value_cansleep(ssi->mcu_resp))
			break;
		if (n % 20 == 0) {
			gpiod_set_value_cansleep(ssi->mcu_req, 0);
			usleep_range(1000, 1100);
			gpiod_set_value_cansleep(ssi->mcu_req, 1);
			usleep_range(1000, 1100);
		}
	}
	mutex_unlock(&ssi->lock);
	*count = n;
	return ret;
}

/* 4.9 bcm477x_bye(): MCU_REQ low, the chip may sleep. */
void shub_ssi_bye(struct shub_ssi *ssi)
{
	mutex_lock(&ssi->lock);
	gpiod_set_value_cansleep(ssi->mcu_req, 0);
	mutex_unlock(&ssi->lock);
}
