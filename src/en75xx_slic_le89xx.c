// SPDX-License-Identifier: GPL-2.0
/*
 * Zarlink/Microsemi VE890/VP890 (Le89116, Le89156, Le89316) FXS SLIC
 * driver over SPI + PCM on EcoNet/Airoha EN75xx.
 *
 * Supported chips:
 *   Le89116: 1-channel FXS (LV Buck-Boost / Flyback)
 *   Le89156: 1-channel FXS (HV 100V Inverting Boost)
 *   Le89316: 1-channel FXS + 1-channel FXO (FXS channel 1 exposed here)
 *
 * Device, DC feed, AC audio, and ringing profiles are loaded from external
 * LE96XXPF v1 firmware blobs (en75xx/zarlink/le89116.fw, le89156.fw,
 * le89316.fw) via request_firmware(). tools/zarlink-profile2fw.py compiles
 * VE890 structured device profiles into raw MPI command streams (0x46,
 * 0x44, 0xE4, 0xF6) alongside the raw MPI DC/AC/ringing sections.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/workqueue.h>

#include "../include/en75xx_voice.h"
#include "en75xx_le96xx_fw.h"
#include "en75xx_pcm_regs.h"

/* VE890/VP890 MPI opcodes (read opcode = write opcode + 1) */
#define VP890_R_NOOP			0x06
#define VP890_R_FUSE5_RD		0x3f	/* 0x01 marks FXO-only Le89010 */
#define VP890_R_TXSLOT_WRT		0x40
#define VP890_R_TXSLOT_RD		0x41
#define VP890_R_RXSLOT_WRT		0x42
#define VP890_R_RXSLOT_RD		0x43
#define VP890_R_CLKSLOTS_WRT		0x44
#define VP890_R_MCLK_CNT_WRT		0x46
#define VP890_R_EC_WRT			0x4a
#define VP890_R_SIGREG_RD		0x4d	/* 2 bytes, no unlock */
#define VP890_R_SIGREG_UL_RD		0x4f	/* 2 bytes, with unlock */
#define VP890_R_STATE_WRT		0x56
#define VP890_R_STATE_RD		0x57
#define VP890_R_DEVMODE_RD		0x5f
#define VP890_R_OPFUNC_WRT		0x60
#define VP890_R_OPFUNC_RD		0x61
#define VP890_R_INTMASK_WRT		0x6c
#define VP890_R_OPCOND_WRT		0x70
#define VP890_R_OPCOND_RD		0x71
#define VP890_R_RCNPCN_RD		0x73
#define VP890_R_DCFEED_WRT		0xc6
#define VP890_R_REGPARAM_WRT		0xe4
#define VP890_R_REGCTRL_WRT		0xe6
#define VP890_R_REGTIMING_WRT		0xf6

#define VP890_EC_CH1			0x01
#define VP890_EC_CH2			0x02

/* VE890 PCN values (silicon revision RCN >= 0x02) */
#define VP890_RCN_MIN			0x02
#define VP890_PCN_89116			0x00	/* LV FXS (Le89116 / Le89156) */
#define VP890_PCN_89316			0x01	/* LV FXS + FXO (Le89316) */
#define VP890_PCN_89010			0x02	/* FXO-only (unsupported) */
#define VP890_PCN_89136			0x04	/* HV FXS (Le89136 / Le89156 HV) */
#define VP890_PCN_89336			0x05	/* HV FXS + FXO (Le89336) */

/* SYS_STATE (0x56): CODEC(0x20) | POL(0x10) | SS(bits 3:0) */
#define VP890_STATE_CODEC		0x20
#define VP890_STATE_POL			0x10
#define VP890_SS_DISCONNECT		0x00
#define VP890_SS_ACTIVE			0x03
#define VP890_SS_IDLE			0x04
#define VP890_SS_BAL_RING		0x07
#define VP890_SS_SHUTDOWN		0x0f

/* REGULATOR_CTRL (0xE6) */
#define VP890_SWOVP_EN			0x10
#define VP890_SWY_OFF			0x00
#define VP890_SWY_LP			0x01
#define VP890_SWY_MP			0x02
#define VP890_SWY_HP			0x03

/* OPFUNC (0x60) */
#define VP890_OPFUNC_ALL_FILTERS	0x3f
#define VP890_OPFUNC_ALAW		(0x00 | VP890_OPFUNC_ALL_FILTERS)
#define VP890_OPFUNC_ULAW		(0x40 | VP890_OPFUNC_ALL_FILTERS)
#define VP890_OPFUNC_LINEAR		(0x80 | VP890_OPFUNC_ALL_FILTERS)

/* OPCOND (0x70): 0x00 = TX & RX paths enabled, HPF enabled, 0 dB RX loss */
#define VP890_OPCOND_NORMAL		0x00

/*
 * SIGREG (0x4D, 2 bytes):
 *   byte 0 (Ch1 FXS + device):
 *     bit 7 = CFAIL, bit 6 = OCALMY, bit 5 = TEMPA, bit 1 = GNK, bit 0 = HOOK
 *   byte 1 (Ch2 FXO):
 *     bit 4 = OVIR, bit 2 = LDN, bit 1 = RING_DET, bit 0 = LIU
 */
#define VP890_SIGREG_LEN		2
#define VP890_SIGREG_CFAIL		0x80
#define VP890_SIGREG_OCALMY		0x40
#define VP890_SIGREG_TEMPA		0x20
#define VP890_SIGREG_GNK		0x02
#define VP890_SIGREG_HOOK		0x01

/* Fault bitmask reported via en75xx_voice_slic_ops.get_faults() */
#define LE89XX_FAULT_OCALM		BIT(0)
#define LE89XX_FAULT_TEMPA		BIT(1)
#define LE89XX_FAULT_CFAIL		BIT(2)
#define LE89XX_FAULT_GNK		BIT(3)

#define LE89XX_MAX_SLOT			127

#define RING_TICK_MS			150
#define RING_ON_TICKS_DEFAULT		5	/* ~0.75 s on  */
#define RING_PERIOD_TICKS_DEFAULT	12	/* ~1.05 s off */
#define HOOK_DEBOUNCE			3

struct le89xx_chip_info {
	const char	*name;
	bool		high_voltage;
	bool		has_fxo;
};

static const struct le89xx_chip_info chip_le89116 = { "le89116", false, false };
static const struct le89xx_chip_info chip_le89156 = { "le89156", true,  false };
static const struct le89xx_chip_info chip_le89316 = { "le89316", false, true  };

struct le89xx_slic {
	struct device			*dev;
	struct spi_device		*spi;
	struct gpio_desc		*reset_gpio;
	struct en75xx_pcm		*pcm;
	struct en75xx_voice_line	*voice;
	const struct le89xx_chip_info	*chip;
	const char			*chip_name;
	struct en75xx_le96xx_fw		fw;
	const char			*profile_variant;
	struct mutex			lock;
	struct delayed_work		tick_work;
	unsigned int			bus_slot;
	unsigned int			pcm_channel;
	u8				rcn, pcn;
	enum en75xx_pcm_codec		codec;
	bool				high_voltage;
	bool				ringing;
	bool				ring_continuous;
	bool				offhook;
	unsigned int			ring_tick;
	unsigned int			ring_on_ticks;
	unsigned int			ring_period_ticks;
	unsigned int			hook_streak;
};

static int feed_ila = -1;
module_param(feed_ila, int, 0644);
MODULE_PARM_DESC(feed_ila, "DC feed loop current limit field (mA = 18 + n, -1 = profile default)");

static char *profile_variant = "";
module_param(profile_variant, charp, 0444);
MODULE_PARM_DESC(profile_variant, "external profile firmware variant (e.g. bb, ib)");

static char *codec = "linear";
module_param(codec, charp, 0444);
MODULE_PARM_DESC(codec, "wire codec: linear (default), ulaw or alaw");

static bool tx_msb;
module_param(tx_msb, bool, 0644);
MODULE_PARM_DESC(tx_msb, "place the playback G.711 code in the slot MSB");

/* ------------------------------------------------------------------ */
/* SPI MPI helpers                                                     */
/* ------------------------------------------------------------------ */

static int le89xx_write(struct le89xx_slic *slic, const u8 *buf, size_t len)
{
	return spi_write(slic->spi, buf, len);
}

static int le89xx_read_reg(struct le89xx_slic *slic, u8 ec, u8 reg,
			   u8 *buf, size_t len)
{
	u8 tx[3];
	size_t tx_len = 0;

	if (ec) {
		tx[tx_len++] = VP890_R_EC_WRT;
		tx[tx_len++] = ec;
	}
	tx[tx_len++] = reg;
	return spi_write_then_read(slic->spi, tx, tx_len, buf, len);
}

static int le89xx_select_ec(struct le89xx_slic *slic, u8 ec)
{
	u8 cmd[2] = { VP890_R_EC_WRT, ec };

	return le89xx_write(slic, cmd, sizeof(cmd));
}

static int le89xx_cmd(struct le89xx_slic *slic, u8 ec, u8 opcode,
		      const u8 *data, size_t len)
{
	u8 buf[8];
	int ret;

	if (len + 1 > sizeof(buf))
		return -EINVAL;

	ret = le89xx_select_ec(slic, ec);
	if (ret)
		return ret;

	buf[0] = opcode;
	memcpy(buf + 1, data, len);
	return le89xx_write(slic, buf, len + 1);
}

static int le89xx_cmd1(struct le89xx_slic *slic, u8 ec, u8 opcode, u8 v)
{
	return le89xx_cmd(slic, ec, opcode, &v, 1);
}

static int le89xx_stream_mpi(struct le89xx_slic *slic, u8 ec,
			     const char *what, const u8 *mpi, size_t mpi_len)
{
	int ret;

	if (!mpi || !mpi_len)
		return -EINVAL;

	if (ec) {
		ret = le89xx_select_ec(slic, ec);
		if (ret)
			return ret;
	}

	ret = le89xx_write(slic, mpi, mpi_len);
	if (ret)
		dev_err(slic->dev, "MPI stream '%s' failed: %d\n", what, ret);
	return ret;
}

/* ------------------------------------------------------------------ */
/* Chip detection                                                      */
/* ------------------------------------------------------------------ */

static const char *le89xx_pcn_default_name(u8 pcn)
{
	switch (pcn) {
	case VP890_PCN_89116:
	case VP890_PCN_89136:
		return "le89116";
	case VP890_PCN_89316:
	case VP890_PCN_89336:
		return "le89316";
	default:
		return NULL;
	}
}

static int le89xx_detect(struct le89xx_slic *slic)
{
	const char *detected_name;
	u8 id[2];
	int ret;

	ret = le89xx_read_reg(slic, VP890_EC_CH1, VP890_R_RCNPCN_RD,
			      id, sizeof(id));
	if (ret)
		return ret;

	slic->rcn = id[0];
	slic->pcn = id[1];

	if ((id[0] == 0x00 && id[1] == 0x00) ||
	    (id[0] == 0xff && id[1] == 0xff)) {
		dev_err(slic->dev, "no VE890 response (rcn %02x pcn %02x)\n",
			id[0], id[1]);
		return -ENODEV;
	}

	if (id[0] < VP890_RCN_MIN || id[0] == 0xff) {
		dev_err(slic->dev, "unsupported VE890 silicon revision 0x%02x\n",
			id[0]);
		return -ENODEV;
	}

	detected_name = le89xx_pcn_default_name(id[1]);
	if (!detected_name) {
		dev_err(slic->dev, "unexpected VE890 chip id %02x %02x\n",
			id[0], id[1]);
		return -ENODEV;
	}

	/* Fuse 5 == 0x01 identifies an FXO-only Le89010 sharing PCN 0x01. */
	if (id[1] == VP890_PCN_89316) {
		u8 fuse5 = 0;

		ret = le89xx_read_reg(slic, VP890_EC_CH1, VP890_R_FUSE5_RD,
				      &fuse5, 1);
		if (ret)
			return ret;
		if (fuse5 == 0x01) {
			dev_err(slic->dev, "FXO-only Le89010 has no FXS channel\n");
			return -ENODEV;
		}
	}

	slic->high_voltage = (id[1] == VP890_PCN_89136 ||
			      id[1] == VP890_PCN_89336 ||
			      (slic->chip && slic->chip->high_voltage));
	slic->chip_name = (slic->chip && slic->chip->name) ?
			  slic->chip->name : detected_name;

	dev_info(slic->dev, "%s detected (rcn %02x pcn %02x, %s)\n",
		 slic->chip_name, id[0], id[1],
		 slic->high_voltage ? "HV" : "LV");
	return 0;
}

/* ------------------------------------------------------------------ */
/* Profiles & line control                                             */
/* ------------------------------------------------------------------ */

static u8 le89xx_regctrl_val(const struct le89xx_slic *slic)
{
	/*
	 * Disable SWOVP on HV devices so 100V ringing does not trip OVP,
	 * matching VP890 API behavior.
	 */
	return slic->high_voltage ? VP890_SWY_HP :
				    (VP890_SWY_HP | VP890_SWOVP_EN);
}

static int le89xx_load_profiles(struct le89xx_slic *slic)
{
	u8 intmask[2] = { 0x7f, 0xff };
	u8 devmode;
	int ret;

	ret = le89xx_stream_mpi(slic, VP890_EC_CH1, "dev",
				slic->fw.dev_mpi, slic->fw.dev_len);
	if (ret)
		return ret;

	ret = le89xx_cmd(slic, VP890_EC_CH1, VP890_R_INTMASK_WRT,
			 intmask, sizeof(intmask));
	if (ret)
		return ret;

	ret = le89xx_stream_mpi(slic, VP890_EC_CH1, "dc",
				slic->fw.dc_mpi, slic->fw.dc_len);
	if (ret)
		return ret;

	ret = le89xx_stream_mpi(slic, VP890_EC_CH1, "ac",
				slic->fw.ac_mpi, slic->fw.ac_len);
	if (ret)
		return ret;

	ret = le89xx_stream_mpi(slic, VP890_EC_CH1, "ring",
				slic->fw.ring_mpi, slic->fw.ring_len);
	if (ret)
		return ret;

	ret = le89xx_read_reg(slic, VP890_EC_CH1, VP890_R_DEVMODE_RD,
			      &devmode, 1);
	if (ret)
		return ret;

	dev_dbg(slic->dev, "VE890 profiles loaded, devmode=0x%02x\n", devmode);
	return 0;
}

static int le89xx_set_feed(struct le89xx_slic *slic)
{
	const u8 *dc_mpi = slic->fw.dc_mpi;
	u8 dc[2];
	int ret;

	if (!dc_mpi || slic->fw.dc_len < 3 || dc_mpi[0] != VP890_R_DCFEED_WRT)
		return -EINVAL;

	dc[0] = dc_mpi[1];
	dc[1] = dc_mpi[2];
	if (feed_ila >= 0)
		dc[1] = (u8)((dc[1] & ~0x1f) | (feed_ila & 0x1f));

	ret = le89xx_cmd(slic, VP890_EC_CH1, VP890_R_DCFEED_WRT, dc, sizeof(dc));
	if (ret)
		return ret;

	return le89xx_cmd1(slic, VP890_EC_CH1, VP890_R_REGCTRL_WRT,
			   le89xx_regctrl_val(slic));
}

static int le89xx_set_state(struct le89xx_slic *slic, u8 ss, bool codec,
			    bool polrev)
{
	u8 v = ss | (codec ? VP890_STATE_CODEC : 0) |
	       (polrev ? VP890_STATE_POL : 0);

	return le89xx_cmd1(slic, VP890_EC_CH1, VP890_R_STATE_WRT, v);
}

static int le89xx_audio_setup(struct le89xx_slic *slic)
{
	u8 opfunc;
	int ret;

	switch (slic->codec) {
	case EN75XX_PCM_CODEC_ALAW:
		opfunc = VP890_OPFUNC_ALAW;
		break;
	case EN75XX_PCM_CODEC_ULAW:
		opfunc = VP890_OPFUNC_ULAW;
		break;
	default:
		opfunc = VP890_OPFUNC_LINEAR;
		break;
	}

	ret = le89xx_set_feed(slic);
	if (ret)
		return ret;

	ret = le89xx_cmd1(slic, VP890_EC_CH1, VP890_R_OPFUNC_WRT, opfunc);
	if (ret)
		return ret;

	ret = le89xx_cmd1(slic, VP890_EC_CH1, VP890_R_OPCOND_WRT,
			  VP890_OPCOND_NORMAL);
	if (ret)
		return ret;

	ret = le89xx_cmd1(slic, VP890_EC_CH1, VP890_R_TXSLOT_WRT,
			  slic->bus_slot);
	if (ret)
		return ret;

	ret = le89xx_cmd1(slic, VP890_EC_CH1, VP890_R_RXSLOT_WRT,
			  slic->bus_slot);
	if (ret)
		return ret;

	ret = le89xx_set_state(slic, VP890_SS_ACTIVE, true, false);
	if (ret)
		return ret;

	if (slic->pcm && slic->pcm->line_ops->set_format) {
		ret = slic->pcm->line_ops->set_format(slic->pcm,
						      slic->pcm_channel,
						      slic->codec, tx_msb);
		if (ret)
			return ret;
	}

	return 0;
}

static int le89xx_read_sigreg(struct le89xx_slic *slic,
			      u8 sig[VP890_SIGREG_LEN])
{
	return le89xx_read_reg(slic, 0, VP890_R_SIGREG_RD,
			       sig, VP890_SIGREG_LEN);
}

static int le89xx_read_hook(struct le89xx_slic *slic, bool *offhook)
{
	u8 sig[VP890_SIGREG_LEN];
	int ret;

	ret = le89xx_read_sigreg(slic, sig);
	if (ret)
		return ret;

	*offhook = !!(sig[0] & VP890_SIGREG_HOOK);
	return 0;
}

static u32 le89xx_decode_faults(const u8 sig[VP890_SIGREG_LEN])
{
	u32 faults = 0;

	if (sig[0] & VP890_SIGREG_OCALMY)
		faults |= LE89XX_FAULT_OCALM;
	if (sig[0] & VP890_SIGREG_TEMPA)
		faults |= LE89XX_FAULT_TEMPA;
	if (sig[0] & VP890_SIGREG_CFAIL)
		faults |= LE89XX_FAULT_CFAIL;
	if (sig[0] & VP890_SIGREG_GNK)
		faults |= LE89XX_FAULT_GNK;

	return faults;
}

/* ------------------------------------------------------------------ */
/* en75xx_voice_slic_ops                                               */
/* ------------------------------------------------------------------ */

static int le89xx_op_get_hook(void *priv)
{
	struct le89xx_slic *slic = priv;

	return slic->offhook ? EN75XX_VOICE_OFFHOOK : EN75XX_VOICE_ONHOOK;
}

static int le89xx_op_ring(void *priv, bool enable, unsigned int on_ms,
			  unsigned int off_ms)
{
	struct le89xx_slic *slic = priv;
	int ret = 0;

	mutex_lock(&slic->lock);

	if (enable) {
		bool continuous = (on_ms == 0 && off_ms == 0);
		unsigned int on_ticks = RING_ON_TICKS_DEFAULT;
		unsigned int period_ticks = RING_PERIOD_TICKS_DEFAULT;

		if (!continuous && on_ms >= RING_TICK_MS && off_ms >= RING_TICK_MS) {
			on_ticks = on_ms / RING_TICK_MS;
			period_ticks = on_ticks + off_ms / RING_TICK_MS;
		}

		if (!slic->ringing) {
			ret = le89xx_cmd1(slic, VP890_EC_CH1,
					  VP890_R_REGCTRL_WRT,
					  le89xx_regctrl_val(slic));
			if (ret)
				goto out;
		}

		if (continuous)
			ret = le89xx_set_state(slic, VP890_SS_BAL_RING,
					       true, false);
		else
			ret = le89xx_set_state(slic, VP890_SS_ACTIVE,
					       false, false);
		if (ret)
			goto out;

		slic->ring_continuous = continuous;
		slic->ring_on_ticks = on_ticks;
		slic->ring_period_ticks = period_ticks;
		slic->ring_tick = 0;
		slic->ringing = true;
	} else {
		slic->ringing = false;
		slic->ring_continuous = false;
		ret = le89xx_set_state(slic, VP890_SS_ACTIVE, true, false);
	}

out:
	mutex_unlock(&slic->lock);
	return ret;
}

static int le89xx_op_set_linefeed(void *priv,
				  enum en75xx_voice_linefeed state)
{
	struct le89xx_slic *slic = priv;
	bool codec = false, polrev = false;
	int ret;
	u8 ss;

	switch (state) {
	case EN75XX_VOICE_LINEFEED_OPEN:
		ss = VP890_SS_DISCONNECT;
		break;
	case EN75XX_VOICE_LINEFEED_STANDBY:
		ss = VP890_SS_IDLE;
		break;
	case EN75XX_VOICE_LINEFEED_ACTIVE:
	case EN75XX_VOICE_LINEFEED_OHT:
		ss = VP890_SS_ACTIVE;
		codec = true;
		break;
	case EN75XX_VOICE_LINEFEED_REVERSE:
	case EN75XX_VOICE_LINEFEED_REV_OHT:
		ss = VP890_SS_ACTIVE;
		codec = true;
		polrev = true;
		break;
	default:
		return -EINVAL;
	}

	mutex_lock(&slic->lock);
	slic->ringing = false;
	slic->ring_continuous = false;
	ret = le89xx_set_state(slic, ss, codec, polrev);
	mutex_unlock(&slic->lock);
	return ret;
}

static int le89xx_op_get_faults(void *priv, u32 *faults)
{
	struct le89xx_slic *slic = priv;
	u8 sig[VP890_SIGREG_LEN];
	int ret;

	mutex_lock(&slic->lock);
	ret = le89xx_read_sigreg(slic, sig);
	mutex_unlock(&slic->lock);
	if (ret)
		return ret;

	*faults = le89xx_decode_faults(sig);
	return 0;
}

static const struct en75xx_voice_slic_ops le89xx_slic_ops = {
	.get_hook = le89xx_op_get_hook,
	.ring = le89xx_op_ring,
	.set_linefeed = le89xx_op_set_linefeed,
	.get_faults = le89xx_op_get_faults,
};

/* ------------------------------------------------------------------ */
/* Cadence + hook sampling                                             */
/* ------------------------------------------------------------------ */

static void le89xx_tick_line(struct le89xx_slic *slic)
{
	bool offhook, in_gap;

	if (slic->ringing) {
		unsigned int phase;

		if (slic->ring_continuous)
			return;

		phase = slic->ring_tick % slic->ring_period_ticks;
		in_gap = phase >= slic->ring_on_ticks;
		if (phase == 0)
			le89xx_set_state(slic, VP890_SS_BAL_RING, true, false);
		else if (phase == slic->ring_on_ticks)
			le89xx_set_state(slic, VP890_SS_ACTIVE, true, false);

		slic->ring_tick++;

		if (!in_gap)
			return;
	}

	if (le89xx_read_hook(slic, &offhook))
		return;

	if (offhook == slic->offhook) {
		slic->hook_streak = 0;
		return;
	}

	if (++slic->hook_streak < HOOK_DEBOUNCE)
		return;

	slic->hook_streak = 0;
	slic->offhook = offhook;

	if (offhook && slic->ringing) {
		slic->ringing = false;
		slic->ring_continuous = false;
		le89xx_set_state(slic, VP890_SS_ACTIVE, true, false);
	}

	dev_dbg(slic->dev, "CH1 %s\n", offhook ? "off-hook" : "on-hook");

	if (slic->voice)
		en75xx_voice_hook_changed(slic->voice, offhook);
}

static void le89xx_tick_work(struct work_struct *work)
{
	struct le89xx_slic *slic = container_of(to_delayed_work(work),
						struct le89xx_slic, tick_work);

	mutex_lock(&slic->lock);
	le89xx_tick_line(slic);
	mutex_unlock(&slic->lock);

	schedule_delayed_work(&slic->tick_work, msecs_to_jiffies(RING_TICK_MS));
}

/* ------------------------------------------------------------------ */
/* Probe & remove                                                      */
/* ------------------------------------------------------------------ */

static int le89xx_bringup(struct le89xx_slic *slic)
{
	bool offhook = false;
	int ret;

	if (slic->reset_gpio) {
		gpiod_set_value_cansleep(slic->reset_gpio, 1);
		msleep(10);
		gpiod_set_value_cansleep(slic->reset_gpio, 0);
		msleep(20);
	}

	ret = le89xx_detect(slic);
	if (ret)
		return ret;

	ret = en75xx_le96xx_fw_load(slic->dev, slic->chip_name,
				    slic->profile_variant, &slic->fw);
	if (ret)
		return ret;

	ret = le89xx_load_profiles(slic);
	if (ret)
		goto err_fw;

	ret = le89xx_audio_setup(slic);
	if (ret)
		goto err_fw;

	if (!le89xx_read_hook(slic, &offhook))
		slic->offhook = offhook;

	return 0;

err_fw:
	en75xx_le96xx_fw_free(&slic->fw);
	return ret;
}

static int le89xx_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct device_node *np = dev->of_node;
	struct device_node *pcm_np;
	const struct spi_device_id *id;
	struct le89xx_slic *slic;
	u32 slot = 0;
	int channel, ret;

	spi->bits_per_word = 8;
	ret = spi_setup(spi);
	if (ret)
		return ret;

	slic = devm_kzalloc(dev, sizeof(*slic), GFP_KERNEL);
	if (!slic)
		return -ENOMEM;

	slic->dev = dev;
	slic->spi = spi;
	slic->chip = of_device_get_match_data(dev);
	if (!slic->chip) {
		id = spi_get_device_id(spi);
		if (id && id->driver_data)
			slic->chip = (const struct le89xx_chip_info *)id->driver_data;
	}

	mutex_init(&slic->lock);
	INIT_DELAYED_WORK(&slic->tick_work, le89xx_tick_work);

	if (!strcmp(codec, "alaw"))
		slic->codec = EN75XX_PCM_CODEC_ALAW;
	else if (!strcmp(codec, "ulaw"))
		slic->codec = EN75XX_PCM_CODEC_ULAW;
	else
		slic->codec = EN75XX_PCM_CODEC_LINEAR16;

	slic->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(slic->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(slic->reset_gpio),
				     "cannot get reset GPIO\n");

	pcm_np = of_parse_phandle(np, "airoha,pcm", 0);
	if (pcm_np) {
		slic->pcm = en75xx_pcm_get_by_fwnode(of_fwnode_handle(pcm_np));
		of_node_put(pcm_np);
	}
	if (!slic->pcm)
		return dev_err_probe(dev, -EPROBE_DEFER, "no PCM controller\n");

	if (of_property_read_u32(np, "airoha,bus-slots", &slot))
		of_property_read_u32(np, "airoha,bus-slot", &slot);

	if (slot > LE89XX_MAX_SLOT) {
		ret = dev_err_probe(dev, -EINVAL,
				    "PCM bus slot %u exceeds VE890 max %u\n",
				    slot, LE89XX_MAX_SLOT);
		goto err_pcm;
	}

	if (profile_variant && *profile_variant)
		slic->profile_variant = profile_variant;
	else
		of_property_read_string(np, "airoha,profile-variant",
					&slic->profile_variant);

	if (of_property_read_bool(np, "airoha,a-law"))
		slic->codec = EN75XX_PCM_CODEC_ALAW;

	channel = en75xx_pcm_channel_for_slot(slic->pcm, slot);
	if (channel < 0) {
		ret = dev_err_probe(dev, channel,
				    "no PCM channel is configured for bus slot %u\n",
				    slot);
		goto err_pcm;
	}

	slic->bus_slot = slot;
	slic->pcm_channel = channel;
	slic->ring_on_ticks = RING_ON_TICKS_DEFAULT;
	slic->ring_period_ticks = RING_PERIOD_TICKS_DEFAULT;

	ret = le89xx_bringup(slic);
	if (ret) {
		dev_err(dev, "bring-up failed: %d\n", ret);
		goto err_pcm;
	}

	slic->voice = en75xx_voice_register_line(dev, slic->pcm,
						 slic->pcm_channel, 0,
						 slic->chip_name,
						 &le89xx_slic_ops, slic);
	if (IS_ERR(slic->voice)) {
		ret = PTR_ERR(slic->voice);
		slic->voice = NULL;
		goto err_fw;
	}

	spi_set_drvdata(spi, slic);
	schedule_delayed_work(&slic->tick_work, msecs_to_jiffies(RING_TICK_MS));

	dev_info(dev, "%s: FXS line ready (bus slot %u, PCM channel %u)\n",
		 slic->chip_name, slic->bus_slot, slic->pcm_channel);
	return 0;

err_fw:
	en75xx_le96xx_fw_free(&slic->fw);
err_pcm:
	en75xx_pcm_put(slic->pcm);
	return ret;
}

static void le89xx_remove(struct spi_device *spi)
{
	struct le89xx_slic *slic = spi_get_drvdata(spi);

	cancel_delayed_work_sync(&slic->tick_work);

	if (slic->voice)
		en75xx_voice_unregister_line(slic->voice);

	mutex_lock(&slic->lock);
	le89xx_set_state(slic, VP890_SS_DISCONNECT, false, false);
	mutex_unlock(&slic->lock);

	en75xx_le96xx_fw_free(&slic->fw);
	en75xx_pcm_put(slic->pcm);
}

static const struct of_device_id le89xx_of_match[] = {
	{ .compatible = "zarlink,le89116",   .data = &chip_le89116 },
	{ .compatible = "microsemi,le89116", .data = &chip_le89116 },
	{ .compatible = "microchip,le89116", .data = &chip_le89116 },
	{ .compatible = "zarlink,le89156",   .data = &chip_le89156 },
	{ .compatible = "microsemi,le89156", .data = &chip_le89156 },
	{ .compatible = "microchip,le89156", .data = &chip_le89156 },
	{ .compatible = "zarlink,le89316",   .data = &chip_le89316 },
	{ .compatible = "microsemi,le89316", .data = &chip_le89316 },
	{ .compatible = "microchip,le89316", .data = &chip_le89316 },
	{ }
};
MODULE_DEVICE_TABLE(of, le89xx_of_match);

static const struct spi_device_id le89xx_spi_ids[] = {
	{ "le89116", (kernel_ulong_t)&chip_le89116 },
	{ "le89156", (kernel_ulong_t)&chip_le89156 },
	{ "le89316", (kernel_ulong_t)&chip_le89316 },
	{ }
};
MODULE_DEVICE_TABLE(spi, le89xx_spi_ids);

static struct spi_driver le89xx_spi_driver = {
	.probe = le89xx_probe,
	.remove = le89xx_remove,
	.id_table = le89xx_spi_ids,
	.driver = {
		.name = "en75xx-slic-le89xx",
		.of_match_table = le89xx_of_match,
	},
};
module_spi_driver(le89xx_spi_driver);

MODULE_DESCRIPTION("Zarlink/Microsemi VE890 (Le89116/Le89156/Le89316) FXS over SPI on EcoNet EN75xx");
MODULE_LICENSE("GPL");
