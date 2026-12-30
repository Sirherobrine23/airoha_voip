#!/usr/bin/env python3
"""Host regression tests compiling the actual kernel firmware parsers with shims.

Requires a C compiler and zlib development files. No module or hardware access.
The shims exercise the on-disk patch (PROSLICP) and config (PROSLICC) parsers,
not Linux firmware lookup or SPI I/O.
"""
import binascii
import ctypes
import importlib.util
import pathlib
import struct
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


def load_cfg2fw():
    spec = importlib.util.spec_from_file_location(
        'proslic_cfg2fw', ROOT / 'tools/proslic-cfg2fw.py'
    )
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def unpack_cfg_pre_cal_ram(blob):
    hdr_size, _flags, n_pre_cal = struct.unpack_from('<HIH', blob, 10)
    # GEN(140) + DCF(96) + RNG(84) + IMP(128) = 448 bytes before pre_cal_ram
    offset = hdr_size + 140 + 96 + 84 + 128
    pairs = []
    for i in range(n_pre_cal):
        addr, val = struct.unpack_from('<H2xI', blob, offset + i * 8)
        pairs.append((addr, val))
    return pairs

SHIMS = r'''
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
typedef uint16_t __le16, u16;
typedef int16_t s16;
typedef uint32_t __le32, u32;
struct device { int unused; };
struct firmware { size_t size; const unsigned char *data; };
#define __packed __attribute__((packed))
#define GFP_KERNEL 0
#define kcalloc(n, s, f) calloc(n, s)
#define kfree(p) free(p)
#define dev_err(...) ((void)0)
#define dev_dbg(...) ((void)0)
#define dev_info(...) ((void)0)
#define EXPORT_SYMBOL_GPL(...)
#define MODULE_DESCRIPTION(...)
#define MODULE_LICENSE(...)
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
/* Linux crc32() exposes the uncomplemented accumulator, unlike zlib. */
static u32 kernel_crc32(u32 seed, const unsigned char *p, size_t n)
{ return (u32)crc32(seed ^ 0xffffffffU, p, n) ^ 0xffffffffU; }
#define crc32 kernel_crc32
'''

WRAPPER = r'''
int check_blob_id(const unsigned char *data, size_t size,
                  const char *chipset, char rev, const char *bom)
{
 struct firmware blob = { size, data };
 struct en75xx_proslic_fw fw = {0};
 struct device dev = {0};
 int ret = proslic_fw_parse(&dev, &blob, "test.fw", chipset, rev, bom, &fw);
 en75xx_proslic_fw_free(&fw);
 return ret;
}

int check_blob(const unsigned char *data, size_t size)
{
 return check_blob_id(data, size, "si3219x", 'A', "lcqc");
}

int check_cfg_blob(const unsigned char *data, size_t size,
                   const char *chipset, const char *bom)
{
 struct firmware blob = { size, data };
 struct en75xx_proslic_cfg cfg = {0};
 struct device dev = {0};
 int ret = proslic_cfg_parse(&dev, &blob, "test_cfg.fw", chipset, bom, &cfg);
 en75xx_proslic_cfg_free(&cfg);
 return ret;
}
'''


def strip_includes(text):
    return '\n'.join(line for line in text.splitlines() if not line.startswith('#include'))


def compile_shared(src_path, out_path):
    cmd = ['cc', '-shared', '-fPIC', '-O1', '-g', '-Wall', '-Werror']
    # Use UBSan when libubsan is installed on the host.
    probe = subprocess.run(cmd + ['-fsanitize=undefined', str(src_path), '-lz', '-o', str(out_path)],
                           capture_output=True)
    if probe.returncode == 0:
        return
    subprocess.run(cmd + [str(src_path), '-lz', '-o', str(out_path)], check=True)


class FirmwareParserTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        path = pathlib.Path(cls.temp.name)
        source = SHIMS + strip_includes((ROOT / 'src/en75xx_proslic_fw.h').read_text())
        source += strip_includes((ROOT / 'src/en75xx_proslic_fw.c').read_text()) + WRAPPER
        (path / 'parser.c').write_text(source)
        compile_shared(path / 'parser.c', path / 'parser.so')
        cls.lib = ctypes.CDLL(str(path / 'parser.so'))
        cls.lib.check_blob.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
        cls.lib.check_blob.restype = ctypes.c_int
        cls.lib.check_blob_id.argtypes = [ctypes.c_void_p, ctypes.c_size_t,
                                          ctypes.c_char_p, ctypes.c_char,
                                          ctypes.c_char_p]
        cls.lib.check_blob_id.restype = ctypes.c_int
        cls.lib.check_cfg_blob.argtypes = [ctypes.c_void_p, ctypes.c_size_t,
                                           ctypes.c_char_p, ctypes.c_char_p]
        cls.lib.check_cfg_blob.restype = ctypes.c_int
        cls.valid = (ROOT / 'firmware/proslic/si3219x_a_lcqc.fw').read_bytes()
        cls.valid_cfg = (ROOT / 'firmware/proslic/si3219x_lcqc_cfg.fw').read_bytes()

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def parse(self, data):
        buf = ctypes.create_string_buffer(bytes(data))
        return self.lib.check_blob(buf, len(data))

    def parse_cfg(self, data, chipset=b'si3219x', bom=b'lcqc'):
        buf = ctypes.create_string_buffer(bytes(data))
        return self.lib.check_cfg_blob(buf, len(data), chipset, bom)

    def test_converter_output_is_accepted(self):
        self.assertEqual(self.parse(self.valid), 0)

    def test_header_identity_is_enforced(self):
        for offset, replacement in [(28, b'si3218x\0'), (36, b'B\0\0\0'),
                                    (40, b'FB\0' + bytes(9)), (40, bytes(12))]:
            with self.subTest(offset=offset, replacement=replacement):
                blob = bytearray(self.valid)
                blob[offset:offset + len(replacement)] = replacement
                self.assertLess(self.parse(blob), 0)

    def test_zero_support_ram_count_is_rejected(self):
        blob = bytearray(self.valid[:56])
        n_data = struct.unpack_from('<H', blob, 16)[0]
        struct.pack_into('<HH', blob, 18, 0, 0)
        blob += self.valid[56:56 + n_data * 4] + self.valid[-32:]
        struct.pack_into('<I', blob, 24, binascii.crc32(blob[56:]))
        self.assertLess(self.parse(blob), 0)

    def test_crc_corruption_is_rejected(self):
        blob = bytearray(self.valid)
        blob[56] ^= 1
        self.assertLess(self.parse(blob), 0)

    def test_truncation_is_rejected(self):
        for size in (0, 55, 56, len(self.valid) - 1):
            with self.subTest(size=size):
                self.assertLess(self.parse(self.valid[:size]), 0)

    def test_missing_terminators_are_rejected(self):
        n_data, n_psdata, n_psaddr = struct.unpack_from('<HHH', self.valid, 16)
        for offset in (56 + (n_data - 1) * 4,
                       56 + n_data * 4 + n_psdata * 4 + (n_psaddr - 1) * 2):
            with self.subTest(offset=offset):
                blob = bytearray(self.valid)
                blob[offset] = 1
                struct.pack_into('<I', blob, 24, binascii.crc32(blob[56:]))
                self.assertLess(self.parse(blob), 0)

    def test_cfg_converter_output_is_accepted(self):
        self.assertEqual(self.parse_cfg(self.valid_cfg), 0)

    def test_cfg_identity_is_enforced(self):
        self.assertLess(self.parse_cfg(self.valid_cfg, chipset=b'si3218x'), 0)
        self.assertLess(self.parse_cfg(self.valid_cfg, bom=b'bb'), 0)

    def test_cfg_crc_corruption_is_rejected(self):
        blob = bytearray(self.valid_cfg)
        blob[60] ^= 1
        self.assertLess(self.parse_cfg(blob), 0)

    def test_cfg_truncation_is_rejected(self):
        for size in (0, 59, 60, len(self.valid_cfg) - 1):
            with self.subTest(size=size):
                self.assertLess(self.parse_cfg(self.valid_cfg[:size]), 0)

    def test_cfg_invalid_bom_topology_is_rejected(self):
        blob = bytearray(self.valid_cfg)
        blob[60] = 99  # gen->bom_option
        struct.pack_into('<I', blob, 24, binascii.crc32(blob[60:]) & 0xffffffff)
        self.assertLess(self.parse_cfg(blob), 0)

    def test_all_five_family_patches_are_accepted(self):
        cases = [
            ('si3217x_b_fb.fw', b'si3217x', b'B', b'fb'),
            ('si3217x_b_bb.fw', b'si3217x', b'B', b'bb'),
            ('si3217x_c_fb.fw', b'si3217x', b'C', b'fb'),
            ('si3218x_a_lcqc.fw', b'si3218x', b'A', b'lcqc'),
            ('si3219x_a_lcqc.fw', b'si3219x', b'A', b'lcqc'),
            ('si3226x_c_fb.fw', b'si3226x', b'C', b'fb'),
            ('si3226x_c_tss.fw', b'si3226x', b'C', b'tss'),
            ('si3226x_c_tss_iso.fw', b'si3226x', b'C', b'tss_iso'),
            ('si3228x_a_lcqc.fw', b'si3228x', b'A', b'lcqc'),
        ]
        for fname, chipset, rev, bom in cases:
            with self.subTest(file=fname):
                data = (ROOT / 'firmware/proslic' / fname).read_bytes()
                buf = ctypes.create_string_buffer(data)
                rc = self.lib.check_blob_id(buf, len(data), chipset, rev, bom)
                self.assertEqual(rc, 0)

    def test_all_five_family_configs_are_accepted(self):
        cases = [
            ('si3217x_fb_cfg.fw', b'si3217x', b'fb'),
            ('si3217x_bb_cfg.fw', b'si3217x', b'bb'),
            ('si3217x_cfg.fw', b'si3217x', b'fb'),
            ('si3218x_lcqc_cfg.fw', b'si3218x', b'lcqc'),
            ('si3218x_cfg.fw', b'si3218x', b'lcqc'),
            ('si3219x_lcqc_cfg.fw', b'si3219x', b'lcqc'),
            ('si3219x_cfg.fw', b'si3219x', b'lcqc'),
            ('si3226x_fb_cfg.fw', b'si3226x', b'fb'),
            ('si3226x_cuk_cfg.fw', b'si3226x', b'cuk'),
            ('si3226x_cfg.fw', b'si3226x', b'fb'),
            ('si3228x_lcqc_cfg.fw', b'si3228x', b'lcqc'),
            ('si3228x_cfg.fw', b'si3228x', b'lcqc'),
        ]
        for fname, chipset, bom in cases:
            with self.subTest(file=fname):
                data = (ROOT / 'firmware/proslic' / fname).read_bytes()
                self.assertEqual(self.parse_cfg(data, chipset=chipset, bom=bom), 0)

    def test_si3217x_revc_oimask_not_clobbered(self):
        cfg2fw = load_cfg2fw()
        # Shipped Si3217x Rev C (LCQCUK) blob must have a single DCDC_OIMASK=0xA00000
        fb_pairs = unpack_cfg_pre_cal_ram(
            (ROOT / 'firmware/proslic/si3217x_fb_cfg.fw').read_bytes()
        )
        oimask_entries = [v for a, v in fb_pairs if a == 1565]
        self.assertEqual(oimask_entries, [0xA00000])

        # Verify LCFB and LCUB BOMs are not clobbered by si3217x_revc_intf.c branches
        intf_src = '''
        switch (seq) {
        case INIT_SEQ_PRE_CAL:
            if (bom == BO_DCDC_LCFB)
                WriteRAM(h, c, SI3217X_COM_RAM_DCDC_OIMASK, 0xE00000L);
            else if (bom == BO_DCDC_LCUB)
                WriteRAM(h, c, SI3217X_COM_RAM_DCDC_OIMASK, 0xC00000L);
            else
                WriteRAM(h, c, SI3217X_COM_RAM_DCDC_OIMASK, 0xA00000L);
            WriteRAM(h, c, SI3217X_COM_RAM_TXACHPF_A1_1, 0x71EB851L);
            break;
        }
        '''
        regs_src = '''
        enum {
            SI3217X_COM_RAM_TXACHPF_A1_1 = 569,
            SI3217X_COM_RAM_DCDC_OIMASK = 1565,
        };
        '''
        with tempfile.TemporaryDirectory() as tmp:
            t = pathlib.Path(tmp)
            (t / 'intf.c').write_text(intf_src)
            (t / 'regs.h').write_text(regs_src)
            for bom_tok, expected in [('BO_DCDC_LCFB', 0xE00000),
                                      ('BO_DCDC_LCUB', 0xC00000),
                                      ('BO_DCDC_LCQCUK', 0xA00000)]:
                gen = ['0x71', bom_tok, 'BO_GDRV_NOT_INSTALLED', 'VDC_4P5_16P0',
                       'VDAA_DISABLED', 'AUTO_ZCAL_ENABLED', 'BO_STD_BOM'] + ['0'] * 47
                const_src = (
                    f'int Si3217x_General_Configuration = {{{",".join(gen)}}};\n'
                    f'int Si3217x_DCfeed_Presets[] = {{{{{",".join(["0"] * 24)}}}}};\n'
                    f'int Si3217x_Ring_Presets[] = {{{{{",".join(["0"] * 34)}}}}};\n'
                    f'int Si3217x_Impedance_Presets[] = {{{{{",".join(["0"] * 33)}}}}};\n'
                )
                (t / 'const.c').write_text(const_src)
                blob, _, _ = cfg2fw.build_config_blob(
                    str(t / 'const.c'), chipset='si3217x', bom='fb', rev='c',
                    intf_path=[str(t / 'intf.c')], regs_paths=[str(t / 'regs.h')],
                )
                pairs = unpack_cfg_pre_cal_ram(blob)
                self.assertEqual([v for a, v in pairs if a == 1565], [expected])

    def test_si3226x_28x_vov_stripped_and_cpump_lp_mask(self):
        cfg2fw = load_cfg2fw()
        for fname in ('si3226x_fb_cfg.fw', 'si3226x_cuk_cfg.fw', 'si3228x_lcqc_cfg.fw'):
            pairs = unpack_cfg_pre_cal_ram(
                (ROOT / 'firmware/proslic' / fname).read_bytes()
            )
            addrs = {a for a, _ in pairs}
            self.assertFalse(addrs & {973, 974, 975}, fname)

        intf_src = '''
        WriteRegX(h, c, PDN, 0x80);
        WriteRAMX(h, c, DCDC_CPUMP_LP_MASK, 0x1100000L);
        WriteRAMX(h, c, VOV_DCDC_SLOPE, 0xFFFFFFL);
        WriteRAMX(h, c, VOV_DCDC_OS, 0xA18937L);
        WriteRAMX(h, c, VOV_RING_BAT_MAX, 0xE49BA5L);
        WriteRAMX(h, c, VDIFFLPF, 0x10038DL);
        PWRSAVE_CTRL_LO;
        '''
        regs_src = '''
        enum {
            MADC_VBAT = 11,
            VDIFFLPF = 445,
            VOV_DCDC_SLOPE = 973,
            VOV_DCDC_OS = 974,
            VOV_RING_BAT_MAX = 975,
            DCDC_CPUMP_LP_MASK = 1616,
        };
        '''
        with tempfile.TemporaryDirectory() as tmp:
            t = pathlib.Path(tmp)
            (t / 'intf.c').write_text(intf_src)
            (t / 'regs.h').write_text(regs_src)
            for bat_tok, expected_cpump in [('BO_DCDC_TSS', 0x100000),
                                            ('BO_DCDC_TSS_ISO', 0x100000),
                                            ('BO_DCDC_EXTERNAL', 0x100000),
                                            ('BO_DCDC_QSS', 0x1100000),
                                            ('BO_DCDC_TRACKING', 0x1100000)]:
                gen = ['0x60', 'BO_DCDC_FLYBACK', bat_tok] + ['0'] * 58
                const_src = (
                    f'int Si3226x_General_Configuration = {{{",".join(gen)}}};\n'
                    f'int Si3226x_DCfeed_Presets[] = {{{{{",".join(["0"] * 24)}}}}};\n'
                    f'int Si3226x_Ring_Presets[] = {{{{{",".join(["0"] * 37)}}}}};\n'
                    f'int Si3226x_Impedance_Presets[] = {{{{{",".join(["0"] * 33)}}}}};\n'
                )
                (t / 'const.c').write_text(const_src)
                blob, _, _ = cfg2fw.build_config_blob(
                    str(t / 'const.c'), chipset='si3226x', bom='tss',
                    intf_path=[str(t / 'intf.c')], regs_paths=[str(t / 'regs.h')],
                )
                pairs = unpack_cfg_pre_cal_ram(blob)
                addrs = {a for a, _ in pairs}
                self.assertFalse(addrs & {973, 974, 975})
                cpump_writes = [v for a, v in pairs if a == 1616]
                self.assertEqual(cpump_writes[-1], expected_cpump, bat_tok)

    def test_si3217x_revb_required_pre_cal_rams(self):
        cfg2fw = load_cfg2fw()
        bb_pairs = dict(unpack_cfg_pre_cal_ram(
            (ROOT / 'firmware/proslic/si3217x_bb_cfg.fw').read_bytes()
        ))
        for addr in (489, 490, 921, 922, 923, 924, 925, 926):
            self.assertIn(addr, bb_pairs)
        self.assertEqual(bb_pairs[1558], 0x00600000)
        self.assertEqual(bb_pairs[1585], 0x00300000)
        self.assertEqual(bb_pairs[1012], 0x00400000)

        for bom_tok, vdc_tok, expected_ov in [
            ('BO_DCDC_BUCK_BOOST', 'VDC_8P0_16P0', 0x400000),
            ('BO_DCDC_PMOS_BUCK_BOOST', 'VDC_9P0_24P0', 0x700000),
            ('BO_DCDC_PMOS_BUCK_BOOST', 'VDC_3P0_6P0', 0x300000),
            ('BO_DCDC_FLYBACK', 'VDC_8P0_16P0', 0xB00000),
        ]:
            gen = ['0x71', bom_tok, 'BO_GDRV_NOT_INSTALLED', vdc_tok,
                   'VDAA_DISABLED', 'AUTO_ZCAL_ENABLED', 'BO_STD_BOM'] + ['0'] * 47
            gen[13] = '0x1111'
            gen[14] = '0x2222'
            gen[26] = '0x3333'
            gen[27] = '0x4444'
            _, _, _, extra = cfg2fw.build_general_17x(gen, 'bb', rev='b')
            extra_map = dict(extra)
            self.assertEqual(extra_map[489], 0x1111)
            self.assertEqual(extra_map[490], 0x2222)
            self.assertEqual(extra_map[923], 0x3333)
            self.assertEqual(extra_map[924], 0x4444)
            self.assertEqual(extra_map[1558], 0x00600000)
            self.assertEqual(extra_map[1585], 0x00300000)
            self.assertEqual(extra_map[1012], expected_ov)


if __name__ == '__main__':
    unittest.main()
