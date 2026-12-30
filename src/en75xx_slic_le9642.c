// SPDX-License-Identifier: GPL-2.0
/*
 * Zarlink/Microsemi/Microchip VE886/VP886/VP887 (Le96xx / ZL88xxx) SLIC
 * driver over ZSI or plain SPI.
 *
 * Supported chips:
 *   1-channel Tracker: Le9641, Le9651
 *   2-channel Tracker: Le9652
 *   2-channel ABS:     Le9622, Le9642, Le9662, ZL88601, ZL88801
 *
 * All chips are driven with raw MPI command streams loaded from external
 * profile firmware blobs (en75xx/zarlink/<chip>.fw) via request_firmware(),
 * rather than through the VP-API-II state machine. That decision is
 * deliberate: the API's calibration path (VpCalLine) only refines
 * supervisory offsets and gains, does not touch the PCM audio path, and
 * its "robust" CALCTRL disconnect sequence actively breaks the switcher
 * write below.
 *
 * Five things here are load-bearing:
 *
 *  1. Never send MPI HWRESET (0x04) in ZSI mode. It drops the SLIC out of
 *     ZSI mode into a state only a physical power cycle recovers from.
 *  2. Only the raw-MPI section of each profile (stripped of trailing
 *     formatted-parameter bytes by tools/zarlink-profile2fw.py) is
 *     streamed to the bus. Streaming trailing bytes leaves a stray
 *     opcode in the stream.
 *  3. In ZSI mode the transmit timeslot must be programmed one slot
 *     BELOW the wanted bus slot. See le9642_program_slots().
 *  4. The switcher, not calibration, is the feed gate: preserve SWPOL
 *     and FREQ from the device profile's SWCTRL register and enable HP
 *     mode in bits 3:0.
 *  5. SIGREG is a device-level 4-byte register with each channel's HOOK
 *     bit in its own byte, so the hook index is (ec - 1), not 0.
 *
 * The ring voltage corrupts the SIGREG hook bit, so during cadenced
 * ringing the hook is only sampled during the off gaps, and during
 * continuous ringing (software-driven cadence from libudsp) hook
 * sampling pauses while ring voltage is energized.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/workqueue.h>

#include "../include/en75xx_voice.h"
#include "en75xx_le96xx_fw.h"
#include "en75xx_pcm_regs.h"
#include "en75xx_zsi.h"

/* MPI opcodes (read opcode = write opcode + 1) */
#define VP886_R_EC_WRT			0x4a
#define VP886_R_NOOP			0x06
#define VP886_R_TXSLOT_WRT		0x40
#define VP886_R_TXSLOT_RD		0x41
#define VP886_R_RXSLOT_WRT		0x42
#define VP886_R_CLKSLOTS_WRT		0x44
#define VP886_R_CLKSLOTS_RD		0x45
#define VP886_R_SIGREG_RD		0x4d	/* no update latch */
#define VP886_R_SIGREG_LATCH_RD		0x4f
#define VP886_R_STATE_WRT		0x56
#define VP886_R_STATE_RD		0x57
#define VP886_R_DEVMODE_RD		0x5f
#define VP886_R_OPFUNC_WRT		0x60
#define VP886_R_OPFUNC_RD		0x61
#define VP886_R_OPCOND_WRT		0x70
#define VP886_R_OPCOND_RD		0x71
#define VP886_R_RCNPCN_RD		0x73
#define VP886_R_GX_WRT			0x80
#define VP886_R_GR_WRT			0x82
#define VP886_R_DCFEED_WRT		0xc6
#define VP886_R_SWCTRL_WRT		0xe6
#define VP886_R_SWCTRL_RD		0xe7

#define VP886_EC_1			0x01
#define VP886_EC_2			0x02
#define VP886_EC_GLOBAL			0x03

/* VP886/VP887 RCN/PCN product code definitions */
#define VP886_RCN_AAA			0x01
#define VP886_RCN_BAA			0x02
#define VP886_RCN_LE964X		0x08

#define VP886_PCN_ZL88601		0x73	/* 2-ch LV ABS (ZL88601/ZL88801/Le9622) */
#define VP886_PCN_LE9642		0x75	/* 2-ch HV ABS (Le9642/Le9662) */
#define VP886_PCN_ZL88602		0x77	/* 2-ch HV ABS (ZL88602/Le9662) */
#define VP886_PCN_ZL88701		0x7b	/* 2-ch LV Tracker */
#define VP886_PCN_LE9652		0x7d	/* 2-ch HV Tracker */
#define VP886_PCN_ZL88702		0x7f	/* 2-ch HV Tracker */
#define VP886_PCN_LE9641		0x49	/* 1-ch LV Tracker */
#define VP886_PCN_LE9661		0x4b	/* 1-ch LV Tracker */
#define VP886_PCN_LE9651		0x4d	/* 1-ch HV Tracker */
#define VP886_PCN_LE9671		0x4f	/* 1-ch HV Tracker */
#define VP886_PCN_LE9641_LEGACY		0x74	/* legacy alias kept for compat */

#define VP886_PCN_2CH_MASK		0x30
#define VP886_PCN_TRACKER_MASK		0x08

/* STATE = CODEC(0x20) | POL(0x10) | SS(bits 3:0) */
#define VP886_STATE_CODEC		0x20
#define VP886_STATE_POL			0x10
#define VP886_SS_DISCONNECT		0x00
#define VP886_SS_ACTIVE			0x03
#define VP886_SS_IDLE			0x04
#define VP886_SS_BAL_RING		0x07
#define VP886_SS_SHUTDOWN		0x0f
#define VP886_STATE_RING_ACTIVE		0x80	/* readback flag */

#define VP886_CLKSLOTS_TCS_MASK		0x07
#define VP886_CLKSLOTS_TCS_ZSI		0x06

/* SWCTRL (0xE6): bits 7:4 = SWPOL/FREQ from dev profile, bits 3:0 = mode */
#define VP886_SWCTRL_CFG_MASK		0xf0
#define VP886_SWCTRL_MODE_Y_HP		0x03
#define VP886_SWCTRL_MODE_Z_HP		0x0c
#define VP886_SWCTRL_MODE_YZ_HP		(VP886_SWCTRL_MODE_Z_HP | \
					 VP886_SWCTRL_MODE_Y_HP)

/*
 * OPFUNC bits 7:6 select the codec (A-law 0x00, u-law 0x40, 16-bit
 * linear 0x80); bits 5:0 enable the audio filters and are always on.
 * The EcoNet reference integration runs these parts with the linear
 * codec, which is what the PCM engine's 16-bit timeslots expect.
 */
#define VP886_OPFUNC_ALL_FILTERS	0x3f
#define VP886_OPFUNC_ALAW		(0x00 | VP886_OPFUNC_ALL_FILTERS)
#define VP886_OPFUNC_ULAW		(0x40 | VP886_OPFUNC_ALL_FILTERS)
#define VP886_OPFUNC_LINEAR		(0x80 | VP886_OPFUNC_ALL_FILTERS)

/*
 * SIGREG (0x4D, 4 bytes):
 *   byte 0:        bit 7 = CFAIL (device clock fail)
 *   bytes 0..1:    per-channel (index = ec - 1):
 *                  bit 6 = OCALM, bit 5 = TEMPA, bit 1 = GNK, bit 0 = HOOK
 *   byte 2:        bit 5 = CPUVLO (charge pump UVLO)
 *   bytes 2..3:    per-channel (index = (ec - 1) + 2):
 *                  bit 6 = OVALM (over-voltage alarm)
 */
#define VP886_SIGREG_LEN		4
#define VP886_SIGREG_CFAIL		0x80
#define VP886_SIGREG_OCALM		0x40
#define VP886_SIGREG_TEMPA		0x20
#define VP886_SIGREG_GNK		0x02
#define VP886_SIGREG_HOOK		0x01
#define VP886_SIGREG_CPUVLO		0x20
#define VP886_SIGREG_OVALM		0x40

/* Fault bitmask reported via en75xx_voice_slic_ops.get_faults() */
#define LE9642_FAULT_OCALM		BIT(0)
#define LE9642_FAULT_TEMPA		BIT(1)
#define LE9642_FAULT_OVALM		BIT(2)
#define LE9642_FAULT_CFAIL		BIT(3)
#define LE9642_FAULT_CPUVLO		BIT(4)
#define LE9642_FAULT_GNK		BIT(5)

/*
 * Ring cadence. The tick worker also samples the hook, so the tick is
 * the resolution of both. The defaults are 750 ms on / 1050 ms off; a
 * caller that asks for a cadence gets it rounded to a whole tick.
 */
#define RING_TICK_MS			150
#define RING_ON_TICKS_DEFAULT		5	/* ~0.75 s on  */
#define RING_PERIOD_TICKS_DEFAULT	12	/* ~1.05 s off */
#define HOOK_DEBOUNCE			3

/*
 * PCLK, in kHz, as programmed by the device profile (2.048 MHz). It sets
 * how many byte timeslots a frame holds, and therefore what a transmit
 * slot of 0 wraps around to.
 */
#define LE9642_PCM_CLK_KHZ		2048
#define LE9642_MAX_SLOT			(LE9642_PCM_CLK_KHZ / 64 - 1)

struct le96xx_chip_info {
	const char	*name;
	unsigned int	max_lines;
	bool		is_tracker;
};

static const struct le96xx_chip_info chip_le9622  = { "le9622",  2, false };
static const struct le96xx_chip_info chip_le9641  = { "le9641",  1, true  };
static const struct le96xx_chip_info chip_le9642  = { "le9642",  2, false };
static const struct le96xx_chip_info chip_le9651  = { "le9651",  1, true  };
static const struct le96xx_chip_info chip_le9652  = { "le9652",  2, true  };
static const struct le96xx_chip_info chip_le9662  = { "le9662",  2, false };
static const struct le96xx_chip_info chip_zl88601 = { "zl88601", 2, false };
static const struct le96xx_chip_info chip_zl88801 = { "zl88801", 2, false };

struct le9642_line {
	struct le9642_slic	*slic;
	struct en75xx_voice_line *voice;
	unsigned int		ec;		/* 1 or 2 */
	unsigned int		bus_slot;
	unsigned int		pcm_channel;
	bool			ringing;
	bool			ring_continuous;
	bool			offhook;
	unsigned int		ring_tick;
	unsigned int		ring_on_ticks;
	unsigned int		ring_period_ticks;
	unsigned int		hook_streak;
	bool			hook_pending;
};

struct le9642_slic {
	struct device		*dev;
	struct en75xx_zsi	*zsi;
	struct spi_device	*spi;
	struct gpio_desc	*reset_gpio;
	struct en75xx_pcm	*pcm;
	const struct le96xx_chip_info *chip;
	const char		*chip_name;
	struct en75xx_le96xx_fw	fw;
	const char		*profile_variant;
	struct mutex		lock;
	struct delayed_work	tick_work;
	unsigned int		n_lines;
	struct le9642_line	line[2];
	u8			rcn, pcn;
	u8			swctrl_base;
	enum en75xx_pcm_codec	codec;
	bool			zsi_tx_shift;
};

/*
 * Loop current limit. Default DC profiles typically ship ILA = 0x07
 * (~25 mA), tuned for a 600R desk phone. A cordless DECT base draws
 * more, and at the low setting the mic modulation barely reaches the
 * voice ADC, so capture sits at idle. mA = 18 + field; 0x14 = 38 mA.
 * Set to -1 to keep the firmware profile's default ILA unchanged.
 */
static int feed_ila = 0x14;
module_param(feed_ila, int, 0644);
MODULE_PARM_DESC(feed_ila, "DC feed loop current limit field (mA = 18 + n, -1 = profile default)");

/*
 * Optional board/BOM profile variant (e.g. "bb", "ib", "abs"). Overrides
 * the airoha,profile-variant device-tree property when set.
 */
static char *profile_variant = "";
module_param(profile_variant, charp, 0444);
MODULE_PARM_DESC(profile_variant, "external profile firmware variant (e.g. bb, ib, abs)");

/*
 * Wire format. The EcoNet reference integration runs these parts with
 * the 16-bit linear codec, which is what the PCM engine's 16-bit
 * timeslots are configured for, so that is the default. The G.711
 * modes remain available for boards that need them; companding then
 * happens in the PCM data path and the character device is unaffected.
 */
static char *codec = "linear";
module_param(codec, charp, 0444);
MODULE_PARM_DESC(codec, "wire codec: linear (default), ulaw or alaw");

/*
 * Only meaningful in a G.711 mode: it picks which byte of the 16-bit
 * timeslot carries the playback code. With the transmit slot shifted
 * correctly for ZSI (see le9642_program_slots) the code lands in the
 * low byte in both directions, so this should stay off.
 */
static bool tx_msb;
module_param(tx_msb, bool, 0644);
MODULE_PARM_DESC(tx_msb, "place the playback G.711 code in the slot MSB");

/* ------------------------------------------------------------------ */
/* MPI transport helpers (ZSI or SPI)                                  */
/* ------------------------------------------------------------------ */

static int le9642_bus_write(struct le9642_slic *slic, const u8 *buf, size_t len)
{
	if (slic->zsi)
		return en75xx_zsi_write(slic->zsi, buf, len);
	return spi_write(slic->spi, buf, len);
}

static int le9642_bus_read_reg(struct le9642_slic *slic, u8 ec, u8 reg,
			       u8 *buf, size_t len)
{
	u8 tx[3];
	size_t tx_len = 0;

	if (slic->zsi)
		return en75xx_zsi_read_reg(slic->zsi, ec, reg, buf, len);

	if (ec) {
		tx[tx_len++] = VP886_R_EC_WRT;
		tx[tx_len++] = ec;
	}
	tx[tx_len++] = reg;
	return spi_write_then_read(slic->spi, tx, tx_len, buf, len);
}

static int le9642_select_ec(struct le9642_slic *slic, u8 ec)
{
	u8 cmd[2] = { VP886_R_EC_WRT, ec };

	return le9642_bus_write(slic, cmd, sizeof(cmd));
}

static int le9642_cmd(struct le9642_slic *slic, u8 ec, u8 opcode,
		      const u8 *data, size_t len)
{
	u8 buf[8];
	int ret;

	if (len + 1 > sizeof(buf))
		return -EINVAL;

	ret = le9642_select_ec(slic, ec);
	if (ret)
		return ret;

	buf[0] = opcode;
	memcpy(buf + 1, data, len);
	return le9642_bus_write(slic, buf, len + 1);
}

static int le9642_cmd1(struct le9642_slic *slic, u8 ec, u8 opcode, u8 v)
{
	return le9642_cmd(slic, ec, opcode, &v, 1);
}

/*
 * Stream a raw-MPI command buffer loaded from external profile firmware.
 */
static int le9642_stream_mpi(struct le9642_slic *slic, u8 ec,
			     const char *what, const u8 *mpi, size_t mpi_len)
{
	int ret;

	if (!mpi || !mpi_len)
		return -EINVAL;

	if (ec) {
		ret = le9642_select_ec(slic, ec);
		if (ret)
			return ret;
	}

	ret = le9642_bus_write(slic, mpi, mpi_len);
	if (ret)
		dev_err(slic->dev, "MPI stream '%s' failed: %d\n", what, ret);
	return ret;
}

static const char *le96xx_pcn_default_name(u8 pcn)
{
	switch (pcn) {
	case VP886_PCN_ZL88601:
		return "zl88601";
	case VP886_PCN_LE9642:
		return "le9642";
	case VP886_PCN_ZL88602:
		return "le9662";
	case VP886_PCN_ZL88701:
		return "zl88701";
	case VP886_PCN_LE9652:
		return "le9652";
	case VP886_PCN_ZL88702:
		return "zl88702";
	case VP886_PCN_LE9641:
	case VP886_PCN_LE9641_LEGACY:
		return "le9641";
	case VP886_PCN_LE9661:
		return "le9661";
	case VP886_PCN_LE9651:
		return "le9651";
	case VP886_PCN_LE9671:
		return "le9671";
	default:
		return NULL;
	}
}

static unsigned int le96xx_pcn_max_lines(u8 pcn)
{
	if (pcn == VP886_PCN_LE9641_LEGACY)
		return 1;
	return (pcn & VP886_PCN_2CH_MASK) ? 2 : 1;
}

static bool le96xx_pcn_is_tracker(u8 pcn)
{
	if (pcn == VP886_PCN_LE9641_LEGACY)
		return true;
	return !!(pcn & VP886_PCN_TRACKER_MASK);
}

static u8 le9642_swctrl_on_val(const struct le9642_slic *slic)
{
	u8 mode = (slic->n_lines > 1 || !le96xx_pcn_is_tracker(slic->pcn)) ?
		  VP886_SWCTRL_MODE_YZ_HP : VP886_SWCTRL_MODE_Y_HP;

	return (slic->swctrl_base & VP886_SWCTRL_CFG_MASK) | mode;
}

static int le9642_detect(struct le9642_slic *slic)
{
	const char *detected_name;
	unsigned int hw_lines;
	u8 id[2];
	int ret;

	ret = le9642_bus_read_reg(slic, VP886_EC_1, VP886_R_RCNPCN_RD,
				  id, sizeof(id));
	if (ret)
		return ret;

	slic->rcn = id[0];
	slic->pcn = id[1];

	if ((id[0] == 0x00 && id[1] == 0x00) ||
	    (id[0] == 0xff && id[1] == 0xff) ||
	    id[0] == 0x00 || id[0] == 0xff) {
		dev_err(slic->dev, "no VE886/Le96xx response (rcn %02x pcn %02x)\n",
			id[0], id[1]);
		return -ENODEV;
	}

	detected_name = le96xx_pcn_default_name(id[1]);
	if (!detected_name) {
		dev_err(slic->dev, "unexpected VE886/Le96xx chip id %02x %02x\n",
			id[0], id[1]);
		return -ENODEV;
	}

	hw_lines = le96xx_pcn_max_lines(id[1]);
	if (slic->n_lines > hw_lines)
		slic->n_lines = hw_lines;

	/*
	 * Several VE886 devices share silicon PCNs (e.g. PCN 0x73 is used by
	 * ZL88601, ZL88801, Le9622, and some Le9662 revisions). Prefer the
	 * DT-matched chip name when set, except when a generic "le9642" DT
	 * node is running on actual 1-channel Le9641 silicon.
	 */
	if (slic->chip && slic->chip->name) {
		if (!strcmp(slic->chip->name, "le9642") &&
		    (id[1] == VP886_PCN_LE9641 ||
		     id[1] == VP886_PCN_LE9641_LEGACY))
			slic->chip_name = "le9641";
		else
			slic->chip_name = slic->chip->name;
	} else {
		slic->chip_name = detected_name;
	}

	dev_info(slic->dev, "%s detected (rcn %02x pcn %02x, %u-ch %s, %s)\n",
		 slic->chip_name, id[0], id[1], hw_lines,
		 (id[1] & VP886_PCN_TRACKER_MASK) ? "tracker" : "abs",
		 slic->zsi ? "ZSI" : "SPI");
	return 0;
}

/* ------------------------------------------------------------------ */
/* Profiles                                                            */
/* ------------------------------------------------------------------ */

static int le9642_load_device_profile(struct le9642_slic *slic)
{
	u8 swctrl, clkslots, devmode;
	int ret;

	ret = le9642_stream_mpi(slic, 0, "dev", slic->fw.dev_mpi,
				slic->fw.dev_len);
	if (ret)
		return ret;

	/*
	 * Cache SWPOL/FREQ bits programmed by dev_mpi so enabling the
	 * switcher never clobbers gate-drive polarity or frequency.
	 */
	ret = le9642_bus_read_reg(slic, VP886_EC_1, VP886_R_SWCTRL_RD,
				  &swctrl, 1);
	if (ret)
		return ret;
	slic->swctrl_base = swctrl & VP886_SWCTRL_CFG_MASK;

	/*
	 * Align CLKSLOTS.TCS with zsi_tx_shift: ZSI needs TXSLOT - 1 (-8)
	 * paired with TCS = 6 (+6) for a net -2 PCLK delay, while plain SPI
	 * uses TXSLOT (+0) with TCS = 0.
	 */
	ret = le9642_bus_read_reg(slic, VP886_EC_1, VP886_R_CLKSLOTS_RD,
				  &clkslots, 1);
	if (ret)
		return ret;
	clkslots = (clkslots & ~VP886_CLKSLOTS_TCS_MASK) |
		   (slic->zsi_tx_shift ? VP886_CLKSLOTS_TCS_ZSI : 0);
	ret = le9642_cmd1(slic, VP886_EC_1, VP886_R_CLKSLOTS_WRT, clkslots);
	if (ret)
		return ret;

	ret = le9642_stream_mpi(slic, VP886_EC_1, "dc", slic->fw.dc_mpi,
				slic->fw.dc_len);
	if (ret)
		return ret;
	ret = le9642_stream_mpi(slic, VP886_EC_1, "ac", slic->fw.ac_mpi,
				slic->fw.ac_len);
	if (ret)
		return ret;
	ret = le9642_stream_mpi(slic, VP886_EC_1, "ring", slic->fw.ring_mpi,
				slic->fw.ring_len);
	if (ret)
		return ret;

	/* read Device Mode back to confirm the profile took */
	ret = le9642_bus_read_reg(slic, VP886_EC_1, VP886_R_DEVMODE_RD,
				  &devmode, 1);
	if (ret)
		return ret;

	dev_dbg(slic->dev,
		"device profile loaded, devmode=0x%02x swctrl_base=0x%02x clkslots=0x%02x\n",
		devmode, slic->swctrl_base, clkslots);
	return 0;
}

/*
 * The DC/AC/ring profiles are per-channel: device init only programs
 * channel 1, so channel 2 needs its own copy or its hybrid and ring
 * generator are wrong.
 */
static int le9642_load_channel_profile(struct le9642_slic *slic, u8 ec)
{
	int ret;

	ret = le9642_stream_mpi(slic, ec, "dc-ch", slic->fw.dc_mpi,
				slic->fw.dc_len);
	if (ret)
		return ret;
	ret = le9642_stream_mpi(slic, ec, "ac-ch", slic->fw.ac_mpi,
				slic->fw.ac_len);
	if (ret)
		return ret;
	return le9642_stream_mpi(slic, ec, "ring-ch", slic->fw.ring_mpi,
				 slic->fw.ring_len);
}

/* ------------------------------------------------------------------ */
/* Line control                                                        */
/* ------------------------------------------------------------------ */

static int le9642_set_feed(struct le9642_slic *slic, struct le9642_line *line)
{
	const u8 *dc_mpi = slic->fw.dc_mpi;
	u8 dc[2];
	int ret;

	if (!dc_mpi || slic->fw.dc_len < 3 || dc_mpi[0] != VP886_R_DCFEED_WRT)
		return -EINVAL;

	dc[0] = dc_mpi[1];
	dc[1] = dc_mpi[2];
	if (feed_ila >= 0)
		dc[1] = (u8)((dc[1] & ~0x1f) | (feed_ila & 0x1f));

	ret = le9642_cmd(slic, line->ec, VP886_R_DCFEED_WRT, dc, sizeof(dc));
	if (ret)
		return ret;

	/* the switcher is the feed gate, so write it directly */
	return le9642_cmd1(slic, line->ec, VP886_R_SWCTRL_WRT,
			   le9642_swctrl_on_val(slic));
}

static int le9642_set_state(struct le9642_slic *slic, struct le9642_line *line,
			    u8 ss, bool codec, bool polrev)
{
	u8 v = ss | (codec ? VP886_STATE_CODEC : 0) |
	       (polrev ? VP886_STATE_POL : 0);

	return le9642_cmd1(slic, line->ec, VP886_R_STATE_WRT, v);
}

/*
 * Program the transmit and receive timeslots.
 *
 * ZSI inserts two PCLK cycles of delay on the transmit side. The clock
 * slot register can only shift forward, so the compensation the vendor
 * API applies is to shift the whole transmit slot back by one byte
 * timeslot (-8 clocks) and let the device profile's clock-slot field
 * add +6 clocks back, netting the -2 that cancels the ZSI delay. Slot 0
 * has no slot below it and wraps to the last slot in the frame.
 *
 * Skipping the shift leaves transmit audio exactly one byte late, which
 * looks like the playback code landing in the wrong half of a 16-bit
 * timeslot. An earlier revision papered over that with a tx_msb byte
 * selector; the shift is the actual fix.
 */
static int le9642_program_slots(struct le9642_slic *slic,
				struct le9642_line *line)
{
	unsigned int tx_slot = line->bus_slot;
	int ret;

	if (slic->zsi_tx_shift)
		tx_slot = tx_slot ? tx_slot - 1 : LE9642_MAX_SLOT;

	ret = le9642_cmd1(slic, line->ec, VP886_R_TXSLOT_WRT, tx_slot);
	if (ret)
		return ret;
	return le9642_cmd1(slic, line->ec, VP886_R_RXSLOT_WRT, line->bus_slot);
}

/*
 * Audio line-up. OPFUNC must be written before TXSLOT/RXSLOT -- the
 * OEM does it in that order and out of order the capture is degraded.
 */
static int le9642_audio_setup(struct le9642_slic *slic,
			      struct le9642_line *line)
{
	static const char * const codec_name[] = {
		[EN75XX_PCM_CODEC_LINEAR16] = "16-bit linear",
		[EN75XX_PCM_CODEC_ULAW] = "u-law",
		[EN75XX_PCM_CODEC_ALAW] = "a-law",
	};
	u8 opfunc;
	int ret;

	switch (slic->codec) {
	case EN75XX_PCM_CODEC_ALAW:
		opfunc = VP886_OPFUNC_ALAW;
		break;
	case EN75XX_PCM_CODEC_ULAW:
		opfunc = VP886_OPFUNC_ULAW;
		break;
	default:
		opfunc = VP886_OPFUNC_LINEAR;
		break;
	}

	ret = le9642_set_feed(slic, line);
	if (ret)
		return ret;

	ret = le9642_cmd1(slic, line->ec, VP886_R_OPFUNC_WRT, opfunc);
	if (ret)
		return ret;

	ret = le9642_program_slots(slic, line);
	if (ret)
		return ret;

	ret = le9642_set_state(slic, line, VP886_SS_ACTIVE, true, false);
	if (ret)
		return ret;

	if (slic->pcm && slic->pcm->line_ops->set_format) {
		ret = slic->pcm->line_ops->set_format(slic->pcm,
						      line->pcm_channel,
						      slic->codec, tx_msb);
		if (ret)
			return ret;
	}

	dev_dbg(slic->dev, "EC_%u audio up: slot %u, dma ch %u, %s\n",
		line->ec, line->bus_slot, line->pcm_channel,
		codec_name[slic->codec]);
	return 0;
}

static int le9642_read_sigreg(struct le9642_slic *slic,
			      u8 sig[VP886_SIGREG_LEN])
{
	/* device-level register: bytes 0..1 and 2..3 are indexed by (ec - 1) */
	return le9642_bus_read_reg(slic, 0, VP886_R_SIGREG_RD,
				   sig, VP886_SIGREG_LEN);
}

static int le9642_read_hook(struct le9642_slic *slic, struct le9642_line *line,
			    bool *offhook)
{
	u8 sig[VP886_SIGREG_LEN];
	int ret;

	ret = le9642_read_sigreg(slic, sig);
	if (ret)
		return ret;

	*offhook = !!(sig[line->ec - 1] & VP886_SIGREG_HOOK);
	return 0;
}

static u32 le9642_decode_faults(const u8 sig[VP886_SIGREG_LEN], unsigned int ec)
{
	unsigned int ch = ec - 1;
	u32 faults = 0;

	if (sig[ch] & VP886_SIGREG_OCALM)
		faults |= LE9642_FAULT_OCALM;
	if (sig[ch] & VP886_SIGREG_TEMPA)
		faults |= LE9642_FAULT_TEMPA;
	if (sig[ch + 2] & VP886_SIGREG_OVALM)
		faults |= LE9642_FAULT_OVALM;
	if (sig[0] & VP886_SIGREG_CFAIL)
		faults |= LE9642_FAULT_CFAIL;
	if (sig[2] & VP886_SIGREG_CPUVLO)
		faults |= LE9642_FAULT_CPUVLO;
	if (sig[ch] & VP886_SIGREG_GNK)
		faults |= LE9642_FAULT_GNK;

	return faults;
}

/* ------------------------------------------------------------------ */
/* en75xx_voice_slic_ops                                               */
/* ------------------------------------------------------------------ */

static int le9642_op_get_hook(void *priv)
{
	struct le9642_line *line = priv;

	return line->offhook ? EN75XX_VOICE_OFFHOOK : EN75XX_VOICE_ONHOOK;
}

static int le9642_op_ring(void *priv, bool enable, unsigned int on_ms,
			  unsigned int off_ms)
{
	struct le9642_line *line = priv;
	struct le9642_slic *slic = line->slic;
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

		if (!line->ringing) {
			ret = le9642_stream_mpi(slic, line->ec, "ring-ch",
						slic->fw.ring_mpi,
						slic->fw.ring_len);
			if (ret)
				goto out;
			ret = le9642_cmd1(slic, line->ec, VP886_R_SWCTRL_WRT,
					  le9642_swctrl_on_val(slic));
			if (ret)
				goto out;
		}

		if (continuous) {
			ret = le9642_set_state(slic, line, VP886_SS_BAL_RING,
					       false, false);
			if (ret)
				goto out;
		} else {
			ret = le9642_set_state(slic, line, VP886_SS_ACTIVE,
					       false, false);
			if (ret)
				goto out;
		}

		line->ring_continuous = continuous;
		line->ring_on_ticks = on_ticks;
		line->ring_period_ticks = period_ticks;
		line->ring_tick = 0;
		line->ringing = true;
	} else {
		line->ringing = false;
		line->ring_continuous = false;
		ret = le9642_set_state(slic, line, VP886_SS_ACTIVE, true, false);
	}
out:
	mutex_unlock(&slic->lock);
	return ret;
}

static int le9642_op_set_linefeed(void *priv,
				  enum en75xx_voice_linefeed state)
{
	struct le9642_line *line = priv;
	struct le9642_slic *slic = line->slic;
	bool codec = false, polrev = false;
	int ret;
	u8 ss;

	switch (state) {
	case EN75XX_VOICE_LINEFEED_OPEN:
		ss = VP886_SS_DISCONNECT;
		break;
	case EN75XX_VOICE_LINEFEED_STANDBY:
		ss = VP886_SS_IDLE;
		break;
	case EN75XX_VOICE_LINEFEED_ACTIVE:
	case EN75XX_VOICE_LINEFEED_OHT:
		ss = VP886_SS_ACTIVE;
		codec = true;
		break;
	case EN75XX_VOICE_LINEFEED_REVERSE:
	case EN75XX_VOICE_LINEFEED_REV_OHT:
		ss = VP886_SS_ACTIVE;
		codec = true;
		polrev = true;
		break;
	default:
		return -EINVAL;
	}

	mutex_lock(&slic->lock);
	line->ringing = false;
	line->ring_continuous = false;
	ret = le9642_set_state(slic, line, ss, codec, polrev);
	mutex_unlock(&slic->lock);
	return ret;
}

static int le9642_op_get_faults(void *priv, u32 *faults)
{
	struct le9642_line *line = priv;
	struct le9642_slic *slic = line->slic;
	u8 sig[VP886_SIGREG_LEN];
	int ret;

	mutex_lock(&slic->lock);
	ret = le9642_read_sigreg(slic, sig);
	mutex_unlock(&slic->lock);
	if (ret)
		return ret;

	*faults = le9642_decode_faults(sig, line->ec);
	return 0;
}

static const struct en75xx_voice_slic_ops le9642_slic_ops = {
	.get_hook = le9642_op_get_hook,
	.ring = le9642_op_ring,
	.set_linefeed = le9642_op_set_linefeed,
	.get_faults = le9642_op_get_faults,
};

/* ------------------------------------------------------------------ */
/* Cadence + hook sampling                                             */
/* ------------------------------------------------------------------ */

static void le9642_tick_line(struct le9642_slic *slic,
			     struct le9642_line *line)
{
	bool offhook, in_gap;

	if (line->ringing) {
		unsigned int phase;

		/*
		 * In continuous ring mode, userspace (e.g. libudsp) drives
		 * the cadence by toggling SET_RING on/off. Skip hook sampling
		 * while the 70-90 V ring voltage is energized.
		 */
		if (line->ring_continuous)
			return;

		phase = line->ring_tick % line->ring_period_ticks;
		in_gap = phase >= line->ring_on_ticks;
		if (phase == 0)
			le9642_set_state(slic, line, VP886_SS_BAL_RING, false, false);
		else if (phase == line->ring_on_ticks)
			le9642_set_state(slic, line, VP886_SS_ACTIVE, true, false);

		line->ring_tick++;

		/*
		 * The 70-90 V ring voltage corrupts the SIGREG hook bit,
		 * so only sample during the silent part of the cadence.
		 */
		if (!in_gap)
			return;
	}

	if (le9642_read_hook(slic, line, &offhook))
		return;

	if (offhook == line->offhook) {
		line->hook_streak = 0;
		return;
	}

	if (++line->hook_streak < HOOK_DEBOUNCE)
		return;

	line->hook_streak = 0;
	line->offhook = offhook;

	if (offhook && line->ringing) {
		line->ringing = false;
		line->ring_continuous = false;
		le9642_set_state(slic, line, VP886_SS_ACTIVE, true, false);
	}

	dev_dbg(slic->dev, "EC_%u %s\n", line->ec,
		offhook ? "off-hook" : "on-hook");

	if (line->voice)
		en75xx_voice_hook_changed(line->voice, offhook);
}

static void le9642_tick_work(struct work_struct *work)
{
	struct le9642_slic *slic = container_of(to_delayed_work(work),
						struct le9642_slic, tick_work);
	unsigned int i;

	mutex_lock(&slic->lock);
	for (i = 0; i < slic->n_lines; i++)
		le9642_tick_line(slic, &slic->line[i]);
	mutex_unlock(&slic->lock);

	schedule_delayed_work(&slic->tick_work, msecs_to_jiffies(RING_TICK_MS));
}

/* ------------------------------------------------------------------ */
/* Bring-up & common probe/remove                                      */
/* ------------------------------------------------------------------ */

static int le9642_bringup(struct le9642_slic *slic)
{
	unsigned int i;
	int ret;

	if (slic->zsi) {
		ret = en75xx_zsi_hw_init(slic->zsi);
		if (ret)
			return ret;

		ret = en75xx_zsi_slic_reset(slic->zsi);
		if (ret)
			return ret;
	} else if (slic->reset_gpio) {
		gpiod_set_value_cansleep(slic->reset_gpio, 1);
		msleep(10);
		gpiod_set_value_cansleep(slic->reset_gpio, 0);
		msleep(20);
	}

	ret = le9642_detect(slic);
	if (ret)
		return ret;

	ret = en75xx_le96xx_fw_load(slic->dev, slic->chip_name,
				    slic->profile_variant, &slic->fw);
	if (ret)
		return ret;

	ret = le9642_load_device_profile(slic);
	if (ret)
		goto err_fw;

	for (i = 0; i < slic->n_lines; i++) {
		struct le9642_line *line = &slic->line[i];
		bool offhook = false;

		if (line->ec != VP886_EC_1) {
			ret = le9642_load_channel_profile(slic, line->ec);
			if (ret)
				goto err_fw;
		}
		ret = le9642_audio_setup(slic, line);
		if (ret)
			goto err_fw;
		if (!le9642_read_hook(slic, line, &offhook))
			line->offhook = offhook;
	}

	return 0;

err_fw:
	en75xx_le96xx_fw_free(&slic->fw);
	return ret;
}

static int le9642_probe_common(struct device *dev, struct le9642_slic *slic)
{
	struct device_node *np = dev->of_node;
	struct device_node *pcm_np;
	unsigned int max_lines = slic->chip ? slic->chip->max_lines : 2;
	u32 slots[2] = { 4, 6 };
	u32 n_lines = 1;
	unsigned int i;
	int ret;

	slic->dev = dev;
	mutex_init(&slic->lock);
	INIT_DELAYED_WORK(&slic->tick_work, le9642_tick_work);

	if (!strcmp(codec, "alaw"))
		slic->codec = EN75XX_PCM_CODEC_ALAW;
	else if (!strcmp(codec, "ulaw"))
		slic->codec = EN75XX_PCM_CODEC_ULAW;
	else
		slic->codec = EN75XX_PCM_CODEC_LINEAR16;

	pcm_np = of_parse_phandle(np, "airoha,pcm", 0);
	if (pcm_np) {
		slic->pcm = en75xx_pcm_get_by_fwnode(of_fwnode_handle(pcm_np));
		of_node_put(pcm_np);
	}
	if (!slic->pcm)
		return dev_err_probe(dev, -EPROBE_DEFER, "no PCM controller\n");

	of_property_read_u32(np, "airoha,lines", &n_lines);
	slic->n_lines = clamp_val(n_lines, 1, max_lines);

	if (of_property_read_u32_array(np, "airoha,bus-slots", slots,
				       slic->n_lines)) {
		if (slic->n_lines == 1)
			of_property_read_u32(np, "airoha,bus-slot", &slots[0]);
	}

	if (profile_variant && *profile_variant)
		slic->profile_variant = profile_variant;
	else
		of_property_read_string(np, "airoha,profile-variant",
					&slic->profile_variant);

	if (of_property_read_bool(np, "airoha,a-law"))
		slic->codec = EN75XX_PCM_CODEC_ALAW;

	/*
	 * The transmit-slot shift compensates for the delay ZSI adds on
	 * the transmit side, so it defaults to on for ZSI and off for plain
	 * SPI/PCM, with DT overrides in either direction.
	 */
	if (slic->zsi)
		slic->zsi_tx_shift = !of_property_read_bool(np, "airoha,no-zsi-tx-shift");
	else
		slic->zsi_tx_shift = of_property_read_bool(np, "airoha,zsi-tx-shift");

	for (i = 0; i < slic->n_lines; i++) {
		if (slots[i] > LE9642_MAX_SLOT) {
			ret = dev_err_probe(dev, -EINVAL,
				"PCM bus slot %u for line %u is past the end of the frame\n",
				slots[i], i);
			goto err_pcm;
		}
		if (i && slots[i] == slots[0]) {
			ret = dev_err_probe(dev, -EINVAL,
				"PCM bus slots must be unique\n");
			goto err_pcm;
		}
	}

	for (i = 0; i < slic->n_lines; i++) {
		struct le9642_line *line = &slic->line[i];
		int channel;

		/*
		 * Ask the PCM engine which DMA channel carries this bus
		 * slot rather than assuming a fixed relationship: the two
		 * are tied together only by the engine's timeslot table.
		 */
		channel = en75xx_pcm_channel_for_slot(slic->pcm, slots[i]);
		if (channel < 0) {
			ret = dev_err_probe(dev, channel,
				"no PCM channel is configured for bus slot %u\n",
				slots[i]);
			goto err_pcm;
		}

		line->slic = slic;
		line->ec = i + 1;
		line->bus_slot = slots[i];
		line->pcm_channel = channel;
		line->ring_on_ticks = RING_ON_TICKS_DEFAULT;
		line->ring_period_ticks = RING_PERIOD_TICKS_DEFAULT;
	}

	ret = le9642_bringup(slic);
	if (ret) {
		dev_err(dev, "bring-up failed: %d\n", ret);
		goto err_pcm;
	}

	for (i = 0; i < slic->n_lines; i++) {
		struct le9642_line *line = &slic->line[i];

		line->voice = en75xx_voice_register_line(dev, slic->pcm,
					line->pcm_channel, i, slic->chip_name,
					&le9642_slic_ops, line);
		if (IS_ERR(line->voice)) {
			ret = PTR_ERR(line->voice);
			line->voice = NULL;
			goto err_lines;
		}
	}

	schedule_delayed_work(&slic->tick_work, msecs_to_jiffies(RING_TICK_MS));

	dev_info(dev, "%s: %u FXS line(s) ready\n", slic->chip_name,
		 slic->n_lines);
	for (i = 0; i < slic->n_lines; i++)
		dev_info(dev, "  line %u: EC_%u, bus slot %u, PCM channel %u\n",
			 i, slic->line[i].ec, slic->line[i].bus_slot,
			 slic->line[i].pcm_channel);
	return 0;

err_lines:
	while (i--)
		en75xx_voice_unregister_line(slic->line[i].voice);
	en75xx_le96xx_fw_free(&slic->fw);
err_pcm:
	en75xx_pcm_put(slic->pcm);
	return ret;
}

static void le9642_remove_common(struct le9642_slic *slic)
{
	unsigned int i;

	cancel_delayed_work_sync(&slic->tick_work);

	for (i = 0; i < slic->n_lines; i++) {
		struct le9642_line *line = &slic->line[i];

		if (line->voice)
			en75xx_voice_unregister_line(line->voice);
		mutex_lock(&slic->lock);
		le9642_set_state(slic, line, VP886_SS_DISCONNECT, false, false);
		mutex_unlock(&slic->lock);
	}

	en75xx_le96xx_fw_free(&slic->fw);
	en75xx_pcm_put(slic->pcm);
}

/* ------------------------------------------------------------------ */
/* ZSI platform_driver                                                 */
/* ------------------------------------------------------------------ */

static int le9642_platform_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct le9642_slic *slic;
	int ret;

	slic = devm_kzalloc(dev, sizeof(*slic), GFP_KERNEL);
	if (!slic)
		return -ENOMEM;

	slic->chip = of_device_get_match_data(dev);
	slic->zsi = en75xx_zsi_get(dev, "airoha,zsi");
	if (IS_ERR(slic->zsi))
		return dev_err_probe(dev, PTR_ERR(slic->zsi),
				     "no ZSI transport\n");

	ret = le9642_probe_common(dev, slic);
	if (ret) {
		en75xx_zsi_put(slic->zsi);
		return ret;
	}

	platform_set_drvdata(pdev, slic);
	return 0;
}

static void le9642_platform_remove(struct platform_device *pdev)
{
	struct le9642_slic *slic = platform_get_drvdata(pdev);

	le9642_remove_common(slic);
	en75xx_zsi_put(slic->zsi);
}

/* ------------------------------------------------------------------ */
/* Plain SPI spi_driver                                                */
/* ------------------------------------------------------------------ */

static int le9642_spi_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct le9642_slic *slic;
	const struct spi_device_id *id;
	int ret;

	spi->bits_per_word = 8;
	ret = spi_setup(spi);
	if (ret)
		return ret;

	slic = devm_kzalloc(dev, sizeof(*slic), GFP_KERNEL);
	if (!slic)
		return -ENOMEM;

	slic->spi = spi;
	slic->chip = of_device_get_match_data(dev);
	if (!slic->chip) {
		id = spi_get_device_id(spi);
		if (id && id->driver_data)
			slic->chip = (const struct le96xx_chip_info *)id->driver_data;
	}

	slic->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(slic->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(slic->reset_gpio),
				     "cannot get reset GPIO\n");

	ret = le9642_probe_common(dev, slic);
	if (ret)
		return ret;

	spi_set_drvdata(spi, slic);
	return 0;
}

static void le9642_spi_remove(struct spi_device *spi)
{
	struct le9642_slic *slic = spi_get_drvdata(spi);

	le9642_remove_common(slic);
}

static const struct of_device_id le9642_of_match[] = {
	{ .compatible = "microsemi,le9622",  .data = &chip_le9622  },
	{ .compatible = "microchip,le9622",  .data = &chip_le9622  },
	{ .compatible = "microsemi,le9641",  .data = &chip_le9641  },
	{ .compatible = "microchip,le9641",  .data = &chip_le9641  },
	{ .compatible = "microsemi,le9642",  .data = &chip_le9642  },
	{ .compatible = "microchip,le9642",  .data = &chip_le9642  },
	{ .compatible = "microsemi,le9651",  .data = &chip_le9651  },
	{ .compatible = "microchip,le9651",  .data = &chip_le9651  },
	{ .compatible = "microsemi,le9652",  .data = &chip_le9652  },
	{ .compatible = "microchip,le9652",  .data = &chip_le9652  },
	{ .compatible = "microsemi,le9662",  .data = &chip_le9662  },
	{ .compatible = "microchip,le9662",  .data = &chip_le9662  },
	{ .compatible = "microsemi,zl88601", .data = &chip_zl88601 },
	{ .compatible = "microchip,zl88601", .data = &chip_zl88601 },
	{ .compatible = "zarlink,zl88601",   .data = &chip_zl88601 },
	{ .compatible = "microsemi,zl88801", .data = &chip_zl88801 },
	{ .compatible = "microchip,zl88801", .data = &chip_zl88801 },
	{ .compatible = "zarlink,zl88801",   .data = &chip_zl88801 },
	{ }
};
MODULE_DEVICE_TABLE(of, le9642_of_match);

static const struct spi_device_id le9642_spi_ids[] = {
	{ "le9622",  (kernel_ulong_t)&chip_le9622  },
	{ "le9641",  (kernel_ulong_t)&chip_le9641  },
	{ "le9642",  (kernel_ulong_t)&chip_le9642  },
	{ "le9651",  (kernel_ulong_t)&chip_le9651  },
	{ "le9652",  (kernel_ulong_t)&chip_le9652  },
	{ "le9662",  (kernel_ulong_t)&chip_le9662  },
	{ "zl88601", (kernel_ulong_t)&chip_zl88601 },
	{ "zl88801", (kernel_ulong_t)&chip_zl88801 },
	{ }
};
MODULE_DEVICE_TABLE(spi, le9642_spi_ids);

static struct platform_driver le9642_platform_driver = {
	.probe = le9642_platform_probe,
	.remove = le9642_platform_remove,
	.driver = {
		.name = "en75xx-slic-le9642",
		.of_match_table = le9642_of_match,
	},
};

static struct spi_driver le9642_spi_driver = {
	.probe = le9642_spi_probe,
	.remove = le9642_spi_remove,
	.id_table = le9642_spi_ids,
	.driver = {
		.name = "en75xx-slic-le9642-spi",
		.of_match_table = le9642_of_match,
	},
};

static int __init le9642_init(void)
{
	int ret;

	ret = platform_driver_register(&le9642_platform_driver);
	if (ret)
		return ret;

	ret = spi_register_driver(&le9642_spi_driver);
	if (ret) {
		platform_driver_unregister(&le9642_platform_driver);
		return ret;
	}

	return 0;
}

static void __exit le9642_exit(void)
{
	spi_unregister_driver(&le9642_spi_driver);
	platform_driver_unregister(&le9642_platform_driver);
}

module_init(le9642_init);
module_exit(le9642_exit);

MODULE_DESCRIPTION("Zarlink/Microsemi VE886 (Le96xx/ZL88xxx) FXS over ZSI/SPI on EcoNet EN75xx");
MODULE_LICENSE("GPL");
