// SPDX-License-Identifier: GPL-2.0
/*
 * Pure GPL-2.0 Silicon Labs / Skyworks ProSLIC FXS driver for EcoNet/Airoha
 * EN75xx voice hardware.
 *
 * Supports all five 1-channel and 2-channel ProSLIC families:
 *   - Si3217x (1-ch, Rev B / Rev C)
 *   - Si3218x (1-ch)
 *   - Si3219x (1-ch, ISI over en75xx-isi-spi)
 *   - Si3226x (2-ch)
 *   - Si3228x (2-ch)
 *
 * All vendor-derived DSP patches and board/BOM electrical presets are kept
 * outside the kernel tree and loaded via request_firmware() at probe time:
 *   - en75xx/proslic/<chipset>_<rev>_<bom>.fw   (DSP patch, PROSLICP v2)
 *   - en75xx/proslic/<chipset>_<bom>_cfg.fw     (electrical config, PROSLICC v1)
 *
 * Interface note: Si32192/Si32193 are ISI parts whose control channel is
 * multiplexed over the PCM bus by en75xx-isi-spi (exposed as a spi_controller),
 * while Si3217x/Si3218x/Si3226x/Si3228x sit on a standard SPI controller. This
 * driver issues ordinary spi_write()/spi_write_then_read() transactions and
 * works on both.
 */
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/fixp-arith.h>
#include <linux/gpio/consumer.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/spi/spi.h>
#include <linux/workqueue.h>

#include "../include/en75xx_voice.h"
#include "en75xx_proslic_fw.h"
#include "en75xx_proslic_regs.h"

#define PROSLIC_MAX_CHANS		2
#define PROSLIC_RAM_HIGH(addr)		(((addr) >> 3) & 0xe0)
#define PROSLIC_RAM_WAIT_TRIES		100

/*
 * PCM timeslot fine adjustment, in PCLK bits.
 *
 * The ProSLIC's PCMTX/PCMRX registers hold the number of PCLK cycles to wait
 * after frame sync, while the EN75xx PCM engine's timeslot table gives the bit
 * position where data starts. They differ by exactly one PCLK cycle.
 */
#define PROSLIC_PCM_SLOT_SKEW		1

/* Hardware dual-oscillator tone generator constants */
#define PROSLIC_TONE_MAX_HZ		3400
#define PROSLIC_TONE_TWOPI		256000
#define PROSLIC_TONE_AMP_0DBM		46684600

enum proslic_family {
	PROSLIC_FAMILY_SI3219X = 0,
	PROSLIC_FAMILY_SI3218X = 1,
	PROSLIC_FAMILY_SI3217X = 2,
	PROSLIC_FAMILY_SI3226X = 3,
	PROSLIC_FAMILY_SI3228X = 4,
};

struct proslic_chip_info {
	enum proslic_family family;
	const char *chipset;
	const char *default_name;
	const char *default_bom;
	u8 max_channels;
};

static const struct proslic_chip_info proslic_info_si3217x = {
	.family = PROSLIC_FAMILY_SI3217X,
	.chipset = "si3217x",
	.default_name = "Si32176",
	.default_bom = "fb",
	.max_channels = 1,
};

static const struct proslic_chip_info proslic_info_si3218x = {
	.family = PROSLIC_FAMILY_SI3218X,
	.chipset = "si3218x",
	.default_name = "Si32184",
	.default_bom = "lcqc",
	.max_channels = 1,
};

static const struct proslic_chip_info proslic_info_si3219x = {
	.family = PROSLIC_FAMILY_SI3219X,
	.chipset = "si3219x",
	.default_name = "Si32192",
	.default_bom = "lcqc",
	.max_channels = 1,
};

static const struct proslic_chip_info proslic_info_si3226x = {
	.family = PROSLIC_FAMILY_SI3226X,
	.chipset = "si3226x",
	.default_name = "Si32260",
	.default_bom = "fb",
	.max_channels = 2,
};

static const struct proslic_chip_info proslic_info_si3228x = {
	.family = PROSLIC_FAMILY_SI3228X,
	.chipset = "si3228x",
	.default_name = "Si32284",
	.default_bom = "lcqc",
	.max_channels = 2,
};

static char *bom = "";
module_param(bom, charp, 0444);
MODULE_PARM_DESC(bom, "ProSLIC BOM variant override (empty = family default)");

static DEFINE_MUTEX(si3219x_devices_lock);
static LIST_HEAD(si3219x_devices);

struct en75xx_si3219x;

struct en75xx_proslic_chan {
	struct en75xx_si3219x *slic;
	u8 hw_chan;
	struct mutex linefeed_lock;
	struct en75xx_voice_line *voice_line;
	struct delayed_work hook_work;
	struct delayed_work ring_work;
	unsigned int pcm_channel;
	unsigned int pcm_slot;
	unsigned int line;
	unsigned int ring_on_ms;
	unsigned int ring_off_ms;
	u32 fault_flags;
	bool ring_enabled;
	bool ring_phase;
	bool last_hook;
};

struct en75xx_si3219x {
	struct spi_device *spi;
	struct gpio_desc *reset_gpio;
	struct mutex io_lock;
	struct mutex ram_lock;
	struct list_head node;
	const struct proslic_chip_info *chip_info;
	const char *part_name;
	const char *bom_name;
	u8 chip_part;
	u8 chip_rev;
	u8 n_channels;
	bool dcdc_polarity_invert;
	struct en75xx_proslic_fw fw;
	struct en75xx_proslic_cfg cfg;
	struct en75xx_pcm *pcm;
	struct en75xx_proslic_chan ch[PROSLIC_MAX_CHANS];
	bool init_attempted;
};

static const u8 si3219x_chan_addr[32] = {
	0x00, 0x10, 0x08, 0x18, 0x04, 0x14, 0x0c, 0x1c,
	0x02, 0x12, 0x0a, 0x1a, 0x06, 0x16, 0x0e, 0x1e,
	0x01, 0x11, 0x09, 0x19, 0x05, 0x15, 0x0d, 0x1d,
	0x03, 0x13, 0x0b, 0x1b, 0x07, 0x17, 0x0f, 0x1f,
};

static bool proslic_is_dual(const struct en75xx_si3219x *slic)
{
	return slic->chip_info->family == PROSLIC_FAMILY_SI3226X ||
	       slic->chip_info->family == PROSLIC_FAMILY_SI3228X;
}

static bool proslic_is_17x_revb(const struct en75xx_si3219x *slic)
{
	return slic->chip_info->family == PROSLIC_FAMILY_SI3217X &&
	       slic->chip_rev == PROSLIC_17X_REV_B;
}

static enum proslic_bat_rail proslic_bat_rail(const struct en75xx_si3219x *slic)
{
	return (enum proslic_bat_rail)((slic->cfg.flags &
					PROSLIC_CFG_FLAG_BAT_MASK) >>
				       PROSLIC_CFG_FLAG_BAT_SHIFT);
}

static void si3219x_set_reset(struct en75xx_si3219x *slic, bool in_reset)
{
	if (!slic->reset_gpio)
		return;
	gpiod_set_value_cansleep(slic->reset_gpio, in_reset ? 1 : 0);
}

static void si3219x_hw_reset(struct en75xx_si3219x *slic)
{
	si3219x_set_reset(slic, true);
	msleep(250);
	si3219x_set_reset(slic, false);
	msleep(250);
}

static int si3219x_write_reg(struct en75xx_si3219x *slic, u8 channel,
			     u8 reg, u8 data)
{
	u8 tx[3];
	int ret;

	if (channel == PROSLIC_CHAN_BCAST)
		tx[0] = PROSLIC_CW_BCAST | PROSLIC_CW_WR;
	else if (channel < ARRAY_SIZE(si3219x_chan_addr))
		tx[0] = PROSLIC_CW_WR | si3219x_chan_addr[channel];
	else
		return -EINVAL;
	tx[1] = reg;
	tx[2] = data;

	mutex_lock(&slic->io_lock);
	ret = spi_write(slic->spi, tx, sizeof(tx));
	mutex_unlock(&slic->io_lock);
	return ret ? -EIO : 0;
}

static int si3219x_read_reg_checked(struct en75xx_si3219x *slic,
				    u8 channel, u8 reg)
{
	u8 tx[2], rx;
	int ret;

	if (channel >= ARRAY_SIZE(si3219x_chan_addr))
		return -EINVAL;
	tx[0] = PROSLIC_CW_RD | si3219x_chan_addr[channel];
	tx[1] = reg;

	mutex_lock(&slic->io_lock);
	ret = spi_write_then_read(slic->spi, tx, sizeof(tx), &rx, 1);
	mutex_unlock(&slic->io_lock);
	return ret ? ret : rx;
}

static int si3219x_wait_ram(struct en75xx_si3219x *slic, u8 channel)
{
	unsigned int tries = PROSLIC_RAM_WAIT_TRIES;
	int val;

	while (tries--) {
		val = si3219x_read_reg_checked(slic, channel,
					       PROSLIC_REG_RAM_WAIT);
		if (val < 0)
			return val;
		if (!(val & 1))
			return 0;
		usleep_range(1000, 2000);
	}
	return -ETIMEDOUT;
}

static int si3219x_write_ram(struct en75xx_si3219x *slic, u8 channel,
			     u16 addr, u32 data)
{
	u32 value = data;
	int ret;

	mutex_lock(&slic->ram_lock);
	ret = si3219x_wait_ram(slic, channel);
	if (ret)
		goto out;

	ret = si3219x_write_reg(slic, channel, PROSLIC_REG_RAM_ADDR_HI,
				PROSLIC_RAM_HIGH(addr));
	if (ret)
		goto out;
	ret = si3219x_write_reg(slic, channel, PROSLIC_REG_RAM_DATA_B0,
				(u8)(value << 3));
	if (ret)
		goto out;
	value >>= 5;
	ret = si3219x_write_reg(slic, channel, PROSLIC_REG_RAM_DATA_B1,
				value & 0xff);
	if (ret)
		goto out;
	value >>= 8;
	ret = si3219x_write_reg(slic, channel, PROSLIC_REG_RAM_DATA_B2,
				value & 0xff);
	if (ret)
		goto out;
	value >>= 8;
	ret = si3219x_write_reg(slic, channel, PROSLIC_REG_RAM_DATA_B3,
				value & 0xff);
	if (ret)
		goto out;
	ret = si3219x_write_reg(slic, channel, PROSLIC_REG_RAM_ADDR_LO,
				addr & 0xff);
	if (ret)
		goto out;

	ret = si3219x_wait_ram(slic, channel);
out:
	mutex_unlock(&slic->ram_lock);
	return ret;
}

static int si3219x_read_ram(struct en75xx_si3219x *slic, u8 channel,
			    u16 addr, u32 *out_val)
{
	int b0, b1, b2, b3, ret;
	u32 data;

	mutex_lock(&slic->ram_lock);
	ret = si3219x_wait_ram(slic, channel);
	if (ret)
		goto out;
	ret = si3219x_write_reg(slic, channel, PROSLIC_REG_RAM_ADDR_HI,
				PROSLIC_RAM_HIGH(addr));
	if (ret)
		goto out;
	ret = si3219x_write_reg(slic, channel, PROSLIC_REG_RAM_ADDR_LO,
				addr & 0xff);
	if (ret)
		goto out;
	ret = si3219x_wait_ram(slic, channel);
	if (ret)
		goto out;

	b3 = si3219x_read_reg_checked(slic, channel, PROSLIC_REG_RAM_DATA_B3);
	b2 = si3219x_read_reg_checked(slic, channel, PROSLIC_REG_RAM_DATA_B2);
	b1 = si3219x_read_reg_checked(slic, channel, PROSLIC_REG_RAM_DATA_B1);
	b0 = si3219x_read_reg_checked(slic, channel, PROSLIC_REG_RAM_DATA_B0);
	if (b3 < 0 || b2 < 0 || b1 < 0 || b0 < 0) {
		ret = -EIO;
		goto out;
	}
	data = ((u32)b3 << 24) | ((u32)b2 << 16) | ((u32)b1 << 8) | (u32)b0;
	*out_val = data >> 3;
	ret = 0;
out:
	mutex_unlock(&slic->ram_lock);
	return ret;
}

static s32 si3219x_sign_extend_29(u32 val)
{
	if (val & PROSLIC_RAM_SIGN_BIT)
		val |= PROSLIC_RAM_SIGN_EXT;
	return (s32)val;
}

static int si3219x_write_ram_table(struct en75xx_si3219x *slic, u8 channel,
				   const struct proslic_ram_pair *pairs,
				   unsigned int count)
{
	unsigned int i;
	int ret;

	for (i = 0; i < count; i++) {
		ret = si3219x_write_ram(slic, channel, pairs[i].addr,
					pairs[i].val);
		if (ret)
			return ret;
	}
	return 0;
}

/*
 * 10^(gain_db/20) in Q30, for whole dB in [-49..+9].
 * Used by both the dual-oscillator tone generator and audio gain scaling.
 */
static u32 si3219x_db_to_gain_q30(int db)
{
	static const u32 neg_10db[5] = {
		0x40000000, 0x143d1362, 0x06666666, 0x02061b8a, 0x00a3d70a,
	};
	static const u32 neg_1db[10] = {
		0x40000000, 0x390a4160, 0x32d64618, 0x2d4efbd6, 0x28619aea,
		0x23fd6678, 0x2013739e, 0x1c9676c7, 0x197a967f, 0x16b54338,
	};
	static const u32 pos_1db[10] = {
		0x40000000, 0x47cf267e, 0x50923be3, 0x5a6703df, 0x656ee3db,
		0x71cf5471, 0x7fb260ed, 0x8f473517, 0xa0c2bf16, 0xb46061b0,
	};

	if (db >= 0)
		return pos_1db[clamp(db, 0, 9)];

	db = -clamp(db, -49, 0);
	return (u32)(((u64)neg_10db[db / 10] * neg_1db[db % 10]) >> 30);
}

static u32 si3219x_scale_u29(u32 val, u32 scale_q30)
{
	return (u32)(((u64)(val & PROSLIC_RAM_MASK) * scale_q30) >> 30) &
	       PROSLIC_RAM_MASK;
}

static u32 si3219x_scale_s29(u32 val, u32 scale_q30)
{
	s64 s = si3219x_sign_extend_29(val);

	s = (s * (s64)scale_q30) >> 30;
	return (u32)s & PROSLIC_RAM_MASK;
}

/*
 * ProSLIC Audio Gain Architecture:
 * - rxgain_db: Analog DAC earpiece gain offset in dB (-30..+9).
 * - txgain_db: Analog ADC mic gain offset in dB (-30..+9, default -10).
 * - rx_acgain / tx_acgain: Optional raw RAM 545/906 and 544 override
 *   (0 = disabled, use calculated dB gain).
 */
static int rxgain_db = -6;
static int txgain_db = -10;
static u32 rx_acgain = 0x04000000;
static u32 tx_acgain;

static int si3219x_set_path_gain(struct en75xx_proslic_chan *ch, int gain_db,
				 bool is_tx)
{
	struct en75xx_si3219x *slic = ch->slic;
	const struct proslic_cfg_impedance *imp = &slic->cfg.impedance;
	u8 hw = ch->hw_chan;
	int gain_pga, gain_eq;
	u32 pga_q30, eq_q30, acgain;
	u32 eq[4];
	int i, ret;

	gain_db = clamp(gain_db, PROSLIC_GAIN_MIN_DB, PROSLIC_GAIN_EXT_MAX_DB);
	if (gain_db == 0) {
		gain_pga = 0;
		gain_eq = 0;
	} else if (gain_db > PROSLIC_GAIN_MAX_DB) {
		if (is_tx) {
			gain_pga = PROSLIC_GAIN_MAX_DB;
			gain_eq = gain_db - PROSLIC_GAIN_MAX_DB;
		} else {
			gain_pga = gain_db - PROSLIC_GAIN_MAX_DB;
			gain_eq = PROSLIC_GAIN_MAX_DB;
		}
	} else if (gain_db > 0) {
		gain_pga = is_tx ? gain_db : 0;
		gain_eq = is_tx ? 0 : gain_db;
	} else {
		gain_pga = is_tx ? 0 : gain_db;
		gain_eq = is_tx ? gain_db : 0;
	}

	pga_q30 = si3219x_db_to_gain_q30(gain_pga);
	eq_q30 = si3219x_db_to_gain_q30(gain_eq);

	if (is_tx) {
		acgain = si3219x_scale_u29(imp->txgain, pga_q30);
		for (i = 0; i < 4; i++)
			eq[i] = si3219x_scale_s29(imp->txaceq[i], eq_q30);

		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_TXACGAIN, acgain);
		for (i = 0; !ret && i < 4; i++)
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_TXACEQ_C0 + i,
						eq[i]);
	} else {
		acgain = si3219x_scale_u29(imp->rxgain, pga_q30);
		for (i = 0; i < 4; i++)
			eq[i] = si3219x_scale_s29(imp->rxaceq[i], eq_q30);

		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_RXACGAIN_SAVE,
					acgain);
		if (!ret)
			ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_RXACGAIN,
						acgain);
		for (i = 0; !ret && i < 4; i++)
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_RXACEQ_C0 + i,
						eq[i]);
	}
	return ret;
}

static int si3219x_apply_chan_gains(struct en75xx_proslic_chan *ch)
{
	struct en75xx_si3219x *slic = ch->slic;
	u8 hw = ch->hw_chan;
	int ret;

	ret = si3219x_set_path_gain(ch, txgain_db, true);
	if (ret)
		return ret;
	ret = si3219x_set_path_gain(ch, rxgain_db, false);
	if (ret)
		return ret;
	if (tx_acgain) {
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_TXACGAIN,
					tx_acgain);
		if (ret)
			return ret;
	}
	if (rx_acgain) {
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_RXACGAIN,
					rx_acgain);
		if (ret)
			return ret;
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_RXACGAIN_SAVE,
					rx_acgain);
		if (ret)
			return ret;
	}
	return 0;
}

/* Caller holds si3219x_devices_lock. */
static int si3219x_apply_gains(struct en75xx_si3219x *slic)
{
	unsigned int i;
	int ret;

	for (i = 0; i < slic->n_channels; i++) {
		ret = si3219x_apply_chan_gains(&slic->ch[i]);
		if (ret)
			return ret;
	}
	return 0;
}

static int param_set_gain(const char *val, const struct kernel_param *kp)
{
	struct en75xx_si3219x *slic;
	bool raw = kp->arg == &rx_acgain || kp->arg == &tx_acgain;
	u32 raw_value = 0, old_raw = 0;
	int value = 0, old_value = 0, ret;

	if (raw) {
		ret = kstrtouint(val, 0, &raw_value);
		if (ret)
			return ret;
		if (raw_value > 0x0fffffff)
			return -ERANGE;
	} else {
		ret = kstrtoint(val, 0, &value);
		if (ret)
			return ret;
		if (value < PROSLIC_GAIN_MIN_DB ||
		    value > PROSLIC_GAIN_EXT_MAX_DB)
			return -ERANGE;
	}

	mutex_lock(&si3219x_devices_lock);
	if (raw) {
		old_raw = *(u32 *)kp->arg;
		*(u32 *)kp->arg = raw_value;
	} else {
		old_value = *(int *)kp->arg;
		*(int *)kp->arg = value;
	}
	ret = 0;
	list_for_each_entry(slic, &si3219x_devices, node) {
		ret = si3219x_apply_gains(slic);
		if (ret)
			break;
	}
	if (ret) {
		if (raw)
			*(u32 *)kp->arg = old_raw;
		else
			*(int *)kp->arg = old_value;
		list_for_each_entry(slic, &si3219x_devices, node) {
			if (si3219x_apply_gains(slic))
				dev_err(&slic->spi->dev,
					"cannot restore audio gains\n");
		}
	}
	mutex_unlock(&si3219x_devices_lock);
	return ret;
}

static const struct kernel_param_ops gain_db_ops = {
	.set = param_set_gain,
	.get = param_get_int,
};
static const struct kernel_param_ops gain_raw_ops = {
	.set = param_set_gain,
	.get = param_get_uint,
};
module_param_cb(rxgain_db, &gain_db_ops, &rxgain_db, 0644);
MODULE_PARM_DESC(rxgain_db, "RX gain in dB (-30..9); raw override takes precedence");
module_param_cb(txgain_db, &gain_db_ops, &txgain_db, 0644);
MODULE_PARM_DESC(txgain_db, "TX gain in dB (-30..9, default -10); raw override takes precedence");
module_param_cb(rx_acgain, &gain_raw_ops, &rx_acgain, 0644);
MODULE_PARM_DESC(rx_acgain, "Raw RX gain override (0 restores calculated RX gain)");
module_param_cb(tx_acgain, &gain_raw_ops, &tx_acgain, 0644);
MODULE_PARM_DESC(tx_acgain, "Raw TX gain override (0 restores calculated TX gain)");

static int capture_slot_adj;
static int playback_slot_adj;

static int si3219x_pcm_timeslot_setup(struct en75xx_si3219x *slic, u8 hw_chan,
				      u16 rxcount, u16 txcount)
{
	int val, ret;

	ret = si3219x_write_reg(slic, hw_chan, PROSLIC_REG_PCMTXLO,
				txcount & 0xff);
	if (ret)
		return ret;

	val = si3219x_read_reg_checked(slic, hw_chan, PROSLIC_REG_PCMTXHI);
	if (val < 0)
		return val;
	val = (val & PROSLIC_PCMTXHI_EDGE) |
	      ((txcount >> 8) & PROSLIC_PCMTXHI_SLOT_MASK);
	ret = si3219x_write_reg(slic, hw_chan, PROSLIC_REG_PCMTXHI, val);
	if (ret)
		return ret;

	ret = si3219x_write_reg(slic, hw_chan, PROSLIC_REG_PCMRXLO,
				rxcount & 0xff);
	if (ret)
		return ret;

	val = si3219x_read_reg_checked(slic, hw_chan, PROSLIC_REG_PCMRXHI);
	if (val < 0)
		return val;
	val = (val & ~PROSLIC_PCMRXHI_SLOT_MASK) |
	      ((rxcount >> 8) & PROSLIC_PCMRXHI_SLOT_MASK);
	return si3219x_write_reg(slic, hw_chan, PROSLIC_REG_PCMRXHI, val);
}

static int si3219x_apply_chan_timeslots(struct en75xx_proslic_chan *ch)
{
	int base = (int)ch->pcm_slot + PROSLIC_PCM_SLOT_SKEW;
	int tx = base + capture_slot_adj;
	int rx = base + playback_slot_adj;

	if (tx < 0 || rx < 0 || tx > 0x3ff || rx > 0x3ff)
		return -EINVAL;

	return si3219x_pcm_timeslot_setup(ch->slic, ch->hw_chan, rx, tx);
}

static int si3219x_apply_timeslots(struct en75xx_si3219x *slic)
{
	unsigned int i;
	int ret;

	for (i = 0; i < slic->n_channels; i++) {
		ret = si3219x_apply_chan_timeslots(&slic->ch[i]);
		if (ret)
			return ret;
	}
	return 0;
}

static int param_set_slot_adj(const char *val, const struct kernel_param *kp)
{
	struct en75xx_si3219x *slic;
	int value, old, ret = kstrtoint(val, 0, &value);

	if (ret)
		return ret;
	if (value < -1023 || value > 1023)
		return -ERANGE;
	mutex_lock(&si3219x_devices_lock);
	old = *(int *)kp->arg;
	*(int *)kp->arg = value;
	list_for_each_entry(slic, &si3219x_devices, node) {
		ret = si3219x_apply_timeslots(slic);
		if (ret)
			break;
	}
	if (ret) {
		*(int *)kp->arg = old;
		list_for_each_entry(slic, &si3219x_devices, node) {
			if (si3219x_apply_timeslots(slic))
				dev_err(&slic->spi->dev,
					"cannot restore PCM timeslots\n");
		}
	}
	mutex_unlock(&si3219x_devices_lock);
	return ret;
}

static const struct kernel_param_ops slot_adj_ops = {
	.set = param_set_slot_adj,
	.get = param_get_int,
};

module_param_cb(capture_slot_adj, &slot_adj_ops, &capture_slot_adj, 0644);
MODULE_PARM_DESC(capture_slot_adj, "PCLK-bit offset applied to capture (ProSLIC TX) timeslot");
module_param_cb(playback_slot_adj, &slot_adj_ops, &playback_slot_adj, 0644);
MODULE_PARM_DESC(playback_slot_adj, "PCLK-bit offset applied to playback (ProSLIC RX) timeslot");

static int en75xx_si3219x_get_hook(void *priv)
{
	struct en75xx_proslic_chan *ch = priv;
	int status;

	status = si3219x_read_reg_checked(ch->slic, ch->hw_chan,
					  PROSLIC_REG_LCRRTP);
	return status < 0 ? status : !!(status & PROSLIC_LCRRTP_LCR);
}

static int si3219x_set_linefeed(struct en75xx_proslic_chan *ch, u8 lf)
{
	struct en75xx_si3219x *slic = ch->slic;
	u8 hw = ch->hw_chan;
	u8 irqen1 = slic->cfg.general.irqen1;
	int state, autord, irq, ret, restore;

	mutex_lock(&ch->linefeed_lock);
	if (lf == PROSLIC_LF_RINGING) {
		state = si3219x_read_reg_checked(slic, hw,
						 PROSLIC_REG_LINEFEED);
		if (state < 0) {
			ret = state;
			goto out;
		}
		if ((state & 0xf) == PROSLIC_LF_RINGING) {
			ret = 0;
			goto out;
		}
		if (irqen1 & PROSLIC_IRQEN1_VBAT) {
			irq = si3219x_read_reg_checked(slic, hw,
						       PROSLIC_REG_IRQEN1);
			if (irq < 0) {
				ret = irq;
				goto out;
			}
			if (si3219x_write_reg(slic, hw, PROSLIC_REG_IRQEN1,
					      irq & ~PROSLIC_IRQEN1_VBAT)) {
				ret = -EIO;
				goto out;
			}
		}
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_LINEFEED, lf);
		goto out;
	}

	autord = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_AUTORD);
	if (autord < 0) {
		ret = autord;
		goto out;
	}
	ret = -EIO;
	if (si3219x_write_reg(slic, hw, PROSLIC_REG_AUTORD,
			      autord & ~PROSLIC_AUTORD_TRACK_EN))
		goto restore_autord;

	state = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_LINEFEED);
	if (state < 0) {
		ret = state;
	} else if ((state & 0xf0) == (PROSLIC_LF_RINGING << 4) &&
		   (state & 0xf) != PROSLIC_LF_RINGING) {
		/* Hardware is still exiting ringing; caller should retry. */
		ret = -EAGAIN;
	} else {
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_LINEFEED, lf);
	}

restore_autord:
	restore = si3219x_write_reg(slic, hw, PROSLIC_REG_AUTORD, autord);
	if (!ret && restore)
		ret = -EIO;
	if (ret != -EAGAIN && (irqen1 & PROSLIC_IRQEN1_VBAT)) {
		restore = si3219x_write_reg(slic, hw, PROSLIC_REG_IRQEN1,
					    irqen1);
		if (!ret && restore)
			ret = -EIO;
	}
out:
	mutex_unlock(&ch->linefeed_lock);
	return ret;
}

static int en75xx_si3219x_set_linefeed(void *priv,
				       enum en75xx_voice_linefeed state)
{
	struct en75xx_proslic_chan *ch = priv;
	u8 lf;

	switch (state) {
	case EN75XX_VOICE_LINEFEED_OPEN:
		lf = PROSLIC_LF_OPEN;
		break;
	case EN75XX_VOICE_LINEFEED_STANDBY:
	case EN75XX_VOICE_LINEFEED_OHT:
		lf = PROSLIC_LF_FWD_OHT;
		break;
	case EN75XX_VOICE_LINEFEED_ACTIVE:
		lf = PROSLIC_LF_FWD_ACTIVE;
		break;
	case EN75XX_VOICE_LINEFEED_REVERSE:
		lf = PROSLIC_LF_REV_ACTIVE;
		break;
	case EN75XX_VOICE_LINEFEED_REV_OHT:
		lf = PROSLIC_LF_REV_OHT;
		break;
	default:
		return -EINVAL;
	}
	return si3219x_set_linefeed(ch, lf);
}

static void en75xx_si3219x_ring_work(struct work_struct *work)
{
	struct en75xx_proslic_chan *ch = container_of(to_delayed_work(work),
		struct en75xx_proslic_chan, ring_work);
	bool next_phase;
	unsigned int delay;
	int ret;

	if (!READ_ONCE(ch->ring_enabled))
		return;

	next_phase = !ch->ring_phase;
	if (next_phase) {
		ret = si3219x_set_linefeed(ch, PROSLIC_LF_RINGING);
		delay = ch->ring_on_ms;
	} else {
		ret = si3219x_set_linefeed(ch, PROSLIC_LF_FWD_ACTIVE);
		delay = ch->ring_off_ms;
	}
	if (ret) {
		dev_warn_ratelimited(&ch->slic->spi->dev,
				     "ch%u ring cadence transition failed: %d\n",
				     ch->hw_chan, ret);
		delay = 20;
	} else {
		ch->ring_phase = next_phase;
	}
	mod_delayed_work(system_wq, &ch->ring_work,
			 max_t(unsigned long, 1, msecs_to_jiffies(delay)));
}

static int en75xx_si3219x_ring(void *priv, bool enable, unsigned int on_ms,
			       unsigned int off_ms)
{
	struct en75xx_proslic_chan *ch = priv;
	int ret;

	WRITE_ONCE(ch->ring_enabled, false);
	cancel_delayed_work_sync(&ch->ring_work);
	if (!enable) {
		ret = si3219x_set_linefeed(ch, PROSLIC_LF_FWD_ACTIVE);
		if (ret)
			return ret;
		ch->ring_phase = false;
		return 0;
	}

	ret = si3219x_set_linefeed(ch, PROSLIC_LF_RINGING);
	if (ret)
		return ret;
	ch->ring_phase = true;

	/* Continuous ringing: libudsp drives cadence in software. */
	if (on_ms == 0 && off_ms == 0)
		return 0;

	ch->ring_on_ms = on_ms ? on_ms : 1000;
	ch->ring_off_ms = off_ms ? off_ms : 4000;
	WRITE_ONCE(ch->ring_enabled, true);
	mod_delayed_work(system_wq, &ch->ring_work,
			 msecs_to_jiffies(ch->ring_on_ms));
	return 0;
}

/*
 * Hardware dual-oscillator tone generation.
 *
 *	OSCxFREQ = cos(2*pi*f/8000) * 2^27, 29-bit two's complement rounded to 2^16
 *	OSCxAMP  = 46684600 * 10^(level/20) * tan(pi*f/8000), rounded to 2^12
 *	OxTA/OxTI = on/off time in 125 us ticks
 */
static u8 tone_omode = 0x22;
module_param(tone_omode, byte, 0444);
MODULE_PARM_DESC(tone_omode, "OMODE tone routing (0x22 line only, 0x66 line + PCM TX)");

static u32 si3219x_osc_freq(unsigned int hz)
{
	s32 c = fixp_cos32_rad(hz * 32, PROSLIC_TONE_TWOPI);

	return (u32)(DIV_ROUND_CLOSEST(c / 16, 65536) * 65536) &
	       PROSLIC_RAM_MASK;
}

static u32 si3219x_osc_amp(unsigned int hz, int level_dbm)
{
	u32 sin_half = fixp_sin32_rad(hz * 16, PROSLIC_TONE_TWOPI);
	u32 cos_half = fixp_cos32_rad(hz * 16, PROSLIC_TONE_TWOPI);
	u64 amp;

	amp = ((u64)PROSLIC_TONE_AMP_0DBM *
	       si3219x_db_to_gain_q30(level_dbm)) >> 30;
	amp *= sin_half;
	do_div(amp, cos_half);

	return (DIV_ROUND_CLOSEST((u32)amp, 4096) * 4096) & PROSLIC_RAM_MASK;
}

static u16 si3219x_tone_ticks(unsigned int ms)
{
	return min_t(unsigned int, ms, 8191) * 8;
}

static int si3219x_tone_stop(struct en75xx_proslic_chan *ch)
{
	int ocon = si3219x_read_reg_checked(ch->slic, ch->hw_chan,
					    PROSLIC_REG_OCON);

	if (ocon < 0)
		return ocon;
	return si3219x_write_reg(ch->slic, ch->hw_chan, PROSLIC_REG_OCON,
				 ocon & ~PROSLIC_OCON_ALL_MASK);
}

static int si3219x_tone_program_osc(struct en75xx_proslic_chan *ch,
				    unsigned int osc_idx, unsigned int hz,
				    int level_dbm, u16 on, u16 off)
{
	struct en75xx_si3219x *slic = ch->slic;
	u8 hw = ch->hw_chan;
	u16 freq_ram = osc_idx == 0 ? PROSLIC_RAM_OSC1FREQ : PROSLIC_RAM_OSC2FREQ;
	u16 amp_ram = osc_idx == 0 ? PROSLIC_RAM_OSC1AMP : PROSLIC_RAM_OSC2AMP;
	u16 phas_ram = osc_idx == 0 ? PROSLIC_RAM_OSC1PHAS : PROSLIC_RAM_OSC2PHAS;
	u8 talo_reg = osc_idx == 0 ? PROSLIC_REG_O1TALO : PROSLIC_REG_O2TALO;
	u32 freq = hz ? si3219x_osc_freq(hz) : 0;
	u32 amp = hz ? si3219x_osc_amp(hz, level_dbm) : 0;
	int ret;

	ret = si3219x_write_ram(slic, hw, freq_ram, freq);
	if (!ret)
		ret = si3219x_write_ram(slic, hw, amp_ram, amp);
	if (!ret)
		ret = si3219x_write_ram(slic, hw, phas_ram, 0);
	if (!ret)
		ret = si3219x_write_reg(slic, hw, talo_reg, on & 0xff);
	if (!ret)
		ret = si3219x_write_reg(slic, hw, talo_reg + 1, on >> 8);
	if (!ret)
		ret = si3219x_write_reg(slic, hw, talo_reg + 2, off & 0xff);
	if (!ret)
		ret = si3219x_write_reg(slic, hw, talo_reg + 3, off >> 8);
	return ret;
}

static int en75xx_si3219x_set_tone_unlocked(struct en75xx_proslic_chan *ch,
					    const struct en75xx_voice_tone *tone)
{
	struct en75xx_si3219x *slic = ch->slic;
	u8 hw = ch->hw_chan;
	u8 omode = 0, ocon_bits;
	u16 on, off;
	int ocon, ret;

	if (tone->freq1_hz > PROSLIC_TONE_MAX_HZ ||
	    tone->freq2_hz > PROSLIC_TONE_MAX_HZ ||
	    tone->level_dbm > 0 || tone->level_dbm < -49 ||
	    tone->on_ms > 8191 || tone->off_ms > 8191 || tone->reserved)
		return -EINVAL;

	ret = si3219x_tone_stop(ch);
	if (ret)
		return ret;

	if (!tone->freq1_hz && !tone->freq2_hz)
		return 0;

	on = si3219x_tone_ticks(tone->on_ms);
	off = si3219x_tone_ticks(tone->off_ms);

	ret = si3219x_tone_program_osc(ch, 0, tone->freq1_hz,
				       tone->level_dbm, on, off);
	if (ret)
		return ret;
	ret = si3219x_tone_program_osc(ch, 1, tone->freq2_hz,
				       tone->level_dbm, on, off);
	if (ret)
		return ret;

	if (tone->freq1_hz)
		omode |= tone_omode & 0x0f;
	if (tone->freq2_hz)
		omode |= tone_omode & 0xf0;

	ret = si3219x_write_reg(slic, hw, PROSLIC_REG_OMODE, omode);
	if (ret)
		return ret;

	ocon = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_OCON);
	if (ocon < 0)
		return ocon;

	ocon_bits = PROSLIC_OCON_OSC1_EN | PROSLIC_OCON_OSC2_EN;
	if (on != 0)
		ocon_bits |= PROSLIC_OCON_OSC1_TA_EN | PROSLIC_OCON_OSC1_TI_EN |
			     PROSLIC_OCON_OSC2_TA_EN | PROSLIC_OCON_OSC2_TI_EN;
	return si3219x_write_reg(slic, hw, PROSLIC_REG_OCON, ocon | ocon_bits);
}

static int en75xx_si3219x_set_tone(void *priv,
				   const struct en75xx_voice_tone *tone)
{
	struct en75xx_proslic_chan *ch = priv;
	int ret;

	mutex_lock(&si3219x_devices_lock);
	ret = en75xx_si3219x_set_tone_unlocked(ch, tone);
	mutex_unlock(&si3219x_devices_lock);
	return ret;
}

static int en75xx_si3219x_get_faults(void *priv, u32 *faults)
{
	struct en75xx_proslic_chan *ch = priv;
	u32 flags = ch->fault_flags;
	int irq3;

	irq3 = si3219x_read_reg_checked(ch->slic, ch->hw_chan,
					PROSLIC_REG_IRQ3);
	if (irq3 < 0) {
		flags |= PROSLIC_FAULT_SPI;
	} else {
		/*
		 * IRQ3 (reg 20): bit 0 = P_HVIC, bit 1 = P_THERM,
		 * bits 2..5 = PQ3..PQ6, bit 6 = DSP, bit 7 = MADC_FS.
		 */
		if (irq3 & 0x3d)
			flags |= PROSLIC_FAULT_POWER_ALARM;
		if (irq3 & BIT(1))
			flags |= PROSLIC_FAULT_THERMAL;
	}
	*faults = flags;
	return 0;
}

static const struct en75xx_voice_slic_ops en75xx_si3219x_ops = {
	.get_hook = en75xx_si3219x_get_hook,
	.ring = en75xx_si3219x_ring,
	.set_linefeed = en75xx_si3219x_set_linefeed,
	.get_faults = en75xx_si3219x_get_faults,
	.set_tone = en75xx_si3219x_set_tone,
};

static void en75xx_si3219x_hook_work(struct work_struct *work)
{
	struct en75xx_proslic_chan *ch = container_of(to_delayed_work(work),
		struct en75xx_proslic_chan, hook_work);
	int hook = en75xx_si3219x_get_hook(ch);

	if (hook >= 0 && !!hook != ch->last_hook) {
		ch->last_hook = !!hook;
		en75xx_voice_hook_changed(ch->voice_line, ch->last_hook);
	}
	mod_delayed_work(system_wq, &ch->hook_work, msecs_to_jiffies(20));
}

/* ---- Hardware bring-up & calibration sequence ---- */

static const char *proslic_decode_part(enum proslic_family family,
				       u8 part_num, u8 rev)
{
	switch (family) {
	case PROSLIC_FAMILY_SI3217X:
		if (rev == PROSLIC_17X_REV_B) {
			switch (part_num) {
			case 0: return "Si32171";
			case 4: return "Si32176";
			case 5: return "Si32177";
			case 6: return "Si32178";
			default: return NULL;
			}
		} else if (rev == PROSLIC_17X_REV_C) {
			switch (part_num) {
			case 0: return "Si32171";
			case 3: return "Si32175";
			case 4: return "Si32176";
			case 5: return "Si32172";
			case 6: return "Si32174";
			default: return NULL;
			}
		}
		return NULL;

	case PROSLIC_FAMILY_SI3218X:
		switch (part_num) {
		case 4: return "Si32184";
		case 5: return "Si32182";
		case 6: return "Si32185";
		case 7: return "Si32183";
		default: return NULL;
		}

	case PROSLIC_FAMILY_SI3219X:
		switch (part_num) {
		case 5: return "Si32192";
		case 7: return "Si32193";
		default: return NULL;
		}

	case PROSLIC_FAMILY_SI3226X:
		switch (part_num) {
		case 0x0: return "Si32260";
		case 0x4: return "Si32360";
		case 0x8: return "Si32266";
		case 0xa: return "Si32268";
		default: return NULL;
		}

	case PROSLIC_FAMILY_SI3228X:
		switch (part_num) {
		case 0x0: return "Si32283";
		case 0x1: return "Si32282";
		case 0x2: return "Si32287";
		case 0x3: return "Si32286";
		case 0x8: return "Si32281";
		case 0x9: return "Si32280";
		case 0xa: return "Si32285";
		case 0xb: return "Si32284";
		default: return NULL;
		}
	}
	return NULL;
}

static char proslic_rev_letter(enum proslic_family family, u8 rev)
{
	switch (family) {
	case PROSLIC_FAMILY_SI3217X:
		return rev <= 3 ? 'A' + rev : 0;
	case PROSLIC_FAMILY_SI3218X:
	case PROSLIC_FAMILY_SI3219X:
		return (rev >= PROSLIC_REV_A && rev <= PROSLIC_REV_A + 25) ?
		       'A' + (rev - PROSLIC_REV_A) : 0;
	case PROSLIC_FAMILY_SI3226X:
		/* Si3226x Rev C reports ID[2:0] == 3 due to silicon erratum. */
		if (rev == PROSLIC_26X_REV_C)
			return 'C';
		return rev <= 2 ? 'A' + rev : 0;
	case PROSLIC_FAMILY_SI3228X:
		return (rev >= PROSLIC_28X_REV_A &&
			rev <= PROSLIC_28X_REV_A + 25) ?
		       'A' + (rev - PROSLIC_28X_REV_A) : 0;
	}
	return 0;
}

static int si3219x_identify_chan(struct en75xx_proslic_chan *ch)
{
	struct en75xx_si3219x *slic = ch->slic;
	u8 hw = ch->hw_chan;
	const char *name;
	int id, enh = 0, mstr, val, ret;
	u8 part, rev;
	u32 ram_test = 0;

	id = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_ID);
	if (id < 0)
		return id;

	part = (id >> PROSLIC_ID_PART_SHIFT) & PROSLIC_ID_PART_MASK;
	rev = id & PROSLIC_ID_REV_MASK;

	if (proslic_is_dual(slic)) {
		enh = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_ENHANCE);
		if (enh < 0)
			return enh;
		if (enh & PROSLIC_ENHANCE_PART_MSB)
			part |= 0x08;
	}

	name = proslic_decode_part(slic->chip_info->family, part, rev);
	if (!name) {
		dev_err(&slic->spi->dev,
			"ch%u: unsupported %s ID 0x%02x (part=%u rev=%u)\n",
			hw, slic->chip_info->chipset, id, part, rev);
		return -ENODEV;
	}

	if (hw == 0) {
		slic->chip_part = part;
		slic->chip_rev = rev;
		slic->part_name = name;
	}

	/* Clear and verify master status (requires active PCLK/FSYNC). */
	ret = si3219x_write_reg(slic, hw, PROSLIC_REG_MSTRSTAT, 0xff);
	if (ret)
		return ret;
	mstr = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_MSTRSTAT);
	if (mstr != PROSLIC_MSTRSTAT_OK) {
		dev_err(&slic->spi->dev,
			"ch%u: MSTRSTAT=0x%02x (expected 0x%02x); check PCLK/FSYNC\n",
			hw, mstr, PROSLIC_MSTRSTAT_OK);
		ch->fault_flags |= PROSLIC_FAULT_SPI;
		return -EIO;
	}

	/* Verify SPI register and indirect RAM communication. */
	ret = si3219x_write_reg(slic, hw, PROSLIC_REG_PCMTXHI, 0x13);
	if (ret)
		return ret;
	usleep_range(5000, 6000);
	val = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_PCMTXHI);
	if (val != 0x13) {
		dev_err(&slic->spi->dev,
			"ch%u: ProSLIC register probe failed (PCMTXHI=0x%02x)\n",
			hw, val);
		ch->fault_flags |= PROSLIC_FAULT_SPI;
		return -EIO;
	}

	ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_VERIFY_IO, 0x12345678);
	if (!ret)
		ret = si3219x_read_ram(slic, hw, PROSLIC_RAM_VERIFY_IO,
				       &ram_test);
	if (ret || ram_test != 0x12345678) {
		dev_err(&slic->spi->dev,
			"ch%u: ProSLIC RAM probe failed (read 0x%08x)\n",
			hw, ram_test);
		ch->fault_flags |= PROSLIC_FAULT_SPI;
		return -EIO;
	}

	dev_info(&slic->spi->dev,
		 "ch%u: detected %s (ID=0x%02x part=%u rev=%u)\n",
		 hw, name, id, part, rev);
	return 0;
}

static int si3219x_enable_user_mode(struct en75xx_si3219x *slic, u8 channel)
{
	static const u8 uam_seq[4] = { 0x02, 0x08, 0x0e, 0x00 };
	int val, i, ret;

	val = si3219x_read_reg_checked(slic, channel, PROSLIC_REG_USERMODE);
	if (val < 0)
		return val;
	if (val & 1)
		return 0;

	for (i = 0; i < ARRAY_SIZE(uam_seq); i++) {
		ret = si3219x_write_reg(slic, channel, PROSLIC_REG_USERMODE,
					uam_seq[i]);
		if (ret)
			return ret;
	}
	return 0;
}

static int si3219x_load_and_verify_patch(struct en75xx_si3219x *slic)
{
	const struct en75xx_proslic_fw *fw = &slic->fw;
	bool has_high = fw->n_entries > PROSLIC_FW_LOW_ENTRIES;
	u32 val = 0;
	unsigned int c;
	int reg, i, ret;

	for (c = 0; c < slic->n_channels; c++) {
		u8 hw = slic->ch[c].hw_chan;

		ret = si3219x_enable_user_mode(slic, hw);
		if (ret)
			return ret;

		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_JMPEN, 0);
		if (ret)
			return ret;

		/*
		 * Dual-channel ProSLICs share PRAM and jump tables across
		 * both channels, so only write and verify them on channel 0.
		 */
		if (c == 0) {
			for (i = 0; i < PROSLIC_FW_LOW_ENTRIES * 2; i++) {
				ret = si3219x_write_reg(slic, hw,
							PROSLIC_REG_JMPTBL_LOW + i,
							0);
				if (ret)
					return ret;
			}
			if (has_high) {
				for (i = 0; i < PROSLIC_FW_LOW_ENTRIES; i++) {
					ret = si3219x_write_ram(slic, hw,
								PROSLIC_RAM_JMPTBL_HIGH + i,
								0);
					if (ret)
						return ret;
				}
			}

			ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_PRAM_ADDR,
						0);
			if (ret)
				return ret;
			for (i = 0; i < PROSLIC_FW_MAX_DATA && fw->data[i]; i++) {
				ret = si3219x_write_ram(slic, hw,
							PROSLIC_RAM_PRAM_DATA,
							fw->data[i] << 9);
				if (ret)
					return ret;
			}

			ret = si3219x_write_reg(slic, hw,
						PROSLIC_REG_RAM_ADDR_HI, 0);
			if (ret)
				return ret;

			for (i = 0; i < PROSLIC_FW_LOW_ENTRIES; i++) {
				ret = si3219x_write_reg(slic, hw,
							PROSLIC_REG_JMPTBL_LOW + i * 2,
							fw->entries[i] & 0xff);
				if (ret)
					return ret;
				ret = si3219x_write_reg(slic, hw,
							PROSLIC_REG_JMPTBL_LOW + i * 2 + 1,
							(fw->entries[i] >> 8) & 0xff);
				if (ret)
					return ret;
			}
			if (has_high) {
				for (i = 0; i < PROSLIC_FW_LOW_ENTRIES; i++) {
					ret = si3219x_write_ram(slic, hw,
								PROSLIC_RAM_JMPTBL_HIGH + i,
								fw->entries[PROSLIC_FW_LOW_ENTRIES + i] &
								0x1fff);
					if (ret)
						return ret;
				}
			}
		}

		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_PATCHID,
					fw->serial);
		if (ret)
			return ret;

		for (i = 0; i < PROSLIC_FW_MAX_PSRAM && fw->ps_addr[i]; i++) {
			ret = si3219x_write_ram(slic, hw, fw->ps_addr[i],
						fw->ps_data[i]);
			if (ret)
				return ret;
		}

		/* Verify PRAM and jump tables on channel 0, support RAM on all. */
		if (c == 0) {
			ret = si3219x_write_reg(slic, hw, PROSLIC_REG_JMPEN, 0);
			if (ret)
				goto err_patch;
			ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_PRAM_ADDR,
						0);
			if (ret)
				goto err_patch;
			for (i = 0; i < PROSLIC_FW_MAX_DATA && fw->data[i]; i++) {
				ret = si3219x_read_ram(slic, hw,
						       PROSLIC_RAM_PRAM_DATA,
						       &val);
				if (ret || val != (fw->data[i] << 9))
					goto err_patch;
			}

			ret = si3219x_write_reg(slic, hw,
						PROSLIC_REG_RAM_ADDR_HI, 0);
			if (ret)
				goto err_patch;
			for (i = 0; i < PROSLIC_FW_LOW_ENTRIES && fw->entries[i]; i++) {
				reg = si3219x_read_reg_checked(slic, hw,
							       PROSLIC_REG_JMPTBL_LOW + i * 2);
				if (reg != (fw->entries[i] & 0xff))
					goto err_patch;
				reg = si3219x_read_reg_checked(slic, hw,
							       PROSLIC_REG_JMPTBL_LOW + i * 2 + 1);
				if (reg != ((fw->entries[i] >> 8) & 0xff))
					goto err_patch;
			}
			if (has_high) {
				for (i = 0; i < PROSLIC_FW_LOW_ENTRIES; i++) {
					ret = si3219x_read_ram(slic, hw,
							       PROSLIC_RAM_JMPTBL_HIGH + i,
							       &val);
					if (ret ||
					    (val & 0x1fff) !=
					    fw->entries[PROSLIC_FW_LOW_ENTRIES + i])
						goto err_patch;
				}
			}
		}

		for (i = 0; i < PROSLIC_FW_MAX_PSRAM && fw->ps_addr[i]; i++) {
			ret = si3219x_read_ram(slic, hw, fw->ps_addr[i], &val);
			if (ret || val != fw->ps_data[i])
				goto err_patch;
		}
	}

	/* Enable patch once all channels have loaded their support RAM. */
	for (c = 0; c < slic->n_channels; c++) {
		ret = si3219x_write_reg(slic, slic->ch[c].hw_chan,
					PROSLIC_REG_JMPEN, 1);
		if (ret)
			return ret;
	}
	return 0;

err_patch:
	for (c = 0; c < slic->n_channels; c++) {
		si3219x_write_ram(slic, slic->ch[c].hw_chan,
				  PROSLIC_RAM_PATCHID, 0);
		slic->ch[c].fault_flags |= PROSLIC_FAULT_PATCH;
	}
	dev_err(&slic->spi->dev, "ProSLIC DSP patch verification failed\n");
	return -EIO;
}

static int si3219x_apply_general_pre_cal(struct en75xx_proslic_chan *ch)
{
	struct en75xx_si3219x *slic = ch->slic;
	const struct proslic_cfg_general *g = &slic->cfg.general;
	u8 hw = ch->hw_chan;
	const struct proslic_ram_pair common_pairs[] = {
		{ PROSLIC_RAM_P_TH_HVIC, g->p_th_hvic },
		{ PROSLIC_RAM_COEF_P_HVIC, g->coef_p_hvic },
		{ PROSLIC_RAM_BAT_HYST, g->bat_hyst },
		{ PROSLIC_RAM_VBATH_EXPECT, g->vbath_expect },
		{ PROSLIC_RAM_VBATR_EXPECT, g->vbatr_expect },
		{ PROSLIC_RAM_PWRSAVE_TIMER, g->pwrsave_timer },
		{ PROSLIC_RAM_OFFHOOK_THRESH, g->pwrsave_ofhk_thresh },
		{ PROSLIC_RAM_VBAT_TRACK_MIN, g->vbat_track_min },
		{ PROSLIC_RAM_VBAT_TRACK_MIN_RNG, g->vbat_track_min_rng },
		{ PROSLIC_RAM_PD_UVLO, g->pd_uvlo },
		{ PROSLIC_RAM_PD_OVLO, g->pd_ovlo },
		{ PROSLIC_RAM_PD_OCLO, g->pd_oclo },
		{ PROSLIC_RAM_PD_SWDRV, g->pd_swdrv },
		{ PROSLIC_RAM_DCDC_UVPOL, g->dcdc_uvpol },
		{ PROSLIC_RAM_DCDC_RNGTYPE, g->dcdc_rngtype },
		{ PROSLIC_RAM_DCDC_ANA_TOFF, g->dcdc_ana_toff },
		{ PROSLIC_RAM_DCDC_ANA_TONMIN, g->dcdc_ana_tonmin },
		{ PROSLIC_RAM_DCDC_ANA_TONMAX, g->dcdc_ana_tonmax },
		{ PROSLIC_RAM_DCDC_OVTHRESH, g->v_ovthresh },
		{ PROSLIC_RAM_SCALE_KAUDIO, g->scale_kaudio },
		{ PROSLIC_RAM_IRING_LIM, g->iring_lim_max },
	};
	const struct proslic_ram_pair revc_pairs[] = {
		{ PROSLIC_RAM_THERM_DBI, g->therm_dbi },
		{ PROSLIC_RAM_VOV_DCDC_SLOPE, g->vov_dcdc_slope },
		{ PROSLIC_RAM_VOV_DCDC_OS, g->vov_dcdc_os },
		{ PROSLIC_RAM_VOV_RING_BAT_MAX, g->vov_ring_bat_max },
		{ PROSLIC_RAM_DCDC_VERR, g->dcdc_verr },
		{ PROSLIC_RAM_DCDC_VERR_HYST, g->dcdc_verr_hyst },
		{ PROSLIC_RAM_DCDC_OITHRESH_LO, g->i_oithresh_lo },
		{ PROSLIC_RAM_DCDC_OITHRESH_HI, g->i_oithresh_hi },
	};
	u32 uvthresh = 0, uvhyst = 0, pwrsave_lo = 0;
	int gpio_cfg, ret;

	ret = si3219x_enable_user_mode(slic, hw);
	if (ret)
		return ret;

	/* Disable powersave and auto-tracking during calibration. */
	ret = si3219x_write_reg(slic, hw, PROSLIC_REG_ENHANCE, 0);
	if (ret)
		return ret;
	ret = si3219x_write_reg(slic, hw, PROSLIC_REG_AUTORD, 0x2f);
	if (ret)
		return ret;

	ret = si3219x_write_ram_table(slic, hw, common_pairs,
				      ARRAY_SIZE(common_pairs));
	if (ret)
		return ret;

	if (!proslic_is_17x_revb(slic)) {
		ret = si3219x_write_ram_table(slic, hw, revc_pairs,
					      ARRAY_SIZE(revc_pairs));
		if (ret)
			return ret;
	}

	if (g->ac_adc_gain) {
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_AC_ADC_GAIN,
					g->ac_adc_gain);
		if (ret)
			return ret;
	}

	if (slic->cfg.flags & PROSLIC_CFG_FLAG_RAW_DCDC_THRESH) {
		uvthresh = g->v_uvthresh;
		uvhyst = g->v_uvhyst;
	} else {
		if (g->v_uvthresh > PROSLIC_UVTHRESH_OFFS)
			uvthresh = ((g->v_uvthresh - PROSLIC_UVTHRESH_OFFS) /
				    PROSLIC_UVTHRESH_SCALE) * PROSLIC_BIT20_LSB;
		if (g->v_uvhyst > PROSLIC_UVHYST_OFFS)
			uvhyst = ((g->v_uvhyst - PROSLIC_UVHYST_OFFS) /
				  PROSLIC_UVHYST_SCALE) * PROSLIC_BIT20_LSB;
	}
	ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_DCDC_UVTHRESH, uvthresh);
	if (!ret)
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_DCDC_UVHYST,
					uvhyst);
	if (ret)
		return ret;

	if (slic->cfg.n_pre_cal_ram) {
		ret = si3219x_write_ram_table(slic, hw, slic->cfg.pre_cal_ram,
					      slic->cfg.n_pre_cal_ram);
		if (ret)
			return ret;
	}

	gpio_cfg = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_GPIO_CFG1);
	if (gpio_cfg < 0)
		return gpio_cfg;
	gpio_cfg = (gpio_cfg & 0xf9) | 0x60;
	ret = si3219x_write_reg(slic, hw, PROSLIC_REG_GPIO_CFG1, gpio_cfg);
	if (ret)
		return ret;
	ret = si3219x_write_reg(slic, hw, PROSLIC_REG_PDN, 0x80);
	if (ret)
		return ret;

	if (!proslic_is_17x_revb(slic)) {
		u32 mask = proslic_is_dual(slic) ? 0x0bffffffU : 0x07ffffffU;

		ret = si3219x_read_ram(slic, hw, PROSLIC_RAM_PWRSAVE_CTRL_LO,
				       &pwrsave_lo);
		if (ret)
			return ret;
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_PWRSAVE_CTRL_LO,
					pwrsave_lo & mask);
		if (ret)
			return ret;
	}

	if (proslic_is_dual(slic)) {
		enum proslic_bat_rail rail = proslic_bat_rail(slic);
		bool pol_inv = !!(slic->cfg.flags &
				  PROSLIC_CFG_FLAG_SWDRV_POL_INV);

		if (slic->dcdc_polarity_invert)
			pol_inv = !pol_inv;

		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_DCDC_SWDRV_POL,
					pol_inv ? 0x100000 : 0);
		if (ret)
			return ret;

		if (rail == PROSLIC_BAT_TSS || rail == PROSLIC_BAT_TSS_ISO ||
		    rail == PROSLIC_BAT_QSS)
			ret = si3219x_write_reg(slic, hw, PROSLIC_REG_OFFLOAD,
						0x03);
		else if (rail == PROSLIC_BAT_EXTERNAL)
			ret = si3219x_write_reg(slic, hw, PROSLIC_REG_OFFLOAD,
						0x13);
		if (ret)
			return ret;
	}

	return 0;
}

static int si3219x_calibrate(struct en75xx_proslic_chan *ch, u8 calr0, u8 calr1,
			     u8 calr2, u8 calr3, unsigned int timeout_ticks)
{
	struct en75xx_si3219x *slic = ch->slic;
	u8 hw = ch->hw_chan;
	const u8 calr[4] = { calr0, calr1, calr2, calr3 };
	unsigned int i, timer = 0;
	int status, ret;

	for (i = 0; i < 4; i++) {
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_CALR0 + i,
					calr[i]);
		if (ret)
			return ret;
	}

	do {
		msleep(10);
		status = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_CALR3);
		if (status < 0)
			return status;
		if (!(status & PROSLIC_CALR3_CAL_EN))
			return 0;
	} while (timer++ <= timeout_ticks);

	ch->fault_flags |= PROSLIC_FAULT_CAL_TIMEOUT;
	dev_err(&slic->spi->dev,
		"ch%u: calibration timed out (CALR=0x%02x/0x%02x/0x%02x/0x%02x)\n",
		hw, calr0, calr1, calr2, calr3);
	return -ETIMEDOUT;
}

static int si3217x_converter_setup(struct en75xx_proslic_chan *ch)
{
	struct en75xx_si3219x *slic = ch->slic;
	u8 hw = ch->hw_chan;
	u32 inv_on = slic->dcdc_polarity_invert ? 0 : 0x100000;
	u32 inv_off = slic->dcdc_polarity_invert ? 0x100000 : 0;
	bool gdrv = !!(slic->cfg.flags & PROSLIC_CFG_FLAG_GDRV_INSTALLED);
	bool vdc_low = !!(slic->cfg.flags & PROSLIC_CFG_FLAG_VDC_LOW);
	int ret;

	if (proslic_is_17x_revb(slic)) {
		switch (slic->cfg.general.bom_option) {
		case PROSLIC_BOM_FLYBACK:
		case PROSLIC_BOM_LCQCUK:
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_DCDC_DCFF_ENABLE, 0);
			if (!ret)
				ret = si3219x_write_ram(slic, hw,
							PROSLIC_RAM_DCDC_SWFET,
							0x300000);
			if (!ret)
				ret = si3219x_write_ram(slic, hw,
							PROSLIC_RAM_DCDC_SWDRV_POL,
							inv_on);
			return ret;

		case PROSLIC_BOM_BUCK_BOOST:
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_DCDC_DCFF_ENABLE,
						0x10000000);
			if (!ret)
				ret = si3219x_write_ram(slic, hw,
							PROSLIC_RAM_DCDC_SWFET,
							0x300000);
			if (!ret)
				ret = si3219x_write_ram(slic, hw,
							PROSLIC_RAM_DCDC_SWDRV_POL,
							inv_off);
			return ret;

		case PROSLIC_BOM_PMOS_BB:
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_DCDC_DCFF_ENABLE,
						vdc_low ? 0x10000000 : 0);
			if (!ret)
				ret = si3219x_write_ram(slic, hw,
							PROSLIC_RAM_DCDC_SWFET,
							0x300000);
			if (!ret)
				ret = si3219x_write_ram(slic, hw,
							PROSLIC_RAM_DCDC_SWDRV_POL,
							inv_off);
			return ret;

		default:
			return -EINVAL;
		}
	}

	/* Si3217x Rev C */
	switch (slic->cfg.general.bom_option) {
	case PROSLIC_BOM_FLYBACK:
	case PROSLIC_BOM_LCQCUK:
	case PROSLIC_BOM_LCUB:
	case PROSLIC_BOM_LCFB:
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_DCDC_LIFT_EN, 0);
		if (!ret)
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_DCDC_SWDRV_POL,
						gdrv ? inv_on : inv_off);
		if (!ret)
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_DCDC_CPUMP,
						gdrv ? 0 : 0x100000);
		if (!ret && !gdrv)
			msleep(20);
		return ret;

	case PROSLIC_BOM_BUCK_BOOST:
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_DCDC_CPUMP, 0);
		if (!ret)
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_DCDC_SWDRV_POL,
						inv_off);
		if (!ret)
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_DCDC_LIFT_EN,
						0x100000);
		return ret;

	case PROSLIC_BOM_PMOS_BB:
		if (gdrv) {
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_DCDC_SWDRV_POL,
						inv_off);
			if (!ret)
				ret = si3219x_write_ram(slic, hw,
							PROSLIC_RAM_DCDC_CPUMP,
							0);
			if (!ret)
				ret = si3219x_write_ram(slic, hw,
							vdc_low ?
							PROSLIC_RAM_DCDC_DCFF_ENABLE :
							PROSLIC_RAM_DCDC_LIFT_EN,
							vdc_low ? 0x10000000 : 0);
		} else {
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_DCDC_SWDRV_POL,
						inv_on);
			if (!ret)
				ret = si3219x_write_ram(slic, hw,
							PROSLIC_RAM_DCDC_CPUMP,
							0x100000);
			if (!ret)
				ret = si3219x_write_ram(slic, hw,
							PROSLIC_RAM_DCDC_LIFT_EN,
							0);
		}
		if (!ret)
			msleep(20);
		return ret;

	default:
		return -EINVAL;
	}
}

static int si3219x_converter_setup(struct en75xx_proslic_chan *ch)
{
	struct en75xx_si3219x *slic = ch->slic;
	u8 hw = ch->hw_chan;
	u32 inv = slic->dcdc_polarity_invert ? 0x100000 : 0;
	int ret;

	if (slic->chip_info->family == PROSLIC_FAMILY_SI3217X)
		return si3217x_converter_setup(ch);

	switch (slic->cfg.general.bom_option) {
	case PROSLIC_BOM_LCCB:
	case PROSLIC_BOM_LCQC_5W:
	case PROSLIC_BOM_LCCB110:
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_DCDC_LIFT_EN, 0);
		if (!ret)
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_DCDC_SWDRV_POL, inv);
		if (!ret)
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_DCDC_CPUMP,
						0x100000);
		if (ret)
			return ret;
		msleep(20);
		return 0;

	case PROSLIC_BOM_LCCB_CP:
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_DCDC_OIMASK,
					0xe00000);
		if (!ret)
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_DCDC_ANA_LPOLY,
						0x03f00000);
		return ret;

	case PROSLIC_BOM_BUCK_BOOST:
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_DCDC_CPUMP, 0);
		if (!ret)
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_DCDC_SWDRV_POL, inv);
		if (!ret)
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_DCDC_LIFT_EN,
						0x100000);
		return ret;

	default:
		return -EINVAL;
	}
}

static int proslic_wait_vbat_up(struct en75xx_proslic_chan *ch, s32 vbath,
				u32 vbath_raw, u32 fail_pd_dcdc)
{
	struct en75xx_si3219x *slic = ch->slic;
	u8 hw = ch->hw_chan;
	u32 vbat_raw = 0;
	s32 vbat;
	unsigned int timer = 0;
	int ret;

	do {
		ret = si3219x_read_ram(slic, hw, PROSLIC_RAM_MADC_VBAT,
				       &vbat_raw);
		if (ret)
			return ret;
		vbat = si3219x_sign_extend_29(vbat_raw);
		if (vbat >= vbath - PROSLIC_COMP_5V)
			return 0;
		msleep(10);
	} while (timer++ < PROSLIC_TIMEOUT_DCDC_UP);

	if (fail_pd_dcdc)
		si3219x_write_ram(slic, hw, PROSLIC_RAM_PD_DCDC, fail_pd_dcdc);
	ch->fault_flags |= PROSLIC_FAULT_DCDC_TIMEOUT;
	dev_err(&slic->spi->dev,
		"ch%u: DC-DC power-up timeout (VBAT=0x%08x, target=0x%08x)\n",
		hw, vbat_raw, vbath_raw);
	return -ETIMEDOUT;
}

static int proslic_dual_power_up_converter(struct en75xx_proslic_chan *ch)
{
	struct en75xx_si3219x *slic = ch->slic;
	enum proslic_bat_rail rail = proslic_bat_rail(slic);
	u8 hw = ch->hw_chan;
	u32 pd_dcdc = 0, vbath_raw = 0, vbat_raw = 0;
	s32 vbath, vbat;
	int enhance, ret;

	ret = si3219x_enable_user_mode(slic, hw);
	if (ret)
		return ret;

	ret = si3219x_read_ram(slic, hw, PROSLIC_RAM_PD_DCDC, &pd_dcdc);
	if (ret || !(pd_dcdc & 0x100000))
		return ret;

	if (rail == PROSLIC_BAT_EXTERNAL) {
		ret = si3219x_read_ram(slic, hw, PROSLIC_RAM_VBATH_EXPECT,
				       &vbath_raw);
		if (ret)
			return ret;
		vbath = si3219x_sign_extend_29(vbath_raw);
		return proslic_wait_vbat_up(ch, vbath, vbath_raw, 0);
	}

	if (rail == PROSLIC_BAT_TSS || rail == PROSLIC_BAT_TSS_ISO ||
	    rail == PROSLIC_BAT_QSS) {
		/* Fixed-rail converter is driven by odd channel (ch 1) only. */
		if ((hw & 1) == 0)
			return 0;

		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_LINEFEED,
					PROSLIC_LF_OPEN);
		if (ret)
			return ret;
		enhance = si3219x_read_reg_checked(slic, hw,
						   PROSLIC_REG_ENHANCE);
		if (enhance < 0)
			return enhance;
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_ENHANCE,
					enhance & 0x07);
		if (!ret)
			ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_PD_DCDC,
						0x700000);
		if (!ret)
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_DCDC_CPUMP,
						0x100000);
		if (ret)
			return ret;
		msleep(10);
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_PD_DCDC,
					0x600000);
		if (ret)
			return ret;
		msleep(500);

		if (rail == PROSLIC_BAT_TSS_ISO) {
			ret = si3219x_write_ram(slic, hw,
						PROSLIC_RAM_DCDC_CPUMP, 0);
			if (ret)
				return ret;
			msleep(10);
			ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_PD_OCLO,
						0x300000);
			if (ret)
				return ret;
			msleep(30);
		}

		ret = si3219x_read_ram(slic, hw, PROSLIC_RAM_VBATH_EXPECT,
				       &vbath_raw);
		if (!ret)
			ret = si3219x_read_ram(slic, hw, PROSLIC_RAM_MADC_VBAT,
					       &vbat_raw);
		if (ret)
			return ret;

		vbath = si3219x_sign_extend_29(vbath_raw);
		vbat = si3219x_sign_extend_29(vbat_raw);
		if (vbat < vbath / 2) {
			si3219x_write_ram(slic, hw, PROSLIC_RAM_PD_DCDC,
					  0x300000);
			msleep(30);
			si3219x_write_ram(slic, hw, PROSLIC_RAM_DCDC_CPUMP, 0);
			ch->fault_flags |= PROSLIC_FAULT_DCDC_SHORT;
			dev_err(&slic->spi->dev,
				"ch%u: DC-DC short-circuit (VBAT=0x%08x, target=0x%08x)\n",
				hw, vbat_raw, vbath_raw);
			return -EIO;
		}
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_DCDC_STATUS, 0);
		if (!ret)
			ret = si3219x_write_reg(slic, hw, PROSLIC_REG_ENHANCE,
						enhance);
		if (ret)
			return ret;
		msleep(50);
		return proslic_wait_vbat_up(ch, vbath, vbath_raw, 0x300000);
	}

	/* Dual-channel tracking converter (Si3226x / Si3228x). */
	ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_DCDC_OITHRESH,
				slic->cfg.general.i_oithresh_lo);
	if (!ret)
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_LINEFEED,
					PROSLIC_LF_OPEN);
	if (ret)
		return ret;

	enhance = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_ENHANCE);
	if (enhance < 0)
		return enhance;
	ret = si3219x_write_reg(slic, hw, PROSLIC_REG_ENHANCE, enhance & 0x07);
	if (!ret)
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_PD_DCDC,
					0x700000);
	if (ret)
		return ret;

	if (slic->cfg.general.bom_option == PROSLIC_BOM_BUCK_BOOST ||
	    (slic->dcdc_polarity_invert &&
	     slic->cfg.general.bom_option == PROSLIC_BOM_PMOS_BB))
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_DCDC_CPUMP, 0);
	else
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_DCDC_CPUMP,
					0x100000);
	if (ret)
		return ret;
	msleep(10);

	ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_PD_DCDC, 0x600000);
	if (ret)
		return ret;
	msleep(50);

	ret = si3219x_read_ram(slic, hw, PROSLIC_RAM_VBATH_EXPECT, &vbath_raw);
	if (!ret)
		ret = si3219x_read_ram(slic, hw, PROSLIC_RAM_MADC_VBAT,
				       &vbat_raw);
	if (ret)
		return ret;

	vbath = si3219x_sign_extend_29(vbath_raw);
	vbat = si3219x_sign_extend_29(vbat_raw);
	if (vbat < vbath / 2) {
		si3219x_write_ram(slic, hw, PROSLIC_RAM_PD_DCDC, 0x300000);
		ch->fault_flags |= PROSLIC_FAULT_DCDC_SHORT;
		dev_err(&slic->spi->dev,
			"ch%u: DC-DC short-circuit (VBAT=0x%08x, target=0x%08x)\n",
			hw, vbat_raw, vbath_raw);
		return -EIO;
	}

	ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_DCDC_STATUS, 0);
	if (!ret)
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_PD_DCDC,
					0x400000);
	if (!ret)
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_ENHANCE, enhance);
	if (ret)
		return ret;
	msleep(50);

	return proslic_wait_vbat_up(ch, vbath, vbath_raw, 0x300000);
}

static int si3219x_power_up_converter(struct en75xx_proslic_chan *ch)
{
	struct en75xx_si3219x *slic = ch->slic;
	u8 hw = ch->hw_chan;
	int enhance, ret;
	u32 vbath_raw = 0, vbat_raw = 0;
	s32 vbath, vbat;

	if (proslic_is_dual(slic))
		return proslic_dual_power_up_converter(ch);

	ret = si3219x_write_reg(slic, hw, PROSLIC_REG_LINEFEED,
				PROSLIC_LF_FWD_OHT);
	if (!ret)
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_LINEFEED,
					PROSLIC_LF_OPEN);
	if (ret)
		return ret;

	enhance = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_ENHANCE);
	if (enhance < 0)
		return enhance;
	ret = si3219x_write_reg(slic, hw, PROSLIC_REG_ENHANCE, enhance & 0x07);
	if (ret)
		return ret;

	ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_PD_DCDC, 0x700000);
	if (ret)
		return ret;

	ret = si3219x_converter_setup(ch);
	if (ret)
		return ret;

	/* Enable digital DC-DC with OV clamping and shutdown for short test. */
	ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_PD_DCDC, 0x600000);
	if (!ret)
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_PD_BIAS,
					0x200000);
	if (!ret)
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_PD_HVIC,
					0x200000);
	if (ret)
		return ret;
	msleep(50);

	ret = si3219x_read_ram(slic, hw, PROSLIC_RAM_VBATH_EXPECT, &vbath_raw);
	if (!ret)
		ret = si3219x_read_ram(slic, hw, PROSLIC_RAM_MADC_VBAT,
				       &vbat_raw);
	if (ret)
		return ret;

	vbath = si3219x_sign_extend_29(vbath_raw);
	vbat = si3219x_sign_extend_29(vbat_raw);
	if (vbat < vbath / 2) {
		si3219x_write_ram(slic, hw, PROSLIC_RAM_PD_DCDC, 0x300000);
		ch->fault_flags |= PROSLIC_FAULT_DCDC_SHORT;
		dev_err(&slic->spi->dev,
			"ch%u: DC-DC short-circuit detected (VBAT=0x%08x, target=0x%08x)\n",
			hw, vbat_raw, vbath_raw);
		return -EIO;
	}

	/* Switch to analog DC-DC converter and restore ENHANCE. */
	ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_DCDC_STATUS, 0);
	if (!ret)
		ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_PD_DCDC,
					0x400000);
	if (!ret)
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_ENHANCE, enhance);
	if (ret)
		return ret;
	msleep(50);

	return proslic_wait_vbat_up(ch, vbath, vbath_raw, 0x900000);
}

static int si3219x_power_down_converter(struct en75xx_proslic_chan *ch)
{
	struct en75xx_si3219x *slic = ch->slic;
	u8 hw = ch->hw_chan;
	u32 pd_dcdc = 0, vbat_raw = 0;
	unsigned int timer = 0;
	int ret;

	si3219x_write_reg(slic, hw, PROSLIC_REG_LINEFEED, PROSLIC_LF_FWD_OHT);
	msleep(10);
	si3219x_write_reg(slic, hw, PROSLIC_REG_LINEFEED, PROSLIC_LF_OPEN);
	msleep(50);

	if (proslic_is_dual(slic) &&
	    proslic_bat_rail(slic) == PROSLIC_BAT_EXTERNAL)
		return 0;

	ret = si3219x_read_ram(slic, hw, PROSLIC_RAM_PD_DCDC, &pd_dcdc);
	if (ret || (pd_dcdc & 0x100000))
		return ret;

	ret = si3219x_write_ram(slic, hw, PROSLIC_RAM_PD_DCDC, 0x900000);
	if (ret)
		return ret;
	msleep(50);

	do {
		ret = si3219x_read_ram(slic, hw, PROSLIC_RAM_MADC_VBAT,
				       &vbat_raw);
		if (ret)
			return ret;
		if (si3219x_sign_extend_29(vbat_raw) <= PROSLIC_COMP_5V)
			return 0;
		msleep(10);
	} while (timer++ < PROSLIC_TIMEOUT_DCDC_DOWN);

	return -ETIMEDOUT;
}

static int si3219x_lb_cal(struct en75xx_proslic_chan *ch)
{
	struct en75xx_si3219x *slic = ch->slic;
	u8 hw = ch->hw_chan;
	int lf, enhance, status, ret;
	unsigned int timer = 0;

	lf = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_LINEFEED);
	enhance = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_ENHANCE);
	if (lf < 0 || enhance < 0)
		return -EIO;

	ret = si3219x_write_reg(slic, hw, PROSLIC_REG_ENHANCE,
				enhance & ~PROSLIC_ENHANCE_PWRSAVE);
	if (!ret)
		ret = si3219x_set_linefeed(ch, PROSLIC_LF_FWD_ACTIVE);
	if (!ret)
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_CALR0,
					PROSLIC_CAL_LB_ALL);
	if (!ret)
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_CALR3,
					PROSLIC_CALR3_CAL_EN);
	if (ret)
		return ret;

	do {
		msleep(10);
		status = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_CALR3);
		if (status < 0)
			return status;
		if (!(status & PROSLIC_CALR3_CAL_EN)) {
			si3219x_write_reg(slic, hw, PROSLIC_REG_LINEFEED, lf);
			si3219x_write_reg(slic, hw, PROSLIC_REG_ENHANCE,
					  enhance);
			return 0;
		}
	} while (timer++ < PROSLIC_TIMEOUT_LB_CAL);

	si3219x_write_reg(slic, hw, PROSLIC_REG_LINEFEED, PROSLIC_LF_OPEN);
	ch->fault_flags |= PROSLIC_FAULT_CAL_TIMEOUT;
	return -ETIMEDOUT;
}

static int si3219x_dcfeed_setup(struct en75xx_proslic_chan *ch)
{
	struct en75xx_si3219x *slic = ch->slic;
	const struct proslic_cfg_dcfeed *d = &slic->cfg.dcfeed;
	u8 hw = ch->hw_chan;
	const struct proslic_ram_pair pairs[] = {
		{ PROSLIC_RAM_SLOPE_VLIM, d->slope_vlim },
		{ PROSLIC_RAM_SLOPE_RFEED, d->slope_rfeed },
		{ PROSLIC_RAM_SLOPE_ILIM, d->slope_ilim },
		{ PROSLIC_RAM_SLOPE_DELTA1, d->delta1 },
		{ PROSLIC_RAM_SLOPE_DELTA2, d->delta2 },
		{ PROSLIC_RAM_V_VLIM, d->v_vlim },
		{ PROSLIC_RAM_V_RFEED, d->v_rfeed },
		{ PROSLIC_RAM_V_ILIM, d->v_ilim },
		{ PROSLIC_RAM_CONST_RFEED, d->const_rfeed },
		{ PROSLIC_RAM_CONST_ILIM, d->const_ilim },
		{ PROSLIC_RAM_I_VLIM, d->i_vlim },
		{ PROSLIC_RAM_LCRONHK, d->lcronhk },
		{ PROSLIC_RAM_LCROFFHK, d->lcroffhk },
		{ PROSLIC_RAM_LCRDBI, d->lcrdbi },
		{ PROSLIC_RAM_LONGHITH, d->longhith },
		{ PROSLIC_RAM_LONGLOTH, d->longloth },
		{ PROSLIC_RAM_LONGDBI, d->longdbi },
		{ PROSLIC_RAM_LCRMASK, d->lcrmask },
		{ PROSLIC_RAM_LCRMASK_POLREV, d->lcrmask_polrev },
		{ PROSLIC_RAM_LCRMASK_STATE, d->lcrmask_state },
		{ PROSLIC_RAM_LCRMASK_LINECAP, d->lcrmask_linecap },
		{ PROSLIC_RAM_VCM_OH, d->vcm_oh },
		{ PROSLIC_RAM_VOV_BAT, d->vov_bat },
		{ PROSLIC_RAM_VOV_GND, d->vov_gnd },
	};
	int lf, ret;

	lf = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_LINEFEED);
	if (lf < 0)
		return lf;

	ret = si3219x_write_reg(slic, hw, PROSLIC_REG_LINEFEED, PROSLIC_LF_OPEN);
	if (!ret)
		ret = si3219x_write_ram_table(slic, hw, pairs,
					      ARRAY_SIZE(pairs));
	if (!ret)
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_LINEFEED, lf);
	return ret;
}

static int si3219x_zsynth_setup(struct en75xx_proslic_chan *ch)
{
	struct en75xx_si3219x *slic = ch->slic;
	const struct proslic_cfg_impedance *z = &slic->cfg.impedance;
	u8 hw = ch->hw_chan;
	const struct proslic_ram_pair pairs[] = {
		{ PROSLIC_RAM_TXACEQ_C0, z->txaceq[0] },
		{ PROSLIC_RAM_TXACEQ_C1, z->txaceq[1] },
		{ PROSLIC_RAM_TXACEQ_C2, z->txaceq[2] },
		{ PROSLIC_RAM_TXACEQ_C3, z->txaceq[3] },
		{ PROSLIC_RAM_RXACEQ_C0, z->rxaceq[0] },
		{ PROSLIC_RAM_RXACEQ_C1, z->rxaceq[1] },
		{ PROSLIC_RAM_RXACEQ_C2, z->rxaceq[2] },
		{ PROSLIC_RAM_RXACEQ_C3, z->rxaceq[3] },
		{ PROSLIC_RAM_ECFIR_C2, z->ecfir[0] },
		{ PROSLIC_RAM_ECFIR_C3, z->ecfir[1] },
		{ PROSLIC_RAM_ECFIR_C4, z->ecfir[2] },
		{ PROSLIC_RAM_ECFIR_C5, z->ecfir[3] },
		{ PROSLIC_RAM_ECFIR_C6, z->ecfir[4] },
		{ PROSLIC_RAM_ECFIR_C7, z->ecfir[5] },
		{ PROSLIC_RAM_ECFIR_C8, z->ecfir[6] },
		{ PROSLIC_RAM_ECFIR_C9, z->ecfir[7] },
		{ PROSLIC_RAM_ECIIR_B0, z->eciir[0] },
		{ PROSLIC_RAM_ECIIR_B1, z->eciir[1] },
		{ PROSLIC_RAM_ECIIR_A1, z->eciir[2] },
		{ PROSLIC_RAM_ECIIR_A2, z->eciir[3] },
		{ PROSLIC_RAM_ZSYNTH_A1, z->zsynth[3] },
		{ PROSLIC_RAM_ZSYNTH_A2, z->zsynth[4] },
		{ PROSLIC_RAM_ZSYNTH_B1, z->zsynth[1] },
		{ PROSLIC_RAM_ZSYNTH_B0, z->zsynth[0] },
		{ PROSLIC_RAM_ZSYNTH_B2, z->zsynth[2] },
		{ PROSLIC_RAM_TXACGAIN, z->txgain },
		{ PROSLIC_RAM_RXACGAIN_SAVE, z->rxgain },
		{ PROSLIC_RAM_RXACGAIN, z->rxgain },
		{ PROSLIC_RAM_RXACHPF_B0_1, z->rxachpf[0] },
		{ PROSLIC_RAM_RXACHPF_B1_1, z->rxachpf[1] },
		{ PROSLIC_RAM_RXACHPF_A1_1, z->rxachpf[2] },
	};
	int lf, ret;

	lf = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_LINEFEED);
	if (lf < 0)
		return lf;

	ret = si3219x_write_reg(slic, hw, PROSLIC_REG_LINEFEED, PROSLIC_LF_OPEN);
	if (!ret)
		ret = si3219x_write_ram_table(slic, hw, pairs,
					      ARRAY_SIZE(pairs));
	if (!ret)
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_RA, z->ra);
	if (!ret)
		ret = si3219x_calibrate(ch, 0x00, PROSLIC_CAL_ZCAL_CALR1,
					0x00, PROSLIC_CALR3_CAL_EN, 50);
	si3219x_write_reg(slic, hw, PROSLIC_REG_LINEFEED, lf);
	return ret;
}

static int si3219x_ring_setup(struct en75xx_proslic_chan *ch)
{
	struct en75xx_si3219x *slic = ch->slic;
	const struct proslic_cfg_ring *r = &slic->cfg.ring;
	u8 hw = ch->hw_chan;
	u32 iring_lim = min(r->iring_lim, slic->cfg.general.iring_lim_max);
	u32 vbatr = min(r->vbatr_expect, slic->cfg.general.vbatr_expect);
	const struct proslic_ram_pair pairs[] = {
		{ PROSLIC_RAM_RTPER, r->rtper },
		{ PROSLIC_RAM_RINGFR, r->freq },
		{ PROSLIC_RAM_RINGAMP, r->amp },
		{ PROSLIC_RAM_RINGPHAS, r->phas },
		{ PROSLIC_RAM_RINGOF, r->offset },
		{ PROSLIC_RAM_SLOPE_RING, r->slope_ring },
		{ PROSLIC_RAM_IRING_LIM, iring_lim },
		{ PROSLIC_RAM_RTACTH, r->rtacth },
		{ PROSLIC_RAM_RTDCTH, r->rtdcth },
		{ PROSLIC_RAM_RTACDB, r->rtacdb },
		{ PROSLIC_RAM_RTDCDB, r->rtdcdb },
		{ PROSLIC_RAM_VOV_RING_BAT, r->vov_ring_bat },
		{ PROSLIC_RAM_VOV_RING_GND, r->vov_ring_gnd },
		{ PROSLIC_RAM_VBATR_EXPECT, vbatr },
		{ PROSLIC_RAM_VBAT_TRACK_MIN_RNG, r->dcdc_vref_min_rng },
		{ PROSLIC_RAM_VCM_RING, r->vcm_ring },
		{ PROSLIC_RAM_VCM_RING_FIXED, r->vcm_ring_fixed },
		{ PROSLIC_RAM_DELTA_VCM, r->delta_vcm },
		{ PROSLIC_RAM_DCDC_RNGTYPE, r->dcdc_rngtype },
	};
	int ret;

	ret = si3219x_write_ram_table(slic, hw, pairs, ARRAY_SIZE(pairs));
	if (!ret)
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_RINGTALO, r->talo);
	if (!ret)
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_RINGTAHI, r->tahi);
	if (!ret)
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_RINGTILO, r->tilo);
	if (!ret)
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_RINGTIHI, r->tihi);
	if (!ret)
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_RINGCON,
					r->ringcon);
	if (!ret)
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_USERSTAT,
					r->userstat);
	return ret;
}

static int si3219x_pcm_setup(struct en75xx_proslic_chan *ch)
{
	struct en75xx_si3219x *slic = ch->slic;
	u8 hw = ch->hw_chan;
	int val, ret;

	if (slic->cfg.n_pcm_ram) {
		ret = si3219x_write_ram_table(slic, hw, slic->cfg.pcm_ram,
					      slic->cfg.n_pcm_ram);
		if (ret)
			return ret;
	}

	/* Enable digital HPF, select narrowband (8 kHz) mode. */
	val = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_DIGCON);
	if (val < 0)
		return val;
	ret = si3219x_write_reg(slic, hw, PROSLIC_REG_DIGCON, val & ~0x0c);
	if (ret)
		return ret;

	val = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_ENHANCE);
	if (val < 0)
		return val;
	ret = si3219x_write_reg(slic, hw, PROSLIC_REG_ENHANCE,
				val & ~PROSLIC_ENHANCE_WIDEBAND);
	if (ret)
		return ret;

	/* 16-bit linear PCM, drive DTX on rising edge of PCLK. */
	ret = si3219x_write_reg(slic, hw, PROSLIC_REG_PCMMODE,
				PROSLIC_PCMMODE_FMT_LINEAR);
	if (ret)
		return ret;

	val = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_PCMTXHI);
	if (val < 0)
		return val;
	return si3219x_write_reg(slic, hw, PROSLIC_REG_PCMTXHI,
				 val & ~PROSLIC_PCMTXHI_EDGE);
}

static int si3219x_pcm_enable(struct en75xx_proslic_chan *ch, bool enable)
{
	struct en75xx_si3219x *slic = ch->slic;
	u8 hw = ch->hw_chan;
	int val = si3219x_read_reg_checked(slic, hw, PROSLIC_REG_PCMMODE);

	if (val < 0)
		return val;
	if (enable)
		val |= PROSLIC_PCMMODE_ENABLE;
	else
		val &= ~PROSLIC_PCMMODE_ENABLE;
	return si3219x_write_reg(slic, hw, PROSLIC_REG_PCMMODE, val);
}

static void si3219x_apply_post_init(struct en75xx_proslic_chan *ch)
{
	struct en75xx_si3219x *slic = ch->slic;
	u8 hw = ch->hw_chan;
	u32 tx_gain = 0, rx_gain = 0;

	si3219x_write_reg(slic, hw, PROSLIC_REG_IRQEN1, 0);
	si3219x_write_reg(slic, hw, PROSLIC_REG_IRQEN2, PROSLIC_IRQEN2_HOOK);
	si3219x_write_reg(slic, hw, PROSLIC_REG_IRQEN3, 0);
	si3219x_write_reg(slic, hw, PROSLIC_REG_IRQEN4, 0);

	si3219x_read_ram(slic, hw, PROSLIC_RAM_TXACGAIN, &tx_gain);
	si3219x_read_ram(slic, hw, PROSLIC_RAM_RXACGAIN, &rx_gain);
	dev_info(&slic->spi->dev,
		 "%s ch%u audio gain: rxgain=%d dB txgain=%d dB TXACGAIN=0x%08x RXACGAIN=0x%08x (PCMMODE=0x%02x ENHANCE=0x%02x)\n",
		 slic->part_name, hw, rxgain_db, txgain_db, tx_gain, rx_gain,
		 si3219x_read_reg_checked(slic, hw, PROSLIC_REG_PCMMODE),
		 si3219x_read_reg_checked(slic, hw, PROSLIC_REG_ENHANCE));
}

static const char *proslic_patch_bom(const struct en75xx_si3219x *slic)
{
	/* Si3226x CUK boards share the Flyback DSP patch. */
	if (slic->chip_info->family == PROSLIC_FAMILY_SI3226X &&
	    slic->bom_name && !strcasecmp(slic->bom_name, "cuk"))
		return "fb";
	return slic->bom_name;
}

static void en75xx_si3219x_power_down(struct en75xx_si3219x *slic)
{
	unsigned int i;
	int ret;

	if (!slic->init_attempted)
		return;
	for (i = 0; i < slic->n_channels; i++) {
		struct en75xx_proslic_chan *ch = &slic->ch[i];

		si3219x_pcm_enable(ch, false);
		ret = si3219x_power_down_converter(ch);
		if (ret)
			dev_warn(&slic->spi->dev,
				 "ch%u: converter power-down failed: %d\n",
				 ch->hw_chan, ret);
		si3219x_set_linefeed(ch, PROSLIC_LF_OPEN);
	}
	si3219x_set_reset(slic, true);
	slic->init_attempted = false;
}

static void en75xx_si3219x_hw_free(struct en75xx_si3219x *slic)
{
	en75xx_si3219x_power_down(slic);
	en75xx_proslic_cfg_free(&slic->cfg);
	en75xx_proslic_fw_free(&slic->fw);
}

static int en75xx_si3219x_hw_init(struct en75xx_si3219x *slic)
{
	unsigned int i;
	u8 calr1, calr2;
	char rev_letter;
	int ret;

	for (i = 0; i < slic->n_channels; i++) {
		struct en75xx_proslic_chan *ch = &slic->ch[i];

		ret = en75xx_pcm_channel_bit_offset(slic->pcm, ch->pcm_channel);
		if (ret < 0) {
			dev_err(&slic->spi->dev,
				"ch%u: PCM channel %u has no timeslot configured\n",
				ch->hw_chan, ch->pcm_channel);
			return ret;
		}
		ch->pcm_slot = ret;
	}

	/* Load external board/BOM electrical preset configuration first. */
	ret = en75xx_proslic_cfg_load(&slic->spi->dev, slic->chip_info->chipset,
				      slic->bom_name, &slic->cfg);
	if (ret)
		return ret;

	/* Ensure PCLK and FSYNC are active before releasing ProSLIC reset. */
	en75xx_pcm_iface_kick(slic->pcm);
	si3219x_hw_reset(slic);
	slic->init_attempted = true;

	for (i = 0; i < slic->n_channels; i++) {
		ret = si3219x_identify_chan(&slic->ch[i]);
		if (ret)
			goto err;
	}

	rev_letter = proslic_rev_letter(slic->chip_info->family, slic->chip_rev);
	if (!rev_letter) {
		dev_err(&slic->spi->dev, "unsupported %s revision %u\n",
			slic->chip_info->chipset, slic->chip_rev);
		ret = -ENODEV;
		goto err;
	}

	ret = en75xx_proslic_fw_load(&slic->spi->dev, slic->chip_info->chipset,
				     rev_letter, proslic_patch_bom(slic),
				     &slic->fw);
	if (ret)
		goto err;

	ret = si3219x_load_and_verify_patch(slic);
	if (ret)
		goto err;

	for (i = 0; i < slic->n_channels; i++) {
		ret = si3219x_apply_general_pre_cal(&slic->ch[i]);
		if (ret)
			goto err;
	}

	/* MADC offset calibration on all channels. */
	for (i = 0; i < slic->n_channels; i++) {
		ret = si3219x_calibrate(&slic->ch[i], 0x00, 0x00, 0x01,
					PROSLIC_CALR3_CAL_EN,
					PROSLIC_TIMEOUT_MADC_CAL);
		if (ret)
			goto err;
	}

	/* Power up DC-DC converters sequentially to limit peak VDC inrush. */
	for (i = 0; i < slic->n_channels; i++) {
		ret = si3219x_power_up_converter(&slic->ch[i]);
		if (ret)
			goto err;
	}

	/* Standard calibration */
	if (proslic_is_17x_revb(slic)) {
		calr1 = PROSLIC_CAL_17XB_CALR1;
		calr2 = PROSLIC_CAL_17XB_CALR2;
	} else {
		calr1 = PROSLIC_CAL_STD_CALR1;
		calr2 = PROSLIC_CAL_STD_CALR2;
	}

	for (i = 0; i < slic->n_channels; i++) {
		struct en75xx_proslic_chan *ch = &slic->ch[i];
		u8 hw = ch->hw_chan;

		ret = si3219x_calibrate(ch, 0x00, calr1, calr2,
					PROSLIC_CALR3_CAL_EN,
					PROSLIC_TIMEOUT_GEN_CAL);
		if (ret)
			goto err;

		/* Post-calibration general settings */
		ret = si3219x_write_reg(slic, hw, PROSLIC_REG_ENHANCE,
					proslic_is_dual(slic) ?
					slic->cfg.general.enhance :
					(slic->cfg.general.enhance & 0x1f));
		if (!ret)
			ret = si3219x_write_reg(slic, hw, PROSLIC_REG_AUTORD,
						slic->cfg.general.auto_reg);
		if (!ret && slic->cfg.general.zcal_en)
			ret = si3219x_write_reg(slic, hw, PROSLIC_REG_ZCAL_EN,
						0x04);
		if (ret)
			goto err;

		/* Longitudinal balance calibration */
		ret = si3219x_lb_cal(ch);
		if (ret) {
			dev_err(&slic->spi->dev,
				"ch%u: longitudinal balance calibration failed: %d\n",
				hw, ret);
			goto err;
		}

		ret = si3219x_dcfeed_setup(ch);
		if (!ret)
			ret = si3219x_zsynth_setup(ch);
		if (!ret)
			ret = si3219x_apply_chan_gains(ch);
		if (!ret)
			ret = si3219x_ring_setup(ch);
		if (!ret)
			ret = si3219x_pcm_setup(ch);
		if (!ret)
			ret = si3219x_apply_chan_timeslots(ch);
		if (!ret)
			ret = si3219x_set_linefeed(ch, PROSLIC_LF_FWD_ACTIVE);
		if (!ret)
			ret = si3219x_pcm_enable(ch, true);
		if (ret)
			goto err;

		si3219x_apply_post_init(ch);
	}

	return 0;

err:
	en75xx_si3219x_hw_free(slic);
	return ret;
}

static int en75xx_si3219x_probe(struct spi_device *spi)
{
	struct en75xx_si3219x *slic;
	struct device_node *pcm_np;
	const struct proslic_chip_info *info;
	u32 pcm_channels[PROSLIC_MAX_CHANS] = { 0, 1 };
	u32 n_lines = 0, base_line = 0;
	const char *dt_bom = NULL;
	unsigned int i;
	int ret, hook;

	info = of_device_get_match_data(&spi->dev);
	if (!info) {
		const struct spi_device_id *id = spi_get_device_id(spi);

		info = id ? (const struct proslic_chip_info *)id->driver_data :
			    &proslic_info_si3219x;
	}

	slic = devm_kzalloc(&spi->dev, sizeof(*slic), GFP_KERNEL);
	if (!slic)
		return -ENOMEM;
	slic->spi = spi;
	slic->chip_info = info;
	slic->part_name = info->default_name;
	mutex_init(&slic->io_lock);
	mutex_init(&slic->ram_lock);
	INIT_LIST_HEAD(&slic->node);

	if (bom && *bom)
		slic->bom_name = bom;
	else if (!device_property_read_string(&spi->dev, "silabs,bom", &dt_bom) &&
		 dt_bom && *dt_bom)
		slic->bom_name = dt_bom;
	else
		slic->bom_name = info->default_bom;

	n_lines = info->max_channels;
	device_property_read_u32(&spi->dev, "airoha,lines", &n_lines);
	slic->n_channels = clamp_val(n_lines, 1, info->max_channels);

	if (device_property_read_u32_array(&spi->dev, "airoha,pcm-channels",
					   pcm_channels, slic->n_channels)) {
		u32 ch0 = 0;

		device_property_read_u32(&spi->dev, "airoha,pcm-channel", &ch0);
		for (i = 0; i < slic->n_channels; i++)
			pcm_channels[i] = ch0 + i;
	}

	if (device_property_read_u32(&spi->dev, "airoha,line-base", &base_line))
		device_property_read_u32(&spi->dev, "reg", &base_line);

	slic->dcdc_polarity_invert =
		device_property_read_bool(&spi->dev,
					  "silabs,dcdc-polarity-invert");

	for (i = 0; i < slic->n_channels; i++) {
		struct en75xx_proslic_chan *ch = &slic->ch[i];

		ch->slic = slic;
		ch->hw_chan = i;
		ch->pcm_channel = pcm_channels[i];
		ch->line = base_line + i;
		mutex_init(&ch->linefeed_lock);
		INIT_DELAYED_WORK(&ch->hook_work, en75xx_si3219x_hook_work);
		INIT_DELAYED_WORK(&ch->ring_work, en75xx_si3219x_ring_work);
	}

	pcm_np = of_parse_phandle(spi->dev.of_node, "airoha,pcm", 0);
	if (!pcm_np)
		return dev_err_probe(&spi->dev, -EINVAL, "missing airoha,pcm\n");
	slic->pcm = en75xx_pcm_get_by_fwnode(of_fwnode_handle(pcm_np));
	of_node_put(pcm_np);
	if (!slic->pcm)
		return -EPROBE_DEFER;

	slic->reset_gpio = devm_gpiod_get_optional(&spi->dev, "reset",
						   GPIOD_OUT_HIGH);
	if (IS_ERR(slic->reset_gpio)) {
		ret = PTR_ERR(slic->reset_gpio);
		goto err_pcm;
	}

	spi->mode = SPI_MODE_3;
	spi->bits_per_word = 8;
	ret = spi_setup(spi);
	if (ret)
		goto err_pcm;

	mutex_lock(&si3219x_devices_lock);
	ret = en75xx_si3219x_hw_init(slic);
	if (ret) {
		mutex_unlock(&si3219x_devices_lock);
		goto err_pcm;
	}

	for (i = 0; i < slic->n_channels; i++) {
		struct en75xx_proslic_chan *ch = &slic->ch[i];

		ch->voice_line = en75xx_voice_register_line(&spi->dev,
							    slic->pcm,
							    ch->pcm_channel,
							    ch->line,
							    slic->part_name,
							    &en75xx_si3219x_ops,
							    ch);
		if (IS_ERR(ch->voice_line)) {
			ret = PTR_ERR(ch->voice_line);
			ch->voice_line = NULL;
			while (i--)
				en75xx_voice_unregister_line(slic->ch[i].voice_line);
			mutex_unlock(&si3219x_devices_lock);
			goto err_hw;
		}
	}

	spi_set_drvdata(spi, slic);
	list_add_tail(&slic->node, &si3219x_devices);
	mutex_unlock(&si3219x_devices_lock);

	for (i = 0; i < slic->n_channels; i++) {
		struct en75xx_proslic_chan *ch = &slic->ch[i];

		hook = en75xx_si3219x_get_hook(ch);
		ch->last_hook = hook > 0;
		mod_delayed_work(system_wq, &ch->hook_work,
				 msecs_to_jiffies(20));
		dev_info(&spi->dev,
			 "%s ProSLIC ch%u initialized on PCM channel %u (line %u)\n",
			 slic->part_name, ch->hw_chan, ch->pcm_channel,
			 ch->line);
	}
	return 0;

err_hw:
	en75xx_si3219x_hw_free(slic);
err_pcm:
	en75xx_pcm_put(slic->pcm);
	return ret;
}

static void en75xx_si3219x_remove(struct spi_device *spi)
{
	struct en75xx_si3219x *slic = spi_get_drvdata(spi);
	unsigned int i;

	mutex_lock(&si3219x_devices_lock);
	list_del_init(&slic->node);
	mutex_unlock(&si3219x_devices_lock);

	for (i = 0; i < slic->n_channels; i++) {
		cancel_delayed_work_sync(&slic->ch[i].hook_work);
		cancel_delayed_work_sync(&slic->ch[i].ring_work);
		if (slic->ch[i].voice_line)
			en75xx_voice_unregister_line(slic->ch[i].voice_line);
	}
	en75xx_si3219x_hw_free(slic);
	en75xx_pcm_put(slic->pcm);
}

static void en75xx_si3219x_shutdown(struct spi_device *spi)
{
	struct en75xx_si3219x *slic = spi_get_drvdata(spi);
	unsigned int i;

	mutex_lock(&si3219x_devices_lock);
	list_del_init(&slic->node);
	mutex_unlock(&si3219x_devices_lock);

	for (i = 0; i < slic->n_channels; i++) {
		cancel_delayed_work_sync(&slic->ch[i].hook_work);
		cancel_delayed_work_sync(&slic->ch[i].ring_work);
	}
	en75xx_si3219x_power_down(slic);
}

static const struct of_device_id en75xx_si3219x_of_match[] = {
	/* Si3217x (1-ch) */
	{ .compatible = "silabs,si32171", .data = &proslic_info_si3217x },
	{ .compatible = "silabs,si32172", .data = &proslic_info_si3217x },
	{ .compatible = "silabs,si32174", .data = &proslic_info_si3217x },
	{ .compatible = "silabs,si32175", .data = &proslic_info_si3217x },
	{ .compatible = "silabs,si32176", .data = &proslic_info_si3217x },
	{ .compatible = "silabs,si32177", .data = &proslic_info_si3217x },
	{ .compatible = "silabs,si32178", .data = &proslic_info_si3217x },
	{ .compatible = "silabs,si3217x", .data = &proslic_info_si3217x },
	/* Si3218x (1-ch) */
	{ .compatible = "silabs,si32182", .data = &proslic_info_si3218x },
	{ .compatible = "silabs,si32183", .data = &proslic_info_si3218x },
	{ .compatible = "silabs,si32184", .data = &proslic_info_si3218x },
	{ .compatible = "silabs,si32185", .data = &proslic_info_si3218x },
	{ .compatible = "silabs,si3218x", .data = &proslic_info_si3218x },
	/* Si3219x (1-ch) */
	{ .compatible = "silabs,si32192", .data = &proslic_info_si3219x },
	{ .compatible = "silabs,si32193", .data = &proslic_info_si3219x },
	{ .compatible = "silabs,si3219x", .data = &proslic_info_si3219x },
	/* Si3226x (2-ch) */
	{ .compatible = "silabs,si32260", .data = &proslic_info_si3226x },
	{ .compatible = "silabs,si32266", .data = &proslic_info_si3226x },
	{ .compatible = "silabs,si32268", .data = &proslic_info_si3226x },
	{ .compatible = "silabs,si32360", .data = &proslic_info_si3226x },
	{ .compatible = "silabs,si3226x", .data = &proslic_info_si3226x },
	/* Si3228x (2-ch) */
	{ .compatible = "silabs,si32280", .data = &proslic_info_si3228x },
	{ .compatible = "silabs,si32281", .data = &proslic_info_si3228x },
	{ .compatible = "silabs,si32282", .data = &proslic_info_si3228x },
	{ .compatible = "silabs,si32283", .data = &proslic_info_si3228x },
	{ .compatible = "silabs,si32284", .data = &proslic_info_si3228x },
	{ .compatible = "silabs,si32285", .data = &proslic_info_si3228x },
	{ .compatible = "silabs,si32286", .data = &proslic_info_si3228x },
	{ .compatible = "silabs,si32287", .data = &proslic_info_si3228x },
	{ .compatible = "silabs,si3228x", .data = &proslic_info_si3228x },
	{ }
};
MODULE_DEVICE_TABLE(of, en75xx_si3219x_of_match);

static const struct spi_device_id en75xx_si3219x_id[] = {
	{ "si32171", (kernel_ulong_t)&proslic_info_si3217x },
	{ "si32172", (kernel_ulong_t)&proslic_info_si3217x },
	{ "si32174", (kernel_ulong_t)&proslic_info_si3217x },
	{ "si32175", (kernel_ulong_t)&proslic_info_si3217x },
	{ "si32176", (kernel_ulong_t)&proslic_info_si3217x },
	{ "si32177", (kernel_ulong_t)&proslic_info_si3217x },
	{ "si32178", (kernel_ulong_t)&proslic_info_si3217x },
	{ "si3217x", (kernel_ulong_t)&proslic_info_si3217x },
	{ "si32182", (kernel_ulong_t)&proslic_info_si3218x },
	{ "si32183", (kernel_ulong_t)&proslic_info_si3218x },
	{ "si32184", (kernel_ulong_t)&proslic_info_si3218x },
	{ "si32185", (kernel_ulong_t)&proslic_info_si3218x },
	{ "si3218x", (kernel_ulong_t)&proslic_info_si3218x },
	{ "si32192", (kernel_ulong_t)&proslic_info_si3219x },
	{ "si32193", (kernel_ulong_t)&proslic_info_si3219x },
	{ "si3219x", (kernel_ulong_t)&proslic_info_si3219x },
	{ "si32260", (kernel_ulong_t)&proslic_info_si3226x },
	{ "si32266", (kernel_ulong_t)&proslic_info_si3226x },
	{ "si32268", (kernel_ulong_t)&proslic_info_si3226x },
	{ "si32360", (kernel_ulong_t)&proslic_info_si3226x },
	{ "si3226x", (kernel_ulong_t)&proslic_info_si3226x },
	{ "si32280", (kernel_ulong_t)&proslic_info_si3228x },
	{ "si32281", (kernel_ulong_t)&proslic_info_si3228x },
	{ "si32282", (kernel_ulong_t)&proslic_info_si3228x },
	{ "si32283", (kernel_ulong_t)&proslic_info_si3228x },
	{ "si32284", (kernel_ulong_t)&proslic_info_si3228x },
	{ "si32285", (kernel_ulong_t)&proslic_info_si3228x },
	{ "si32286", (kernel_ulong_t)&proslic_info_si3228x },
	{ "si32287", (kernel_ulong_t)&proslic_info_si3228x },
	{ "si3228x", (kernel_ulong_t)&proslic_info_si3228x },
	{ }
};
MODULE_DEVICE_TABLE(spi, en75xx_si3219x_id);

static struct spi_driver en75xx_si3219x_driver = {
	.driver = {
		.name = "en75xx-si3219x",
		.of_match_table = en75xx_si3219x_of_match,
	},
	.id_table = en75xx_si3219x_id,
	.probe = en75xx_si3219x_probe,
	.remove = en75xx_si3219x_remove,
	.shutdown = en75xx_si3219x_shutdown,
};
module_spi_driver(en75xx_si3219x_driver);

MODULE_DESCRIPTION("Pure GPL-2.0 Silicon Labs Si3217x/18x/19x/26x/28x ProSLIC FXS driver for EN75xx");
MODULE_FIRMWARE("en75xx/proslic/si3217x_b_fb.fw");
MODULE_FIRMWARE("en75xx/proslic/si3217x_b_bb.fw");
MODULE_FIRMWARE("en75xx/proslic/si3217x_c_fb.fw");
MODULE_FIRMWARE("en75xx/proslic/si3217x_fb_cfg.fw");
MODULE_FIRMWARE("en75xx/proslic/si3217x_bb_cfg.fw");
MODULE_FIRMWARE("en75xx/proslic/si3217x_cfg.fw");
MODULE_FIRMWARE("en75xx/proslic/si3218x_a_lcqc.fw");
MODULE_FIRMWARE("en75xx/proslic/si3218x_lcqc_cfg.fw");
MODULE_FIRMWARE("en75xx/proslic/si3218x_cfg.fw");
MODULE_FIRMWARE("en75xx/proslic/si3219x_a_lcqc.fw");
MODULE_FIRMWARE("en75xx/proslic/si3219x_a.fw");
MODULE_FIRMWARE("en75xx/proslic/si3219x_lcqc_cfg.fw");
MODULE_FIRMWARE("en75xx/proslic/si3219x_cfg.fw");
MODULE_FIRMWARE("en75xx/proslic/si3226x_c_fb.fw");
MODULE_FIRMWARE("en75xx/proslic/si3226x_c_tss.fw");
MODULE_FIRMWARE("en75xx/proslic/si3226x_c_tss_iso.fw");
MODULE_FIRMWARE("en75xx/proslic/si3226x_fb_cfg.fw");
MODULE_FIRMWARE("en75xx/proslic/si3226x_cuk_cfg.fw");
MODULE_FIRMWARE("en75xx/proslic/si3226x_cfg.fw");
MODULE_FIRMWARE("en75xx/proslic/si3228x_a_lcqc.fw");
MODULE_FIRMWARE("en75xx/proslic/si3228x_lcqc_cfg.fw");
MODULE_FIRMWARE("en75xx/proslic/si3228x_cfg.fw");
MODULE_LICENSE("GPL");
