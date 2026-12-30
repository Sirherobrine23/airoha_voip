/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Zarlink/Microsemi VE886 (Le96xx/ZL88xxx) and VE890 (Le89xxx) profile
 * firmware loader.
 *
 * Device, DC feed, AC audio, and ringing profiles are kept outside the
 * kernel modules as external firmware blobs loaded via request_firmware().
 * tools/zarlink-profile2fw.py converts Profile Wizard C profile files into
 * these blobs.
 */
#ifndef _EN75XX_LE96XX_FW_H
#define _EN75XX_LE96XX_FW_H

#include <linux/device.h>
#include <linux/types.h>

#define LE96XX_FW_MAGIC		"LE96XXPF"
#define LE96XX_FW_VERSION	1
#define LE96XX_FW_HDR_SIZE	48

/* Maximum raw-MPI byte length allowed per profile section. */
#define LE96XX_FW_MAX_PROFILE	256

/*
 * On-disk little-endian header. Immediately followed by the four raw-MPI
 * byte streams in order: dev_mpi, dc_mpi, ac_mpi, ring_mpi.
 */
struct le96xx_fw_hdr {
	u8	magic[8];	/* "LE96XXPF" */
	__le16	version;	/* LE96XX_FW_VERSION */
	__le16	hdr_size;	/* LE96XX_FW_HDR_SIZE */
	__le16	dev_len;	/* device profile raw-MPI length */
	__le16	dc_len;		/* DC feed profile raw-MPI length */
	__le16	ac_len;		/* AC audio profile raw-MPI length */
	__le16	ring_len;	/* ringing profile raw-MPI length */
	__le32	crc32;		/* IEEE CRC32 of payload after header */
	char	chipset[8];	/* e.g. "le9642", "le964x", "zl88601", "le89116" */
	char	variant[12];	/* optional board/BOM variant e.g. "bb", "ib" */
	__le32	reserved;	/* must be 0 */
} __packed;

struct en75xx_le96xx_fw {
	u8	*dev_mpi;
	u8	*dc_mpi;
	u8	*ac_mpi;
	u8	*ring_mpi;
	size_t	dev_len;
	size_t	dc_len;
	size_t	ac_len;
	size_t	ring_len;
	char	name[64];
};

/*
 * Load external profile firmware for @chipset (e.g. "le9642", "le9641",
 * "le9622", "le9651", "le9652", "le9662", "zl88601", "zl88801",
 * "le89116", "le89156", "le89316") and optional @variant (e.g. "bb",
 * "ib", or NULL/empty).
 *
 * Lookup order under en75xx/zarlink/:
 *   1. <chipset>_<variant>.fw   (if @variant is non-empty)
 *   2. <family>_<variant>.fw    (if @variant is non-empty and chipset has a family fallback)
 *   3. <chipset>.fw
 *   4. <family>.fw              (if chipset has a family fallback, e.g. le964x/le965x)
 */
int en75xx_le96xx_fw_load(struct device *dev, const char *chipset,
			  const char *variant, struct en75xx_le96xx_fw *fw);

void en75xx_le96xx_fw_free(struct en75xx_le96xx_fw *fw);

#endif /* _EN75XX_LE96XX_FW_H */
