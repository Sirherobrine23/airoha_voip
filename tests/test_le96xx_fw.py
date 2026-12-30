#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Host regression tests for Zarlink VE886/VE890 profile firmware and driver ops.

Compiles the actual kernel firmware parser (src/en75xx_le96xx_fw.c) and
detection/linefeed/ring/fault functions from src/en75xx_slic_le9642.c and
src/en75xx_slic_le89xx.c with host shims.
Requires a C compiler and zlib development files. No module or hardware access.
"""
import binascii
import ctypes
import pathlib
import struct
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]

ALL_CHIPS = (
    ('le9622',  'abs'),
    ('le9641',  'bb'),
    ('le9642',  'abs'),
    ('le9651',  'ib'),
    ('le9652',  'ib'),
    ('le9662',  'abs'),
    ('zl88601', 'abs'),
    ('zl88801', 'abs'),
    ('le89116', 'bb'),
    ('le89156', 'ib'),
    ('le89316', 'bb'),
)

FW_SHIMS = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <zlib.h>
typedef uint8_t u8;
typedef uint16_t __le16;
typedef uint32_t __le32, u32;
struct device { int unused; };
struct firmware { size_t size; const unsigned char *data; };
#define __packed __attribute__((packed))
#define GFP_KERNEL 0
static void *kmemdup(const void *src, size_t len, int gfp)
{
	void *p = malloc(len);
	if (p)
		memcpy(p, src, len);
	return p;
}
#define kfree(p) free(p)
#define dev_err(...) ((void)0)
#define dev_dbg(...) ((void)0)
#define dev_info(...) ((void)0)
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define le16_to_cpu(x) (x)
#define le32_to_cpu(x) (x)
#else
#define le16_to_cpu(x) __builtin_bswap16(x)
#define le32_to_cpu(x) __builtin_bswap32(x)
#endif
#define strscpy(d, s, n) snprintf(d, n, "%s", s)
static int request_firmware(const struct firmware **f, const char *n,
			    struct device *d) { return -ENOENT; }
static void release_firmware(const struct firmware *f) {}
static u32 kernel_crc32(u32 seed, const unsigned char *p, size_t n)
{ return (u32)crc32(seed ^ 0xffffffffU, p, n) ^ 0xffffffffU; }
#define crc32 kernel_crc32
'''

FW_WRAPPER = r'''
int check_blob(const unsigned char *data, size_t size,
	       const char *chipset, const char *variant)
{
	struct firmware blob = { size, data };
	struct en75xx_le96xx_fw fw = {0};
	struct device dev = {0};
	int ret = le96xx_fw_parse(&dev, &blob, "test.fw", chipset, variant, &fw);
	if (!ret) {
		if (!fw.dev_mpi || !fw.dc_mpi || !fw.ac_mpi || !fw.ring_mpi)
			ret = -EFAULT;
	}
	en75xx_le96xx_fw_free(&fw);
	return ret;
}
'''


def strip_includes(text):
    return '\n'.join(
        line for line in text.splitlines() if not line.startswith('#include')
    )


def extract_function(source, signature):
    start = source.index(signature)
    return source[start:source.index('\n}', start) + 2]


class Le96xxFirmwareParserTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix='le96xx-fw-test-')
        path = pathlib.Path(cls.temp.name)
        source = (
            FW_SHIMS
            + strip_includes((ROOT / 'src/en75xx_le96xx_fw.h').read_text())
            + '\n'
            + strip_includes((ROOT / 'src/en75xx_le96xx_fw.c').read_text())
            + '\n'
            + FW_WRAPPER
        )
        (path / 'parser.c').write_text(source)
        subprocess.run(
            [
                'cc', '-shared', '-fPIC', '-Wall', '-Werror', '-O1', '-g',
                str(path / 'parser.c'), '-lz', '-o', str(path / 'parser.so'),
            ],
            check=True,
        )
        cls.lib = ctypes.CDLL(str(path / 'parser.so'))
        cls.lib.check_blob.argtypes = [
            ctypes.c_void_p,
            ctypes.c_size_t,
            ctypes.c_char_p,
            ctypes.c_char_p,
        ]
        cls.lib.check_blob.restype = ctypes.c_int

        cls.fw_path = ROOT / 'firmware/zarlink/le9642.fw'
        cls.valid = cls.fw_path.read_bytes()

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def parse(self, data, chipset=b'le9642', variant=b'abs'):
        buf = ctypes.create_string_buffer(bytes(data))
        return self.lib.check_blob(buf, len(data), chipset, variant)

    def test_all_11_chip_blobs_present_and_valid(self):
        for chip, variant in ALL_CHIPS:
            with self.subTest(chip=chip):
                fw_file = ROOT / 'firmware/zarlink' / f'{chip}.fw'
                self.assertTrue(fw_file.is_file(), f'missing {fw_file}')
                raw = fw_file.read_bytes()
                self.assertEqual(
                    self.parse(raw, chip.encode(), variant.encode()), 0
                )
                self.assertEqual(self.parse(raw, chip.encode(), b''), 0)
                res = subprocess.run(
                    [
                        'python3',
                        str(ROOT / 'tools/zarlink-profile2fw.py'),
                        '--dump',
                        str(fw_file),
                    ],
                    capture_output=True,
                    text=True,
                    check=True,
                )
                self.assertIn('CRC32:', res.stdout)
                self.assertIn('OK', res.stdout)

    def test_converter_output_is_accepted_for_le9642_and_le9641(self):
        # le9642.fw is 2-ch TBABS (abs); le9641.fw is 1-ch Tracker (bb).
        self.assertEqual(self.parse(self.valid, b'le9642', b'abs'), 0)
        self.assertEqual(self.parse(self.valid, b'le9642', b''), 0)
        self.assertLess(self.parse(self.valid, b'le9641', b'abs'), 0)

        le9641 = (ROOT / 'firmware/zarlink/le9641.fw').read_bytes()
        self.assertEqual(self.parse(le9641, b'le9641', b'bb'), 0)
        self.assertLess(self.parse(le9641, b'le9642', b'bb'), 0)

    def test_le964x_family_fallback_matching(self):
        blob = bytearray(self.valid)
        blob[24:32] = b'le964x'.ljust(8, b'\x00')
        self.assertEqual(self.parse(blob, b'le9641', b'abs'), 0)
        self.assertEqual(self.parse(blob, b'le9642', b'abs'), 0)
        self.assertLess(self.parse(blob, b'le9662', b'abs'), 0)

    def test_2ch_and_abs_swparam_ec2_programming(self):
        # Critical #2 & #3: 2-ch Tracker (le9652) and all 5 ABS chips must
        # explicitly program EC_1 (SWY) and EC_2 (SWZ) SWPARAM (0xE4) and
        # restore EC_1.
        expected_tail = {
            'le9622':  bytes((0x4A, 0x01, 0xE4, 0x04, 0x80, 0x00,
                              0x4A, 0x02, 0xE4, 0x0B, 0x80, 0x00, 0x4A, 0x01)),
            'le9642':  bytes((0x4A, 0x01, 0xE4, 0x04, 0x80, 0x00,
                              0x4A, 0x02, 0xE4, 0x0D, 0x80, 0x00, 0x4A, 0x01)),
            'le9652':  bytes((0x4A, 0x01, 0xE4, 0x04, 0x92, 0x0A,
                              0x4A, 0x02, 0xE4, 0x04, 0x92, 0x0A, 0x4A, 0x01)),
            'le9662':  bytes((0x4A, 0x01, 0xE4, 0x04, 0xA0, 0x00,
                              0x4A, 0x02, 0xE4, 0x0B, 0xA0, 0x00, 0x4A, 0x01)),
            'zl88601': bytes((0x4A, 0x01, 0xE4, 0x04, 0xA0, 0x00,
                              0x4A, 0x02, 0xE4, 0x0F, 0xA0, 0x00, 0x4A, 0x01)),
            'zl88801': bytes((0x4A, 0x01, 0xE4, 0x04, 0xA0, 0x00,
                              0x4A, 0x02, 0xE4, 0x0B, 0xA0, 0x00, 0x4A, 0x01)),
        }
        for chip, tail in expected_tail.items():
            with self.subTest(chip=chip):
                raw = (ROOT / 'firmware/zarlink' / f'{chip}.fw').read_bytes()
                dev_len = struct.unpack_from('<H', raw, 12)[0]
                dev_mpi = raw[48 : 48 + dev_len]
                self.assertTrue(dev_mpi.endswith(tail))

        # 1-ch Trackers (le9641, le9651) keep 20-byte dev_mpi without EC_2.
        for chip in ('le9641', 'le9651'):
            with self.subTest(chip=chip):
                raw = (ROOT / 'firmware/zarlink' / f'{chip}.fw').read_bytes()
                dev_len = struct.unpack_from('<H', raw, 12)[0]
                self.assertEqual(dev_len, 20)

        # le9642.fw specifically uses TBABS (SWCTRL=0x40), not Le9641 BB.
        dev_len = struct.unpack_from('<H', self.valid, 12)[0]
        dev_mpi = self.valid[48 : 48 + dev_len]
        self.assertIn(b'\xe6\x40', dev_mpi[:20])

    def test_le965x_family_fallback_matching(self):
        blob = bytearray((ROOT / 'firmware/zarlink/le9652.fw').read_bytes())
        blob[24:32] = b'le965x'.ljust(8, b'\x00')
        self.assertEqual(self.parse(blob, b'le9651', b'ib'), 0)
        self.assertEqual(self.parse(blob, b'le9652', b'ib'), 0)
        self.assertLess(self.parse(blob, b'le9662', b'ib'), 0)

    def test_ve890_device_profile_compilation(self):
        # Verify VE890 structured device profile (mpi_len == 0) compiles to
        # 15-byte raw MPI (0x46, 0x44, 0xE4 with 60V clamp, 0xF6).
        synth = pathlib.Path(self.temp.name) / 've890_synth.c'
        out_fw = pathlib.Path(self.temp.name) / 'le89116_synth.fw'
        synth.write_text(
            'const VpProfileDataType DEV_PROFILE_BuckBoost[] = {\n'
            '  0x00, 0xFF, 0x00, 0x14, 0x05, 0x00,\n'
            '  0x08, 0x00, 0x02, 0x00, 0x40, 0x02, 0x0A, 0x00,\n'
            '  0xE4, 0x02, 0x44, 0x0A,\n'
            '  0x75, 0x00, 0x98, 0x40, 0xC0, 0x40\n'
            '};\n'
            'const VpProfileDataType DC_FXS_DEF[] = {\n'
            '  0x00, 0x01, 0x00, 0x05, 0x02, 0x03, 0xC6, 0x13, 0xC7\n'
            '};\n'
            'const VpProfileDataType AC_FXS_RF50_600R_DEF[] = {\n'
            '  0xC0, 0x00, 0xBC, 0x04, 0x01, 0x02, 0x80, 0x00\n'
            '};\n'
            'const VpProfileDataType RING_25HZ_DEF[] = {\n'
            '  0x00, 0x04, 0x00, 0x04, 0x01, 0x02, 0xD2, 0x00\n'
            '};\n'
        )
        subprocess.run(
            [
                'python3',
                str(ROOT / 'tools/zarlink-profile2fw.py'),
                '--chipset', 'le89116',
                '--variant', 'bb',
                '-o', str(out_fw),
                str(synth),
            ],
            check=True,
            capture_output=True,
            text=True,
        )
        blob = out_fw.read_bytes()
        self.assertEqual(self.parse(blob, b'le89116', b'bb'), 0)
        dev_len = struct.unpack_from('<H', blob, 12)[0]
        self.assertEqual(dev_len, 15)
        dev_mpi = blob[48 : 48 + dev_len]
        # 0x46 0x02, 0x44 0x40, 0xE4 0x02 0x44 0x0B (clamped from 0x0A), 0xF6 <6B>
        self.assertEqual(
            dev_mpi,
            bytes((0x46, 0x02, 0x44, 0x40, 0xE4, 0x02, 0x44, 0x0B,
                   0xF6, 0x75, 0x00, 0x98, 0x40, 0xC0, 0x40)),
        )

    def test_dump_and_list_cli(self):
        res = subprocess.run(
            ['python3', str(ROOT / 'tools/zarlink-profile2fw.py'), '--dump', str(self.fw_path)],
            capture_output=True,
            text=True,
            check=True,
        )
        self.assertIn('CRC32:', res.stdout)
        self.assertIn('OK', res.stdout)

        synth = pathlib.Path(self.temp.name) / 'synth_profiles.c'
        synth.write_text(
            'VpProfileDataType DEV_PROFILE_SYNTH_ZSI[] = {\n'
            '  0x00, 0xFF, 0x00, 0x0C, 0x04, 0x04, 0x46, 0x02,\n'
            '  0x44, 0x46, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00\n'
            '};\n'
            'const VpProfileDataType AC_FXS_SYNTH_600R[] = {\n'
            '  0x00, 0x01, 0x00, 0x0A, 0x01, 0x02, 0x80, 0x00,\n'
            '  0x00, 0x00, 0x00, 0x00, 0x00, 0x00\n'
            '};\n'
        )
        res_list = subprocess.run(
            [
                'python3',
                str(ROOT / 'tools/zarlink-profile2fw.py'),
                '--list',
                str(synth),
            ],
            capture_output=True,
            text=True,
            check=True,
        )
        self.assertIn('DEV_PROFILE_SYNTH_ZSI', res_list.stdout)
        self.assertIn('AC_FXS_SYNTH_600R', res_list.stdout)

    def test_ib_profile_conversion(self):
        ib_blob = bytearray(self.valid)
        ib_blob[24:32] = b'le9642'.ljust(8, b'\x00')
        ib_blob[32:44] = b'ib'.ljust(12, b'\x00')
        self.assertEqual(self.parse(ib_blob, b'le9642', b'ib'), 0)
        self.assertLess(self.parse(ib_blob, b'le9641', b'ib'), 0)

    def test_chipset_and_variant_mismatch_rejected(self):
        self.assertLess(self.parse(self.valid, b'le9662', b'abs'), 0)
        self.assertLess(self.parse(self.valid, b'le9642', b'ib'), 0)

    def test_crc_corruption_rejected(self):
        blob = bytearray(self.valid)
        blob[48] ^= 0x01
        self.assertLess(self.parse(blob), 0)

    def test_truncation_rejected(self):
        for size in (0, 47, 48, len(self.valid) - 1):
            with self.subTest(size=size):
                self.assertLess(self.parse(self.valid[:size]), 0)

    def test_bad_magic_and_reserved_rejected(self):
        blob = bytearray(self.valid)
        blob[0:4] = b'NOPE'
        self.assertLess(self.parse(blob), 0)

        blob = bytearray(self.valid)
        struct.pack_into('<I', blob, 44, 1)
        self.assertLess(self.parse(blob), 0)

    def test_short_dc_profile_rejected(self):
        blob = bytearray(self.valid[:48])
        dev_len, dc_len, ac_len, ring_len = struct.unpack_from('<HHHH', blob, 12)
        payload = bytearray(self.valid[48:])
        new_payload = (
            payload[:dev_len]
            + payload[dev_len:dev_len + 2]
            + payload[dev_len + dc_len:]
        )
        struct.pack_into('<H', blob, 14, 2)
        struct.pack_into('<I', blob, 20, binascii.crc32(new_payload) & 0xFFFFFFFF)
        self.assertLess(self.parse(blob + new_payload), 0)


class Le9642DriverOpsTests(unittest.TestCase):
    def test_all_ve886_compatibles_and_no_hardcoded_profiles(self):
        src = (ROOT / 'src/en75xx_slic_le9642.c').read_text()

        for forbidden in (
            'static const u8 dev_profile',
            'static const u8 dc_profile',
            'static const u8 ac_profile',
            'static const u8 ring_profile',
            'VP886_SWCTRL_ON',
        ):
            self.assertNotIn(forbidden, src)

        for chip in ('le9622', 'le9641', 'le9642', 'le9651', 'le9652',
                     'le9662', 'zl88601', 'zl88801'):
            self.assertIn(f'"microsemi,{chip}"', src)

    def test_linefeed_continuous_ring_detection_and_faults(self):
        src = (ROOT / 'src/en75xx_slic_le9642.c').read_text()

        harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
#define BIT(n) (1U << (n))

enum en75xx_voice_linefeed {
	EN75XX_VOICE_LINEFEED_OPEN = 0,
	EN75XX_VOICE_LINEFEED_STANDBY = 1,
	EN75XX_VOICE_LINEFEED_ACTIVE = 2,
	EN75XX_VOICE_LINEFEED_REVERSE = 3,
	EN75XX_VOICE_LINEFEED_OHT = 4,
	EN75XX_VOICE_LINEFEED_REV_OHT = 5,
};

#define VP886_EC_1 0x01
#define VP886_PCN_ZL88601 0x73
#define VP886_PCN_LE9642 0x75
#define VP886_PCN_ZL88602 0x77
#define VP886_PCN_ZL88701 0x7b
#define VP886_PCN_LE9652 0x7d
#define VP886_PCN_ZL88702 0x7f
#define VP886_PCN_LE9641 0x49
#define VP886_PCN_LE9661 0x4b
#define VP886_PCN_LE9651 0x4d
#define VP886_PCN_LE9671 0x4f
#define VP886_PCN_LE9641_LEGACY 0x74
#define VP886_PCN_2CH_MASK 0x30
#define VP886_PCN_TRACKER_MASK 0x08

#define VP886_R_CLKSLOTS_WRT 0x44
#define VP886_R_CLKSLOTS_RD 0x45
#define VP886_R_STATE_WRT 0x56
#define VP886_R_DEVMODE_RD 0x5f
#define VP886_R_SWCTRL_WRT 0xe6
#define VP886_R_SWCTRL_RD 0xe7
#define VP886_STATE_CODEC 0x20
#define VP886_STATE_POL 0x10
#define VP886_SS_DISCONNECT 0x00
#define VP886_SS_ACTIVE 0x03
#define VP886_SS_IDLE 0x04
#define VP886_SS_BAL_RING 0x07
#define VP886_CLKSLOTS_TCS_MASK 0x07
#define VP886_CLKSLOTS_TCS_ZSI 0x06
#define VP886_SWCTRL_CFG_MASK 0xf0
#define VP886_SWCTRL_MODE_Y_HP 0x03
#define VP886_SWCTRL_MODE_Z_HP 0x0c
#define VP886_SWCTRL_MODE_YZ_HP (VP886_SWCTRL_MODE_Z_HP | VP886_SWCTRL_MODE_Y_HP)
#define VP886_SIGREG_LEN 4
#define VP886_SIGREG_CFAIL 0x80
#define VP886_SIGREG_OCALM 0x40
#define VP886_SIGREG_TEMPA 0x20
#define VP886_SIGREG_GNK 0x02
#define VP886_SIGREG_HOOK 0x01
#define VP886_SIGREG_CPUVLO 0x20
#define VP886_SIGREG_OVALM 0x40
#define LE9642_FAULT_OCALM BIT(0)
#define LE9642_FAULT_TEMPA BIT(1)
#define LE9642_FAULT_OVALM BIT(2)
#define LE9642_FAULT_CFAIL BIT(3)
#define LE9642_FAULT_CPUVLO BIT(4)
#define LE9642_FAULT_GNK BIT(5)
#define RING_TICK_MS 150
#define RING_ON_TICKS_DEFAULT 5
#define RING_PERIOD_TICKS_DEFAULT 12
#define HOOK_DEBOUNCE 3

struct en75xx_le96xx_fw {
	const u8 *dev_mpi, *dc_mpi, *ac_mpi, *ring_mpi;
	size_t dev_len, dc_len, ac_len, ring_len;
};
struct le9642_slic {
	int lock;
	void *dev;
	struct en75xx_le96xx_fw fw;
	unsigned int n_lines;
	u8 pcn;
	u8 swctrl_base;
	bool zsi_tx_shift;
};
struct le9642_line {
	struct le9642_slic *slic;
	void *voice;
	unsigned int ec;
	bool ringing;
	bool ring_continuous;
	bool offhook;
	unsigned int ring_tick;
	unsigned int ring_on_ticks;
	unsigned int ring_period_ticks;
	unsigned int hook_streak;
};

#define mutex_lock(m) ((void)(m))
#define mutex_unlock(m) ((void)(m))
#define dev_dbg(...) ((void)0)

static u8 last_state_val, last_swctrl_val, last_clkslots_val;
static u8 fake_swctrl_rd, fake_clkslots_rd;
static int state_writes, sigreg_reads, hook_events;
static int dc_streams, ac_streams, ring_streams;
static bool last_hook_event;
static u8 fake_sigreg[VP886_SIGREG_LEN];

static int le9642_cmd1(struct le9642_slic *slic, u8 ec, u8 opcode, u8 v)
{
	if (opcode == VP886_R_STATE_WRT) {
		last_state_val = v;
		state_writes++;
	} else if (opcode == VP886_R_SWCTRL_WRT) {
		last_swctrl_val = v;
	} else if (opcode == VP886_R_CLKSLOTS_WRT) {
		last_clkslots_val = v;
	}
	return 0;
}
static int le9642_bus_read_reg(struct le9642_slic *slic, u8 ec, u8 reg,
			       u8 *buf, size_t len)
{
	if (reg == VP886_R_SWCTRL_RD)
		buf[0] = fake_swctrl_rd;
	else if (reg == VP886_R_CLKSLOTS_RD)
		buf[0] = fake_clkslots_rd;
	else
		memset(buf, 0, len);
	return 0;
}
static int le9642_stream_mpi(struct le9642_slic *slic, u8 ec,
			     const char *what, const u8 *mpi, size_t mpi_len)
{
	if (strcmp(what, "dc") == 0 || strcmp(what, "dc-ch") == 0)
		dc_streams++;
	else if (strcmp(what, "ac") == 0 || strcmp(what, "ac-ch") == 0)
		ac_streams++;
	else if (strcmp(what, "ring") == 0 || strcmp(what, "ring-ch") == 0)
		ring_streams++;
	return 0;
}
static int le9642_read_sigreg(struct le9642_slic *slic, u8 sig[VP886_SIGREG_LEN])
{
	sigreg_reads++;
	memcpy(sig, fake_sigreg, VP886_SIGREG_LEN);
	return 0;
}
static int le9642_read_hook(struct le9642_slic *slic, struct le9642_line *line, bool *offhook)
{
	u8 sig[VP886_SIGREG_LEN];
	le9642_read_sigreg(slic, sig);
	*offhook = !!(sig[line->ec - 1] & VP886_SIGREG_HOOK);
	return 0;
}
static void en75xx_voice_hook_changed(void *voice, bool offhook)
{
	hook_events++;
	last_hook_event = offhook;
}
'''
        for sig in (
            'static const char *le96xx_pcn_default_name(',
            'static unsigned int le96xx_pcn_max_lines(',
            'static bool le96xx_pcn_is_tracker(',
            'static u8 le9642_swctrl_on_val(',
            'static int le9642_load_device_profile(',
            'static int le9642_set_state(',
            'static u32 le9642_decode_faults(',
            'static int le9642_op_ring(',
            'static int le9642_op_set_linefeed(',
            'static int le9642_op_get_faults(',
            'static void le9642_tick_line(',
        ):
            harness += '\n' + extract_function(src, sig)

        harness += r'''
int main(void)
{
	static const u8 dummy[4] = { 0xc6, 0x10, 0x07, 0x00 };
	struct le9642_slic slic = {
		.fw = { dummy, dummy, dummy, dummy, 4, 4, 4, 4 },
		.n_lines = 2,
		.pcn = VP886_PCN_LE9642,
	};
	struct le9642_line line1 = { .slic = &slic, .voice = (void *)1, .ec = 1 };
	struct le9642_line line2 = { .slic = &slic, .voice = (void *)2, .ec = 2 };
	u32 faults = 0;

	/* Critical #1 & #4: SWCTRL preservation and CLKSLOTS.TCS alignment */
	fake_swctrl_rd = 0x40; /* Le9642 TBABS: SWPOL=1, FREQ=0 */
	fake_clkslots_rd = 0x40; /* XE=Pos, TCS=0 */
	slic.zsi_tx_shift = true;
	assert(le9642_load_device_profile(&slic) == 0);
	assert(slic.swctrl_base == 0x40);
	assert(le9642_swctrl_on_val(&slic) == 0x4f);
	assert(last_clkslots_val == 0x46); /* TCS=6 for ZSI */

	/* Plain SPI: zsi_tx_shift=false forces TCS=0 while preserving XE */
	fake_swctrl_rd = 0x00; /* Le9651/Le9652/ZL88601: SWPOL=0, FREQ=0 */
	fake_clkslots_rd = 0x46;
	slic.zsi_tx_shift = false;
	slic.pcn = VP886_PCN_LE9651;
	slic.n_lines = 1;
	assert(le9642_load_device_profile(&slic) == 0);
	assert(slic.swctrl_base == 0x00);
	assert(le9642_swctrl_on_val(&slic) == 0x03); /* 1-ch tracker: SWY only */
	assert(last_clkslots_val == 0x40); /* TCS=0 for SPI */

	/* 2-ch Tracker (Le9652) enables both SWY and SWZ without clobbering 0x00 */
	slic.pcn = VP886_PCN_LE9652;
	slic.n_lines = 2;
	assert(le9642_swctrl_on_val(&slic) == 0x0f);

	/* 1-line DT on 2-ch ABS still enables both SWY and SWZ for HV ringing */
	slic.pcn = VP886_PCN_LE9642;
	slic.n_lines = 1;
	slic.swctrl_base = 0x40;
	assert(le9642_swctrl_on_val(&slic) == 0x4f);

	/* PCN identification & channel counts for all VE886/VP886/VP887 parts */
	assert(strcmp(le96xx_pcn_default_name(VP886_PCN_ZL88601), "zl88601") == 0);
	assert(le96xx_pcn_max_lines(VP886_PCN_ZL88601) == 2);
	assert(strcmp(le96xx_pcn_default_name(VP886_PCN_LE9642), "le9642") == 0);
	assert(le96xx_pcn_max_lines(VP886_PCN_LE9642) == 2);
	assert(strcmp(le96xx_pcn_default_name(VP886_PCN_ZL88602), "le9662") == 0);
	assert(le96xx_pcn_max_lines(VP886_PCN_ZL88602) == 2);
	assert(strcmp(le96xx_pcn_default_name(VP886_PCN_LE9652), "le9652") == 0);
	assert(le96xx_pcn_max_lines(VP886_PCN_LE9652) == 2);
	assert(strcmp(le96xx_pcn_default_name(VP886_PCN_LE9641), "le9641") == 0);
	assert(le96xx_pcn_max_lines(VP886_PCN_LE9641) == 1);
	assert(strcmp(le96xx_pcn_default_name(VP886_PCN_LE9651), "le9651") == 0);
	assert(le96xx_pcn_max_lines(VP886_PCN_LE9651) == 1);
	assert(le96xx_pcn_default_name(0x00) == NULL);
	assert(le96xx_pcn_default_name(0xff) == NULL);

	/* Linefeed states including OHT and REV_OHT */
	assert(le9642_op_set_linefeed(&line1, EN75XX_VOICE_LINEFEED_OPEN) == 0);
	assert(last_state_val == VP886_SS_DISCONNECT);
	assert(le9642_op_set_linefeed(&line1, EN75XX_VOICE_LINEFEED_STANDBY) == 0);
	assert(last_state_val == VP886_SS_IDLE);
	assert(le9642_op_set_linefeed(&line1, EN75XX_VOICE_LINEFEED_ACTIVE) == 0);
	assert(last_state_val == (VP886_SS_ACTIVE | VP886_STATE_CODEC));
	assert(le9642_op_set_linefeed(&line1, EN75XX_VOICE_LINEFEED_REVERSE) == 0);
	assert(last_state_val == (VP886_SS_ACTIVE | VP886_STATE_CODEC | VP886_STATE_POL));
	assert(le9642_op_set_linefeed(&line1, EN75XX_VOICE_LINEFEED_OHT) == 0);
	assert(last_state_val == (VP886_SS_ACTIVE | VP886_STATE_CODEC));
	assert(le9642_op_set_linefeed(&line1, EN75XX_VOICE_LINEFEED_REV_OHT) == 0);
	assert(last_state_val == (VP886_SS_ACTIVE | VP886_STATE_CODEC | VP886_STATE_POL));
	assert(le9642_op_set_linefeed(&line1, 99) == -EINVAL);

	/* Continuous ring (on_ms == 0 && off_ms == 0) */
	/* Critical #6: ring start must NOT re-stream dc_mpi (clobbering feed_ila) */
	state_writes = 0;
	sigreg_reads = 0;
	dc_streams = 0;
	ac_streams = 0;
	ring_streams = 0;
	last_swctrl_val = 0;
	assert(le9642_op_ring(&line1, true, 0, 0) == 0);
	assert(line1.ringing && line1.ring_continuous);
	assert(dc_streams == 0 && ac_streams == 0 && ring_streams == 1);
	assert(last_swctrl_val == 0x4f);
	assert(last_state_val == VP886_SS_BAL_RING);
	state_writes = 0;
	le9642_tick_line(&slic, &line1);
	assert(state_writes == 0 && sigreg_reads == 0);

	/* Stop ring restores ACTIVE + CODEC */
	assert(le9642_op_ring(&line1, false, 0, 0) == 0);
	assert(!line1.ringing && !line1.ring_continuous);
	assert(last_state_val == (VP886_SS_ACTIVE | VP886_STATE_CODEC));

	/* Fault decoding per channel */
	memset(fake_sigreg, 0, sizeof(fake_sigreg));
	fake_sigreg[0] = VP886_SIGREG_OCALM | VP886_SIGREG_CFAIL;
	fake_sigreg[1] = VP886_SIGREG_TEMPA | VP886_SIGREG_GNK;
	fake_sigreg[2] = VP886_SIGREG_CPUVLO;
	fake_sigreg[3] = VP886_SIGREG_OVALM;

	assert(le9642_op_get_faults(&line1, &faults) == 0);
	assert(faults == (LE9642_FAULT_OCALM | LE9642_FAULT_CFAIL | LE9642_FAULT_CPUVLO));

	assert(le9642_op_get_faults(&line2, &faults) == 0);
	assert(faults == (LE9642_FAULT_TEMPA | LE9642_FAULT_OVALM |
			  LE9642_FAULT_CFAIL | LE9642_FAULT_CPUVLO | LE9642_FAULT_GNK));

	return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix='le9642-ops-test-') as tmp:
            binary = pathlib.Path(tmp) / 'test'
            subprocess.run(
                ['cc', '-Wall', '-Werror', '-x', 'c', '-', '-o', str(binary)],
                input=harness,
                text=True,
                check=True,
            )
            subprocess.run([str(binary)], check=True, timeout=5)


class Le89xxDriverOpsTests(unittest.TestCase):
    def test_all_ve890_compatibles_and_no_hardcoded_profiles(self):
        src = (ROOT / 'src/en75xx_slic_le89xx.c').read_text()

        for forbidden in (
            'static const u8 dev_profile',
            'static const u8 dc_profile',
            'static const u8 ac_profile',
            'static const u8 ring_profile',
            'VP886_SWCTRL_ON',
        ):
            self.assertNotIn(forbidden, src)

        for chip in ('le89116', 'le89156', 'le89316'):
            self.assertIn(f'"zarlink,{chip}"', src)
            self.assertIn(f'"microsemi,{chip}"', src)

    def test_ve890_detection_linefeed_ring_hook_and_faults(self):
        src = (ROOT / 'src/en75xx_slic_le89xx.c').read_text()

        harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
#define BIT(n) (1U << (n))

enum en75xx_voice_linefeed {
	EN75XX_VOICE_LINEFEED_OPEN = 0,
	EN75XX_VOICE_LINEFEED_STANDBY = 1,
	EN75XX_VOICE_LINEFEED_ACTIVE = 2,
	EN75XX_VOICE_LINEFEED_REVERSE = 3,
	EN75XX_VOICE_LINEFEED_OHT = 4,
	EN75XX_VOICE_LINEFEED_REV_OHT = 5,
};

#define VP890_EC_CH1 0x01
#define VP890_PCN_89116 0x00
#define VP890_PCN_89316 0x01
#define VP890_PCN_89010 0x02
#define VP890_PCN_89136 0x04
#define VP890_PCN_89336 0x05

#define VP890_R_STATE_WRT 0x56
#define VP890_R_REGCTRL_WRT 0xe6
#define VP890_STATE_CODEC 0x20
#define VP890_STATE_POL 0x10
#define VP890_SS_DISCONNECT 0x00
#define VP890_SS_ACTIVE 0x03
#define VP890_SS_IDLE 0x04
#define VP890_SS_BAL_RING 0x07
#define VP890_SWOVP_EN 0x10
#define VP890_SWY_HP 0x03

#define VP890_SIGREG_LEN 2
#define VP890_SIGREG_CFAIL 0x80
#define VP890_SIGREG_OCALMY 0x40
#define VP890_SIGREG_TEMPA 0x20
#define VP890_SIGREG_GNK 0x02
#define VP890_SIGREG_HOOK 0x01

#define LE89XX_FAULT_OCALM BIT(0)
#define LE89XX_FAULT_TEMPA BIT(1)
#define LE89XX_FAULT_CFAIL BIT(2)
#define LE89XX_FAULT_GNK BIT(3)

#define RING_TICK_MS 150
#define RING_ON_TICKS_DEFAULT 5
#define RING_PERIOD_TICKS_DEFAULT 12
#define HOOK_DEBOUNCE 3

struct le89xx_slic {
	int lock;
	void *dev;
	void *voice;
	bool high_voltage;
	bool ringing;
	bool ring_continuous;
	bool offhook;
	unsigned int ring_tick;
	unsigned int ring_on_ticks;
	unsigned int ring_period_ticks;
	unsigned int hook_streak;
};

#define mutex_lock(m) ((void)(m))
#define mutex_unlock(m) ((void)(m))
#define dev_dbg(...) ((void)0)

static u8 last_state_val;
static int state_writes, sigreg_reads, hook_events;
static bool last_hook_event;
static u8 fake_sigreg[VP890_SIGREG_LEN];

static int le89xx_cmd1(struct le89xx_slic *slic, u8 ec, u8 opcode, u8 v)
{
	if (opcode == VP890_R_STATE_WRT) {
		last_state_val = v;
		state_writes++;
	}
	return 0;
}
static int le89xx_read_sigreg(struct le89xx_slic *slic, u8 sig[VP890_SIGREG_LEN])
{
	sigreg_reads++;
	memcpy(sig, fake_sigreg, VP890_SIGREG_LEN);
	return 0;
}
static int le89xx_read_hook(struct le89xx_slic *slic, bool *offhook)
{
	u8 sig[VP890_SIGREG_LEN];
	le89xx_read_sigreg(slic, sig);
	*offhook = !!(sig[0] & VP890_SIGREG_HOOK);
	return 0;
}
static void en75xx_voice_hook_changed(void *voice, bool offhook)
{
	hook_events++;
	last_hook_event = offhook;
}
'''
        for sig in (
            'static const char *le89xx_pcn_default_name(',
            'static u8 le89xx_regctrl_val(',
            'static int le89xx_set_state(',
            'static u32 le89xx_decode_faults(',
            'static int le89xx_op_ring(',
            'static int le89xx_op_set_linefeed(',
            'static int le89xx_op_get_faults(',
            'static void le89xx_tick_line(',
        ):
            harness += '\n' + extract_function(src, sig)

        harness += r'''
int main(void)
{
	struct le89xx_slic slic = { .voice = (void *)1 };
	u32 faults = 0;

	/* PCN identification */
	assert(strcmp(le89xx_pcn_default_name(VP890_PCN_89116), "le89116") == 0);
	assert(strcmp(le89xx_pcn_default_name(VP890_PCN_89136), "le89116") == 0);
	assert(strcmp(le89xx_pcn_default_name(VP890_PCN_89316), "le89316") == 0);
	assert(strcmp(le89xx_pcn_default_name(VP890_PCN_89336), "le89316") == 0);
	assert(le89xx_pcn_default_name(VP890_PCN_89010) == NULL);
	assert(le89xx_pcn_default_name(0xff) == NULL);

	/* LV vs HV regulator control */
	slic.high_voltage = false;
	assert(le89xx_regctrl_val(&slic) == (VP890_SWY_HP | VP890_SWOVP_EN));
	slic.high_voltage = true;
	assert(le89xx_regctrl_val(&slic) == VP890_SWY_HP);

	/* Linefeed states including OHT and REV_OHT */
	assert(le89xx_op_set_linefeed(&slic, EN75XX_VOICE_LINEFEED_OPEN) == 0);
	assert(last_state_val == VP890_SS_DISCONNECT);
	assert(le89xx_op_set_linefeed(&slic, EN75XX_VOICE_LINEFEED_STANDBY) == 0);
	assert(last_state_val == VP890_SS_IDLE);
	assert(le89xx_op_set_linefeed(&slic, EN75XX_VOICE_LINEFEED_ACTIVE) == 0);
	assert(last_state_val == (VP890_SS_ACTIVE | VP890_STATE_CODEC));
	assert(le89xx_op_set_linefeed(&slic, EN75XX_VOICE_LINEFEED_REVERSE) == 0);
	assert(last_state_val == (VP890_SS_ACTIVE | VP890_STATE_CODEC | VP890_STATE_POL));
	assert(le89xx_op_set_linefeed(&slic, EN75XX_VOICE_LINEFEED_OHT) == 0);
	assert(last_state_val == (VP890_SS_ACTIVE | VP890_STATE_CODEC));
	assert(le89xx_op_set_linefeed(&slic, EN75XX_VOICE_LINEFEED_REV_OHT) == 0);
	assert(last_state_val == (VP890_SS_ACTIVE | VP890_STATE_CODEC | VP890_STATE_POL));
	assert(le89xx_op_set_linefeed(&slic, 99) == -EINVAL);

	/* Critical #5: VE890 ringing requires VP890_STATE_CODEC (0x27) */
	state_writes = 0;
	sigreg_reads = 0;
	assert(le89xx_op_ring(&slic, true, 0, 0) == 0);
	assert(slic.ringing && slic.ring_continuous);
	assert(last_state_val == (VP890_SS_BAL_RING | VP890_STATE_CODEC));
	state_writes = 0;
	le89xx_tick_line(&slic);
	assert(state_writes == 0 && sigreg_reads == 0);

	/* Cadenced ring tick phase == 0 also sets 0x27 */
	assert(le89xx_op_ring(&slic, true, 750, 1050) == 0);
	assert(slic.ringing && !slic.ring_continuous);
	le89xx_tick_line(&slic);
	assert(last_state_val == (VP890_SS_BAL_RING | VP890_STATE_CODEC));

	/* Stop ring restores ACTIVE + CODEC */
	assert(le89xx_op_ring(&slic, false, 0, 0) == 0);
	assert(!slic.ringing && !slic.ring_continuous);
	assert(last_state_val == (VP890_SS_ACTIVE | VP890_STATE_CODEC));

	/* Hook debounce */
	fake_sigreg[0] = VP890_SIGREG_HOOK;
	le89xx_tick_line(&slic);
	le89xx_tick_line(&slic);
	assert(hook_events == 0 && !slic.offhook);
	le89xx_tick_line(&slic);
	assert(hook_events == 1 && slic.offhook && last_hook_event);

	/* 2-byte SIGREG fault decoding */
	fake_sigreg[0] = VP890_SIGREG_OCALMY | VP890_SIGREG_TEMPA |
			 VP890_SIGREG_CFAIL | VP890_SIGREG_GNK;
	fake_sigreg[1] = 0;
	assert(le89xx_op_get_faults(&slic, &faults) == 0);
	assert(faults == (LE89XX_FAULT_OCALM | LE89XX_FAULT_TEMPA |
			  LE89XX_FAULT_CFAIL | LE89XX_FAULT_GNK));

	return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix='le89xx-ops-test-') as tmp:
            binary = pathlib.Path(tmp) / 'test'
            subprocess.run(
                ['cc', '-Wall', '-Werror', '-x', 'c', '-', '-o', str(binary)],
                input=harness,
                text=True,
                check=True,
            )
            subprocess.run([str(binary)], check=True, timeout=5)


if __name__ == '__main__':
    unittest.main()
