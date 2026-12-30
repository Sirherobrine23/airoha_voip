// SPDX-License-Identifier: GPL-2.0
/*
 * Loader for external ProSLIC DSP patches and electrical preset/config blobs.
 *
 * All on-disk integers are little-endian so one set of firmware blobs works
 * across ARM and big-endian MIPS platforms. Every blob is validated for magic,
 * version, header size, chipset/revision/BOM identity, payload bounds, and
 * CRC32 before any data is copied into native-endian buffers.
 */

#include <linux/crc32.h>
#include <linux/ctype.h>
#include <linux/firmware.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "en75xx_proslic_fw.h"

static bool proslic_id_match(const char *field, size_t field_len,
			     const char *expect)
{
	return strnlen(field, field_len) == strlen(expect) &&
	       !strncasecmp(field, expect, field_len);
}

static int proslic_fw_parse(struct device *dev, const struct firmware *blob,
			    const char *name, const char *chipset,
			    char revision, const char *bom,
			    struct en75xx_proslic_fw *fw)
{
	const struct proslic_fw_hdr *hdr;
	const __le32 *src32;
	const __le16 *src16;
	unsigned int n_data, n_psdata, n_psaddr, n_entries, i;
	size_t expect;
	u32 crc;

	if (blob->size < PROSLIC_FW_HDR_SIZE) {
		dev_err(dev, "%s: truncated (%zu bytes)\n", name, blob->size);
		return -EINVAL;
	}

	hdr = (const struct proslic_fw_hdr *)blob->data;

	if (memcmp(hdr->magic, PROSLIC_FW_MAGIC, sizeof(hdr->magic))) {
		dev_err(dev, "%s: bad magic\n", name);
		return -EINVAL;
	}
	if (le16_to_cpu(hdr->version) != PROSLIC_FW_VERSION) {
		dev_err(dev, "%s: version %u, this driver speaks %u\n",
			name, le16_to_cpu(hdr->version), PROSLIC_FW_VERSION);
		return -EINVAL;
	}
	if (le16_to_cpu(hdr->hdr_size) != PROSLIC_FW_HDR_SIZE) {
		dev_err(dev, "%s: header is %u bytes, expected %u\n",
			name, le16_to_cpu(hdr->hdr_size), PROSLIC_FW_HDR_SIZE);
		return -EINVAL;
	}

	/* A filename (including the fallback name) does not identify a patch. */
	if (!proslic_id_match(hdr->chipset, sizeof(hdr->chipset), chipset) ||
	    strnlen(hdr->revision, sizeof(hdr->revision)) != 1 ||
	    tolower(hdr->revision[0]) != tolower(revision) ||
	    (bom && *bom &&
	     !proslic_id_match(hdr->bom, sizeof(hdr->bom), bom))) {
		dev_err(dev, "%s: patch chipset, revision or BOM mismatch\n", name);
		return -EINVAL;
	}

	n_data = le16_to_cpu(hdr->n_data);
	n_psdata = le16_to_cpu(hdr->n_psdata);
	n_psaddr = le16_to_cpu(hdr->n_psaddr);
	n_entries = le16_to_cpu(hdr->n_entries);

	if (!n_data || n_data > PROSLIC_FW_MAX_DATA ||
	    !n_psaddr || n_psaddr > PROSLIC_FW_MAX_PSRAM ||
	    n_psdata != n_psaddr ||
	    (n_entries != PROSLIC_FW_LOW_ENTRIES &&
	     n_entries != PROSLIC_FW_NUM_ENTRIES)) {
		dev_err(dev,
			"%s: implausible sizes (data %u, ps %u/%u, entries %u)\n",
			name, n_data, n_psaddr, n_psdata, n_entries);
		return -EINVAL;
	}

	/* The jump table is always stored padded to 16 entries on disk. */
	expect = (size_t)n_data * 4 + (size_t)n_psdata * 4 +
		 (size_t)n_psaddr * 2 + PROSLIC_FW_NUM_ENTRIES * 2;

	if (blob->size - PROSLIC_FW_HDR_SIZE != expect) {
		dev_err(dev, "%s: payload is %zu bytes, header implies %zu\n",
			name, blob->size - PROSLIC_FW_HDR_SIZE, expect);
		return -EINVAL;
	}

	/* Match binascii.crc32() in tools/proslic-patch2fw.py. */
	crc = crc32(~0U, blob->data + PROSLIC_FW_HDR_SIZE, expect) ^ ~0U;
	if (crc != le32_to_cpu(hdr->crc32)) {
		dev_err(dev, "%s: CRC mismatch (%#010x != %#010x)\n",
			name, crc, le32_to_cpu(hdr->crc32));
		return -EINVAL;
	}

	fw->data = kcalloc(n_data + 1, sizeof(*fw->data), GFP_KERNEL);
	fw->ps_data = kcalloc(n_psdata + 1, sizeof(*fw->ps_data), GFP_KERNEL);
	fw->ps_addr = kcalloc(n_psaddr + 1, sizeof(*fw->ps_addr), GFP_KERNEL);
	fw->entries = kcalloc(PROSLIC_FW_NUM_ENTRIES, sizeof(*fw->entries),
			      GFP_KERNEL);
	if (!fw->data || !fw->ps_data || !fw->ps_addr || !fw->entries) {
		en75xx_proslic_fw_free(fw);
		return -ENOMEM;
	}

	src32 = (const __le32 *)(blob->data + PROSLIC_FW_HDR_SIZE);
	for (i = 0; i < n_data; i++)
		fw->data[i] = le32_to_cpu(src32[i]);

	src32 += n_data;
	for (i = 0; i < n_psdata; i++)
		fw->ps_data[i] = le32_to_cpu(src32[i]);

	src16 = (const __le16 *)(src32 + n_psdata);
	for (i = 0; i < n_psaddr; i++)
		fw->ps_addr[i] = le16_to_cpu(src16[i]);

	src16 += n_psaddr;
	for (i = 0; i < PROSLIC_FW_NUM_ENTRIES; i++)
		fw->entries[i] = le16_to_cpu(src16[i]);

	if (fw->data[n_data - 1] != 0 || fw->ps_addr[n_psaddr - 1] != 0) {
		dev_err(dev, "%s: arrays are not zero-terminated\n", name);
		en75xx_proslic_fw_free(fw);
		return -EINVAL;
	}

	fw->serial = le32_to_cpu(hdr->serial);
	fw->n_entries = n_entries;
	strscpy(fw->name, name, sizeof(fw->name));

	dev_info(dev,
		 "%s: %.8s rev %.4s bom %.12s, serial %#010x, %u patch words\n",
		 name, hdr->chipset, hdr->revision,
		 hdr->bom[0] ? hdr->bom : "-", fw->serial, n_data - 1);
	return 0;
}

int en75xx_proslic_fw_load(struct device *dev, const char *chipset,
			   char revision, const char *bom,
			   struct en75xx_proslic_fw *fw)
{
	const struct firmware *blob;
	char name[64];
	int ret;

	memset(fw, 0, sizeof(*fw));

	if (bom && *bom) {
		char lower[16];
		unsigned int i;

		for (i = 0; i < sizeof(lower) - 1 && bom[i]; i++)
			lower[i] = tolower(bom[i]);
		lower[i] = '\0';

		snprintf(name, sizeof(name), "en75xx/proslic/%s_%c_%s.fw",
			 chipset, tolower(revision), lower);
		ret = request_firmware(&blob, name, dev);
		if (!ret)
			goto parse;

		dev_dbg(dev, "%s not present, trying without the BOM\n", name);
	}

	snprintf(name, sizeof(name), "en75xx/proslic/%s_%c.fw",
		 chipset, tolower(revision));
	ret = request_firmware(&blob, name, dev);
	if (ret) {
		dev_err(dev, "no patch firmware for %s rev %c: %d\n",
			chipset, revision, ret);
		return ret;
	}

parse:
	ret = proslic_fw_parse(dev, blob, name, chipset, revision, bom, fw);
	release_firmware(blob);
	return ret;
}
EXPORT_SYMBOL_GPL(en75xx_proslic_fw_load);

void en75xx_proslic_fw_free(struct en75xx_proslic_fw *fw)
{
	if (!fw)
		return;

	kfree(fw->data);
	kfree(fw->ps_data);
	kfree(fw->ps_addr);
	kfree(fw->entries);
	memset(fw, 0, sizeof(*fw));
}
EXPORT_SYMBOL_GPL(en75xx_proslic_fw_free);

static int proslic_cfg_parse(struct device *dev, const struct firmware *blob,
			     const char *name, const char *chipset,
			     const char *bom, struct en75xx_proslic_cfg *cfg)
{
	const struct proslic_cfg_hdr *hdr;
	const struct proslic_cfg_general_le *gen;
	const struct proslic_cfg_dcfeed_le *dcf;
	const struct proslic_cfg_ring_le *rng;
	const struct proslic_cfg_impedance_le *imp;
	const struct proslic_cfg_ram_pair_le *pairs;
	unsigned int n_pre_cal, n_pcm, i;
	const u8 *p;
	size_t expect;
	u32 crc;

	if (blob->size < PROSLIC_CFG_HDR_SIZE) {
		dev_err(dev, "%s: truncated (%zu bytes)\n", name, blob->size);
		return -EINVAL;
	}

	hdr = (const struct proslic_cfg_hdr *)blob->data;

	if (memcmp(hdr->magic, PROSLIC_CFG_MAGIC, sizeof(hdr->magic))) {
		dev_err(dev, "%s: bad magic\n", name);
		return -EINVAL;
	}
	if (le16_to_cpu(hdr->version) != PROSLIC_CFG_VERSION) {
		dev_err(dev, "%s: version %u, this driver speaks %u\n",
			name, le16_to_cpu(hdr->version), PROSLIC_CFG_VERSION);
		return -EINVAL;
	}
	if (le16_to_cpu(hdr->hdr_size) != PROSLIC_CFG_HDR_SIZE) {
		dev_err(dev, "%s: header is %u bytes, expected %u\n",
			name, le16_to_cpu(hdr->hdr_size), PROSLIC_CFG_HDR_SIZE);
		return -EINVAL;
	}

	if (!proslic_id_match(hdr->chipset, sizeof(hdr->chipset), chipset) ||
	    (bom && *bom &&
	     !proslic_id_match(hdr->bom, sizeof(hdr->bom), bom))) {
		dev_err(dev, "%s: config chipset or BOM mismatch\n", name);
		return -EINVAL;
	}

	n_pre_cal = le16_to_cpu(hdr->n_pre_cal_ram);
	n_pcm = le16_to_cpu(hdr->n_pcm_ram);
	if (n_pre_cal > PROSLIC_CFG_MAX_RAM || n_pcm > PROSLIC_CFG_MAX_RAM) {
		dev_err(dev, "%s: too many RAM init entries (%u/%u)\n",
			name, n_pre_cal, n_pcm);
		return -EINVAL;
	}

	expect = sizeof(*gen) + sizeof(*dcf) + sizeof(*rng) + sizeof(*imp) +
		 (size_t)(n_pre_cal + n_pcm) * sizeof(*pairs);
	if (blob->size - PROSLIC_CFG_HDR_SIZE != expect) {
		dev_err(dev, "%s: payload is %zu bytes, header implies %zu\n",
			name, blob->size - PROSLIC_CFG_HDR_SIZE, expect);
		return -EINVAL;
	}

	crc = crc32(~0U, blob->data + PROSLIC_CFG_HDR_SIZE, expect) ^ ~0U;
	if (crc != le32_to_cpu(hdr->crc32)) {
		dev_err(dev, "%s: CRC mismatch (%#010x != %#010x)\n",
			name, crc, le32_to_cpu(hdr->crc32));
		return -EINVAL;
	}

	p = blob->data + PROSLIC_CFG_HDR_SIZE;
	gen = (const struct proslic_cfg_general_le *)p;
	p += sizeof(*gen);
	dcf = (const struct proslic_cfg_dcfeed_le *)p;
	p += sizeof(*dcf);
	rng = (const struct proslic_cfg_ring_le *)p;
	p += sizeof(*rng);
	imp = (const struct proslic_cfg_impedance_le *)p;
	p += sizeof(*imp);

	if (gen->bom_option > PROSLIC_BOM_MAX) {
		dev_err(dev, "%s: unsupported BOM topology %u\n",
			name, gen->bom_option);
		return -EINVAL;
	}

	cfg->flags = le32_to_cpu(hdr->flags);
	cfg->general.bom_option = gen->bom_option;
	cfg->general.zcal_en = gen->zcal_en;
	cfg->general.pm_bom = gen->pm_bom;
	cfg->general.irqen1 = gen->irqen1;
	cfg->general.irqen2 = gen->irqen2;
	cfg->general.irqen3 = gen->irqen3;
	cfg->general.irqen4 = gen->irqen4;
	cfg->general.enhance = gen->enhance;
	cfg->general.auto_reg = gen->auto_reg;
	cfg->general.iring_lim_max = le32_to_cpu(gen->iring_lim_max);
	cfg->general.i_oithresh_lo = le32_to_cpu(gen->i_oithresh_lo);
	cfg->general.i_oithresh_hi = le32_to_cpu(gen->i_oithresh_hi);
	cfg->general.v_ovthresh = le32_to_cpu(gen->v_ovthresh);
	cfg->general.v_uvthresh = le32_to_cpu(gen->v_uvthresh);
	cfg->general.v_uvhyst = le32_to_cpu(gen->v_uvhyst);
	cfg->general.p_th_hvic = le32_to_cpu(gen->p_th_hvic);
	cfg->general.coef_p_hvic = le32_to_cpu(gen->coef_p_hvic);
	cfg->general.bat_hyst = le32_to_cpu(gen->bat_hyst);
	cfg->general.vbath_expect = le32_to_cpu(gen->vbath_expect);
	cfg->general.vbatr_expect = le32_to_cpu(gen->vbatr_expect);
	cfg->general.pwrsave_timer = le32_to_cpu(gen->pwrsave_timer);
	cfg->general.pwrsave_ofhk_thresh = le32_to_cpu(gen->pwrsave_ofhk_thresh);
	cfg->general.vbat_track_min = le32_to_cpu(gen->vbat_track_min);
	cfg->general.vbat_track_min_rng = le32_to_cpu(gen->vbat_track_min_rng);
	cfg->general.therm_dbi = le32_to_cpu(gen->therm_dbi);
	cfg->general.vov_dcdc_slope = le32_to_cpu(gen->vov_dcdc_slope);
	cfg->general.vov_dcdc_os = le32_to_cpu(gen->vov_dcdc_os);
	cfg->general.vov_ring_bat_max = le32_to_cpu(gen->vov_ring_bat_max);
	cfg->general.dcdc_verr = le32_to_cpu(gen->dcdc_verr);
	cfg->general.dcdc_verr_hyst = le32_to_cpu(gen->dcdc_verr_hyst);
	cfg->general.pd_uvlo = le32_to_cpu(gen->pd_uvlo);
	cfg->general.pd_ovlo = le32_to_cpu(gen->pd_ovlo);
	cfg->general.pd_oclo = le32_to_cpu(gen->pd_oclo);
	cfg->general.pd_swdrv = le32_to_cpu(gen->pd_swdrv);
	cfg->general.dcdc_uvpol = le32_to_cpu(gen->dcdc_uvpol);
	cfg->general.dcdc_rngtype = le32_to_cpu(gen->dcdc_rngtype);
	cfg->general.dcdc_ana_toff = le32_to_cpu(gen->dcdc_ana_toff);
	cfg->general.dcdc_ana_tonmin = le32_to_cpu(gen->dcdc_ana_tonmin);
	cfg->general.dcdc_ana_tonmax = le32_to_cpu(gen->dcdc_ana_tonmax);
	cfg->general.scale_kaudio = le32_to_cpu(gen->scale_kaudio);
	cfg->general.ac_adc_gain = le32_to_cpu(gen->ac_adc_gain);

	cfg->dcfeed.slope_vlim = le32_to_cpu(dcf->slope_vlim);
	cfg->dcfeed.slope_rfeed = le32_to_cpu(dcf->slope_rfeed);
	cfg->dcfeed.slope_ilim = le32_to_cpu(dcf->slope_ilim);
	cfg->dcfeed.delta1 = le32_to_cpu(dcf->delta1);
	cfg->dcfeed.delta2 = le32_to_cpu(dcf->delta2);
	cfg->dcfeed.v_vlim = le32_to_cpu(dcf->v_vlim);
	cfg->dcfeed.v_rfeed = le32_to_cpu(dcf->v_rfeed);
	cfg->dcfeed.v_ilim = le32_to_cpu(dcf->v_ilim);
	cfg->dcfeed.const_rfeed = le32_to_cpu(dcf->const_rfeed);
	cfg->dcfeed.const_ilim = le32_to_cpu(dcf->const_ilim);
	cfg->dcfeed.i_vlim = le32_to_cpu(dcf->i_vlim);
	cfg->dcfeed.lcronhk = le32_to_cpu(dcf->lcronhk);
	cfg->dcfeed.lcroffhk = le32_to_cpu(dcf->lcroffhk);
	cfg->dcfeed.lcrdbi = le32_to_cpu(dcf->lcrdbi);
	cfg->dcfeed.longhith = le32_to_cpu(dcf->longhith);
	cfg->dcfeed.longloth = le32_to_cpu(dcf->longloth);
	cfg->dcfeed.longdbi = le32_to_cpu(dcf->longdbi);
	cfg->dcfeed.lcrmask = le32_to_cpu(dcf->lcrmask);
	cfg->dcfeed.lcrmask_polrev = le32_to_cpu(dcf->lcrmask_polrev);
	cfg->dcfeed.lcrmask_state = le32_to_cpu(dcf->lcrmask_state);
	cfg->dcfeed.lcrmask_linecap = le32_to_cpu(dcf->lcrmask_linecap);
	cfg->dcfeed.vcm_oh = le32_to_cpu(dcf->vcm_oh);
	cfg->dcfeed.vov_bat = le32_to_cpu(dcf->vov_bat);
	cfg->dcfeed.vov_gnd = le32_to_cpu(dcf->vov_gnd);

	cfg->ring.rtper = le32_to_cpu(rng->rtper);
	cfg->ring.freq = le32_to_cpu(rng->freq);
	cfg->ring.amp = le32_to_cpu(rng->amp);
	cfg->ring.phas = le32_to_cpu(rng->phas);
	cfg->ring.offset = le32_to_cpu(rng->offset);
	cfg->ring.slope_ring = le32_to_cpu(rng->slope_ring);
	cfg->ring.iring_lim = le32_to_cpu(rng->iring_lim);
	cfg->ring.rtacth = le32_to_cpu(rng->rtacth);
	cfg->ring.rtdcth = le32_to_cpu(rng->rtdcth);
	cfg->ring.rtacdb = le32_to_cpu(rng->rtacdb);
	cfg->ring.rtdcdb = le32_to_cpu(rng->rtdcdb);
	cfg->ring.vov_ring_bat = le32_to_cpu(rng->vov_ring_bat);
	cfg->ring.vov_ring_gnd = le32_to_cpu(rng->vov_ring_gnd);
	cfg->ring.vbatr_expect = le32_to_cpu(rng->vbatr_expect);
	cfg->ring.dcdc_vref_min_rng = le32_to_cpu(rng->dcdc_vref_min_rng);
	cfg->ring.vcm_ring = le32_to_cpu(rng->vcm_ring);
	cfg->ring.vcm_ring_fixed = le32_to_cpu(rng->vcm_ring_fixed);
	cfg->ring.delta_vcm = le32_to_cpu(rng->delta_vcm);
	cfg->ring.dcdc_rngtype = le32_to_cpu(rng->dcdc_rngtype);
	cfg->ring.talo = rng->talo;
	cfg->ring.tahi = rng->tahi;
	cfg->ring.tilo = rng->tilo;
	cfg->ring.tihi = rng->tihi;
	cfg->ring.ringcon = rng->ringcon;
	cfg->ring.userstat = rng->userstat;

	for (i = 0; i < 4; i++) {
		cfg->impedance.txaceq[i] = le32_to_cpu(imp->txaceq[i]);
		cfg->impedance.rxaceq[i] = le32_to_cpu(imp->rxaceq[i]);
		cfg->impedance.eciir[i] = le32_to_cpu(imp->eciir[i]);
	}
	for (i = 0; i < 8; i++)
		cfg->impedance.ecfir[i] = le32_to_cpu(imp->ecfir[i]);
	for (i = 0; i < 5; i++)
		cfg->impedance.zsynth[i] = le32_to_cpu(imp->zsynth[i]);
	cfg->impedance.txgain = le32_to_cpu(imp->txgain);
	cfg->impedance.rxgain = le32_to_cpu(imp->rxgain);
	for (i = 0; i < 3; i++)
		cfg->impedance.rxachpf[i] = le32_to_cpu(imp->rxachpf[i]);
	cfg->impedance.txgain_db = (s16)le16_to_cpu(imp->txgain_db);
	cfg->impedance.rxgain_db = (s16)le16_to_cpu(imp->rxgain_db);
	cfg->impedance.ra = imp->ra;

	pairs = (const struct proslic_cfg_ram_pair_le *)p;
	if (n_pre_cal) {
		cfg->pre_cal_ram = kcalloc(n_pre_cal, sizeof(*cfg->pre_cal_ram),
					   GFP_KERNEL);
		if (!cfg->pre_cal_ram) {
			en75xx_proslic_cfg_free(cfg);
			return -ENOMEM;
		}
		for (i = 0; i < n_pre_cal; i++) {
			cfg->pre_cal_ram[i].addr = le16_to_cpu(pairs[i].addr);
			cfg->pre_cal_ram[i].val = le32_to_cpu(pairs[i].val);
		}
		cfg->n_pre_cal_ram = n_pre_cal;
		pairs += n_pre_cal;
	}

	if (n_pcm) {
		cfg->pcm_ram = kcalloc(n_pcm, sizeof(*cfg->pcm_ram), GFP_KERNEL);
		if (!cfg->pcm_ram) {
			en75xx_proslic_cfg_free(cfg);
			return -ENOMEM;
		}
		for (i = 0; i < n_pcm; i++) {
			cfg->pcm_ram[i].addr = le16_to_cpu(pairs[i].addr);
			cfg->pcm_ram[i].val = le32_to_cpu(pairs[i].val);
		}
		cfg->n_pcm_ram = n_pcm;
	}

	strscpy(cfg->name, name, sizeof(cfg->name));

	dev_info(dev, "%s: %.8s bom %.12s preset %.8s (%u pre-cal, %u pcm RAM)\n",
		 name, hdr->chipset, hdr->bom[0] ? hdr->bom : "-",
		 hdr->preset[0] ? hdr->preset : "-", n_pre_cal, n_pcm);
	return 0;
}

int en75xx_proslic_cfg_load(struct device *dev, const char *chipset,
			    const char *bom, struct en75xx_proslic_cfg *cfg)
{
	const struct firmware *blob;
	char name[64];
	int ret;

	memset(cfg, 0, sizeof(*cfg));

	if (bom && *bom) {
		char lower[16];
		unsigned int i;

		for (i = 0; i < sizeof(lower) - 1 && bom[i]; i++)
			lower[i] = tolower(bom[i]);
		lower[i] = '\0';

		snprintf(name, sizeof(name), "en75xx/proslic/%s_%s_cfg.fw",
			 chipset, lower);
		ret = request_firmware(&blob, name, dev);
		if (!ret)
			goto parse;

		dev_dbg(dev, "%s not present, trying without the BOM\n", name);
	}

	snprintf(name, sizeof(name), "en75xx/proslic/%s_cfg.fw", chipset);
	ret = request_firmware(&blob, name, dev);
	if (ret) {
		dev_err(dev, "no config firmware for %s: %d\n", chipset, ret);
		return ret;
	}

parse:
	ret = proslic_cfg_parse(dev, blob, name, chipset, bom, cfg);
	release_firmware(blob);
	return ret;
}
EXPORT_SYMBOL_GPL(en75xx_proslic_cfg_load);

void en75xx_proslic_cfg_free(struct en75xx_proslic_cfg *cfg)
{
	if (!cfg)
		return;

	kfree(cfg->pre_cal_ram);
	kfree(cfg->pcm_ram);
	memset(cfg, 0, sizeof(*cfg));
}
EXPORT_SYMBOL_GPL(en75xx_proslic_cfg_free);
