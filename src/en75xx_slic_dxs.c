// SPDX-License-Identifier: GPL-2.0
/*
 * Pure GPL-2.0 Linux kernel driver for MaxLinear/Intel DUSLIC-XS
 * (PEF32001 / PEF32002) FXS SLICs on Airoha/EcoNet EN75xx SoCs.
 *
 * Speaks the DUSLIC-XS CSI/SPI host register and 32-bit mailbox protocol
 * directly over the Linux SPI/CSI bus, loading external PRAM patch
 * (DXS_FW.bin, optional) and BBD coefficient/calibration (DXS_BBD.bin,
 * required) blobs via request_firmware().
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include <en75xx_voice.h>
#include <en75xx_dxs_kernel.h>
#include "en75xx_dxs_regs.h"

#define DXS_POLL_INTERVAL_MS		20
#define DXS_CMD_TIMEOUT_MS		3000
#define DXS_OPMODE_TIMEOUT_MS		500
#define DXS_CALIBRATE_TIMEOUT_MS	500
#define DXS_MBI_POLL_LOOPS		1000
#define DXS_RESET_MIN_MS		1
#define DXS_RESET_MAX_MS		1000
#define DXS_BBD_MAX_BLOCKS_PER_TAG	10

static char *bringup_mode;
module_param(bringup_mode, charp, 0444);
MODULE_PARM_DESC(bringup_mode,
		 "Override DTS mode: identify, firmware, start, bbd, calibrate or voice");

static unsigned int stage_wait_ms = 1000;
module_param(stage_wait_ms, uint, 0444);
MODULE_PARM_DESC(stage_wait_ms,
		 "Diagnostic stage settling time (100..60000 ms); unused in voice mode");

static bool event_trace;
module_param(event_trace, bool, 0644);
MODULE_PARM_DESC(event_trace,
		 "Trace DXS mailbox events, opmode transitions, and faults");

struct en75xx_dxs_spi {
	struct spi_device *spi;
	struct gpio_desc *reset_gpio;
	u32 reset_interval_ms;
	u32 index;
	bool csi;
	bool en7523_csi;
};

struct dxs_pcm_cfg {
	u32 dcl_freq;
	u8 max_timeslots;
	u8 tx_edge;
	u8 rx_edge;
	u8 tx_offset;
	u8 rx_offset;
};

struct en75xx_dxs;

struct en75xx_dxs_line {
	struct en75xx_dxs *dxs;
	struct en75xx_voice_line *voice;
	struct delayed_work ring_work;
	u8 chan;
	u32 pcm_channel;
	u8 pcm_rx_slot;
	u8 pcm_tx_slot;
	bool pcm_active;
	bool hook;
	bool notified_hook;
	bool ringing;
	bool ring_cadence;
	bool ring_phase_on;
	unsigned int ring_on_ms;
	unsigned int ring_off_ms;
	u8 curr_opmode;
	u8 saved_linefeed_opmode;
	bool opmode_pending;
	bool opmode_rejected;
	bool cal_needed;
	bool cal_running;
	bool cal_done;
	u32 faults;
};

struct en75xx_dxs {
	struct device *dev;
	struct en75xx_dxs_spi *bus;
	struct en75xx_pcm *pcm;
	struct en75xx_dxs_line line[DXS_MAX_CHANNELS];
	struct delayed_work events;
	struct mutex lock;
	struct mutex spi_lock;
	struct dxs_pcm_cfg pcm_cfg;
	enum dxs_dcdc_type dcdc_type;
	unsigned int count;
	bool spi_active;
	bool spi_setup_busy;
	bool irq_registered;
	bool pcm_if_enabled;
	bool stopping;
	bool boot_fin;
	u16 mbi_free_bytes;
	u32 sys_ctrl_word;
	u32 hw_version;
	u32 fw_version;
	u32 loaded_fw;
	u8 fw_major;
	u8 chip_ch_flag;
	u32 faults;
	/* Synchronous mailbox read response buffer (protected by spi_lock) */
	bool cmd_resp_ready;
	u32 cmd_resp[DXS_MBX_MAX_WORDS];
	u8 cmd_resp_words;
};

/* ========================================================================= */
/* Low-level SPI / CSI Register & Mailbox Transport                          */
/* ========================================================================= */

static int dxs_spi_write_raw(struct en75xx_dxs *dxs, u8 offset,
			     const void *buf, size_t len, bool is_mbx)
{
	struct en75xx_dxs_spi *bus = dxs->bus;
	u8 tx_buf[DXS_SPI_MAX_XFER];
	size_t written = 0;

	if (!bus || !bus->spi || !len || (offset & 1))
		return -EINVAL;

	tx_buf[0] = DXS_SPI_HDR_WRITE;
	tx_buf[1] = offset;
	if (!bus->csi && len > 2 && !is_mbx)
		tx_buf[1] |= DXS_SPI_HDR_AUTOINC;

	while (written < len) {
		size_t frag = len - written;
		size_t max_frag = DXS_SPI_MAX_XFER - DXS_SPI_HDR_LEN;
		size_t tx_len = DXS_SPI_HDR_LEN;
		int ret;

		if (frag > max_frag)
			frag = max_frag;
		if (bus->csi && frag > DXS_CSI_MAX_PAYLOAD)
			frag = DXS_CSI_MAX_PAYLOAD;
		if (is_mbx && frag > 4)
			frag -= frag % 4;

		if (is_mbx) {
			const u32 *words = buf;
			size_t i;

			for (i = 0; i < frag; i += 4)
				put_unaligned_be32(words[(written + i) / 4],
						   &tx_buf[tx_len + i]);
		} else {
			const u16 *words = buf;
			size_t i;

			for (i = 0; i < frag; i += 2)
				put_unaligned_be16(words[(written + i) / 2],
						   &tx_buf[tx_len + i]);
		}

		tx_len += frag;
		written += frag;

		/*
		 * CSI framing duplicates a standalone 16-bit register write
		 * into a 6-byte frame: 7e <off> <hi> <lo> <hi> <lo>.
		 */
		if (bus->csi && !is_mbx && frag == 2) {
			tx_buf[tx_len] = tx_buf[DXS_SPI_HDR_LEN];
			tx_buf[tx_len + 1] = tx_buf[DXS_SPI_HDR_LEN + 1];
			tx_len += 2;
		}

		ret = spi_write_then_read(bus->spi, tx_buf, tx_len, NULL, 0);
		if (ret)
			return ret;
	}

	return 0;
}

static int dxs_spi_read_raw(struct en75xx_dxs *dxs, u8 offset,
			    void *buf, size_t len, bool is_mbx)
{
	struct en75xx_dxs_spi *bus = dxs->bus;
	u8 tx_buf[DXS_SPI_HDR_LEN];
	u8 rx_buf[DXS_SPI_MAX_XFER];
	size_t done = 0;

	if (!bus || !bus->spi || !len || (offset & 1))
		return -EINVAL;

	tx_buf[0] = DXS_SPI_HDR_READ;
	tx_buf[1] = offset;
	if (!bus->csi && len > 2 && !is_mbx)
		tx_buf[1] |= DXS_SPI_HDR_AUTOINC;

	while (done < len) {
		size_t frag = len - done;
		size_t max_frag = DXS_SPI_MAX_XFER - DXS_SPI_HDR_LEN;
		size_t rx_len, rx_off;
		int ret;

		if (frag > max_frag)
			frag = max_frag;
		if (bus->csi && frag > DXS_CSI_MAX_PAYLOAD)
			frag = DXS_CSI_MAX_PAYLOAD;
		if (is_mbx && frag > 4)
			frag -= frag % 4;

		/*
		 * CSI always reads 10 bytes and shifts useful payload by 1 byte.
		 */
		rx_len = bus->csi ? DXS_CSI_READ_LEN : frag;
		rx_off = bus->csi ? DXS_CSI_READ_OFFSET : 0;

		ret = spi_write_then_read(bus->spi, tx_buf, sizeof(tx_buf),
					  rx_buf, rx_len);
		if (ret)
			return ret;

		if (is_mbx) {
			u32 *words = buf;
			size_t i;

			for (i = 0; i < frag; i += 4)
				words[(done + i) / 4] =
					get_unaligned_be32(&rx_buf[rx_off + i]);
		} else {
			u16 *words = buf;
			size_t i;

			for (i = 0; i < frag; i += 2)
				words[(done + i) / 2] =
					get_unaligned_be16(&rx_buf[rx_off + i]);
		}

		done += frag;
	}

	return 0;
}

static int dxs_spi_setup_locked(struct en75xx_dxs *dxs)
{
	const u16 cfg_val = DXS_CFG_SC_MD | DXS_CFG_8BIT_EN;
	unsigned int loop, retries = 0;
	u16 rb = 0;
	int ret;

	if (dxs->spi_active || dxs->spi_setup_busy)
		return 0;

	dxs->spi_setup_busy = true;

	for (loop = 0; loop <= 400; loop++) {
		ret = dxs_spi_write_raw(dxs, DXS_REG_HOST_CFG, &cfg_val,
					sizeof(cfg_val), false);
		if (ret)
			break;

		ret = dxs_spi_read_raw(dxs, DXS_REG_HOST_CFG, &rb,
				       sizeof(rb), false);
		if (ret)
			break;

		if (rb == cfg_val) {
			dxs->spi_setup_busy = false;
			dxs->spi_active = true;
			return 0;
		}

		if (rb != 0xffff) {
			if (++retries > 3) {
				ret = -EIO;
				break;
			}
		}

		msleep(5);
	}

	dxs->spi_setup_busy = false;
	return ret ? ret : -ETIMEDOUT;
}

static int dxs_reg_write_locked(struct en75xx_dxs *dxs, u8 reg, u16 val)
{
	int ret = dxs_spi_setup_locked(dxs);

	if (ret)
		return ret;
	return dxs_spi_write_raw(dxs, reg, &val, sizeof(val), false);
}

static int dxs_reg_read_locked(struct en75xx_dxs *dxs, u8 reg, u16 *val)
{
	int ret = dxs_spi_setup_locked(dxs);

	if (ret)
		return ret;
	return dxs_spi_read_raw(dxs, reg, val, sizeof(*val), false);
}

static int dxs_reg_write(struct en75xx_dxs *dxs, u8 reg, u16 val)
{
	int ret;

	mutex_lock(&dxs->spi_lock);
	ret = dxs_reg_write_locked(dxs, reg, val);
	mutex_unlock(&dxs->spi_lock);
	return ret;
}

static int dxs_reg_read(struct en75xx_dxs *dxs, u8 reg, u16 *val)
{
	int ret;

	mutex_lock(&dxs->spi_lock);
	ret = dxs_reg_read_locked(dxs, reg, val);
	mutex_unlock(&dxs->spi_lock);
	return ret;
}

static u16 dxs_runtime_host_cfg(struct en75xx_dxs *dxs)
{
	u16 cfg = DXS_CFG_SC_MD | DXS_CFG_8BIT_EN;

	if (dxs->bus && dxs->bus->en7523_csi)
		cfg |= DXS_CFG_INT_POS;
	return cfg;
}

static int dxs_reg_access_test(struct en75xx_dxs *dxs)
{
	u16 orig = 0, val;
	unsigned int i;
	int ret;

	ret = dxs_reg_read(dxs, DXS_REG_ACCESS_TEST, &orig);
	if (ret)
		return ret;

	for (i = 0; i <= 31; i++) {
		ret = dxs_reg_write(dxs, DXS_REG_ACCESS_TEST, (u16)i);
		if (ret)
			return ret;
		ret = dxs_reg_read(dxs, DXS_REG_ACCESS_TEST, &val);
		if (ret)
			return ret;
		if (val != (u16)i) {
			dev_err(dxs->dev,
				"DXS access test mismatch: wrote %#x read %#x\n",
				i, val);
			dxs_reg_write(dxs, DXS_REG_ACCESS_TEST, orig);
			return -EIO;
		}
	}

	return dxs_reg_write(dxs, DXS_REG_ACCESS_TEST, orig);
}

/* ========================================================================= */
/* Mailbox Command / Outbox Transport                                        */
/* ========================================================================= */

static int dxs_mbx_wait_inbox_locked(struct en75xx_dxs *dxs, u16 bytes)
{
	unsigned int i;
	u16 reg = 0;
	int ret;

	for (i = 0; i < DXS_MBI_POLL_LOOPS; i++) {
		if (dxs->mbi_free_bytes < bytes) {
			ret = dxs_reg_read_locked(dxs, DXS_REG_HOST_LEN, &reg);
			if (ret)
				return ret;
			dxs->mbi_free_bytes = (reg & 0x00ffU) << 1;
		}
		if (dxs->mbi_free_bytes >= bytes) {
			dxs->mbi_free_bytes -= bytes;
			return 0;
		}
		usleep_range(100, 200);
	}

	return -ETIMEDOUT;
}

static int dxs_mbx_write_locked(struct en75xx_dxs *dxs, const u32 *words,
				u8 nwords)
{
	u16 bytes = nwords * sizeof(u32);
	int ret;

	if (!nwords || bytes > DXS_MBX_SIZE_BYTES)
		return -EINVAL;

	ret = dxs_mbx_wait_inbox_locked(dxs, bytes);
	if (ret)
		return ret;

	return dxs_spi_write_raw(dxs, DXS_REG_HOST_DATA, words, bytes, true);
}

static int dxs_cmd_write(struct en75xx_dxs *dxs, const u32 *words, u8 nwords)
{
	int ret;

	mutex_lock(&dxs->spi_lock);
	ret = dxs_mbx_write_locked(dxs, words, nwords);
	mutex_unlock(&dxs->spi_lock);
	return ret;
}

static int dxs_obx_read_words_locked(struct en75xx_dxs *dxs, u32 *dst,
				     u8 max_words, u8 *out_words)
{
	u16 len_reg = 0, words16;
	int ret;

	*out_words = 0;
	ret = dxs_reg_read_locked(dxs, DXS_REG_HOST_LEN, &len_reg);
	if (ret)
		return ret;

	words16 = len_reg >> 8;
	if ((words16 & 1) || words16 > (DXS_MBX_SIZE_BYTES / 2)) {
		dxs->faults |= DXS_FAULT_MBX_ERR;
		return -EPROTO;
	}
	if (!words16)
		return 0;

	if (words16 > (u16)max_words * 2)
		words16 = (u16)max_words * 2;

	ret = dxs_spi_read_raw(dxs, DXS_REG_HOST_DATA, dst,
			       words16 * sizeof(u16), true);
	if (ret)
		return ret;

	*out_words = words16 / 2;
	return 0;
}

static void dxs_handle_event_locked(struct en75xx_dxs *dxs, const u32 *msg,
				    u8 payload_words)
{
	u32 hdr = msg[0];
	u8 mod = dxs_hdr_mod(hdr);
	u8 ecmd = dxs_hdr_ecmd(hdr);
	u8 chan = dxs_hdr_chan(hdr);

	if (event_trace)
		dev_info(dxs->dev,
			 "DXS evt hdr=%#010x p0=%#010x p1=%#010x\n",
			 hdr, payload_words ? msg[1] : 0,
			 payload_words > 1 ? msg[2] : 0);

	if (mod == DXS_EVT_MOD_SYS) {
		if (ecmd == DXS_EVT_ECMD_BOOTFIN) {
			dxs->boot_fin = true;
		} else if (ecmd == DXS_EVT_ECMD_CMDERR && payload_words >= 2) {
			u32 ack = dxs_cmd_hdr(false, DXS_CMD_EOP, 0,
					      DXS_MOD_SYS, DXS_ECMD_SYS_CERR_ACK, 0);

			dxs->faults |= DXS_FAULT_CMD_ERR;
			dev_err_ratelimited(dxs->dev,
					    "DXS command error: reason=%#x rejected=%#010x\n",
					    msg[1] & 0x3fffU, msg[2]);
			dxs_mbx_write_locked(dxs, &ack, 1);
		} else if (ecmd == DXS_EVT_ECMD_INTERR && payload_words >= 1) {
			u8 err_code = msg[1] & 0x1fU;

			if (err_code == DXS_INTERR_CLK_FAIL)
				dxs->faults |= DXS_FAULT_CLK_FAIL;
			else if (err_code == DXS_INTERR_SYNC_FAIL)
				dxs->faults |= DXS_FAULT_SYNC_FAIL;
			dev_warn_ratelimited(dxs->dev,
					     "DXS internal error event %u\n",
					     err_code);
		}
		return;
	}

	if (mod == DXS_EVT_MOD_ALI && ecmd == DXS_EVT_ECMD_SDD &&
	    payload_words >= 1 && chan < DXS_MAX_CHANNELS) {
		struct en75xx_dxs_line *line = &dxs->line[chan];
		u8 evt = msg[1] & 0x1fU;
		u8 opmode = (msg[1] >> 8) & 0xffU;

		switch (evt) {
		case DXS_EVT_SDD_ONH:
			WRITE_ONCE(line->hook, false);
			break;
		case DXS_EVT_SDD_OFFH:
			WRITE_ONCE(line->hook, true);
			WRITE_ONCE(line->ringing, false);
			WRITE_ONCE(line->ring_cadence, false);
			break;
		case DXS_EVT_SDD_OPC:
			WRITE_ONCE(line->curr_opmode, opmode);
			WRITE_ONCE(line->opmode_rejected, false);
			WRITE_ONCE(line->opmode_pending, false);
			if (opmode == DXS_OPMODE_CALIBRATE) {
				line->cal_running = true;
			} else if (line->cal_running) {
				line->cal_running = false;
				line->cal_done = true;
				line->cal_needed = false;
			}
			break;
		case DXS_EVT_SDD_OMI:
		case DXS_EVT_SDD_OPM_DIS:
			WRITE_ONCE(line->opmode_rejected, true);
			WRITE_ONCE(line->opmode_pending, false);
			break;
		case DXS_EVT_SDD_OTEMP:
			line->faults |= DXS_FAULT_OVERTEMP;
			dxs->faults |= DXS_FAULT_OVERTEMP;
			WRITE_ONCE(line->curr_opmode, DXS_OPMODE_DISABLED);
			WRITE_ONCE(line->opmode_pending, false);
			dev_warn_ratelimited(dxs->dev,
					     "DXS ch %u over-temperature fault\n",
					     chan);
			break;
		case DXS_EVT_SDD_OTEMP_FIN:
			line->faults &= ~DXS_FAULT_OVERTEMP;
			break;
		case DXS_EVT_SDD_GF:
			line->faults |= DXS_FAULT_GROUND_FAULT;
			dxs->faults |= DXS_FAULT_GROUND_FAULT;
			WRITE_ONCE(line->curr_opmode, DXS_OPMODE_DISABLED);
			WRITE_ONCE(line->opmode_pending, false);
			dev_warn_ratelimited(dxs->dev,
					     "DXS ch %u ground fault\n", chan);
			break;
		case DXS_EVT_SDD_GF_FIN:
			line->faults &= ~DXS_FAULT_GROUND_FAULT;
			break;
		case DXS_EVT_SDD_GK:
			line->faults |= DXS_FAULT_GROUND_KEY;
			dxs->faults |= DXS_FAULT_GROUND_KEY;
			break;
		case DXS_EVT_SDD_GK_FIN:
			line->faults &= ~DXS_FAULT_GROUND_KEY;
			break;
		default:
			break;
		}
	}
}

static int dxs_service_outbox_locked(struct en75xx_dxs *dxs)
{
	u16 int1 = 0, int2 = 0;
	u32 msg[DXS_MBX_MAX_WORDS];
	u8 got = 0;
	int ret;

	if (!dxs->spi_active)
		return 0;

	ret = dxs_reg_read_locked(dxs, DXS_REG_HOST_INT1, &int1);
	if (ret)
		return ret;

	if (int1 & DXS_INT1_ERR) {
		ret = dxs_reg_read_locked(dxs, DXS_REG_HOST_INT2, &int2);
		if (!ret) {
			if (int2 & (DXS_INT2_OBX_UFL | DXS_INT2_IBX_OFL)) {
				dxs->faults |= DXS_FAULT_MBX_ERR;
				dev_warn_ratelimited(dxs->dev,
						     "DXS mailbox error INT2=%#x\n",
						     int2);
			}
			dxs_reg_write_locked(dxs, DXS_REG_HOST_INT2, int2);
		}
	}

	if (!(int1 & DXS_INT1_OBX_RDY))
		return 0;

	while (true) {
		u8 pay_bytes, pay_words, read_words = 0;
		u32 hdr;

		ret = dxs_obx_read_words_locked(dxs, &msg[0], 1, &got);
		if (ret || got != 1)
			break;

		hdr = msg[0];
		pay_bytes = dxs_hdr_len(hdr);
		pay_words = pay_bytes / 4;

		if ((pay_bytes & 3) || pay_words > (DXS_MBX_MAX_WORDS - 1)) {
			dev_err_ratelimited(dxs->dev,
					    "DXS outbox out of sync: hdr=%#010x\n",
					    hdr);
			dxs->faults |= DXS_FAULT_MBX_ERR;
			return -EPROTO;
		}

		if (pay_words > 0) {
			ret = dxs_obx_read_words_locked(dxs, &msg[1],
							pay_words, &read_words);
			if (ret || read_words != pay_words)
				return ret ? ret : -EPROTO;
		}

		if (dxs_hdr_cmd(hdr) == DXS_CMD_EVT) {
			dxs_handle_event_locked(dxs, msg, pay_words);
		} else if (dxs_hdr_is_read(hdr)) {
			memcpy(dxs->cmd_resp, msg,
			       (pay_words + 1) * sizeof(u32));
			dxs->cmd_resp_words = pay_words + 1;
			dxs->cmd_resp_ready = true;
		} else {
			dev_warn_ratelimited(dxs->dev,
					     "DXS unexpected outbox hdr=%#010x\n",
					     hdr);
		}
	}

	return ret;
}

static int dxs_cmd_read(struct en75xx_dxs *dxs, u32 hdr, u32 *resp,
			u8 resp_words)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(DXS_CMD_TIMEOUT_MS);
	u32 req = hdr | DXS_HDR_RW_BIT;
	int ret;

	if (!resp || !resp_words || resp_words > DXS_MBX_MAX_WORDS)
		return -EINVAL;

	mutex_lock(&dxs->spi_lock);
	dxs->cmd_resp_ready = false;
	ret = dxs_mbx_write_locked(dxs, &req, 1);
	if (ret) {
		mutex_unlock(&dxs->spi_lock);
		return ret;
	}

	while (!dxs->cmd_resp_ready) {
		ret = dxs_service_outbox_locked(dxs);
		if (ret) {
			mutex_unlock(&dxs->spi_lock);
			return ret;
		}
		if (dxs->cmd_resp_ready)
			break;
		if (time_after(jiffies, deadline)) {
			mutex_unlock(&dxs->spi_lock);
			return -ETIMEDOUT;
		}
		mutex_unlock(&dxs->spi_lock);
		usleep_range(500, 1000);
		mutex_lock(&dxs->spi_lock);
	}

	if (dxs->cmd_resp_words < resp_words) {
		mutex_unlock(&dxs->spi_lock);
		return -EPROTO;
	}
	memcpy(resp, dxs->cmd_resp, resp_words * sizeof(u32));
	dxs->cmd_resp_ready = false;
	mutex_unlock(&dxs->spi_lock);
	return 0;
}

/* ========================================================================= */
/* Reset, Boot, Version, and Firmware Patch Download                         */
/* ========================================================================= */

static void dxs_gpio_reset(struct en75xx_dxs *dxs)
{
	struct en75xx_dxs_spi *bus = dxs->bus;

	if (!bus || !bus->reset_gpio)
		return;

	gpiod_set_value_cansleep(bus->reset_gpio, 1);
	msleep(bus->reset_interval_ms);
	gpiod_set_value_cansleep(bus->reset_gpio, 0);
	msleep(bus->reset_interval_ms);
}

static int dxs_wait_boot_finished(struct en75xx_dxs *dxs, unsigned int loops)
{
	u16 binf = 0;
	unsigned int i;
	int ret;

	for (i = 0; i < loops; i++) {
		ret = dxs_reg_read(dxs, DXS_REG_HOST_BINF, &binf);
		if (!ret && (binf & DXS_BINF_STATE_MASK) >= DXS_BINF_BOOT_DONE)
			return 0;
		msleep(2);
	}

	return -ETIMEDOUT;
}

static int dxs_init_irq_regs(struct en75xx_dxs *dxs)
{
	int ret;

	ret = dxs_reg_write(dxs, DXS_REG_HOST_IEN1,
			    DXS_INT1_OBX_RDY | DXS_INT1_ERR);
	if (ret)
		return ret;

	return dxs_reg_write(dxs, DXS_REG_HOST_IEN2,
			     DXS_INT2_OBX_UFL | DXS_INT2_IBX_OFL);
}

static int dxs_reset_controller(struct en75xx_dxs *dxs, u16 boot_mode)
{
	u32 cmd[2];
	unsigned int ch;
	int ret;

	if (dxs->spi_active) {
		for (ch = 0; ch < DXS_MAX_CHANNELS; ch++) {
			cmd[0] = dxs_cmd_hdr(false, DXS_CMD_SDD, ch,
					     DXS_MOD_SDD, DXS_ECMD_SDD_OPMODE, 4);
			cmd[1] = (u32)DXS_OPMODE_DISABLED << 16;
			dxs_cmd_write(dxs, cmd, 2);
		}
		msleep(100);
	}

	ret = dxs_reg_write(dxs, DXS_REG_HOST_BCFG, boot_mode);
	if (ret)
		return ret;

	dxs->boot_fin = false;
	dxs->mbi_free_bytes = 0;
	dxs->cmd_resp_ready = false;

	ret = dxs_reg_write(dxs, DXS_REG_HOST_CFG,
			    DXS_CFG_RST_CORE | DXS_CFG_8BIT_EN);
	if (ret)
		return ret;

	if (boot_mode == DXS_BCFG_BOOT_ROM)
		ret = dxs_wait_boot_finished(dxs, 500);

	return ret;
}

static int dxs_read_version(struct en75xx_dxs *dxs, u32 *hw, u32 *fw,
			    unsigned int *channels)
{
	u32 hdr = dxs_cmd_hdr(true, DXS_CMD_EOP, 0, DXS_MOD_SYS,
			      DXS_ECMD_SYS_VERS, 12);
	u32 resp[4] = { 0 };
	u8 dev_id, ch_flag, maj, min, hf;
	int ret;

	ret = dxs_cmd_read(dxs, hdr, resp, 4);
	if (ret)
		return ret;

	dev_id = resp[1] & 0xffU;
	ch_flag = (resp[1] >> 8) & 0x01U;
	maj = (resp[2] >> 24) & 0xffU;
	min = (resp[2] >> 16) & 0xffU;
	hf = (resp[2] >> 8) & 0xffU;

	dxs->hw_version = dev_id & 0x1fU;
	dxs->fw_version = ((u32)maj << 24) | ((u32)min << 16) | ((u32)hf << 8);
	dxs->fw_major = maj & 0x7fU;
	dxs->chip_ch_flag = ch_flag;

	if (hw)
		*hw = dxs->hw_version;
	if (fw)
		*fw = dxs->fw_version;
	if (channels)
		*channels = ch_flag ? 1 : 2;

	return 0;
}

static int dxs_download_pram(struct en75xx_dxs *dxs, const u8 *patch,
			     size_t patch_len)
{
	u32 buf[DXS_MBX_MAX_WORDS];
	size_t pos = 0;
	int ret;

	if (!patch || !patch_len || (patch_len & 3))
		return -EINVAL;

	ret = dxs_reset_controller(dxs, DXS_BCFG_BOOT_SPI);
	if (ret)
		return ret;

	mutex_lock(&dxs->spi_lock);
	while (pos < patch_len) {
		size_t chunk = min_t(size_t, patch_len - pos, DXS_MBX_SIZE_BYTES);
		size_t i;

		chunk -= chunk % 4;
		for (i = 0; i < chunk; i += 4)
			buf[i / 4] = get_unaligned_be32(&patch[pos + i]);

		ret = dxs_spi_write_raw(dxs, DXS_REG_HOST_DATA, buf, chunk, true);
		if (ret)
			break;
		pos += chunk;
	}
	mutex_unlock(&dxs->spi_lock);
	if (ret)
		return ret;

	ret = dxs_wait_boot_finished(dxs, 50);
	if (ret)
		return ret;

	return dxs_reg_write(dxs, DXS_REG_HOST_BCFG, DXS_BCFG_BOOT_ROM);
}

static int dxs_select_fw_slice(const u8 *data, size_t size, u8 rom_major,
			       u8 ch_flag, const u8 **slice, size_t *slice_len)
{
	u32 type, length, magic, version, timestamp;
	u32 v11_off, v11_len, v12_1_off, v12_1_len, v12_2_off, v12_2_len;
	u32 off = 0, len = 0;

	if (!data || size < DXS_FW_HDR_BYTES || size > DXS_FW_MAX_SIZE)
		return -EINVAL;

	type = get_unaligned_be32(data + 0);
	length = get_unaligned_be32(data + 4);
	magic = get_unaligned_be32(data + 8);
	version = get_unaligned_be32(data + 12);
	timestamp = get_unaligned_be32(data + 16);
	v11_off = get_unaligned_be32(data + 20);
	v11_len = get_unaligned_be32(data + 24);
	v12_1_off = get_unaligned_be32(data + 28);
	v12_1_len = get_unaligned_be32(data + 32);
	v12_2_off = get_unaligned_be32(data + 36);
	v12_2_len = get_unaligned_be32(data + 40);

	if (type != DXS_FW_TYPE_GLOBAL_V1 || magic != DXS_FW_GLOBAL_MAGIC ||
	    !version || !timestamp ||
	    (size_t)length + DXS_FW_HDR_BYTES != size ||
	    (u64)v11_len + v12_1_len + v12_2_len != length)
		return -EINVAL;

	switch (rom_major) {
	case 1:
		off = v11_off;
		len = v11_len;
		break;
	case 2:
		if (ch_flag == 0) {
			if (v12_2_len <= DXS_FW_V12_FOOTER_BYTES)
				return -EINVAL;
			off = v12_2_off;
			len = v12_2_len - DXS_FW_V12_FOOTER_BYTES;
		} else {
			if (v12_1_len <= DXS_FW_V12_FOOTER_BYTES)
				return -EINVAL;
			off = v12_1_off;
			len = v12_1_len - DXS_FW_V12_FOOTER_BYTES;
		}
		break;
	default:
		return -ENOTSUPP;
	}

	if (!len || (u64)off + len > length)
		return -EINVAL;

	*slice = data + DXS_FW_HDR_BYTES + off;
	*slice_len = len;
	return 0;
}

static int dxs_boot_firmware(struct en75xx_dxs *dxs, const struct firmware *fw)
{
	u32 hw = 0, version = 0;
	unsigned int count = 0;
	u16 cfg, rb = 0;
	int ret;

	ret = dxs_read_version(dxs, &hw, &version, &count);
	if (ret)
		return ret;

	dev_info(dxs->dev, "DXS ROM: HW %#x FW %#x, %u FXS\n",
		 hw, version, count);
	if (count != dxs->count) {
		dev_err(dxs->dev, "DXS has %u FXS; DTS describes %u\n",
			count, dxs->count);
		return -ENODEV;
	}

	if (fw) {
		const u8 *slice = NULL;
		size_t slice_len = 0;

		ret = dxs_select_fw_slice(fw->data, fw->size, dxs->fw_major,
					  dxs->chip_ch_flag, &slice, &slice_len);
		if (ret) {
			dev_err(dxs->dev, "DXS firmware container invalid: %d\n", ret);
			return ret;
		}

		ret = dxs_download_pram(dxs, slice, slice_len);
		if (ret)
			return ret;

		ret = dxs_init_irq_regs(dxs);
		if (ret)
			return ret;

		ret = dxs_read_version(dxs, &hw, &version, &count);
		if (ret)
			return ret;
		if (count != dxs->count)
			return -ENODEV;
	} else {
		dev_info(dxs->dev, "DXS: no PRAM patch provided, using ROM firmware\n");
	}

	cfg = dxs_runtime_host_cfg(dxs);
	ret = dxs_reg_write(dxs, DXS_REG_HOST_CFG, cfg);
	if (!ret)
		ret = dxs_reg_read(dxs, DXS_REG_HOST_CFG, &rb);
	if (ret || (rb & 0x0007U) != cfg) {
		dev_err(dxs->dev,
			"DXS runtime HOST_CFG mismatch: wrote %#x read %#x ret=%d\n",
			cfg, rb, ret);
		return ret ? ret : -EIO;
	}

	dxs->loaded_fw = version;
	dev_info(dxs->dev, "DXS firmware running: HW %#x FW %#x, %u FXS\n",
		 hw, version, count);
	return 0;
}

static int dxs_verify_firmware(struct en75xx_dxs *dxs, const char *stage)
{
	u32 hw = 0, version = 0;
	unsigned int count = 0;
	int ret;

	ret = dxs_read_version(dxs, &hw, &version, &count);
	if (ret) {
		dev_err(dxs->dev, "DXS %s: version query failed: %d\n",
			stage, ret);
		return ret;
	}
	dev_info(dxs->dev, "DXS %s: HW %#x FW %#x, %u FXS (expected FW %#x)\n",
		 stage, hw, version, count, dxs->loaded_fw);
	if (version != dxs->loaded_fw || count != dxs->count) {
		dev_err(dxs->dev,
			"DXS %s: firmware identity changed; stopping bring-up\n",
			stage);
		return -EIO;
	}
	return 0;
}

static int dxs_wait_stage(struct en75xx_dxs *dxs, const char *stage)
{
	dev_info(dxs->dev, "DXS %s: waiting %u ms before fresh version query\n",
		 stage, stage_wait_ms);
	msleep(stage_wait_ms);
	return dxs_verify_firmware(dxs, stage);
}

/* ========================================================================= */
/* SDD Opmode & Calibration                                                  */
/* ========================================================================= */

static void dxs_schedule_pending_hooks(struct en75xx_dxs *dxs)
{
	bool pending = false;
	unsigned int i;

	if (!dxs->irq_registered || READ_ONCE(dxs->stopping))
		return;

	mutex_lock(&dxs->spi_lock);
	for (i = 0; i < dxs->count; i++) {
		if (READ_ONCE(dxs->line[i].hook) != dxs->line[i].notified_hook) {
			pending = true;
			break;
		}
	}
	mutex_unlock(&dxs->spi_lock);

	if (pending)
		schedule_delayed_work(&dxs->events, 0);
}

static int dxs_set_opmode(struct en75xx_dxs_line *line, u8 opmode)
{
	struct en75xx_dxs *dxs = line->dxs;
	unsigned long deadline;
	u32 cmd[2];
	int ret;

	if (opmode != DXS_OPMODE_DISABLED &&
	    opmode == READ_ONCE(line->curr_opmode) &&
	    !READ_ONCE(line->opmode_pending))
		return 0;

	WRITE_ONCE(line->opmode_rejected, false);
	WRITE_ONCE(line->opmode_pending,
		   opmode != READ_ONCE(line->curr_opmode));
	cmd[0] = dxs_cmd_hdr(false, DXS_CMD_SDD, line->chan,
			     DXS_MOD_SDD, DXS_ECMD_SDD_OPMODE, 4);
	cmd[1] = (u32)opmode << 16;

	ret = dxs_cmd_write(dxs, cmd, 2);
	if (ret) {
		WRITE_ONCE(line->opmode_pending, false);
		return ret;
	}

	if (!READ_ONCE(line->opmode_pending))
		return 0;

	deadline = jiffies + msecs_to_jiffies(DXS_OPMODE_TIMEOUT_MS);
	while (READ_ONCE(line->opmode_pending)) {
		mutex_lock(&dxs->spi_lock);
		ret = dxs_service_outbox_locked(dxs);
		mutex_unlock(&dxs->spi_lock);
		if (ret) {
			WRITE_ONCE(line->opmode_pending, false);
			goto out_notify;
		}
		if (!READ_ONCE(line->opmode_pending))
			break;
		if (time_after(jiffies, deadline)) {
			WRITE_ONCE(line->opmode_pending, false);
			ret = -ETIMEDOUT;
			goto out_notify;
		}
		usleep_range(1000, 2000);
	}

	if (READ_ONCE(line->opmode_rejected)) {
		WRITE_ONCE(line->opmode_rejected, false);
		ret = -EIO;
	}

out_notify:
	dxs_schedule_pending_hooks(dxs);
	return ret;
}

static int dxs_calibrate_line(struct en75xx_dxs_line *line)
{
	struct en75xx_dxs *dxs = line->dxs;
	unsigned long deadline = jiffies + msecs_to_jiffies(DXS_CALIBRATE_TIMEOUT_MS);
	u32 cmd[2];
	int ret;

	line->cal_done = false;
	line->cal_running = false;
	WRITE_ONCE(line->opmode_rejected, false);
	WRITE_ONCE(line->opmode_pending, true);

	cmd[0] = dxs_cmd_hdr(false, DXS_CMD_SDD, line->chan,
			     DXS_MOD_SDD, DXS_ECMD_SDD_OPMODE, 4);
	cmd[1] = (u32)DXS_OPMODE_CALIBRATE << 16;

	ret = dxs_cmd_write(dxs, cmd, 2);
	if (ret) {
		WRITE_ONCE(line->opmode_pending, false);
		return ret;
	}

	while (!line->cal_done) {
		mutex_lock(&dxs->spi_lock);
		ret = dxs_service_outbox_locked(dxs);
		mutex_unlock(&dxs->spi_lock);
		if (ret) {
			WRITE_ONCE(line->opmode_pending, false);
			return ret;
		}
		if (line->cal_done)
			break;
		if (READ_ONCE(line->opmode_rejected)) {
			WRITE_ONCE(line->opmode_rejected, false);
			WRITE_ONCE(line->opmode_pending, false);
			return -EIO;
		}
		if (time_after(jiffies, deadline)) {
			WRITE_ONCE(line->opmode_pending, false);
			dev_err(dxs->dev,
				"DXS ch %u calibration timeout (opmode=%u running=%u)\n",
				line->chan, READ_ONCE(line->curr_opmode),
				line->cal_running);
			return -ETIMEDOUT;
		}
		usleep_range(2000, 4000);
	}

	return 0;
}

/* ========================================================================= */
/* BBD Parser, DC/DC Topology Validation, and Coefficient Download           */
/* ========================================================================= */

static enum dxs_dcdc_type dxs_parse_dcdc_topology(const char *name)
{
	static const struct {
		const char *name;
		enum dxs_dcdc_type type;
	} map[] = {
		{ "IBB12",   DXS_DCDC_IBB },
		{ "IBB",     DXS_DCDC_IBB },
		{ "CIBB12",  DXS_DCDC_CIBB },
		{ "CIBB",    DXS_DCDC_CIBB },
		{ "IB12",    DXS_DCDC_IB },
		{ "IB",      DXS_DCDC_IB },
		{ "CIB12",   DXS_DCDC_CIB },
		{ "CIB",     DXS_DCDC_CIB },
		{ "BB48",    DXS_DCDC_BB },
		{ "BB",      DXS_DCDC_BB },
		{ "CBB48",   DXS_DCDC_CBB },
		{ "CBB",     DXS_DCDC_CBB },
		{ "IFB3",    DXS_DCDC_IFB },
		{ "IFB12",   DXS_DCDC_IFB },
		{ "IFB",     DXS_DCDC_IFB },
		{ "CIFB12",  DXS_DCDC_CIFB },
		{ "CIFB",    DXS_DCDC_CIFB },
		{ "IBGD12",  DXS_DCDC_IBGD },
		{ "IBGD",    DXS_DCDC_IBGD },
		{ "CIBGD12", DXS_DCDC_CIBGD },
		{ "CIBGD",   DXS_DCDC_CIBGD },
		{ "IBVD3",   DXS_DCDC_IBVD },
		{ "IBVD12",  DXS_DCDC_IBVD },
		{ "IBVD",    DXS_DCDC_IBVD },
		{ "CIBVD3",  DXS_DCDC_CIBVD },
		{ "CIBVD",   DXS_DCDC_CIBVD },
	};
	unsigned int i;

	if (!name)
		return DXS_DCDC_NONE;

	for (i = 0; i < ARRAY_SIZE(map); i++)
		if (!strcmp(name, map[i].name))
			return map[i].type;

	return DXS_DCDC_NONE;
}

static bool dxs_dcdc_is_combined(enum dxs_dcdc_type type)
{
	switch (type) {
	case DXS_DCDC_CIBB:
	case DXS_DCDC_CIB:
	case DXS_DCDC_CBB:
	case DXS_DCDC_CIFB:
	case DXS_DCDC_CIBGD:
	case DXS_DCDC_CIBVD:
		return true;
	default:
		return false;
	}
}

static int dxs_bbd_unwrap_archive(const u8 *data, size_t size,
				  enum dxs_dcdc_type dcdc,
				  const u8 **out_data, size_t *out_size)
{
	u32 type, total_len, magic, toc, hdr_len;
	u32 off = 0, len = 0, bit = 0;

	if (size < DXS_BBD_ARCHIVE_V1_BYTES) {
		*out_data = data;
		*out_size = size;
		return 0;
	}

	type = get_unaligned_be32(data + 0);
	total_len = get_unaligned_be32(data + 4);
	magic = get_unaligned_be32(data + 8);
	toc = get_unaligned_be32(data + 12);

	if (magic != DXS_BBD_ARCHIVE_MAGIC ||
	    (type != DXS_BBD_ARCHIVE_V1 && type != DXS_BBD_ARCHIVE_V2)) {
		*out_data = data;
		*out_size = size;
		return 0;
	}

	hdr_len = (type == DXS_BBD_ARCHIVE_V1) ?
		  DXS_BBD_ARCHIVE_V1_BYTES : DXS_BBD_ARCHIVE_V2_BYTES;
	if (size < hdr_len || (size_t)hdr_len + total_len > size)
		return -EINVAL;

	switch (dcdc) {
	case DXS_DCDC_IBB:
		bit = DXS_BBD_TOC_IBB;
		off = get_unaligned_be32(data + 16);
		len = get_unaligned_be32(data + 20);
		break;
	case DXS_DCDC_CIBB:
		bit = DXS_BBD_TOC_CIBB;
		off = get_unaligned_be32(data + 24);
		len = get_unaligned_be32(data + 28);
		break;
	case DXS_DCDC_IFB:
		bit = DXS_BBD_TOC_IFB;
		off = get_unaligned_be32(data + 32);
		len = get_unaligned_be32(data + 36);
		break;
	case DXS_DCDC_CIFB:
		bit = DXS_BBD_TOC_CIFB;
		off = get_unaligned_be32(data + 40);
		len = get_unaligned_be32(data + 44);
		break;
	case DXS_DCDC_IB:
		bit = DXS_BBD_TOC_IB;
		off = get_unaligned_be32(data + 48);
		len = get_unaligned_be32(data + 52);
		break;
	case DXS_DCDC_BB:
		bit = DXS_BBD_TOC_BB;
		off = get_unaligned_be32(data + 56);
		len = get_unaligned_be32(data + 60);
		break;
	case DXS_DCDC_CBB:
		bit = DXS_BBD_TOC_CBB;
		off = get_unaligned_be32(data + 64);
		len = get_unaligned_be32(data + 68);
		break;
	case DXS_DCDC_CIB:
		if (type != DXS_BBD_ARCHIVE_V2)
			return -ENOENT;
		bit = DXS_BBD_TOC_CIB;
		off = get_unaligned_be32(data + 72);
		len = get_unaligned_be32(data + 76);
		break;
	default:
		return -ENOENT;
	}

	if (!(toc & bit) || !len || (u64)off + len > total_len)
		return -ENOENT;

	*out_data = data + hdr_len + off;
	*out_size = len;
	return 0;
}

static int dxs_bbd_check_integrity(const u8 *buf, size_t size)
{
	size_t pos = 0;
	unsigned int masters = 0, families = 0, ends = 0, blocks = 0;

	if (!buf || size < 16 || size > DXS_BBD_MAX_SIZE)
		return -EINVAL;

	while (pos < size) {
		u16 tag;
		u32 len;

		if (size - pos < 8)
			return -EINVAL;
		tag = get_unaligned_be16(buf + pos);
		len = get_unaligned_be32(buf + pos + 4);
		pos += 8;

		if (len > size - pos)
			return -EINVAL;

		if (tag == DXS_BBD_TAG_MASTER) {
			u32 magic, family;

			if (len < 12)
				return -EINVAL;
			masters++;
			magic = get_unaligned_be32(buf + pos);
			family = get_unaligned_be32(buf + pos + 4);
			if (magic != DXS_BBD_MASTER_MAGIC)
				return -EINVAL;
			if (family == DXS_BBD_FAMILY_MAGIC)
				families++;
		} else if (tag == DXS_BBD_TAG_END) {
			ends++;
		} else if (families == 1) {
			blocks++;
		}

		pos += len;
	}

	if (!masters || families != 1 || ends != 1 || !blocks)
		return -EINVAL;

	return 0;
}

static bool dxs_bbd_find_block(const u8 *buf, size_t size, u16 wanted_tag,
			       unsigned int wanted_idx, const u8 **out_data,
			       u32 *out_len)
{
	size_t pos = 0;
	unsigned int idx = 0;
	bool in_family = false;

	*out_data = NULL;
	*out_len = 0;

	while (pos + 8 <= size) {
		u16 tag = get_unaligned_be16(buf + pos);
		u32 len = get_unaligned_be32(buf + pos + 4);

		pos += 8;
		if (len > size - pos)
			return false;

		if (tag == DXS_BBD_TAG_MASTER && len >= 12) {
			u32 family = get_unaligned_be32(buf + pos + 4);

			in_family = (family == DXS_BBD_FAMILY_MAGIC);
		} else if (in_family && tag == wanted_tag) {
			if (idx == wanted_idx) {
				*out_data = buf + pos;
				*out_len = len;
				return true;
			}
			idx++;
		}

		pos += len;
	}

	return false;
}

static int dxs_bbd_send_cram(struct en75xx_dxs_line *line, u8 dest,
			     const u8 *data, u32 size)
{
	struct en75xx_dxs *dxs = line->dxs;
	u16 base_off;
	u32 total_words, pos_words = 0;
	u32 msg[DXS_MBX_MAX_WORDS];

	if (size < 6 || (size & 1))
		return -EINVAL;

	base_off = get_unaligned_be16(data);
	total_words = (size - 4) / 2; /* exclude 2-byte offset and 2-byte CRC */
	data += 2;

	while (total_words > 0) {
		u8 msg_bytes, chunk_words;
		u16 blk_off;
		u8 i1[4];
		unsigned int i;
		int ret;

		if (total_words > (DXS_COEFF_MAX_PAYLOAD / 2) - 1)
			msg_bytes = DXS_COEFF_MAX_PAYLOAD;
		else
			msg_bytes = (total_words + 1) * 2;
		msg_bytes -= msg_bytes % 4;
		if (msg_bytes < 4)
			break;

		chunk_words = (msg_bytes / 2) - 1;
		blk_off = base_off + pos_words;

		i1[0] = ((dest & 1U) << 7) | ((blk_off >> 3) & 0x7fU);
		i1[1] = ((blk_off & 7U) << 5) | (chunk_words & 0x1fU);
		i1[2] = data[pos_words * 2];
		i1[3] = data[pos_words * 2 + 1];

		msg[0] = dxs_cmd_hdr(false, DXS_CMD_SDD, line->chan,
				     DXS_MOD_SDD, DXS_ECMD_SDD_COEFF, msg_bytes);
		msg[1] = get_unaligned_be32(i1);

		for (i = 0; i < (msg_bytes / 4) - 1; i++) {
			size_t off = (pos_words + 1 + i * 2) * 2;

			msg[2 + i] = get_unaligned_be32(data + off);
		}

		ret = dxs_cmd_write(dxs, msg, 1 + (msg_bytes / 4));
		if (ret)
			return ret;

		pos_words += chunk_words;
		total_words -= chunk_words;
	}

	return 0;
}

static int dxs_bbd_send_ring_cfg(struct en75xx_dxs_line *line,
				 const u8 *data, u32 size)
{
	u32 msg[6] = { 0 };
	u8 trip, wave, crest;

	if (size < 20)
		return -EINVAL;

	trip = (data[0] >> 4) & 0x03U;
	wave = (data[0] >> 3) & 0x01U;
	crest = data[0] & 0x07U;

	msg[0] = dxs_cmd_hdr(false, DXS_CMD_SDD, line->chan,
			     DXS_MOD_SDD, DXS_ECMD_SDD_RING_CFG, 20);
	msg[1] = ((u32)trip << 28) | ((u32)wave << 27) |
		 ((u32)crest << 24) | get_unaligned_be16(data + 2);
	msg[2] = ((u32)get_unaligned_be16(data + 4) << 16) |
		 get_unaligned_be16(data + 6);
	msg[3] = ((u32)get_unaligned_be16(data + 8) << 16) |
		 get_unaligned_be16(data + 10);
	msg[4] = ((u32)get_unaligned_be16(data + 12) << 16) |
		 get_unaligned_be16(data + 14);
	msg[5] = get_unaligned_be16(data + 18);

	return dxs_cmd_write(line->dxs, msg, 6);
}

static int dxs_bbd_send_basic_cfg(struct en75xx_dxs_line *line,
				  const u8 *data, u32 size)
{
	struct en75xx_dxs *dxs = line->dxs;
	u32 hdr = dxs_cmd_hdr(false, DXS_CMD_SDD, line->chan,
			      DXS_MOD_SDD, DXS_ECMD_SDD_BASIC_CFG, 20);
	u32 msg[6] = { 0 };
	u32 active_dup, gs_dup, gndk_dup, esd_dup, autobias;
	u32 clp_offhook, dcdc_ovh, clp_ovh, stby_volt;
	int ret;

	if (size < 20)
		return -EINVAL;

	ret = dxs_cmd_read(dxs, hdr, msg, 6);
	if (ret)
		return ret;

	active_dup = data[0] & 0x0fU;
	gs_dup = (data[1] >> 4) & 0x0fU;
	gndk_dup = (data[2] >> 4) & 0x0fU;
	esd_dup = data[2] & 0x0fU;
	autobias = (data[3] >> 5) & 0x01U;
	clp_offhook = (data[4] >> 4) & 0x0fU;
	dcdc_ovh = data[4] & 0x0fU;
	clp_ovh = (data[5] >> 3) & 0x1fU;
	stby_volt = (data[5] >> 1) & 0x03U;

	msg[0] = hdr;
	msg[1] = (msg[1] & 0xf00f00dfU) |
		 (active_dup << 24) | (gs_dup << 20) |
		 (gndk_dup << 12) | (esd_dup << 8) | (autobias << 5);
	msg[2] = (msg[2] & 0x00010000U) |
		 (clp_offhook << 28) | (dcdc_ovh << 24) |
		 (clp_ovh << 19) | (stby_volt << 17) |
		 get_unaligned_be16(data + 6);
	msg[3] = ((u32)get_unaligned_be16(data + 8) << 16) |
		 get_unaligned_be16(data + 10);
	msg[4] = ((u32)get_unaligned_be16(data + 12) << 16) |
		 (msg[4] & 0xffffU);
	msg[5] = ((u32)get_unaligned_be16(data + 16) << 16) |
		 get_unaligned_be16(data + 18);

	return dxs_cmd_write(dxs, msg, 6);
}

static int dxs_bbd_send_mwl_cfg(struct en75xx_dxs_line *line,
				const u8 *data, u32 size)
{
	struct en75xx_dxs *dxs = line->dxs;
	u32 hdr = dxs_cmd_hdr(false, DXS_CMD_SDD, line->chan,
			      DXS_MOD_SDD, DXS_ECMD_SDD_MWL_CFG, 8);
	u32 msg[3] = { 0 };
	int ret;

	if (size < 8)
		return -EINVAL;

	ret = dxs_cmd_read(dxs, hdr, msg, 3);
	if (ret)
		return ret;

	msg[0] = hdr;
	msg[1] = get_unaligned_be32(data);
	msg[2] = get_unaligned_be32(data + 4);
	return dxs_cmd_write(dxs, msg, 3);
}

static int dxs_charge_pump_enable(struct en75xx_dxs *dxs)
{
	u32 cmd[2];
	u32 volt;
	int ret = 0;

	if (dxs->dcdc_type != DXS_DCDC_IFB &&
	    dxs->dcdc_type != DXS_DCDC_CIFB &&
	    dxs->dcdc_type != DXS_DCDC_IB &&
	    dxs->dcdc_type != DXS_DCDC_CIB)
		return 0;

	if ((dxs->sys_ctrl_word & BIT(1)) &&
	    ((dxs->sys_ctrl_word >> 2) & 0x3U) >= 3U)
		return 0;

	cmd[0] = dxs_cmd_hdr(false, DXS_CMD_EOP, 0, DXS_MOD_SYS,
			     DXS_ECMD_SYS_CTRL, 4);
	for (volt = 0; volt <= 3; volt++) {
		cmd[1] = BIT(6) | (volt << 2) | BIT(1);
		ret = dxs_cmd_write(dxs, cmd, 2);
		if (ret)
			break;
		dxs->sys_ctrl_word = cmd[1];
	}
	return ret;
}

static int dxs_bbd_send_dcdc_cfg(struct en75xx_dxs_line *line,
				 const u8 *data, u32 size)
{
	struct en75xx_dxs *dxs = line->dxs;
	u8 target_ch = dxs_dcdc_is_combined(dxs->dcdc_type) ? 0 : line->chan;
	u32 hdr = dxs_cmd_hdr(false, DXS_CMD_SDD, target_ch,
			      DXS_MOD_SDD, DXS_ECMD_SDD_DCDC_CFG, 8);
	u32 msg[3] = { 0 };
	enum dxs_dcdc_type bbd_dcdc;
	int ret;

	if (size < 8)
		return -EINVAL;

	bbd_dcdc = (enum dxs_dcdc_type)(((data[1] >> 4) & 0x0fU) + 1);
	if (bbd_dcdc != dxs->dcdc_type) {
		dev_err(dxs->dev,
			"DXS BBD DC/DC topology %u does not match DT topology %u\n",
			bbd_dcdc, dxs->dcdc_type);
		return -EINVAL;
	}

	ret = dxs_cmd_read(dxs, hdr, msg, 3);
	if (ret)
		return ret;

	msg[0] = hdr;
	msg[1] = get_unaligned_be32(data);
	msg[2] = get_unaligned_be32(data + 4);
	ret = dxs_cmd_write(dxs, msg, 3);
	if (ret)
		return ret;

	line->cal_needed = true;
	if (dxs_dcdc_is_combined(dxs->dcdc_type) && dxs->count > 1)
		dxs->line[line->chan ^ 1].cal_needed = true;

	return dxs_charge_pump_enable(dxs);
}

static int dxs_download_bbd(struct en75xx_dxs *dxs, const u8 *raw, size_t raw_len,
			    bool calibrate)
{
	static const u16 block_order[] = {
		DXS_BBD_TAG_CRAM,
		DXS_BBD_TAG_CRAM2,
		DXS_BBD_TAG_SLIC,
		DXS_BBD_TAG_RING_CFG,
		DXS_BBD_TAG_DC_BASIC_CFG,
		DXS_BBD_TAG_UTD,
		DXS_BBD_TAG_MWL,
		DXS_BBD_TAG_DCDC,
	};
	const u8 *bbd = NULL;
	size_t bbd_len = 0;
	unsigned int i, j, ch;
	int ret;

	ret = dxs_bbd_unwrap_archive(raw, raw_len, dxs->dcdc_type,
				     &bbd, &bbd_len);
	if (ret)
		return ret;

	ret = dxs_bbd_check_integrity(bbd, bbd_len);
	if (ret) {
		dev_err(dxs->dev, "DXS BBD integrity check failed\n");
		return ret;
	}

	for (i = 0; i < ARRAY_SIZE(block_order); i++) {
		u16 tag = block_order[i];

		for (j = 0; j < DXS_BBD_MAX_BLOCKS_PER_TAG; j++) {
			const u8 *blk = NULL;
			u32 blk_len = 0;

			if (!dxs_bbd_find_block(bbd, bbd_len, tag, j,
						&blk, &blk_len))
				break;

			for (ch = 0; ch < dxs->count; ch++) {
				struct en75xx_dxs_line *line = &dxs->line[ch];

				switch (tag) {
				case DXS_BBD_TAG_CRAM:
					ret = dxs_bbd_send_cram(line,
								DXS_COEFF_DEST_ACSW,
								blk, blk_len);
					break;
				case DXS_BBD_TAG_CRAM2:
					ret = dxs_bbd_send_cram(line,
								DXS_COEFF_DEST_ACDC,
								blk, blk_len);
					break;
				case DXS_BBD_TAG_RING_CFG:
					ret = dxs_bbd_send_ring_cfg(line, blk,
								    blk_len);
					break;
				case DXS_BBD_TAG_DC_BASIC_CFG:
					ret = dxs_bbd_send_basic_cfg(line, blk,
								     blk_len);
					break;
				case DXS_BBD_TAG_MWL:
					ret = dxs_bbd_send_mwl_cfg(line, blk,
								   blk_len);
					break;
				case DXS_BBD_TAG_DCDC:
					ret = dxs_bbd_send_dcdc_cfg(line, blk,
								    blk_len);
					break;
				case DXS_BBD_TAG_SLIC:
				case DXS_BBD_TAG_UTD:
				default:
					ret = 0;
					break;
				}
				if (ret) {
					dev_err(dxs->dev,
						"DXS BBD tag %#x ch %u failed: %d\n",
						tag, ch, ret);
					return ret;
				}
			}
		}
	}

	ret = dxs_verify_firmware(dxs, "after BBD blocks, before calibration");
	if (ret)
		return ret;

	if (!calibrate)
		return 0;

	for (ch = 0; ch < dxs->count; ch++) {
		if (!dxs->line[ch].cal_needed)
			continue;
		ret = dxs_calibrate_line(&dxs->line[ch]);
		if (ret)
			return ret;
	}

	return 0;
}

/* ========================================================================= */
/* PCM Interface & Channel Configuration                                     */
/* ========================================================================= */

static int dxs_parse_pcm_settings(struct en75xx_dxs *dxs)
{
	struct device_node *np = dxs->dev->of_node;
	struct dxs_pcm_cfg *cfg = &dxs->pcm_cfg;
	u32 freq, edge, offset;

	if (of_property_read_u32(np, "clock-frequency", &freq) ||
	    of_property_read_u32(np, "maxlinear,pcm-tx-edge", &edge) || edge > 1)
		return -EINVAL;
	cfg->tx_edge = edge;

	if (of_property_read_u32(np, "maxlinear,pcm-rx-edge", &edge) || edge > 1)
		return -EINVAL;
	cfg->rx_edge = edge;

	cfg->tx_offset = 0;
	if (of_find_property(np, "maxlinear,pcm-tx-offset", NULL)) {
		if (of_property_read_u32(np, "maxlinear,pcm-tx-offset", &offset) ||
		    offset > 7)
			return -EINVAL;
		cfg->tx_offset = offset;
	}

	cfg->rx_offset = 0;
	if (of_find_property(np, "maxlinear,pcm-rx-offset", NULL)) {
		if (of_property_read_u32(np, "maxlinear,pcm-rx-offset", &offset) ||
		    offset > 7)
			return -EINVAL;
		cfg->rx_offset = offset;
	}

	switch (freq) {
	case 1024000:
		cfg->max_timeslots = 16;
		break;
	case 2048000:
		cfg->max_timeslots = 32;
		break;
	case 4096000:
		cfg->max_timeslots = 64;
		break;
	case 8192000:
		cfg->max_timeslots = 128;
		break;
	default:
		return -EINVAL;
	}
	cfg->dcl_freq = freq;

	dev_info(dxs->dev,
		 "DXS PCM: %u Hz (%u slots), TX/RX edges %u/%u, offsets %u/%u bits\n",
		 cfg->dcl_freq, cfg->max_timeslots, cfg->tx_edge, cfg->rx_edge,
		 cfg->tx_offset, cfg->rx_offset);
	return 0;
}

static int dxs_configure_pcm(struct en75xx_dxs *dxs)
{
	struct dxs_pcm_cfg *cfg = &dxs->pcm_cfg;
	u32 cmd[2];
	unsigned int i;
	int txbit, rxbit, ret;

	/* PCM_IF_CTRL: EN=1, DSEN=1, XS=tx_edge, RS=!rx_edge (1=rising, 0=falling) */
	cmd[0] = dxs_cmd_hdr(false, DXS_CMD_EOP, 0, DXS_MOD_PCM,
			     DXS_ECMD_PCM_IF_CTRL, 4);
	cmd[1] = BIT(31) | BIT(30) |
		 ((u32)(cfg->tx_offset & 7U) << 24) |
		 ((u32)(cfg->tx_edge & 1U) << 22) |
		 ((u32)(!cfg->rx_edge) << 21) |
		 ((u32)(cfg->rx_offset & 7U) << 16);

	ret = dxs_cmd_write(dxs, cmd, 2);
	if (ret)
		return ret;
	dxs->pcm_if_enabled = true;

	for (i = 0; i < dxs->count; i++) {
		struct en75xx_dxs_line *line = &dxs->line[i];
		u8 rx_slot, tx_slot;

		ret = en75xx_pcm_channel_offsets(dxs->pcm, line->pcm_channel,
						 &txbit, &rxbit);
		if (ret || (txbit % 8) || (rxbit % 8))
			return -EINVAL;

		/* DXS RX listens to SoC TX; DXS TX drives SoC RX. */
		rx_slot = txbit / 8;
		tx_slot = rxbit / 8;
		if ((rx_slot + 2) > cfg->max_timeslots ||
		    (tx_slot + 2) > cfg->max_timeslots)
			return -EINVAL;

		/* PCM_CH_CTRL: EN=1, COD=0 (16-bit linear), WIDE=0 (8 kHz) */
		cmd[0] = dxs_cmd_hdr(false, DXS_CMD_EOP, line->chan,
				     DXS_MOD_PCM, DXS_ECMD_PCM_CH_CTRL, 4);
		cmd[1] = BIT(31) |
			 ((u32)(tx_slot & 0x7fU) << 8) |
			 (u32)(rx_slot & 0x7fU);

		ret = dxs_cmd_write(dxs, cmd, 2);
		if (ret)
			return ret;

		line->pcm_rx_slot = rx_slot;
		line->pcm_tx_slot = tx_slot;
		line->pcm_active = true;

		ret = dxs->pcm->line_ops->set_format(dxs->pcm, line->pcm_channel,
						     EN75XX_PCM_CODEC_LINEAR16,
						     false);
		if (ret)
			return ret;

		dev_info(dxs->dev,
			 "FXS %u: PCM ch %u, TX/RX bits %d/%d (DXS RX/TX slots %u/%u)\n",
			 i, line->pcm_channel, txbit, rxbit, rx_slot, tx_slot);
	}

	return 0;
}

static void dxs_disable_pcm(struct en75xx_dxs *dxs)
{
	u32 cmd[2];
	unsigned int i;

	for (i = 0; i < dxs->count; i++) {
		struct en75xx_dxs_line *line = &dxs->line[i];

		if (!line->pcm_active)
			continue;
		cmd[0] = dxs_cmd_hdr(false, DXS_CMD_EOP, line->chan,
				     DXS_MOD_PCM, DXS_ECMD_PCM_CH_CTRL, 4);
		cmd[1] = 0;
		dxs_cmd_write(dxs, cmd, 2);
		line->pcm_active = false;
	}

	if (dxs->pcm_if_enabled) {
		cmd[0] = dxs_cmd_hdr(false, DXS_CMD_EOP, 0, DXS_MOD_PCM,
				     DXS_ECMD_PCM_IF_CTRL, 4);
		cmd[1] = 0;
		dxs_cmd_write(dxs, cmd, 2);
		dxs->pcm_if_enabled = false;
	}
}

/* ========================================================================= */
/* Voice Core SLIC Operations (Linefeed, Ring, Hook, Faults)                 */
/* ========================================================================= */

static int dxs_linefeed_to_opmode(enum en75xx_voice_linefeed feed, u8 *opmode)
{
	switch (feed) {
	case EN75XX_VOICE_LINEFEED_OPEN:
		*opmode = DXS_OPMODE_DISABLED;
		return 0;
	case EN75XX_VOICE_LINEFEED_STANDBY:
		*opmode = DXS_OPMODE_STANDBY;
		return 0;
	case EN75XX_VOICE_LINEFEED_ACTIVE:
	case EN75XX_VOICE_LINEFEED_OHT:
		*opmode = DXS_OPMODE_ACTIVE;
		return 0;
	case EN75XX_VOICE_LINEFEED_REVERSE:
	case EN75XX_VOICE_LINEFEED_REV_OHT:
		*opmode = DXS_OPMODE_ACTIVE_REVPOL;
		return 0;
	default:
		return -EINVAL;
	}
}

static u8 dxs_ring_opmode(const struct en75xx_dxs_line *line)
{
	u8 curr = READ_ONCE(line->curr_opmode);

	if (curr == DXS_OPMODE_ACTIVE_REVPOL ||
	    curr == DXS_OPMODE_RING_REVPOL ||
	    line->saved_linefeed_opmode == DXS_OPMODE_ACTIVE_REVPOL)
		return DXS_OPMODE_RING_REVPOL;

	return DXS_OPMODE_RING_BURST;
}

static u8 dxs_ring_pause_opmode(const struct en75xx_dxs_line *line)
{
	if (line->saved_linefeed_opmode == DXS_OPMODE_ACTIVE_REVPOL)
		return DXS_OPMODE_ACTIVE_REVPOL;

	return DXS_OPMODE_STANDBY;
}

static void dxs_ring_cadence_work(struct work_struct *work)
{
	struct en75xx_dxs_line *line =
		container_of(to_delayed_work(work), struct en75xx_dxs_line,
			     ring_work);
	struct en75xx_dxs *dxs = line->dxs;
	unsigned int delay_ms;
	int ret;

	mutex_lock(&dxs->lock);
	if (!READ_ONCE(line->ringing) || !READ_ONCE(line->ring_cadence) ||
	    READ_ONCE(line->hook) || READ_ONCE(dxs->stopping)) {
		mutex_unlock(&dxs->lock);
		return;
	}

	line->ring_phase_on = !line->ring_phase_on;
	if (line->ring_phase_on) {
		if (READ_ONCE(line->curr_opmode) == DXS_OPMODE_DISABLED ||
		    line->saved_linefeed_opmode == DXS_OPMODE_DISABLED) {
			WRITE_ONCE(line->ringing, false);
			WRITE_ONCE(line->ring_cadence, false);
			mutex_unlock(&dxs->lock);
			return;
		}
		ret = dxs_set_opmode(line, dxs_ring_opmode(line));
		delay_ms = line->ring_on_ms;
	} else {
		ret = dxs_set_opmode(line, dxs_ring_pause_opmode(line));
		delay_ms = line->ring_off_ms;
	}
	if (ret) {
		WRITE_ONCE(line->ringing, false);
		WRITE_ONCE(line->ring_cadence, false);
		mutex_unlock(&dxs->lock);
		return;
	}
	mutex_unlock(&dxs->lock);

	if (!READ_ONCE(dxs->stopping))
		schedule_delayed_work(&line->ring_work, msecs_to_jiffies(delay_ms));
}

static int dxs_get_hook(void *priv)
{
	struct en75xx_dxs_line *line = priv;

	return READ_ONCE(line->hook) ? 1 : 0;
}

static int dxs_set_linefeed(void *priv, enum en75xx_voice_linefeed feed)
{
	struct en75xx_dxs_line *line = priv;
	struct en75xx_dxs *dxs = line->dxs;
	u8 opmode;
	int ret;

	ret = dxs_linefeed_to_opmode(feed, &opmode);
	if (ret)
		return ret;

	cancel_delayed_work_sync(&line->ring_work);

	mutex_lock(&dxs->lock);
	WRITE_ONCE(line->ringing, false);
	WRITE_ONCE(line->ring_cadence, false);
	line->saved_linefeed_opmode = opmode;
	ret = dxs_set_opmode(line, opmode);
	mutex_unlock(&dxs->lock);
	return ret;
}

static int dxs_ring(void *priv, bool enable, unsigned int on_ms,
		    unsigned int off_ms)
{
	struct en75xx_dxs_line *line = priv;
	struct en75xx_dxs *dxs = line->dxs;
	bool continuous = false;
	int ret = 0;

	if (enable) {
		if (on_ms == 0 && off_ms == 0) {
			continuous = true;
		} else {
			if (on_ms > 16000 || off_ms > 16000)
				return -ERANGE;
			if (!on_ms)
				on_ms = 1000;
			if (!off_ms)
				off_ms = 4000;
		}
	}

	cancel_delayed_work_sync(&line->ring_work);

	mutex_lock(&dxs->lock);
	if (enable && READ_ONCE(line->hook)) {
		ret = -EBUSY;
		goto out;
	}

	if (!enable) {
		WRITE_ONCE(line->ringing, false);
		WRITE_ONCE(line->ring_cadence, false);
		ret = dxs_set_opmode(line, line->saved_linefeed_opmode);
		goto out;
	}

	if (READ_ONCE(line->curr_opmode) == DXS_OPMODE_DISABLED ||
	    line->saved_linefeed_opmode == DXS_OPMODE_DISABLED) {
		ret = -EINVAL;
		goto out;
	}

	ret = dxs_set_opmode(line, dxs_ring_opmode(line));
	if (!ret) {
		WRITE_ONCE(line->ringing, true);
		line->ring_phase_on = true;
		WRITE_ONCE(line->ring_cadence, !continuous);
		line->ring_on_ms = on_ms;
		line->ring_off_ms = off_ms;
	}
out:
	mutex_unlock(&dxs->lock);

	if (!ret && enable && !continuous && !READ_ONCE(dxs->stopping))
		schedule_delayed_work(&line->ring_work, msecs_to_jiffies(on_ms));

	return ret;
}

static int dxs_get_faults(void *priv, u32 *faults)
{
	struct en75xx_dxs_line *line = priv;

	*faults = READ_ONCE(line->faults) | READ_ONCE(line->dxs->faults);
	return 0;
}

static const struct en75xx_voice_slic_ops dxs_slic_ops = {
	.get_hook = dxs_get_hook,
	.set_linefeed = dxs_set_linefeed,
	.ring = dxs_ring,
	.get_faults = dxs_get_faults,
};

/* ========================================================================= */
/* Event Polling & Threaded IRQ Handling                                     */
/* ========================================================================= */

static void dxs_process_events(struct en75xx_dxs *dxs)
{
	bool hooks[DXS_MAX_CHANNELS];
	bool changed[DXS_MAX_CHANNELS];
	unsigned int i;

	mutex_lock(&dxs->spi_lock);
	dxs_service_outbox_locked(dxs);
	for (i = 0; i < dxs->count; i++) {
		hooks[i] = READ_ONCE(dxs->line[i].hook);
		changed[i] = (hooks[i] != dxs->line[i].notified_hook);
		dxs->line[i].notified_hook = hooks[i];
	}
	mutex_unlock(&dxs->spi_lock);

	/* Never invoke voice core callbacks while holding SLIC locks. */
	for (i = 0; i < dxs->count; i++) {
		if (changed[i] && dxs->line[i].voice)
			en75xx_voice_hook_changed(dxs->line[i].voice, hooks[i]);
	}
}

static void dxs_events_work(struct work_struct *work)
{
	struct en75xx_dxs *dxs =
		container_of(to_delayed_work(work), struct en75xx_dxs, events);

	if (READ_ONCE(dxs->stopping))
		return;

	dxs_process_events(dxs);

	if (!READ_ONCE(dxs->stopping) && !dxs->irq_registered)
		schedule_delayed_work(&dxs->events,
				      msecs_to_jiffies(DXS_POLL_INTERVAL_MS));
}

static irqreturn_t dxs_irq_thread(int irq, void *dev_id)
{
	struct en75xx_dxs *dxs = dev_id;

	if (!READ_ONCE(dxs->stopping))
		dxs_process_events(dxs);
	return IRQ_HANDLED;
}

/* ========================================================================= */
/* Device Bring-up, Shutdown, and Platform / SPI Drivers                     */
/* ========================================================================= */

static int dxs_dev_start(struct en75xx_dxs *dxs)
{
	u32 cmd[2];
	int ret;

	/* SYS_Control: SYCLKE=1, CP_VOLT=5.0V (3), CP_EN=0, PLIM=0, SE=0 */
	dxs->sys_ctrl_word = BIT(6) | (3U << 2);
	cmd[0] = dxs_cmd_hdr(false, DXS_CMD_EOP, 0, DXS_MOD_SYS,
			     DXS_ECMD_SYS_CTRL, 4);
	cmd[1] = dxs->sys_ctrl_word;

	ret = dxs_cmd_write(dxs, cmd, 2);
	if (ret)
		return ret;

	return dxs_init_irq_regs(dxs);
}

static void dxs_shutdown(struct en75xx_dxs *dxs)
{
	unsigned int i;

	WRITE_ONCE(dxs->stopping, true);
	if (dxs->irq_registered && dxs->bus && dxs->bus->spi &&
	    dxs->bus->spi->irq > 0)
		disable_irq(dxs->bus->spi->irq);

	cancel_delayed_work_sync(&dxs->events);

	for (i = 0; i < dxs->count; i++) {
		struct en75xx_dxs_line *line = &dxs->line[i];

		cancel_delayed_work_sync(&line->ring_work);
		if (line->voice) {
			en75xx_voice_unregister_line(line->voice);
			line->voice = NULL;
		}
		if (dxs->spi_active)
			dxs_set_opmode(line, DXS_OPMODE_DISABLED);
	}

	if (dxs->spi_active) {
		dxs_disable_pcm(dxs);
		dxs_reset_controller(dxs, DXS_BCFG_BOOT_ROM);
	}

	if (dxs->pcm) {
		en75xx_pcm_put(dxs->pcm);
		dxs->pcm = NULL;
	}
}

static int en75xx_dxs_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev, *supplier;
	struct device_node *np;
	struct spi_device *spi;
	struct en75xx_dxs_spi *bus;
	struct en75xx_dxs *dxs;
	const struct firmware *fw = NULL, *bbd = NULL;
	const char *mode = "identify";
	const char *fwname = NULL, *bbdname = EN75XX_DXS_DEFAULT_BBD;
	const char *topology = NULL;
	u32 channels[DXS_MAX_CHANNELS];
	bool voice, start_only, bbd_only, calibrate_only, fw_only;
	int count, ret, i, txbit, rxbit;

	dxs = devm_kzalloc(dev, sizeof(*dxs), GFP_KERNEL);
	if (!dxs)
		return -ENOMEM;

	dxs->dev = dev;
	mutex_init(&dxs->lock);
	mutex_init(&dxs->spi_lock);
	INIT_DELAYED_WORK(&dxs->events, dxs_events_work);
	for (i = 0; i < DXS_MAX_CHANNELS; i++) {
		dxs->line[i].dxs = dxs;
		dxs->line[i].chan = i;
		INIT_DELAYED_WORK(&dxs->line[i].ring_work,
				  dxs_ring_cadence_work);
	}

	np = of_parse_phandle(dev->of_node, "maxlinear,slic", 0);
	if (!np)
		return -EINVAL;
	supplier = bus_find_device_by_of_node(&spi_bus_type, np);
	of_node_put(np);
	if (!supplier)
		return -EPROBE_DEFER;

	spi = to_spi_device(supplier);
	bus = spi_get_drvdata(spi);
	if (!bus) {
		put_device(supplier);
		return -EPROBE_DEFER;
	}
	dxs->bus = bus;

	if (!device_link_add(dev, supplier, DL_FLAG_AUTOREMOVE_CONSUMER)) {
		put_device(supplier);
		return -ENOMEM;
	}
	put_device(supplier);

	np = of_parse_phandle(dev->of_node, "airoha,pcm", 0);
	if (!np)
		return -EINVAL;
	dxs->pcm = en75xx_pcm_get_by_fwnode(of_fwnode_handle(np));
	of_node_put(np);
	if (!dxs->pcm)
		return -EPROBE_DEFER;
	if (IS_ERR(dxs->pcm))
		return PTR_ERR(dxs->pcm);
	if (!device_link_add(dev, dxs->pcm->dev, DL_FLAG_AUTOREMOVE_CONSUMER)) {
		ret = -ENOMEM;
		goto fail;
	}

	of_property_read_string(dev->of_node, "airoha,bringup-mode", &mode);
	if (bringup_mode)
		mode = bringup_mode;
	if (strcmp(mode, "identify") && strcmp(mode, "firmware") &&
	    strcmp(mode, "start") && strcmp(mode, "bbd") &&
	    strcmp(mode, "calibrate") && strcmp(mode, "voice")) {
		ret = -EINVAL;
		goto fail;
	}

	voice = !strcmp(mode, "voice");
	fw_only = !strcmp(mode, "firmware");
	start_only = !strcmp(mode, "start");
	bbd_only = !strcmp(mode, "bbd");
	calibrate_only = !strcmp(mode, "calibrate");

	if (!voice && strcmp(mode, "identify") &&
	    (stage_wait_ms < 100 || stage_wait_ms > 60000)) {
		ret = -EINVAL;
		goto fail;
	}

	count = of_property_count_u32_elems(dev->of_node, "airoha,pcm-channels");
	if (count < 1 || count > DXS_MAX_CHANNELS ||
	    of_property_read_u32_array(dev->of_node, "airoha,pcm-channels",
				       channels, count)) {
		ret = -EINVAL;
		goto fail;
	}
	dxs->count = count;

	for (i = 0; i < count; i++) {
		struct en75xx_dxs_line *line = &dxs->line[i];

		line->pcm_channel = channels[i];
		line->saved_linefeed_opmode = DXS_OPMODE_STANDBY;
		if (en75xx_pcm_channel_offsets(dxs->pcm, channels[i],
					       &txbit, &rxbit) ||
		    (i && channels[0] == channels[1])) {
			ret = -EINVAL;
			goto fail;
		}
	}

	if (voice || bbd_only || calibrate_only) {
		if (of_property_read_string(dev->of_node,
					    "maxlinear,dcdc-topology", &topology)) {
			ret = -EINVAL;
			goto fail;
		}
		dxs->dcdc_type = dxs_parse_dcdc_topology(topology);
		if (dxs->dcdc_type == DXS_DCDC_NONE) {
			ret = -EINVAL;
			goto fail;
		}
		of_property_read_string(dev->of_node, "maxlinear,bbd-firmware",
					&bbdname);
		if (voice) {
			ret = dxs_parse_pcm_settings(dxs);
			if (ret)
				goto fail;
		}
		ret = request_firmware(&bbd, bbdname, dev);
		if (ret)
			goto fail;
	}

	if (strcmp(mode, "identify")) {
		if (!of_property_read_string(dev->of_node, "firmware-name",
					     &fwname)) {
			ret = request_firmware(&fw, fwname, dev);
			if (ret && fw_only)
				goto fail;
			if (ret) {
				dev_info(dev,
					 "DXS optional patch %s not found (%d); continuing with ROM\n",
					 fwname, ret);
				fw = NULL;
			}
		} else if (fw_only) {
			ret = request_firmware(&fw, EN75XX_DXS_DEFAULT_FW, dev);
			if (ret)
				goto fail;
		} else {
			if (firmware_request_nowarn(&fw, EN75XX_DXS_DEFAULT_FW,
						    dev))
				fw = NULL;
		}
	}

	dev_info(dev, "DXS %u: starting basic access test (%s mode, %s)\n",
		 bus->index, mode, bus->csi ? "CSI" : "SPI");

	dxs_gpio_reset(dxs);
	ret = dxs_reg_access_test(dxs);
	if (ret)
		goto fail;

	ret = dxs_reset_controller(dxs, DXS_BCFG_BOOT_ROM);
	if (ret)
		goto fail;

	ret = dxs_init_irq_regs(dxs);
	if (ret)
		goto fail;

	if (!strcmp(mode, "identify")) {
		dev_info(dev,
			 "DXS access test passed; no firmware/BBD or linefeed started\n");
		platform_set_drvdata(pdev, dxs);
		return 0;
	}

	ret = dxs_boot_firmware(dxs, fw);
	if (ret)
		goto fail;

	if (fw_only) {
		ret = dxs_wait_stage(dxs, "after firmware download");
		if (ret)
			goto fail;
		dev_info(dev,
			 "DXS firmware test passed; no BBD, PCM or linefeed started\n");
		platform_set_drvdata(pdev, dxs);
		release_firmware(fw);
		return 0;
	}

	ret = dxs_dev_start(dxs);
	if (ret)
		goto fail;

	ret = (start_only || bbd_only || calibrate_only) ?
		dxs_wait_stage(dxs, "after DEV_START") :
		dxs_verify_firmware(dxs, "after DEV_START");
	if (ret)
		goto fail;

	if (start_only) {
		dev_info(dev,
			 "DXS DEV_START test passed; no BBD, PCM or linefeed started\n");
		platform_set_drvdata(pdev, dxs);
		release_firmware(fw);
		return 0;
	}

	dev_info(dev, "DXS DEV_START completed; loading BBD %s (%zu bytes)\n",
		 bbdname, bbd->size);
	ret = dxs_download_bbd(dxs, bbd->data, bbd->size, !bbd_only);
	if (ret)
		goto fail;

	if (bbd_only) {
		ret = dxs_wait_stage(dxs, "after BBD blocks, before calibration");
		if (ret)
			goto fail;
		dev_info(dev,
			 "DXS BBD blocks test passed; calibration pending\n");
		platform_set_drvdata(pdev, dxs);
		release_firmware(bbd);
		release_firmware(fw);
		return 0;
	}

	dev_info(dev, "DXS BBD accepted: %zu bytes, topology %s\n",
		 bbd->size, topology);
	ret = dxs_verify_firmware(dxs, "after BBD calibration");
	if (ret)
		goto fail;

	if (calibrate_only) {
		ret = dxs_wait_stage(dxs, "after calibration, before PCM");
		if (ret)
			goto fail;
		dev_info(dev,
			 "DXS calibration test passed; no PCM or linefeed started\n");
		platform_set_drvdata(pdev, dxs);
		release_firmware(bbd);
		release_firmware(fw);
		return 0;
	}

	ret = dxs_configure_pcm(dxs);
	if (ret)
		goto fail;

	for (i = 0; i < count; i++) {
		struct en75xx_dxs_line *line = &dxs->line[i];

		ret = dxs_set_linefeed(line, EN75XX_VOICE_LINEFEED_STANDBY);
		if (ret)
			goto fail;

		line->notified_hook = READ_ONCE(line->hook);
		line->voice = en75xx_voice_register_line(
			dev, dxs->pcm, line->pcm_channel,
			bus->index * DXS_MAX_CHANNELS + i,
			count == 2 ? "PEF32002" : "PEF32001",
			&dxs_slic_ops, line);
		if (IS_ERR(line->voice)) {
			ret = PTR_ERR(line->voice);
			line->voice = NULL;
			goto fail;
		}
	}

	if (bus->spi->irq > 0) {
		ret = devm_request_threaded_irq(dev, bus->spi->irq, NULL,
						dxs_irq_thread,
						IRQF_ONESHOT,
						dev_name(dev), dxs);
		if (!ret) {
			dxs->irq_registered = true;
			dev_info(dev, "DXS using threaded IRQ %d\n",
				 bus->spi->irq);
		} else {
			dev_warn(dev,
				 "DXS IRQ %d request failed (%d), falling back to polling\n",
				 bus->spi->irq, ret);
		}
	}

	platform_set_drvdata(pdev, dxs);
	if (!dxs->irq_registered)
		schedule_delayed_work(&dxs->events,
				      msecs_to_jiffies(DXS_POLL_INTERVAL_MS));

	release_firmware(bbd);
	release_firmware(fw);
	return 0;

fail:
	release_firmware(bbd);
	release_firmware(fw);
	dxs_shutdown(dxs);
	return dev_err_probe(dev, ret, "DXS bring-up failed\n");
}

static void en75xx_dxs_remove(struct platform_device *pdev)
{
	dxs_shutdown(platform_get_drvdata(pdev));
}

static const struct of_device_id en75xx_dxs_of_match[] = {
	{ .compatible = "airoha,en75xx-dxs-fxs" },
	{ }
};
MODULE_DEVICE_TABLE(of, en75xx_dxs_of_match);

static struct platform_driver en75xx_dxs_platform_driver = {
	.probe = en75xx_dxs_probe,
	.remove = en75xx_dxs_remove,
	.shutdown = en75xx_dxs_remove,
	.driver = {
		.name = "en75xx-dxs-fxs",
		.of_match_table = en75xx_dxs_of_match,
	},
};

/* ========================================================================= */
/* SPI Device Binding (maxlinear,pef32001 / pef32002 / lantiq,duslicxs)      */
/* ========================================================================= */

static int en75xx_dxs_spi_probe(struct spi_device *spi)
{
	struct device_node *ctl_np = spi->controller->dev.of_node;
	struct en75xx_dxs_spi *bus;
	u32 index = spi_get_chipselect(spi, 0);
	u32 interval = 10;
	int ret;

	of_property_read_u32(spi->dev.of_node, "airoha,tapi-device", &index);

	bus = devm_kzalloc(&spi->dev, sizeof(*bus), GFP_KERNEL);
	if (!bus)
		return -ENOMEM;

	spi->mode = SPI_MODE_3;
	spi->bits_per_word = 8;
	ret = spi_setup(spi);
	if (ret)
		return ret;

	bus->reset_gpio = devm_gpiod_get_optional(&spi->dev, "reset",
						  GPIOD_OUT_LOW);
	if (!bus->reset_gpio)
		bus->reset_gpio = devm_gpiod_get_optional(&spi->dev,
							  "intel,reset",
							  GPIOD_OUT_LOW);
	if (IS_ERR(bus->reset_gpio))
		return dev_err_probe(&spi->dev, PTR_ERR(bus->reset_gpio),
				     "cannot get DXS reset GPIO\n");

	if (of_property_read_u32(spi->dev.of_node, "reset-interval-ms",
				 &interval))
		of_property_read_u32(spi->dev.of_node, "intel,reset-interval",
				     &interval);
	if (interval < DXS_RESET_MIN_MS || interval > DXS_RESET_MAX_MS)
		return -EINVAL;

	bus->spi = spi;
	bus->index = index;
	bus->reset_interval_ms = interval;
	bus->en7523_csi = of_device_is_compatible(ctl_np,
						  "airoha,en7523-csi-spi");
	bus->csi = bus->en7523_csi ||
		   of_device_is_compatible(ctl_np, "econet,en751221-csi-spi");

	spi_set_drvdata(spi, bus);
	dev_info(&spi->dev,
		 "DXS %s device %u bound (reset %s, IRQ %d)\n",
		 bus->csi ? "CSI" : "SPI", index,
		 bus->reset_gpio ? "GPIO" : "external", spi->irq);
	return 0;
}

static void en75xx_dxs_spi_remove(struct spi_device *spi)
{
	spi_set_drvdata(spi, NULL);
}

static const struct of_device_id en75xx_dxs_spi_of_match[] = {
	{ .compatible = "maxlinear,pef32001" },
	{ .compatible = "maxlinear,pef32002" },
	{ .compatible = "lantiq,duslicxs" },
	{ }
};
MODULE_DEVICE_TABLE(of, en75xx_dxs_spi_of_match);

static const struct spi_device_id en75xx_dxs_spi_ids[] = {
	{ "pef32001", 0 },
	{ "pef32002", 0 },
	{ "duslicxs", 0 },
	{ }
};
MODULE_DEVICE_TABLE(spi, en75xx_dxs_spi_ids);

static struct spi_driver en75xx_dxs_spi_driver = {
	.driver = {
		.name = "en75xx-dxs-spi",
		.of_match_table = en75xx_dxs_spi_of_match,
	},
	.id_table = en75xx_dxs_spi_ids,
	.probe = en75xx_dxs_spi_probe,
	.remove = en75xx_dxs_spi_remove,
};

static int __init en75xx_dxs_init(void)
{
	int ret;

	ret = spi_register_driver(&en75xx_dxs_spi_driver);
	if (ret)
		return ret;

	ret = platform_driver_register(&en75xx_dxs_platform_driver);
	if (ret)
		spi_unregister_driver(&en75xx_dxs_spi_driver);
	return ret;
}

static void __exit en75xx_dxs_exit(void)
{
	platform_driver_unregister(&en75xx_dxs_platform_driver);
	spi_unregister_driver(&en75xx_dxs_spi_driver);
}

module_init(en75xx_dxs_init);
module_exit(en75xx_dxs_exit);

MODULE_DESCRIPTION("Pure GPL-2.0 MaxLinear PEF32001/PEF32002 DUSLIC-XS driver for EN75xx");
MODULE_LICENSE("GPL");
