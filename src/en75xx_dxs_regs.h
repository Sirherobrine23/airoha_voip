/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MaxLinear/Intel DUSLIC-XS (PEF32001/PEF32002) hardware registers,
 * CSI/SPI framing, mailbox commands, firmware container, and BBD constants.
 */
#ifndef _EN75XX_DXS_REGS_H
#define _EN75XX_DXS_REGS_H

#include <linux/bits.h>
#include <linux/types.h>

#define DXS_MAX_CHANNELS		2

/* Host SPI/CSI register offsets (16-bit registers, even offsets) */
#define DXS_REG_HOST_CFG		0x06
#define DXS_REG_HOST_IEN1		0x08
#define DXS_REG_HOST_IEN2		0x0a
#define DXS_REG_HOST_STAT1		0x0c
#define DXS_REG_HOST_STAT2		0x0e
#define DXS_REG_HOST_INT1		0x10
#define DXS_REG_HOST_INT2		0x12
#define DXS_REG_HOST_DATA		0x14
#define DXS_REG_HOST_LEN		0x18
#define DXS_REG_HOST_CMD		0x1c
#define DXS_REG_HOST_BCFG		0x20
#define DXS_REG_HOST_BINF		0x24
#define DXS_REG_ACCESS_TEST		0x48

/* HOST_CFG bits */
#define DXS_CFG_INT_POS			BIT(0)
#define DXS_CFG_SC_MD			BIT(1)
#define DXS_CFG_8BIT_EN			BIT(2)
#define DXS_CFG_RST_CORE		BIT(7)

/* HOST_IEN1 / HOST_INT1 bits */
#define DXS_INT1_ERR			BIT(0)
#define DXS_INT1_IBX_EMP		BIT(9)
#define DXS_INT1_OBX_RDY		BIT(11)

/* HOST_IEN2 / HOST_INT2 bits */
#define DXS_INT2_IBX_OFL		BIT(8)
#define DXS_INT2_OBX_UFL		BIT(9)

/* HOST_BCFG boot mode values */
#define DXS_BCFG_BOOT_ROM		0x0000
#define DXS_BCFG_BOOT_SPI		0x0003

/* HOST_BINF boot state mask and ready threshold */
#define DXS_BINF_STATE_MASK		0x00ff
#define DXS_BINF_BOOT_DONE		0x0010

/* SPI/CSI 2-byte transfer header */
#define DXS_SPI_HDR_LEN			2
#define DXS_SPI_HDR_READ		0xbe	/* R(0x80) | RESERVED(0x3e) */
#define DXS_SPI_HDR_WRITE		0x7e	/* W(0x40) | RESERVED(0x3e) */
#define DXS_SPI_HDR_AUTOINC		0x01
#define DXS_SPI_MAX_XFER		16
#define DXS_CSI_MAX_PAYLOAD		4
#define DXS_CSI_READ_LEN		10
#define DXS_CSI_READ_OFFSET		1

/* Mailbox geometry */
#define DXS_MBX_SIZE_BYTES		32
#define DXS_MBX_MAX_WORDS		8

/*
 * 32-bit big-endian mailbox command header layout:
 *  [31]    RW     (0 = write, 1 = read)
 *  [28:24] CMD    (1 = SDD, 6 = EOP, 9 = EVT)
 *  [19:16] CHAN   (0 = channel A, 1 = channel B)
 *  [15:13] MOD    (module ID)
 *  [12:8]  ECMD   (command sub-ID)
 *  [7:0]   LENGTH (payload length in bytes, multiple of 4)
 */
#define DXS_HDR_RW_BIT			BIT(31)
#define DXS_HDR_CMD_SHIFT		24
#define DXS_HDR_CMD_MASK		0x1fU
#define DXS_HDR_CHAN_SHIFT		16
#define DXS_HDR_CHAN_MASK		0x0fU
#define DXS_HDR_MOD_SHIFT		13
#define DXS_HDR_MOD_MASK		0x07U
#define DXS_HDR_ECMD_SHIFT		8
#define DXS_HDR_ECMD_MASK		0x1fU
#define DXS_HDR_LEN_MASK		0xffU

static inline u32 dxs_cmd_hdr(bool read, u8 cmd, u8 chan, u8 mod, u8 ecmd, u8 len)
{
	return (read ? DXS_HDR_RW_BIT : 0U) |
	       ((u32)(cmd & DXS_HDR_CMD_MASK) << DXS_HDR_CMD_SHIFT) |
	       ((u32)(chan & DXS_HDR_CHAN_MASK) << DXS_HDR_CHAN_SHIFT) |
	       ((u32)(mod & DXS_HDR_MOD_MASK) << DXS_HDR_MOD_SHIFT) |
	       ((u32)(ecmd & DXS_HDR_ECMD_MASK) << DXS_HDR_ECMD_SHIFT) |
	       (u32)(len & DXS_HDR_LEN_MASK);
}

static inline bool dxs_hdr_is_read(u32 hdr)
{
	return !!(hdr & DXS_HDR_RW_BIT);
}

static inline u8 dxs_hdr_cmd(u32 hdr)
{
	return (hdr >> DXS_HDR_CMD_SHIFT) & DXS_HDR_CMD_MASK;
}

static inline u8 dxs_hdr_chan(u32 hdr)
{
	return (hdr >> DXS_HDR_CHAN_SHIFT) & DXS_HDR_CHAN_MASK;
}

static inline u8 dxs_hdr_mod(u32 hdr)
{
	return (hdr >> DXS_HDR_MOD_SHIFT) & DXS_HDR_MOD_MASK;
}

static inline u8 dxs_hdr_ecmd(u32 hdr)
{
	return (hdr >> DXS_HDR_ECMD_SHIFT) & DXS_HDR_ECMD_MASK;
}

static inline u8 dxs_hdr_len(u32 hdr)
{
	return hdr & DXS_HDR_LEN_MASK;
}

/* Mailbox CMD types */
#define DXS_CMD_SDD			1
#define DXS_CMD_EOP			6
#define DXS_CMD_EVT			9

/* EOP module IDs */
#define DXS_MOD_PCM			0
#define DXS_MOD_SIG_GEN			3
#define DXS_MOD_SIG_DET			6
#define DXS_MOD_SYS			7

/* SDD module ID */
#define DXS_MOD_SDD			0

/* EOP SYS sub-commands */
#define DXS_ECMD_SYS_CERR_ACK		0
#define DXS_ECMD_SYS_VERS		6
#define DXS_ECMD_SYS_CAPS		7
#define DXS_ECMD_SYS_CTRL		8

/* EOP PCM sub-commands */
#define DXS_ECMD_PCM_IF_CTRL		0
#define DXS_ECMD_PCM_CH_CTRL		1
#define DXS_ECMD_PCM_CH_MUTE		4

/* SDD sub-commands */
#define DXS_ECMD_SDD_BASIC_CFG		4
#define DXS_ECMD_SDD_RING_CFG		5
#define DXS_ECMD_SDD_MWL_CFG		6
#define DXS_ECMD_SDD_OPMODE		7
#define DXS_ECMD_SDD_DCDC_CFG		12
#define DXS_ECMD_SDD_COEFF		13

/* SDD operating modes */
#define DXS_OPMODE_DISABLED		0
#define DXS_OPMODE_RING_BURST		1
#define DXS_OPMODE_STANDBY		2
#define DXS_OPMODE_ACTIVE		3
#define DXS_OPMODE_CALIBRATE		6
#define DXS_OPMODE_RING_REVPOL		17
#define DXS_OPMODE_ACTIVE_REVPOL	19
#define DXS_OPMODE_IGNORED		0xff

/* SDD coefficient destinations */
#define DXS_COEFF_DEST_ACSW		0
#define DXS_COEFF_DEST_ACDC		1
#define DXS_COEFF_MAX_PAYLOAD		28

/* Event module IDs and sub-commands */
#define DXS_EVT_MOD_ALI			1
#define DXS_EVT_MOD_SYS			7

#define DXS_EVT_ECMD_BOOTFIN		0
#define DXS_EVT_ECMD_CMDERR		2
#define DXS_EVT_ECMD_SDD		4
#define DXS_EVT_ECMD_SIG		5
#define DXS_EVT_ECMD_INTERR		11

/* SYS internal error codes */
#define DXS_INTERR_EQO			1
#define DXS_INTERR_CLK_FAIL		2
#define DXS_INTERR_SYNC_FAIL		3

/* SDD event codes */
#define DXS_EVT_SDD_OTEMP		0
#define DXS_EVT_SDD_GF			3
#define DXS_EVT_SDD_GK			4
#define DXS_EVT_SDD_OPC			5
#define DXS_EVT_SDD_ONH			9
#define DXS_EVT_SDD_OFFH		10
#define DXS_EVT_SDD_GF_FIN		12
#define DXS_EVT_SDD_GK_FIN		13
#define DXS_EVT_SDD_OTEMP_FIN		14
#define DXS_EVT_SDD_OMI			17
#define DXS_EVT_SDD_OPM_DIS		18

/* Driver fault bitmask reported via EN75XX_VOICE_GET_STATE */
#define DXS_FAULT_OVERTEMP		BIT(0)
#define DXS_FAULT_GROUND_FAULT		BIT(1)
#define DXS_FAULT_GROUND_KEY		BIT(2)
#define DXS_FAULT_CLK_FAIL		BIT(3)
#define DXS_FAULT_SYNC_FAIL		BIT(4)
#define DXS_FAULT_CMD_ERR		BIT(5)
#define DXS_FAULT_MBX_ERR		BIT(6)

/* Firmware patch container header (44 bytes, big-endian u32s) */
#define DXS_FW_TYPE_GLOBAL_V1		0xd0000001U
#define DXS_FW_GLOBAL_MAGIC		0x44585346U /* "DXSF" */
#define DXS_FW_HDR_BYTES		44
#define DXS_FW_V12_FOOTER_BYTES		24
#define DXS_FW_MAX_SIZE			(256 * 1024)

/* BBD container and archive constants */
#define DXS_BBD_MAX_SIZE		(64 * 1024)
#define DXS_BBD_ARCHIVE_V1		0x05000001U
#define DXS_BBD_ARCHIVE_V2		0x05000002U
#define DXS_BBD_ARCHIVE_MAGIC		0x42424435U /* "BBD5" */
#define DXS_BBD_ARCHIVE_V1_BYTES	72
#define DXS_BBD_ARCHIVE_V2_BYTES	80

#define DXS_BBD_TOC_IBB			BIT(4)
#define DXS_BBD_TOC_CIBB		BIT(5)
#define DXS_BBD_TOC_IFB			BIT(6)
#define DXS_BBD_TOC_CIFB		BIT(7)
#define DXS_BBD_TOC_IB			BIT(8)
#define DXS_BBD_TOC_BB			BIT(9)
#define DXS_BBD_TOC_CBB			BIT(10)
#define DXS_BBD_TOC_CIB			BIT(11)

#define DXS_BBD_TAG_END			0x0000
#define DXS_BBD_TAG_MASTER		0x000a
#define DXS_BBD_TAG_CRAM		0x1001
#define DXS_BBD_TAG_SLIC		0x1002
#define DXS_BBD_TAG_RING_CFG		0x1003
#define DXS_BBD_TAG_DC_BASIC_CFG	0x1005
#define DXS_BBD_TAG_UTD			0x1007
#define DXS_BBD_TAG_MWL			0x1008
#define DXS_BBD_TAG_DCDC		0x1009
#define DXS_BBD_TAG_CRAM2		0x1020

#define DXS_BBD_MASTER_MAGIC		0x21626264U /* "!bbd" */
#define DXS_BBD_FAMILY_MAGIC		0x44585321U /* "DXS!" */

/* DC/DC converter hardware topology IDs (matches BBD DcDcHw + 1) */
enum dxs_dcdc_type {
	DXS_DCDC_NONE = 0,
	DXS_DCDC_IBB = 1,
	DXS_DCDC_CIBB = 2,
	DXS_DCDC_IB = 3,
	DXS_DCDC_CIB = 4,
	DXS_DCDC_BB = 5,
	DXS_DCDC_CBB = 6,
	DXS_DCDC_IFB = 7,
	DXS_DCDC_CIFB = 8,
	DXS_DCDC_IBGD = 9,
	DXS_DCDC_CIBGD = 10,
	DXS_DCDC_IBVD = 11,
	DXS_DCDC_CIBVD = 12,
};

#endif /* _EN75XX_DXS_REGS_H */
