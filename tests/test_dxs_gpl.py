"""Host unit tests for the pure GPL-2.0 DUSLIC-XS driver (en75xx_slic_dxs.c)."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / 'src/en75xx_slic_dxs.c'
REGS = ROOT / 'src/en75xx_dxs_regs.h'


def extract_fn(source, signature):
    start = source.index(signature)
    end = source.index('\n}', start) + 2
    return source[start:end]


def run_c(code):
    with tempfile.TemporaryDirectory(prefix='dxs-gpl-test-') as tmp:
        binary = Path(tmp) / 'test'
        subprocess.run(
            ['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
             '-Wno-unused-function', '-Wno-unused-parameter',
             '-x', 'c', '-', '-o', str(binary)],
            input=code, text=True, check=True,
        )
        subprocess.run([str(binary)], check=True, timeout=5)


COMMON_PROLOGUE = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

#define BIT(nr) (1U << (nr))
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define WRITE_ONCE(x, val) ((x) = (val))
#define READ_ONCE(x) (x)
#define ENOTSUPP 524

static inline u16 get_unaligned_be16(const void *p)
{
    const u8 *b = p;
    return ((u16)b[0] << 8) | b[1];
}
static inline u32 get_unaligned_be32(const void *p)
{
    const u8 *b = p;
    return ((u32)b[0] << 24) | ((u32)b[1] << 16) | ((u32)b[2] << 8) | b[3];
}
static inline void put_unaligned_be16(u16 v, void *p)
{
    u8 *b = p;
    b[0] = v >> 8;
    b[1] = v & 0xff;
}
static inline void put_unaligned_be32(u32 v, void *p)
{
    u8 *b = p;
    b[0] = (v >> 24) & 0xff;
    b[1] = (v >> 16) & 0xff;
    b[2] = (v >> 8) & 0xff;
    b[3] = v & 0xff;
}
'''


def strip_kernel_includes(header_text):
    lines = []
    for line in header_text.splitlines():
        if line.strip().startswith('#include <linux/'):
            continue
        lines.append(line)
    return '\n'.join(lines) + '\n'


class DxsGplTests(unittest.TestCase):
    def test_csi_and_spi_framing(self):
        src = SRC.read_text()
        regs = strip_kernel_includes(REGS.read_text())
        code = COMMON_PROLOGUE + regs + r'''
struct spi_device { int dummy; };
struct en75xx_dxs_spi {
    struct spi_device *spi;
    bool csi;
    bool en7523_csi;
};
struct en75xx_dxs {
    struct en75xx_dxs_spi *bus;
};

struct xfer_rec {
    u8 tx[16];
    unsigned tx_len;
    unsigned rx_len;
};
static struct xfer_rec log_xfers[8];
static unsigned log_cnt;
static u8 mock_rx[16];

static int spi_write_then_read(struct spi_device *spi,
                               const void *txbuf, unsigned n_tx,
                               void *rxbuf, unsigned n_rx)
{
    (void)spi;
    assert(log_cnt < 8 && n_tx <= 16 && n_rx <= 16);
    memcpy(log_xfers[log_cnt].tx, txbuf, n_tx);
    log_xfers[log_cnt].tx_len = n_tx;
    log_xfers[log_cnt].rx_len = n_rx;
    log_cnt++;
    if (rxbuf && n_rx)
        memcpy(rxbuf, mock_rx, n_rx);
    return 0;
}
'''
        code += extract_fn(src, 'static int dxs_spi_write_raw(') + '\n'
        code += extract_fn(src, 'static int dxs_spi_read_raw(') + '\n'
        code += extract_fn(src, 'static u16 dxs_runtime_host_cfg(') + '\n'
        code += r'''
int main(void)
{
    struct spi_device spi = {0};
    struct en75xx_dxs_spi bus = { .spi = &spi, .csi = true, .en7523_csi = true };
    struct en75xx_dxs dxs = { .bus = &bus };

    /* 1. Runtime HOST_CFG */
    assert(dxs_runtime_host_cfg(&dxs) == 0x0007);
    bus.en7523_csi = false;
    assert(dxs_runtime_host_cfg(&dxs) == 0x0006);

    /* 2. CSI standalone 16-bit register write: duplicated word */
    log_cnt = 0;
    u16 val = 0x1234;
    assert(dxs_spi_write_raw(&dxs, DXS_REG_HOST_CFG, &val, 2, false) == 0);
    assert(log_cnt == 1);
    assert(log_xfers[0].tx_len == 6);
    const u8 exp_reg[] = { 0x7e, 0x06, 0x12, 0x34, 0x12, 0x34 };
    assert(memcmp(log_xfers[0].tx, exp_reg, 6) == 0);

    /* 3. CSI mailbox write (calibration ch0: 0x01000704, 0x00060000) */
    log_cnt = 0;
    u32 cal_cmd[2] = {
        dxs_cmd_hdr(false, DXS_CMD_SDD, 0, DXS_MOD_SDD, DXS_ECMD_SDD_OPMODE, 4),
        (u32)DXS_OPMODE_CALIBRATE << 16,
    };
    assert(cal_cmd[0] == 0x01000704U && cal_cmd[1] == 0x00060000U);
    assert(dxs_spi_write_raw(&dxs, DXS_REG_HOST_DATA, cal_cmd, 8, true) == 0);
    assert(log_cnt == 2);
    const u8 exp_mbx0[] = { 0x7e, 0x14, 0x01, 0x00, 0x07, 0x04 };
    const u8 exp_mbx1[] = { 0x7e, 0x14, 0x00, 0x06, 0x00, 0x00 };
    assert(log_xfers[0].tx_len == 6 && memcmp(log_xfers[0].tx, exp_mbx0, 6) == 0);
    assert(log_xfers[1].tx_len == 6 && memcmp(log_xfers[1].tx, exp_mbx1, 6) == 0);

    /* 4. CSI read: 10-byte RX, discard byte 0 */
    log_cnt = 0;
    memset(mock_rx, 0, sizeof(mock_rx));
    mock_rx[0] = 0xaa;
    mock_rx[1] = 0xde;
    mock_rx[2] = 0xad;
    mock_rx[3] = 0xbe;
    mock_rx[4] = 0xef;
    u32 rdw = 0;
    assert(dxs_spi_read_raw(&dxs, DXS_REG_HOST_DATA, &rdw, 4, true) == 0);
    assert(log_cnt == 1 && log_xfers[0].rx_len == 10);
    assert(log_xfers[0].tx[0] == 0xbe && log_xfers[0].tx[1] == 0x14);
    assert(rdw == 0xdeadbeefU);

    /* 5. Standard SPI: auto-increment on multi-word reg, exact RX length */
    bus.csi = false;
    log_cnt = 0;
    u16 regs_out[2] = { 0x1122, 0x3344 };
    assert(dxs_spi_write_raw(&dxs, DXS_REG_HOST_IEN1, regs_out, 4, false) == 0);
    assert(log_cnt == 1 && log_xfers[0].tx_len == 6);
    assert(log_xfers[0].tx[0] == 0x7e && log_xfers[0].tx[1] == (0x08 | 0x01));

    log_cnt = 0;
    mock_rx[0] = 0x55; mock_rx[1] = 0xaa;
    u16 r16 = 0;
    assert(dxs_spi_read_raw(&dxs, DXS_REG_HOST_BINF, &r16, 2, false) == 0);
    assert(log_cnt == 1 && log_xfers[0].rx_len == 2 && r16 == 0x55aa);
    return 0;
}
'''
        run_c(code)

    def test_firmware_and_bbd_parsers(self):
        src = SRC.read_text()
        regs = strip_kernel_includes(REGS.read_text())
        code = COMMON_PROLOGUE + regs
        code += extract_fn(src, 'static int dxs_select_fw_slice(') + '\n'
        code += extract_fn(src, 'static enum dxs_dcdc_type dxs_parse_dcdc_topology(') + '\n'
        code += extract_fn(src, 'static int dxs_bbd_unwrap_archive(') + '\n'
        code += extract_fn(src, 'static int dxs_bbd_check_integrity(') + '\n'
        code += extract_fn(src, 'static bool dxs_bbd_find_block(') + '\n'
        code += r'''
int main(void)
{
    /* 1. Firmware container selection */
    u8 fw[DXS_FW_HDR_BYTES + 8 + 32 + 40];
    memset(fw, 0, sizeof(fw));
    put_unaligned_be32(DXS_FW_TYPE_GLOBAL_V1, fw + 0);
    put_unaligned_be32(8 + 32 + 40, fw + 4);
    put_unaligned_be32(DXS_FW_GLOBAL_MAGIC, fw + 8);
    put_unaligned_be32(0x02010300, fw + 12);
    put_unaligned_be32(1234567890, fw + 16);
    put_unaligned_be32(0, fw + 20);  put_unaligned_be32(8, fw + 24);
    put_unaligned_be32(8, fw + 28);  put_unaligned_be32(32, fw + 32);
    put_unaligned_be32(40, fw + 36); put_unaligned_be32(40, fw + 40);

    const u8 *slice = NULL;
    size_t slen = 0;
    assert(dxs_select_fw_slice(fw, sizeof(fw), 1, 0, &slice, &slen) == 0);
    assert(slice == fw + DXS_FW_HDR_BYTES && slen == 8);
    assert(dxs_select_fw_slice(fw, sizeof(fw), 2, 1, &slice, &slen) == 0);
    assert(slice == fw + DXS_FW_HDR_BYTES + 8 && slen == 32 - 24);
    assert(dxs_select_fw_slice(fw, sizeof(fw), 2, 0, &slice, &slen) == 0);
    assert(slice == fw + DXS_FW_HDR_BYTES + 40 && slen == 40 - 24);
    assert(dxs_select_fw_slice(fw, sizeof(fw) - 1, 2, 0, &slice, &slen) == -EINVAL);

    /* 2. DC/DC topology parser */
    assert(dxs_parse_dcdc_topology("CIBB12") == DXS_DCDC_CIBB);
    assert(dxs_parse_dcdc_topology("IBB12") == DXS_DCDC_IBB);
    assert(dxs_parse_dcdc_topology("bogus") == DXS_DCDC_NONE);

    /* 3. Synthetic BBD buffer: MASTER + DCDC + END */
    u8 bbd[20 + 16 + 8];
    memset(bbd, 0, sizeof(bbd));
    /* Master block (tag 0x000a, ver 1, len 12) */
    put_unaligned_be16(DXS_BBD_TAG_MASTER, bbd + 0);
    put_unaligned_be16(1, bbd + 2);
    put_unaligned_be32(12, bbd + 4);
    put_unaligned_be32(DXS_BBD_MASTER_MAGIC, bbd + 8);
    put_unaligned_be32(DXS_BBD_FAMILY_MAGIC, bbd + 12);
    /* DCDC block (tag 0x1009, ver 1, len 8) */
    put_unaligned_be16(DXS_BBD_TAG_DCDC, bbd + 20);
    put_unaligned_be16(1, bbd + 22);
    put_unaligned_be32(8, bbd + 24);
    bbd[28] = 0x12; bbd[29] = 0x10; /* DcDcHw = 1 -> CIBB (1+1=2) */
    /* End block (tag 0x0000, ver 0, len 0) */
    put_unaligned_be16(DXS_BBD_TAG_END, bbd + 36);
    put_unaligned_be16(0, bbd + 38);
    put_unaligned_be32(0, bbd + 40);

    const u8 *unwrapped = NULL;
    size_t ulen = 0;
    assert(dxs_bbd_unwrap_archive(bbd, sizeof(bbd), DXS_DCDC_CIBB, &unwrapped, &ulen) == 0);
    assert(unwrapped == bbd && ulen == sizeof(bbd));
    assert(dxs_bbd_check_integrity(bbd, sizeof(bbd)) == 0);
    assert(dxs_bbd_check_integrity(bbd, sizeof(bbd) - 8) == -EINVAL); /* missing end */

    const u8 *blk = NULL;
    u32 blen = 0;
    assert(dxs_bbd_find_block(bbd, sizeof(bbd), DXS_BBD_TAG_DCDC, 0, &blk, &blen));
    assert(blk == bbd + 28 && blen == 8);
    assert(!dxs_bbd_find_block(bbd, sizeof(bbd), DXS_BBD_TAG_DCDC, 1, &blk, &blen));
    return 0;
}
'''
        run_c(code)

    def test_linefeed_oht_and_continuous_ring(self):
        src = SRC.read_text()
        regs = strip_kernel_includes(REGS.read_text())
        code = COMMON_PROLOGUE + regs + r'''
enum en75xx_voice_linefeed {
    EN75XX_VOICE_LINEFEED_OPEN = 0,
    EN75XX_VOICE_LINEFEED_STANDBY = 1,
    EN75XX_VOICE_LINEFEED_ACTIVE = 2,
    EN75XX_VOICE_LINEFEED_REVERSE = 3,
    EN75XX_VOICE_LINEFEED_OHT = 4,
    EN75XX_VOICE_LINEFEED_REV_OHT = 5,
};
struct mutex { int dummy; };
struct delayed_work { int scheduled; unsigned delay; };
static inline void mutex_lock(struct mutex *m) { (void)m; }
static inline void mutex_unlock(struct mutex *m) { (void)m; }
static inline unsigned msecs_to_jiffies(unsigned ms) { return ms; }
static inline void cancel_delayed_work_sync(struct delayed_work *w) { w->scheduled = 0; }
static inline void schedule_delayed_work(struct delayed_work *w, unsigned d)
{ w->scheduled = 1; w->delay = d; }

struct en75xx_dxs {
    struct mutex lock;
    bool stopping;
};
struct en75xx_dxs_line {
    struct en75xx_dxs *dxs;
    struct delayed_work ring_work;
    bool hook;
    bool ringing;
    bool ring_cadence;
    bool ring_phase_on;
    unsigned int ring_on_ms;
    unsigned int ring_off_ms;
    u8 curr_opmode;
    u8 saved_linefeed_opmode;
};
static u8 last_opmode;
static int dxs_set_opmode(struct en75xx_dxs_line *line, u8 opmode)
{
    last_opmode = opmode;
    line->curr_opmode = opmode;
    return 0;
}
'''
        code += extract_fn(src, 'static int dxs_linefeed_to_opmode(') + '\n'
        code += extract_fn(src, 'static u8 dxs_ring_opmode(') + '\n'
        code += extract_fn(src, 'static u8 dxs_ring_pause_opmode(') + '\n'
        code += extract_fn(src, 'static int dxs_ring(') + '\n'
        code += r'''
int main(void)
{
    u8 op = 0;
    assert(dxs_linefeed_to_opmode(EN75XX_VOICE_LINEFEED_OPEN, &op) == 0 && op == DXS_OPMODE_DISABLED);
    assert(dxs_linefeed_to_opmode(EN75XX_VOICE_LINEFEED_STANDBY, &op) == 0 && op == DXS_OPMODE_STANDBY);
    assert(dxs_linefeed_to_opmode(EN75XX_VOICE_LINEFEED_ACTIVE, &op) == 0 && op == DXS_OPMODE_ACTIVE);
    assert(dxs_linefeed_to_opmode(EN75XX_VOICE_LINEFEED_REVERSE, &op) == 0 && op == DXS_OPMODE_ACTIVE_REVPOL);
    assert(dxs_linefeed_to_opmode(EN75XX_VOICE_LINEFEED_OHT, &op) == 0 && op == DXS_OPMODE_ACTIVE);
    assert(dxs_linefeed_to_opmode(EN75XX_VOICE_LINEFEED_REV_OHT, &op) == 0 && op == DXS_OPMODE_ACTIVE_REVPOL);
    assert(dxs_linefeed_to_opmode(99, &op) == -EINVAL);

    struct en75xx_dxs dxs = {0};
    struct en75xx_dxs_line line = {
        .dxs = &dxs,
        .curr_opmode = DXS_OPMODE_STANDBY,
        .saved_linefeed_opmode = DXS_OPMODE_STANDBY,
    };

    /* Continuous ring (on=0, off=0): no cadence timer scheduled */
    assert(dxs_ring(&line, true, 0, 0) == 0);
    assert(last_opmode == DXS_OPMODE_RING_BURST);
    assert(line.ringing && !line.ring_cadence && !line.ring_work.scheduled);

    /* Stop ring: restores saved linefeed */
    assert(dxs_ring(&line, false, 0, 0) == 0);
    assert(last_opmode == DXS_OPMODE_STANDBY && !line.ringing);

    /* Cadenced ring: schedules ring_work */
    assert(dxs_ring(&line, true, 1000, 4000) == 0);
    assert(line.ringing && line.ring_cadence && line.ring_work.scheduled && line.ring_work.delay == 1000);

    /* Reverse polarity uses RING_REVPOL and pauses in ACTIVE_REVPOL */
    line.curr_opmode = DXS_OPMODE_ACTIVE_REVPOL;
    line.saved_linefeed_opmode = DXS_OPMODE_ACTIVE_REVPOL;
    assert(dxs_ring(&line, true, 1000, 4000) == 0);
    assert(last_opmode == DXS_OPMODE_RING_REVPOL);
    assert(dxs_ring_pause_opmode(&line) == DXS_OPMODE_ACTIVE_REVPOL);
    assert(dxs_ring(&line, false, 0, 0) == 0);
    assert(last_opmode == DXS_OPMODE_ACTIVE_REVPOL);

    /* DISABLED blocks direct ringing */
    line.curr_opmode = DXS_OPMODE_DISABLED;
    line.saved_linefeed_opmode = DXS_OPMODE_DISABLED;
    last_opmode = 0xff;
    assert(dxs_ring(&line, true, 0, 0) == -EINVAL);
    assert(last_opmode == 0xff && !line.ringing);

    /* Fault-forced DISABLED curr_opmode also blocks ringing */
    line.curr_opmode = DXS_OPMODE_DISABLED;
    line.saved_linefeed_opmode = DXS_OPMODE_STANDBY;
    assert(dxs_ring(&line, true, 0, 0) == -EINVAL);
    assert(!line.ringing);

    /* Out of range cadence */
    line.curr_opmode = DXS_OPMODE_STANDBY;
    assert(dxs_ring(&line, true, 17000, 1000) == -ERANGE);

    /* Off-hook blocks ringing */
    line.hook = true;
    assert(dxs_ring(&line, true, 0, 0) == -EBUSY);
    return 0;
}
'''
        run_c(code)

    def test_outbox_event_decoding(self):
        src = SRC.read_text()
        regs = strip_kernel_includes(REGS.read_text())
        code = COMMON_PROLOGUE + regs + r'''
static bool event_trace = false;
#define dev_info(...) ((void)0)
#define dev_warn_ratelimited(...) ((void)0)
#define dev_err_ratelimited(...) ((void)0)
struct en75xx_dxs_line {
    bool hook;
    bool ringing;
    bool ring_cadence;
    u8 curr_opmode;
    bool opmode_pending;
    bool opmode_rejected;
    bool cal_needed;
    bool cal_running;
    bool cal_done;
    u32 faults;
};
struct en75xx_dxs {
    void *dev;
    struct en75xx_dxs_line line[DXS_MAX_CHANNELS];
    bool boot_fin;
    u32 faults;
};
static u32 ack_sent;
static int dxs_mbx_write_locked(struct en75xx_dxs *dxs, const u32 *w, u8 n)
{
    (void)dxs;
    assert(n == 1);
    ack_sent = w[0];
    return 0;
}
'''
        code += extract_fn(src, 'static void dxs_handle_event_locked(') + '\n'
        code += r'''
int main(void)
{
    struct en75xx_dxs dxs = {0};
    dxs.line[0].ringing = true;
    dxs.line[0].cal_needed = true;

    /* OFFH on ch 0 -> hook=true, ring trip stops ringing */
    u32 offh[2] = {
        dxs_cmd_hdr(false, DXS_CMD_EVT, 0, DXS_EVT_MOD_ALI, DXS_EVT_ECMD_SDD, 4),
        DXS_EVT_SDD_OFFH,
    };
    dxs_handle_event_locked(&dxs, offh, 1);
    assert(dxs.line[0].hook && !dxs.line[0].ringing);

    /* ONH on ch 0 -> hook=false */
    u32 onh[2] = {
        dxs_cmd_hdr(false, DXS_CMD_EVT, 0, DXS_EVT_MOD_ALI, DXS_EVT_ECMD_SDD, 4),
        DXS_EVT_SDD_ONH,
    };
    dxs_handle_event_locked(&dxs, onh, 1);
    assert(!dxs.line[0].hook);

    /* Calibration OPC: Calibrate -> Disabled completes calibration */
    u32 opc_cal[2] = {
        dxs_cmd_hdr(false, DXS_CMD_EVT, 0, DXS_EVT_MOD_ALI, DXS_EVT_ECMD_SDD, 4),
        ((u32)DXS_OPMODE_CALIBRATE << 8) | DXS_EVT_SDD_OPC,
    };
    dxs_handle_event_locked(&dxs, opc_cal, 1);
    assert(dxs.line[0].cal_running && !dxs.line[0].cal_done);

    u32 opc_dis[2] = {
        dxs_cmd_hdr(false, DXS_CMD_EVT, 0, DXS_EVT_MOD_ALI, DXS_EVT_ECMD_SDD, 4),
        ((u32)DXS_OPMODE_DISABLED << 8) | DXS_EVT_SDD_OPC,
    };
    dxs_handle_event_locked(&dxs, opc_dis, 1);
    assert(!dxs.line[0].cal_running && dxs.line[0].cal_done && !dxs.line[0].cal_needed);

    /* CMDERR sends ACK 0x0600e000 and sets DXS_FAULT_CMD_ERR */
    u32 cerr[3] = {
        dxs_cmd_hdr(false, DXS_CMD_EVT, 0, DXS_EVT_MOD_SYS, DXS_EVT_ECMD_CMDERR, 8),
        0x0001, 0x01000704,
    };
    dxs_handle_event_locked(&dxs, cerr, 2);
    assert(ack_sent == 0x0600e000U && (dxs.faults & DXS_FAULT_CMD_ERR));

    /* OTEMP fault and clear */
    u32 otemp[2] = {
        dxs_cmd_hdr(false, DXS_CMD_EVT, 0, DXS_EVT_MOD_ALI, DXS_EVT_ECMD_SDD, 4),
        DXS_EVT_SDD_OTEMP,
    };
    dxs_handle_event_locked(&dxs, otemp, 1);
    assert(dxs.line[0].faults & DXS_FAULT_OVERTEMP);
    otemp[1] = DXS_EVT_SDD_OTEMP_FIN;
    dxs_handle_event_locked(&dxs, otemp, 1);
    assert(!(dxs.line[0].faults & DXS_FAULT_OVERTEMP));

    /* OMI / OPM_DIS preserve curr_opmode and set opmode_rejected */
    dxs.line[0].curr_opmode = DXS_OPMODE_STANDBY;
    dxs.line[0].opmode_pending = true;
    dxs.line[0].opmode_rejected = false;
    u32 omi[2] = {
        dxs_cmd_hdr(false, DXS_CMD_EVT, 0, DXS_EVT_MOD_ALI, DXS_EVT_ECMD_SDD, 4),
        DXS_EVT_SDD_OMI,
    };
    dxs_handle_event_locked(&dxs, omi, 1);
    assert(dxs.line[0].curr_opmode == DXS_OPMODE_STANDBY);
    assert(!dxs.line[0].opmode_pending && dxs.line[0].opmode_rejected);

    dxs.line[0].curr_opmode = DXS_OPMODE_ACTIVE;
    dxs.line[0].opmode_pending = true;
    dxs.line[0].opmode_rejected = false;
    omi[1] = DXS_EVT_SDD_OPM_DIS;
    dxs_handle_event_locked(&dxs, omi, 1);
    assert(dxs.line[0].curr_opmode == DXS_OPMODE_ACTIVE);
    assert(!dxs.line[0].opmode_pending && dxs.line[0].opmode_rejected);
    return 0;
}
'''
        run_c(code)

    def test_opmode_rejection_hook_notify_and_calibrate_cleanup(self):
        src = SRC.read_text()
        regs = strip_kernel_includes(REGS.read_text())
        code = COMMON_PROLOGUE + regs + r'''
#define DXS_OPMODE_TIMEOUT_MS 10
#define DXS_CALIBRATE_TIMEOUT_MS 10
#define dev_err(...) ((void)0)

struct mutex { int dummy; };
struct delayed_work { int scheduled; unsigned delay; };
static inline void mutex_lock(struct mutex *m) { (void)m; }
static inline void mutex_unlock(struct mutex *m) { (void)m; }
static unsigned long jiffies = 0;
static inline unsigned long msecs_to_jiffies(unsigned ms) { return ms; }
static inline bool time_after(unsigned long a, unsigned long b) { return (long)(b - a) < 0; }
static inline void usleep_range(unsigned a, unsigned b) { (void)a; (void)b; jiffies += 5; }
static inline void schedule_delayed_work(struct delayed_work *w, unsigned d)
{ w->scheduled++; w->delay = d; }

struct en75xx_dxs;
struct en75xx_dxs_line {
    struct en75xx_dxs *dxs;
    u8 chan;
    bool hook;
    bool notified_hook;
    u8 curr_opmode;
    bool opmode_pending;
    bool opmode_rejected;
    bool cal_running;
    bool cal_done;
};
struct en75xx_dxs {
    void *dev;
    struct en75xx_dxs_line line[DXS_MAX_CHANNELS];
    struct delayed_work events;
    struct mutex spi_lock;
    unsigned int count;
    bool irq_registered;
    bool stopping;
};

static int mock_write_ret = 0;
static int mock_outbox_mode = 0;

static int dxs_cmd_write(struct en75xx_dxs *dxs, const u32 *words, u8 nwords)
{
    (void)dxs; (void)words; (void)nwords;
    return mock_write_ret;
}

static int dxs_service_outbox_locked(struct en75xx_dxs *dxs)
{
    if (mock_outbox_mode == 1) {
        /* Reject opmode (OMI) while keeping curr_opmode intact */
        dxs->line[0].opmode_rejected = true;
        dxs->line[0].opmode_pending = false;
    } else if (mock_outbox_mode == 2) {
        /* Complete opmode AND drain an OFFH hook change in IRQ mode */
        dxs->line[0].curr_opmode = DXS_OPMODE_RING_BURST;
        dxs->line[0].opmode_pending = false;
        dxs->line[0].hook = true;
    }
    return 0;
}
'''
        code += extract_fn(src, 'static void dxs_schedule_pending_hooks(') + '\n'
        code += extract_fn(src, 'static int dxs_set_opmode(') + '\n'
        code += extract_fn(src, 'static int dxs_calibrate_line(') + '\n'
        code += r'''
int main(void)
{
    struct en75xx_dxs dxs = { .count = 1, .irq_registered = true };
    dxs.line[0].dxs = &dxs;
    dxs.line[0].chan = 0;
    dxs.line[0].curr_opmode = DXS_OPMODE_STANDBY;

    /* 1. Rejected opmode returns -EIO and preserves curr_opmode */
    mock_outbox_mode = 1;
    assert(dxs_set_opmode(&dxs.line[0], DXS_OPMODE_RING_BURST) == -EIO);
    assert(dxs.line[0].curr_opmode == DXS_OPMODE_STANDBY);
    assert(!dxs.line[0].opmode_pending && !dxs.line[0].opmode_rejected);
    assert(dxs.events.scheduled == 0);

    /* 2. Hook event drained during dxs_set_opmode in IRQ mode schedules events work */
    mock_outbox_mode = 2;
    assert(dxs_set_opmode(&dxs.line[0], DXS_OPMODE_RING_BURST) == 0);
    assert(dxs.line[0].curr_opmode == DXS_OPMODE_RING_BURST);
    assert(dxs.events.scheduled == 1 && dxs.events.delay == 0);

    /* 3. dxs_calibrate_line clears opmode_pending on write error */
    mock_write_ret = -EIO;
    assert(dxs_calibrate_line(&dxs.line[0]) == -EIO);
    assert(!dxs.line[0].opmode_pending);

    /* 4. dxs_calibrate_line clears opmode_pending on OMI rejection */
    mock_write_ret = 0;
    mock_outbox_mode = 1;
    assert(dxs_calibrate_line(&dxs.line[0]) == -EIO);
    assert(!dxs.line[0].opmode_pending && !dxs.line[0].opmode_rejected);

    /* 5. dxs_calibrate_line clears opmode_pending on timeout */
    mock_outbox_mode = 0;
    jiffies = 0;
    assert(dxs_calibrate_line(&dxs.line[0]) == -ETIMEDOUT);
    assert(!dxs.line[0].opmode_pending);
    return 0;
}
'''
        run_c(code)

    def test_charge_pump_enable_guard(self):
        src = SRC.read_text()
        regs = strip_kernel_includes(REGS.read_text())
        code = COMMON_PROLOGUE + regs + r'''
struct en75xx_dxs {
    enum dxs_dcdc_type dcdc_type;
    u32 sys_ctrl_word;
};
static unsigned write_calls;
static u32 written_words[8];
static int dxs_cmd_write(struct en75xx_dxs *dxs, const u32 *words, u8 nwords)
{
    (void)dxs;
    assert(nwords == 2 && write_calls < 8);
    written_words[write_calls++] = words[1];
    return 0;
}
'''
        code += extract_fn(src, 'static int dxs_charge_pump_enable(') + '\n'
        code += r'''
int main(void)
{
    struct en75xx_dxs dxs = {
        .dcdc_type = DXS_DCDC_CIFB,
        .sys_ctrl_word = BIT(6) | (3U << 2),
    };

    /* Channel 0: ramps CP_VOLT 0..3 with CP_EN=1 */
    assert(dxs_charge_pump_enable(&dxs) == 0);
    assert(write_calls == 4);
    assert(written_words[0] == (BIT(6) | (0U << 2) | BIT(1)));
    assert(written_words[3] == (BIT(6) | (3U << 2) | BIT(1)));
    assert(dxs.sys_ctrl_word == (BIT(6) | (3U << 2) | BIT(1)));

    /* Channel 1: already enabled at 5.0V -> no re-ramp */
    assert(dxs_charge_pump_enable(&dxs) == 0);
    assert(write_calls == 4);
    return 0;
}
'''
        run_c(code)


if __name__ == '__main__':
    unittest.main()
