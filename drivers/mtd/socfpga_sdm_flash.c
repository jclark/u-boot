// SPDX-License-Identifier: GPL-2.0+
/*
 * QSPI flash owned by the Secure Device Manager (SDM) of SoC64 devices
 *
 * When the SDM keeps the flash, the HPS cannot use the QSPI controller. The SDM reads,
 * erases and writes the flash itself on request through its mailbox.
 *
 * Copyright (C) 2026 James Clark <jjc@jclark.com>
 */
#include <cyclic.h>
#include <dm.h>
#include <errno.h>
#include <log.h>
#include <asm/cache.h>
#include <asm/arch/clock_manager.h>
#include <asm/arch/mailbox_s10.h>
#include <asm/arch/smc_api.h>
#include <dm/device_compat.h>
#include <linux/mtd/mtd.h>
#include <linux/sizes.h>
#include <linux/string.h>

#define SDM_FLASH_CHUNK		SZ_4K

/* Address, word count and data of one request */
static u32 sdm_args[2 + SDM_FLASH_CHUNK / 4] __aligned(ARCH_DMA_MINALIGN);

/*
 * Not -EIO on failure: "mtd erase" ignores that, carries on with the next
 * block and reports success.
 */
static int sdm_flash_cmd(u32 cmd, u32 len, u32 *resp_len, u32 *resp)
{
	int err = smc_send_mailbox(cmd, len, sdm_args, 0, resp_len, resp);

	if (err) {
		log_err("SDM mailbox command %u failed: 0x%x\n", cmd, err);
		return -EREMOTEIO;
	}

	return 0;
}

static int sdm_flash_close(void)
{
	return sdm_flash_cmd(MBOX_QSPI_CLOSE, 0, NULL, NULL);
}

static int sdm_flash_open(void)
{
	int ret;

	if (smc_send_mailbox(MBOX_QSPI_OPEN, 0, sdm_args, 0, NULL, NULL)) {
		/* An earlier session may still be open. If not, this close fails. */
		smc_send_mailbox(MBOX_QSPI_CLOSE, 0, sdm_args, 0, NULL, NULL);
		ret = sdm_flash_cmd(MBOX_QSPI_OPEN, 0, NULL, NULL);
		if (ret)
			return ret;
	}

	sdm_args[0] = 0;
	ret = sdm_flash_cmd(MBOX_QSPI_SET_CS, 1, NULL, NULL);
	if (ret)
		sdm_flash_close();

	return ret;
}

static int sdm_flash_erase(struct mtd_info *mtd, struct erase_info *instr)
{
	u64 offset;
	int ret, err;

	if (!IS_ALIGNED(instr->addr | instr->len, mtd->erasesize))
		return -EINVAL;

	ret = sdm_flash_open();
	if (ret)
		return ret;

	for (offset = 0; !ret && offset < instr->len; offset += mtd->erasesize) {
		sdm_args[0] = instr->addr + offset;
		sdm_args[1] = mtd->erasesize / 4;
		ret = sdm_flash_cmd(MBOX_QSPI_ERASE, 2, NULL, NULL);
		if (ret) {
			instr->fail_addr = instr->addr + offset;
			dev_err(mtd->dev, "erase failed at 0x%llx\n", instr->fail_addr);
		}
		schedule();
	}
	err = sdm_flash_close();
	if (!ret)
		ret = err;
	instr->state = ret ? MTD_ERASE_FAILED : MTD_ERASE_DONE;

	return ret;
}

static int sdm_flash_read(struct mtd_info *mtd, loff_t from, size_t len,
			  size_t *retlen, u_char *buf)
{
	u32 words, got;
	size_t copied = 0;
	int ret, err;

	*retlen = 0;
	if (!IS_ALIGNED(from | len | (uintptr_t)buf, 4))
		return -EINVAL;

	ret = sdm_flash_open();
	if (ret)
		return ret;

	while (copied < len) {
		words = min_t(size_t, len - copied, SDM_FLASH_CHUNK) / 4;
		got = words;
		sdm_args[0] = from + copied;
		sdm_args[1] = words;
		ret = sdm_flash_cmd(MBOX_QSPI_READ, 2, &got, (u32 *)(buf + copied));
		if (!ret && got != words)
			ret = -EREMOTEIO;
		if (ret)
			break;
		copied += words * 4;
		schedule();
	}
	err = sdm_flash_close();
	if (!ret)
		ret = err;
	*retlen = copied;

	return ret;
}

static int sdm_flash_write(struct mtd_info *mtd, loff_t to, size_t len,
			   size_t *retlen, const u_char *buf)
{
	size_t written = 0;
	u32 size;
	int ret, err;

	*retlen = 0;
	if (!IS_ALIGNED(to | len, 4))
		return -EINVAL;

	ret = sdm_flash_open();
	if (ret)
		return ret;

	while (written < len) {
		size = min_t(size_t, len - written, SDM_FLASH_CHUNK);
		sdm_args[0] = to + written;
		sdm_args[1] = size / 4;
		memcpy(&sdm_args[2], buf + written, size);
		ret = sdm_flash_cmd(MBOX_QSPI_WRITE, 2 + size / 4, NULL, NULL);
		if (ret)
			break;
		written += size;
		schedule();
	}
	err = sdm_flash_close();
	if (!ret)
		ret = err;
	*retlen = written;

	return ret;
}

static int sdm_flash_probe(struct udevice *dev)
{
	static u32 info[16] __aligned(ARCH_DMA_MINALIGN);
	struct mtd_info *mtd = dev_get_uclass_priv(dev);
	u32 len = ARRAY_SIZE(info);
	u32 density;
	int ret, err;

	/* SPL records a clock if the HPS has the controller: leave it to cadence_qspi */
	if (cm_get_qspi_controller_clk_hz())
		return -ENODEV;

	ret = sdm_flash_open();
	if (ret)
		return ret;
	ret = sdm_flash_cmd(MBOX_QSPI_GET_DEVICE_INFO, 0, &len, info);
	err = sdm_flash_close();
	if (!ret)
		ret = err;
	if (ret)
		return ret;

	/* The first word is the density as in SFDP: bits - 1, or a power of two */
	if (!len || !info[0])
		return -ENODEV;
	if (info[0] & BIT(31)) {
		density = info[0] & ~BIT(31);
		/* The SDM commands take a 32-bit address, so 4 GiB at most */
		if (density < 3 || density > 35)
			return -EINVAL;
		mtd->size = BIT_ULL(density - 3);
	} else {
		mtd->size = ((u64)info[0] + 1) / 8;
	}

	mtd->dev = dev;
	mtd->name = "sdm-flash";
	mtd->type = MTD_NORFLASH;
	mtd->flags = MTD_CAP_NORFLASH;
	mtd->erasesize = SZ_64K;
	mtd->writesize = 4;
	mtd->writebufsize = SDM_FLASH_CHUNK;
	mtd->_erase = sdm_flash_erase;
	mtd->_read = sdm_flash_read;
	mtd->_write = sdm_flash_write;

	return add_mtd_device(mtd) ? -ENOMEM : 0;
}

U_BOOT_DRIVER(socfpga_sdm_flash) = {
	.name	= "socfpga_sdm_flash",
	.id	= UCLASS_MTD,
	.probe	= sdm_flash_probe,
};

U_BOOT_DRVINFO(socfpga_sdm_flash) = {
	.name	= "socfpga_sdm_flash",
};
