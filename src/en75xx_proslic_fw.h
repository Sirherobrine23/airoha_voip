/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Loader for external ProSLIC DSP patch and electrical preset/config blobs.
 *
 * All vendor-derived DSP patches and BOM/electrical calibration tables live
 * outside the kernel tree and are loaded via request_firmware() at probe time.
 *
 *  - Patch blobs (PROSLICP v2): converted by tools/proslic-patch2fw.py
 *  - Config blobs (PROSLICC v1): converted by tools/proslic-cfg2fw.py
 */
#ifndef _EN75XX_PROSLIC_FW_H
#define _EN75XX_PROSLIC_FW_H

#include <linux/device.h>
#include <linux/types.h>

/* ---- DSP Patch Blob (PROSLICP v2) ---- */

#define PROSLIC_FW_MAGIC	"PROSLICP"
#define PROSLIC_FW_VERSION	2
#define PROSLIC_FW_HDR_SIZE	56

#define PROSLIC_FW_MAX_DATA	1024
#define PROSLIC_FW_MAX_PSRAM	128
#define PROSLIC_FW_LOW_ENTRIES	8
#define PROSLIC_FW_NUM_ENTRIES	16

/*
 * On-disk patch header (56 bytes, little-endian).
 */
struct proslic_fw_hdr {
	u8	magic[8];
	__le16	version;
	__le16	hdr_size;
	__le32	serial;
	__le16	n_data;		/* patchData words, includes terminator   */
	__le16	n_psdata;	/* psRamData words                        */
	__le16	n_psaddr;	/* psRamAddr words, includes terminator   */
	__le16	n_entries;	/* real jump-table entries: 8 or 16       */
	__le32	crc32;		/* of everything after this header        */
	char	chipset[8];	/* "si3219x", "si3218x"                   */
	char	revision[4];	/* "A"                                    */
	char	bom[12];	/* "LCQC", "FB", "BB", "TSS", "TSS_ISO"   */
	__le32	reserved;
} __packed;

struct en75xx_proslic_fw {
	u32	*data;
	u16	*entries;
	u16	*ps_addr;
	u32	*ps_data;
	u32	serial;
	u16	n_entries;
	char	name[64];
};

/* ---- Board / Electrical Preset Config Blob (PROSLICC v1) ---- */

#define PROSLIC_CFG_MAGIC	"PROSLICC"
#define PROSLIC_CFG_VERSION	1
#define PROSLIC_CFG_HDR_SIZE	60
#define PROSLIC_CFG_MAX_RAM	128

/* Flags in proslic_cfg_hdr.flags (0 = legacy Si3218x/Si3219x defaults) */
#define PROSLIC_CFG_FLAG_RAW_DCDC_THRESH	(1U << 0)
#define PROSLIC_CFG_FLAG_GDRV_INSTALLED		(1U << 1)
#define PROSLIC_CFG_FLAG_VDC_LOW		(1U << 2)
#define PROSLIC_CFG_FLAG_BAT_SHIFT		4
#define PROSLIC_CFG_FLAG_BAT_MASK		(0x7U << PROSLIC_CFG_FLAG_BAT_SHIFT)
#define PROSLIC_CFG_FLAG_SWDRV_POL_INV		(1U << 7)

enum proslic_bat_rail {
	PROSLIC_BAT_TRACKING	= 0,
	PROSLIC_BAT_TSS		= 1,
	PROSLIC_BAT_TSS_ISO	= 2,
	PROSLIC_BAT_QSS		= 3,
	PROSLIC_BAT_EXTERNAL	= 4,
};

enum proslic_bom_topology {
	PROSLIC_BOM_LCCB	= 0,
	PROSLIC_BOM_LCQC_5W	= 1,
	PROSLIC_BOM_LCCB110	= 2,
	PROSLIC_BOM_LCCB_CP	= 3,
	PROSLIC_BOM_BUCK_BOOST	= 4,
	PROSLIC_BOM_FLYBACK	= 5,
	PROSLIC_BOM_LCQCUK	= 6,
	PROSLIC_BOM_PMOS_BB	= 7,
	PROSLIC_BOM_CUK		= 8,
	PROSLIC_BOM_LCUB	= 9,
	PROSLIC_BOM_LCFB	= 10,
	PROSLIC_BOM_MAX		= PROSLIC_BOM_LCFB,
};

struct proslic_cfg_hdr {
	u8	magic[8];
	__le16	version;
	__le16	hdr_size;
	__le32	flags;
	__le16	n_pre_cal_ram;
	__le16	n_pcm_ram;
	__le16	reserved0;
	__le16	reserved1;
	__le32	crc32;		/* of everything after this header        */
	char	chipset[8];	/* "si3219x", "si3218x"                   */
	char	bom[12];	/* "LCQC", "LCCB", "BB", "FB"             */
	char	preset[8];	/* preset label, e.g. "default"           */
	__le32	reserved2;
} __packed;

struct proslic_cfg_general_le {
	u8	bom_option;
	u8	zcal_en;
	u8	pm_bom;
	u8	irqen1;
	u8	irqen2;
	u8	irqen3;
	u8	irqen4;
	u8	enhance;
	u8	auto_reg;
	u8	pad[3];
	__le32	iring_lim_max;
	__le32	i_oithresh_lo;
	__le32	i_oithresh_hi;
	__le32	v_ovthresh;
	__le32	v_uvthresh;
	__le32	v_uvhyst;
	__le32	p_th_hvic;
	__le32	coef_p_hvic;
	__le32	bat_hyst;
	__le32	vbath_expect;
	__le32	vbatr_expect;
	__le32	pwrsave_timer;
	__le32	pwrsave_ofhk_thresh;
	__le32	vbat_track_min;
	__le32	vbat_track_min_rng;
	__le32	therm_dbi;
	__le32	vov_dcdc_slope;
	__le32	vov_dcdc_os;
	__le32	vov_ring_bat_max;
	__le32	dcdc_verr;
	__le32	dcdc_verr_hyst;
	__le32	pd_uvlo;
	__le32	pd_ovlo;
	__le32	pd_oclo;
	__le32	pd_swdrv;
	__le32	dcdc_uvpol;
	__le32	dcdc_rngtype;
	__le32	dcdc_ana_toff;
	__le32	dcdc_ana_tonmin;
	__le32	dcdc_ana_tonmax;
	__le32	scale_kaudio;
	__le32	ac_adc_gain;
} __packed;

struct proslic_cfg_dcfeed_le {
	__le32	slope_vlim;
	__le32	slope_rfeed;
	__le32	slope_ilim;
	__le32	delta1;
	__le32	delta2;
	__le32	v_vlim;
	__le32	v_rfeed;
	__le32	v_ilim;
	__le32	const_rfeed;
	__le32	const_ilim;
	__le32	i_vlim;
	__le32	lcronhk;
	__le32	lcroffhk;
	__le32	lcrdbi;
	__le32	longhith;
	__le32	longloth;
	__le32	longdbi;
	__le32	lcrmask;
	__le32	lcrmask_polrev;
	__le32	lcrmask_state;
	__le32	lcrmask_linecap;
	__le32	vcm_oh;
	__le32	vov_bat;
	__le32	vov_gnd;
} __packed;

struct proslic_cfg_ring_le {
	__le32	rtper;
	__le32	freq;
	__le32	amp;
	__le32	phas;
	__le32	offset;
	__le32	slope_ring;
	__le32	iring_lim;
	__le32	rtacth;
	__le32	rtdcth;
	__le32	rtacdb;
	__le32	rtdcdb;
	__le32	vov_ring_bat;
	__le32	vov_ring_gnd;
	__le32	vbatr_expect;
	__le32	dcdc_vref_min_rng;
	__le32	vcm_ring;
	__le32	vcm_ring_fixed;
	__le32	delta_vcm;
	__le32	dcdc_rngtype;
	u8	talo;
	u8	tahi;
	u8	tilo;
	u8	tihi;
	u8	ringcon;
	u8	userstat;
	u8	pad[2];
} __packed;

struct proslic_cfg_impedance_le {
	__le32	txaceq[4];
	__le32	rxaceq[4];
	__le32	ecfir[8];
	__le32	eciir[4];
	__le32	zsynth[5];	/* b0, b1, b2, a1, a2 */
	__le32	txgain;
	__le32	rxgain;
	__le32	rxachpf[3];	/* b0_1, b1_1, a1_1 */
	__le16	txgain_db;
	__le16	rxgain_db;
	u8	ra;
	u8	pad[3];
} __packed;

struct proslic_cfg_ram_pair_le {
	__le16	addr;
	__le16	pad;
	__le32	val;
} __packed;

/* Native-endian runtime representation */
struct proslic_cfg_general {
	u8	bom_option;
	u8	zcal_en;
	u8	pm_bom;
	u8	irqen1;
	u8	irqen2;
	u8	irqen3;
	u8	irqen4;
	u8	enhance;
	u8	auto_reg;
	u32	iring_lim_max;
	u32	i_oithresh_lo;
	u32	i_oithresh_hi;
	u32	v_ovthresh;
	u32	v_uvthresh;
	u32	v_uvhyst;
	u32	p_th_hvic;
	u32	coef_p_hvic;
	u32	bat_hyst;
	u32	vbath_expect;
	u32	vbatr_expect;
	u32	pwrsave_timer;
	u32	pwrsave_ofhk_thresh;
	u32	vbat_track_min;
	u32	vbat_track_min_rng;
	u32	therm_dbi;
	u32	vov_dcdc_slope;
	u32	vov_dcdc_os;
	u32	vov_ring_bat_max;
	u32	dcdc_verr;
	u32	dcdc_verr_hyst;
	u32	pd_uvlo;
	u32	pd_ovlo;
	u32	pd_oclo;
	u32	pd_swdrv;
	u32	dcdc_uvpol;
	u32	dcdc_rngtype;
	u32	dcdc_ana_toff;
	u32	dcdc_ana_tonmin;
	u32	dcdc_ana_tonmax;
	u32	scale_kaudio;
	u32	ac_adc_gain;
};

struct proslic_cfg_dcfeed {
	u32	slope_vlim;
	u32	slope_rfeed;
	u32	slope_ilim;
	u32	delta1;
	u32	delta2;
	u32	v_vlim;
	u32	v_rfeed;
	u32	v_ilim;
	u32	const_rfeed;
	u32	const_ilim;
	u32	i_vlim;
	u32	lcronhk;
	u32	lcroffhk;
	u32	lcrdbi;
	u32	longhith;
	u32	longloth;
	u32	longdbi;
	u32	lcrmask;
	u32	lcrmask_polrev;
	u32	lcrmask_state;
	u32	lcrmask_linecap;
	u32	vcm_oh;
	u32	vov_bat;
	u32	vov_gnd;
};

struct proslic_cfg_ring {
	u32	rtper;
	u32	freq;
	u32	amp;
	u32	phas;
	u32	offset;
	u32	slope_ring;
	u32	iring_lim;
	u32	rtacth;
	u32	rtdcth;
	u32	rtacdb;
	u32	rtdcdb;
	u32	vov_ring_bat;
	u32	vov_ring_gnd;
	u32	vbatr_expect;
	u32	dcdc_vref_min_rng;
	u32	vcm_ring;
	u32	vcm_ring_fixed;
	u32	delta_vcm;
	u32	dcdc_rngtype;
	u8	talo;
	u8	tahi;
	u8	tilo;
	u8	tihi;
	u8	ringcon;
	u8	userstat;
};

struct proslic_cfg_impedance {
	u32	txaceq[4];
	u32	rxaceq[4];
	u32	ecfir[8];
	u32	eciir[4];
	u32	zsynth[5];
	u32	txgain;
	u32	rxgain;
	u32	rxachpf[3];
	s16	txgain_db;
	s16	rxgain_db;
	u8	ra;
};

struct proslic_ram_pair {
	u16	addr;
	u32	val;
};

struct en75xx_proslic_cfg {
	u32				flags;
	struct proslic_cfg_general	general;
	struct proslic_cfg_dcfeed	dcfeed;
	struct proslic_cfg_ring		ring;
	struct proslic_cfg_impedance	impedance;
	struct proslic_ram_pair		*pre_cal_ram;
	u16				n_pre_cal_ram;
	struct proslic_ram_pair		*pcm_ram;
	u16				n_pcm_ram;
	char				name[64];
};

/*
 * Loads en75xx/proslic/<chipset>_<rev>_<bom>.fw, falling back to
 * <chipset>_<rev>.fw when @bom is NULL or the BOM-specific blob is
 * absent. @revision is a letter: 'A', 'B', 'C'.
 */
int en75xx_proslic_fw_load(struct device *dev, const char *chipset,
			   char revision, const char *bom,
			   struct en75xx_proslic_fw *fw);
void en75xx_proslic_fw_free(struct en75xx_proslic_fw *fw);

/*
 * Loads en75xx/proslic/<chipset>_<bom>_cfg.fw, falling back to
 * en75xx/proslic/<chipset>_cfg.fw when @bom is NULL or the BOM-specific
 * config blob is absent.
 */
int en75xx_proslic_cfg_load(struct device *dev, const char *chipset,
			    const char *bom, struct en75xx_proslic_cfg *cfg);
void en75xx_proslic_cfg_free(struct en75xx_proslic_cfg *cfg);

#endif /* _EN75XX_PROSLIC_FW_H */
