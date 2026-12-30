// SPDX-License-Identifier: GPL-2.0
/*
 * Loader for Zarlink/Microsemi VE886 (Le96xx/ZL88xxx) and VE890 (Le89xxx)
 * profile firmware blobs.
 *
 * Blobs carry only the raw-MPI command streams extracted from the device,
 * DC feed, AC audio, and ringing profiles (without trailing formatted
 * parameter bytes), validated by magic, version, chipset identity, section
 * bounds, and IEEE CRC32.
 */

#include <linux/crc32.h>
#include <linux/ctype.h>
#include <linux/firmware.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "en75xx_le96xx_fw.h"

static const char *le96xx_family_fallback(const char *chipset)
{
	if (!strncasecmp(chipset, "le964", 5))
		return "le964x";
	if (!strncasecmp(chipset, "le965", 5))
		return "le965x";
	return NULL;
}

static bool le96xx_chipset_matches(const char *hdr_chip, size_t hdr_len,
				   const char *want)
{
	const char *family;
	size_t n = strnlen(hdr_chip, hdr_len);

	if (n == strlen(want) && !strncasecmp(hdr_chip, want, hdr_len))
		return true;

	family = le96xx_family_fallback(want);
	if (family && n == strlen(family) &&
	    !strncasecmp(hdr_chip, family, hdr_len))
		return true;

	return false;
}

static bool le96xx_variant_matches(const char *hdr_var, size_t hdr_len,
				   const char *want)
{
	size_t n;

	if (!want || !*want)
		return true;

	n = strnlen(hdr_var, hdr_len);
	return n == strlen(want) && !strncasecmp(hdr_var, want, hdr_len);
}

static int le96xx_fw_parse(struct device *dev, const struct firmware *blob,
			   const char *name, const char *chipset,
			   const char *variant, struct en75xx_le96xx_fw *fw)
{
	const struct le96xx_fw_hdr *hdr;
	const u8 *p;
	size_t dev_len, dc_len, ac_len, ring_len, expect;
	u32 crc;

	if (blob->size < LE96XX_FW_HDR_SIZE) {
		dev_err(dev, "%s: truncated (%zu bytes)\n", name, blob->size);
		return -EINVAL;
	}

	hdr = (const struct le96xx_fw_hdr *)blob->data;

	if (memcmp(hdr->magic, LE96XX_FW_MAGIC, sizeof(hdr->magic))) {
		dev_err(dev, "%s: bad magic\n", name);
		return -EINVAL;
	}
	if (le16_to_cpu(hdr->version) != LE96XX_FW_VERSION) {
		dev_err(dev, "%s: version %u, this driver speaks %u\n",
			name, le16_to_cpu(hdr->version), LE96XX_FW_VERSION);
		return -EINVAL;
	}
	if (le16_to_cpu(hdr->hdr_size) != LE96XX_FW_HDR_SIZE) {
		dev_err(dev, "%s: header is %u bytes, expected %u\n",
			name, le16_to_cpu(hdr->hdr_size), LE96XX_FW_HDR_SIZE);
		return -EINVAL;
	}
	if (le32_to_cpu(hdr->reserved) != 0) {
		dev_err(dev, "%s: non-zero reserved header field\n", name);
		return -EINVAL;
	}

	if (!le96xx_chipset_matches(hdr->chipset, sizeof(hdr->chipset), chipset) ||
	    !le96xx_variant_matches(hdr->variant, sizeof(hdr->variant), variant)) {
		dev_err(dev, "%s: profile chipset or variant mismatch\n", name);
		return -EINVAL;
	}

	dev_len = le16_to_cpu(hdr->dev_len);
	dc_len = le16_to_cpu(hdr->dc_len);
	ac_len = le16_to_cpu(hdr->ac_len);
	ring_len = le16_to_cpu(hdr->ring_len);

	if (!dev_len || dev_len > LE96XX_FW_MAX_PROFILE ||
	    dc_len < 3 || dc_len > LE96XX_FW_MAX_PROFILE ||
	    !ac_len || ac_len > LE96XX_FW_MAX_PROFILE ||
	    !ring_len || ring_len > LE96XX_FW_MAX_PROFILE) {
		dev_err(dev,
			"%s: implausible section sizes (dev %zu, dc %zu, ac %zu, ring %zu)\n",
			name, dev_len, dc_len, ac_len, ring_len);
		return -EINVAL;
	}

	expect = dev_len + dc_len + ac_len + ring_len;
	if (blob->size - LE96XX_FW_HDR_SIZE != expect) {
		dev_err(dev, "%s: payload is %zu bytes, header implies %zu\n",
			name, blob->size - LE96XX_FW_HDR_SIZE, expect);
		return -EINVAL;
	}

	/* Match binascii.crc32() in tools/zarlink-profile2fw.py. */
	crc = crc32(~0U, blob->data + LE96XX_FW_HDR_SIZE, expect) ^ ~0U;
	if (crc != le32_to_cpu(hdr->crc32)) {
		dev_err(dev, "%s: CRC mismatch (%#010x != %#010x)\n",
			name, crc, le32_to_cpu(hdr->crc32));
		return -EINVAL;
	}

	p = blob->data + LE96XX_FW_HDR_SIZE;
	fw->dev_mpi = kmemdup(p, dev_len, GFP_KERNEL);
	p += dev_len;
	fw->dc_mpi = kmemdup(p, dc_len, GFP_KERNEL);
	p += dc_len;
	fw->ac_mpi = kmemdup(p, ac_len, GFP_KERNEL);
	p += ac_len;
	fw->ring_mpi = kmemdup(p, ring_len, GFP_KERNEL);

	if (!fw->dev_mpi || !fw->dc_mpi || !fw->ac_mpi || !fw->ring_mpi) {
		en75xx_le96xx_fw_free(fw);
		return -ENOMEM;
	}

	fw->dev_len = dev_len;
	fw->dc_len = dc_len;
	fw->ac_len = ac_len;
	fw->ring_len = ring_len;
	strscpy(fw->name, name, sizeof(fw->name));

	dev_info(dev,
		 "%s: %.8s variant %.12s (dev %zu, dc %zu, ac %zu, ring %zu MPI bytes)\n",
		 name, hdr->chipset, hdr->variant[0] ? hdr->variant : "-",
		 dev_len, dc_len, ac_len, ring_len);
	return 0;
}

static void le96xx_tolower(char *dst, size_t dst_size, const char *src)
{
	unsigned int i;

	for (i = 0; i < dst_size - 1 && src[i]; i++)
		dst[i] = tolower(src[i]);
	dst[i] = '\0';
}

int en75xx_le96xx_fw_load(struct device *dev, const char *chipset,
			  const char *variant, struct en75xx_le96xx_fw *fw)
{
	const struct firmware *blob = NULL;
	const char *family;
	char chip_l[16], var_l[16], name[64];
	int ret = -ENOENT;

	memset(fw, 0, sizeof(*fw));
	le96xx_tolower(chip_l, sizeof(chip_l), chipset);
	family = le96xx_family_fallback(chip_l);

	if (variant && *variant) {
		le96xx_tolower(var_l, sizeof(var_l), variant);

		snprintf(name, sizeof(name), "en75xx/zarlink/%s_%s.fw",
			 chip_l, var_l);
		ret = request_firmware(&blob, name, dev);
		if (!ret)
			goto parse;

		if (family) {
			snprintf(name, sizeof(name), "en75xx/zarlink/%s_%s.fw",
				 family, var_l);
			ret = request_firmware(&blob, name, dev);
			if (!ret)
				goto parse;
		}
		dev_dbg(dev, "variant '%s' profile blob not found, trying default\n",
			variant);
	}

	snprintf(name, sizeof(name), "en75xx/zarlink/%s.fw", chip_l);
	ret = request_firmware(&blob, name, dev);
	if (!ret) {
		variant = NULL;
		goto parse;
	}

	if (family) {
		snprintf(name, sizeof(name), "en75xx/zarlink/%s.fw", family);
		ret = request_firmware(&blob, name, dev);
		if (!ret) {
			variant = NULL;
			goto parse;
		}
	}

	dev_err(dev, "no Zarlink profile firmware for %s: %d\n", chipset, ret);
	return ret;

parse:
	ret = le96xx_fw_parse(dev, blob, name, chipset, variant, fw);
	release_firmware(blob);
	return ret;
}

void en75xx_le96xx_fw_free(struct en75xx_le96xx_fw *fw)
{
	if (!fw)
		return;

	kfree(fw->dev_mpi);
	kfree(fw->dc_mpi);
	kfree(fw->ac_mpi);
	kfree(fw->ring_mpi);
	memset(fw, 0, sizeof(*fw));
}
