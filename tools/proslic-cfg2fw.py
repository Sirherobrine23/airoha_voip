#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
Convert Silicon Labs / Skyworks ProSLIC constants C files into external
firmware configuration blobs (PROSLICC v1) loaded via request_firmware().

Supports all 5 ProSLIC families:
  - Si3217x (1-ch, Rev B / Rev C)
  - Si3218x (1-ch)
  - Si3219x (1-ch)
  - Si3226x (2-ch)
  - Si3228x (2-ch)

Extracts the board electrical configuration (general DC-DC parameters,
DC feed preset, ringing preset, and impedance/hybrid/ACEQ preset) from a
vendor *_constants.c file and optionally extracts pre-calibration and
narrowband PCM filter RAM pairs from the companion *_intf.c and
*_registers.h files.

Usage:
    proslic-cfg2fw.py \\
        --intf vendor/proslic/src/si3219x_intf.c \\
        --regs vendor/proslic/inc/si3219x_registers.h \\
        --bom lcqc -o firmware/proslic \\
        vendor/proslic/custom/si3219x_LCCB_constants.c

    proslic-cfg2fw.py --dump firmware/proslic/si3219x_lcqc_cfg.fw
"""

import argparse
import binascii
import os
import re
import struct
import sys

MAGIC = b"PROSLICC"
VERSION = 1
HDR_SIZE = 60
MAX_RAM_PAIRS = 128

# Flags in proslic_cfg_hdr.flags
FLAG_RAW_DCDC_THRESH = 1 << 0
FLAG_GDRV_INSTALLED = 1 << 1
FLAG_VDC_LOW = 1 << 2
FLAG_BAT_SHIFT = 4
FLAG_SWDRV_POL_INV = 1 << 7

BOM_ENUM = {
    "BO_DCDC_LCCB": 0,
    "BO_DCDC_LCQC_5W": 1,
    "BO_DCDC_LCCB110": 2,
    "BO_DCDC_LCCB_CP": 3,
    "BO_DCDC_BUCK_BOOST": 4,
    "BO_DCDC_FLYBACK": 5,
    "BO_DCDC_LCQCUK": 6,
    "BO_DCDC_LCQC_LP": 6,
    "BO_DCDC_LCQC_3W": 6,
    "BO_DCDC_LCQC_MP": 6,
    "BO_DCDC_LCQC_6W": 6,
    "BO_DCDC_LCQC_HP": 6,
    "BO_DCDC_QCUK": 6,
    "BO_DCDC_LCQC_7P6W": 6,
    "BO_DCDC_PMOS_BUCK_BOOST": 7,
    "BO_DCDC_P_BUCK_BOOST_5V": 7,
    "BO_DCDC_P_BUCK_BOOST_12V": 7,
    "BO_DCDC_P_BUCK_BOOST_12V_HV": 7,
    "BO_DCDC_CUK": 8,
    "BO_DCDC_LCUB": 9,
    "BO_DCDC_LCFB": 10,
}

BAT_ENUM = {
    "BO_DCDC_TRACKING": 0,
    "TRACKING": 0,
    "BO_DCDC_TSS": 1,
    "BO_DCDC_FIXED_RAIL": 1,
    "FIXED": 1,
    "BO_DCDC_TSS_ISO": 2,
    "BO_DCDC_QSS": 3,
    "BO_DCDC_EXTERNAL": 4,
}

ZCAL_ENUM = {
    "AUTO_ZCAL_DISABLED": 0,
    "AUTO_ZCAL_ENABLED": 1,
}

PM_BOM_ENUM = {
    "BO_STD_BOM": 0,
    "BO_PM_BOM": 1,
}

# BOM audio scaling constants (from ProSLIC hardware specification)
BOM_KAUDIO_PM = 0x08000000
BOM_KAUDIO_NO_PM = 0x003A2E8B
BOM_AC_ADC_GAIN_PM = 0x0151EB80
BOM_AC_ADC_GAIN_NO_PM = 0x0099999A

IRING_LIM_MAX_BY_CHIP = {
    "si3217x": 0x00A00000,
    "si3218x": 0x00A00000,
    "si3219x": 0x006C94D7,
    "si3226x": 0x00A00000,
    "si3228x": 0x00A00000,
}

BIT20LSB = 1048576

# Struct pack formats matching src/en75xx_proslic_fw.h (all little-endian)
HDR_FMT = "<8sHHIHHHHI8s12s8sI"
GEN_FMT = "<BBBBBBBBB3x32I"
DCF_FMT = "<24I"
RNG_FMT = "<19IBBBBBB2x"
IMP_FMT = "<30IhhB3x"
PAIR_FMT = "<H2xI"


class ConfigError(Exception):
    pass


def strip_comments_and_preproc(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    # Keep only the #else branch of #ifdef ENABLE_HIRES_GAIN (standard dB)
    text = re.sub(
        r"#ifdef\s+ENABLE_HIRES_GAIN.*?#else(.*?)#endif",
        r"\1",
        text,
        flags=re.S,
    )
    text = re.sub(r"^\s*#.*$", "", text, flags=re.M)
    return text


def extract_brace_block(text, start_pos):
    depth = 1
    pos = start_pos
    while pos < len(text) and depth > 0:
        if text[pos] == "{":
            depth += 1
        elif text[pos] == "}":
            depth -= 1
        pos += 1
    if depth != 0:
        raise ConfigError("unbalanced braces in input")
    return text[start_pos:pos - 1]


def split_top_level_braces(body):
    """Split an array of struct initializers into individual element bodies."""
    items = []
    depth = 0
    start = None
    for idx, ch in enumerate(body):
        if ch == "{":
            if depth == 0:
                start = idx + 1
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0 and start is not None:
                items.append(body[start:idx])
                start = None
    return items


def parse_tokens(body):
    """Flatten nested braces and return list of token strings."""
    flat = body.replace("{", " ").replace("}", " ")
    tokens = []
    for tok in re.split(r"[,\s]+", flat.strip()):
        if tok:
            tokens.append(tok)
    return tokens


def parse_int(tok, symmap=None):
    if symmap and tok in symmap:
        return symmap[tok]
    clean = tok.rstrip("UuLl")
    return int(clean, 0)


def find_struct_body(text, name_regex):
    m = re.search(name_regex + r"\s*(?:\[\s*\])?\s*=\s*\{", text)
    if not m:
        raise ConfigError("cannot find %s" % name_regex)
    return extract_brace_block(text, m.end())


def parse_register_enum(paths):
    """Parse RAM symbol -> address map from one or more vendor *_registers.h."""
    regs = {}
    if isinstance(paths, str):
        paths = [paths]
    for path in paths:
        with open(path, "r", errors="replace") as f:
            text = strip_comments_and_preproc(f.read())
        # Prefixed enums: SI3219X_RAM_*, SI3218X_RAM_*, SI3217X_COM_RAM_*, etc.
        for name, val in re.findall(
            r"\b(SI32\w+_RAM_\w+)\s*=\s*(0x[0-9a-fA-F]+|\d+)", text
        ):
            regs[name] = int(val, 0)
        # Unprefixed enums (Si3226x / Si3228x)
        enums = re.findall(r"enum\s*\w*\s*\{([^}]+)\}", text, re.S)
        for eb in enums:
            pairs = {
                m.group(1): int(m.group(2), 0)
                for m in re.finditer(r"\b(\w+)\s*=\s*(0x[0-9a-fA-F]+|\d+)", eb)
            }
            if "MADC_VBAT" in pairs or "TXACGAIN" in pairs or "PD_DCDC" in pairs:
                regs.update(pairs)
    return regs


def parse_intf_ram_tables(intf_paths, regs_map):
    """Extract hardcoded pre-cal RAM pairs and narrowband PCM IIR RAM pairs."""
    if isinstance(intf_paths, str):
        intf_paths = [intf_paths]

    pre_cal = []
    pcm_nb = []
    for intf_path in intf_paths:
        with open(intf_path, "r", errors="replace") as f:
            text = strip_comments_and_preproc(f.read())

        if not pre_cal:
            # Si3219x style: ProslicRAMInit gp_values[] = { ... };
            m = re.search(r"ProslicRAMInit\s+gp_values\s*\[\s*\]\s*=\s*\{", text)
            if m:
                body = extract_brace_block(text, m.end())
                for entry in split_top_level_braces(body):
                    toks = parse_tokens(entry)
                    if len(toks) != 2:
                        continue
                    addr_tok, val_tok = toks
                    if addr_tok.lower().startswith("0xffff"):
                        continue
                    if addr_tok in regs_map and re.match(
                        r"^-?(?:0x[0-9a-fA-F]+|\d+)[UuLl]*$", val_tok
                    ):
                        pre_cal.append((regs_map[addr_tok], parse_int(val_tok)))
            else:
                # Si3218x / Si3217x RevB/C style: case INIT_SEQ_PRE_CAL: ... break;
                m = re.search(r"case\s+INIT_SEQ_PRE_CAL\s*:(.*?)break\s*;", text, re.S)
                if m:
                    for addr_tok, val_tok in re.findall(
                        r"WriteRAM\s*\([^,]+,[^,]+,\s*(\w+)\s*,\s*(-?(?:0x[0-9a-fA-F]+|\d+)[UuLl]*)\s*\)",
                        m.group(1),
                    ):
                        # Si3217x Rev C writes DCDC_OIMASK inside BOM if/else branches;
                        # build_general_17x() emits the exact BOM-specific value instead.
                        if addr_tok == "SI3217X_COM_RAM_DCDC_OIMASK":
                            continue
                        if addr_tok in regs_map:
                            pre_cal.append((regs_map[addr_tok], parse_int(val_tok)))
                else:
                    # Si3226x / Si3228x style: Hardcoded mods to default settings
                    m = re.search(
                        r"WriteRegX\s*\([^,]+,[^,]+,\s*PDN\s*,\s*0x80\s*\)\s*;(.*?)PWRSAVE_CTRL_LO",
                        text,
                        re.S,
                    )
                    if m:
                        for addr_tok, val_tok in re.findall(
                            r"WriteRAMX\s*\([^,]+,[^,]+,\s*(\w+)\s*,\s*(-?(?:0x[0-9a-fA-F]+|\d+)[UuLl]*)\s*\)",
                            m.group(1),
                        ):
                            # Smart VOV RAMs (973/974/975) come from the ring preset via
                            # general config; skip vendor fallback defaults so they are
                            # not clobbered when pre_cal_ram runs.
                            if addr_tok in ("VOV_DCDC_SLOPE", "VOV_DCDC_OS", "VOV_RING_BAT_MAX"):
                                continue
                            if addr_tok in regs_map:
                                pre_cal.append((regs_map[addr_tok], parse_int(val_tok)))

        if not pcm_nb:
            m = re.search(r"ProslicRAMInit\s+nbCfg\s*\[\s*\]\s*=\s*\{", text)
            if m:
                body = extract_brace_block(text, m.end())
                for entry in split_top_level_braces(body):
                    toks = parse_tokens(entry)
                    if len(toks) != 2:
                        continue
                    addr_tok, val_tok = toks
                    if addr_tok.lower().startswith("0xffff"):
                        continue
                    if addr_tok in regs_map:
                        pcm_nb.append((regs_map[addr_tok], parse_int(val_tok)))
            else:
                m = re.search(
                    r"Si32(?:17|18|26|28)x_PCMSetup\s*\(.*?else\s*\{(.*?)\}", text, re.S
                )
                if m:
                    for addr_tok, val_tok in re.findall(
                        r"WriteRAM\s*\([^,]+,[^,]+,\s*(\w+)\s*,\s*(-?(?:0x[0-9a-fA-F]+|\d+)[UuLl]*)\s*\)",
                        m.group(1),
                    ):
                        if addr_tok in regs_map:
                            pcm_nb.append((regs_map[addr_tok], parse_int(val_tok)))

    return pre_cal, pcm_nb


def detect_chipset(path, text):
    m = re.search(r"Si(32(?:17|18|19|26|28))[x0]_General_Configuration", text)
    if m:
        return "si%sx" % m.group(1)
    m = re.search(r"si(32(?:17|18|19|26|28))[x0_]?", os.path.basename(path), re.I)
    if m:
        return "si%sx" % m.group(1)
    raise ConfigError("cannot determine chipset (pass --chipset)")


def scale_thresh(val, offs, scale):
    if val <= offs:
        return 0
    return ((val - offs) // scale) * BIT20LSB


def build_general_18x_19x(chipset, gen_toks, bom):
    if len(gen_toks) < 44:
        raise ConfigError(
            "General_Configuration has %d fields, expected 44" % len(gen_toks)
        )
    bom_opt = BOM_ENUM.get(gen_toks[1])
    if bom_opt is None:
        raise ConfigError("unsupported BOM_OPT %r" % gen_toks[1])
    zcal_en = parse_int(gen_toks[3], ZCAL_ENUM)
    pm_bom = parse_int(gen_toks[4], PM_BOM_ENUM)

    if not bom:
        bom = "LCQC" if bom_opt in (0, 1) else ("BB" if bom_opt == 4 else "LCCB")

    scale_kaudio = BOM_KAUDIO_PM if pm_bom else BOM_KAUDIO_NO_PM
    ac_adc_gain = BOM_AC_ADC_GAIN_PM if pm_bom else BOM_AC_ADC_GAIN_NO_PM
    iring_lim_max = IRING_LIM_MAX_BY_CHIP[chipset]

    gen_ram_indices = [
        5, 6, 7, 8, 9,
        12, 13, 14, 15, 16,
        17, 18, 19, 20, 22,
        23, 24, 26, 27, 28,
        29, 30, 31, 32, 33,
        34, 35, 36, 37,
    ]
    gen_u32s = (
        [iring_lim_max]
        + [parse_int(gen_toks[i]) for i in gen_ram_indices]
        + [scale_kaudio, ac_adc_gain]
    )
    gen_bytes = struct.pack(
        GEN_FMT,
        bom_opt, zcal_en, pm_bom,
        parse_int(gen_toks[38]), parse_int(gen_toks[39]),
        parse_int(gen_toks[40]), parse_int(gen_toks[41]),
        parse_int(gen_toks[42]), parse_int(gen_toks[43]),
        *gen_u32s,
    )
    return gen_bytes, 0, bom, []


def build_general_17x(gen_toks, bom, rev="c"):
    if len(gen_toks) < 54:
        raise ConfigError(
            "Si3217x General_Configuration has %d fields, expected 54"
            % len(gen_toks)
        )
    bom_tok = gen_toks[1]
    bom_opt = BOM_ENUM.get(bom_tok)
    if bom_opt is None:
        raise ConfigError("unsupported Si3217x BOM_OPT %r" % bom_tok)

    flags = FLAG_RAW_DCDC_THRESH
    if gen_toks[2] == "BO_GDRV_INSTALLED":
        flags |= FLAG_GDRV_INSTALLED
    if gen_toks[3] == "VDC_3P0_6P0":
        flags |= FLAG_VDC_LOW

    zcal_en = parse_int(gen_toks[5], ZCAL_ENUM)
    pm_bom = parse_int(gen_toks[6], PM_BOM_ENUM)

    if not bom:
        if bom_opt == BOM_ENUM["BO_DCDC_BUCK_BOOST"]:
            bom = "BB"
        elif bom_opt == BOM_ENUM["BO_DCDC_PMOS_BUCK_BOOST"]:
            bom = "PBB"
        else:
            bom = "FB"

    scale_kaudio = BOM_KAUDIO_PM if pm_bom else BOM_KAUDIO_NO_PM
    ac_adc_gain = BOM_AC_ADC_GAIN_PM if pm_bom else BOM_AC_ADC_GAIN_NO_PM
    iring_lim_max = IRING_LIM_MAX_BY_CHIP["si3217x"]

    oi_scale = 2 if bom_tok in ("BO_DCDC_LCQC_LP", "BO_DCDC_LCQCUK", "BO_DCDC_LCQC_3W") else 1
    oi_shift = 1 if bom_tok == "BO_DCDC_LCFB" else 0

    raw_oi = parse_int(gen_toks[7])
    raw_oi_lo = parse_int(gen_toks[8])
    raw_oi_hi = parse_int(gen_toks[9])
    raw_ov = parse_int(gen_toks[10])
    raw_uv = parse_int(gen_toks[11])
    raw_uvh = parse_int(gen_toks[12])

    oithresh = scale_thresh((oi_scale * raw_oi) >> oi_shift, 900, 100)
    oithresh_lo = scale_thresh((oi_scale * raw_oi_lo) >> oi_shift, 900, 100)
    oithresh_hi = scale_thresh((oi_scale * raw_oi_hi) >> oi_shift, 900, 100)

    if rev.lower() == "b":
        ovthresh = scale_thresh(raw_ov, 70000, 6000)
        uvthresh = scale_thresh(raw_uv, 5000, 335)
        uvhyst = scale_thresh(raw_uvh, 1000, 200)
    else:
        ovthresh = scale_thresh(raw_ov, 71000, 3000)
        uvthresh = scale_thresh(raw_uv, 4057, 187)
        uvhyst = scale_thresh(raw_uvh, 548, 47)

    extra_ram = [(1548, oithresh)]  # PROSLIC_RAM_DCDC_OITHRESH
    if rev.lower() == "b":
        if bom_opt == BOM_ENUM["BO_DCDC_BUCK_BOOST"]:
            psr_ovthresh = 0x400000
        elif bom_opt == BOM_ENUM["BO_DCDC_PMOS_BUCK_BOOST"]:
            psr_ovthresh = 0x700000 if gen_toks[3] == "VDC_9P0_24P0" else 0x300000
        else:
            psr_ovthresh = 0xB00000
        extra_ram.extend([
            (489, parse_int(gen_toks[13])),   # DCDC_FSW_VTHLO
            (490, parse_int(gen_toks[14])),   # DCDC_FSW_VHYST
            (921, parse_int(gen_toks[24])),   # DCDC_FSW_NORM
            (922, parse_int(gen_toks[25])),   # DCDC_FSW_NORM_LO
            (923, parse_int(gen_toks[26])),   # DCDC_FSW_RINGING
            (924, parse_int(gen_toks[27])),   # DCDC_FSW_RINGING_LO
            (925, parse_int(gen_toks[28])),   # DCDC_DIN_LIM
            (926, parse_int(gen_toks[29])),   # DCDC_VOUT_LIM
            (1558, 0x00600000),               # DCDC_VREF_CTRL (CONST_DCDC_VREF_CTRL_REVB)
            (1585, 0x00300000),               # DCDC_ANA_GAIN (CONST_DCDC_ANA_GAIN_REVB)
            (1012, psr_ovthresh),             # PSR_DCDC_OVTHRESH_NEW (UNUSED1012)
        ])
    else:
        if bom_tok == "BO_DCDC_LCFB":
            oimask = 0xE00000
        elif bom_tok == "BO_DCDC_LCUB":
            oimask = 0xC00000
        else:
            oimask = 0xA00000
        extra_ram.append((1565, oimask))  # PROSLIC_RAM_DCDC_OIMASK

    gen_u32s = [
        iring_lim_max,
        oithresh_lo, oithresh_hi, ovthresh, uvthresh, uvhyst,
        parse_int(gen_toks[15]), parse_int(gen_toks[16]),  # p_th_hvic, coef_p_hvic
        parse_int(gen_toks[17]), parse_int(gen_toks[18]), parse_int(gen_toks[19]),  # bat_hyst, vbath, vbatr
        parse_int(gen_toks[20]), parse_int(gen_toks[21]),  # pwrsave_timer, ofhk_thresh
        parse_int(gen_toks[22]), parse_int(gen_toks[23]),  # vbat_track_min, _rng
        parse_int(gen_toks[31]),  # therm_dbi
        parse_int(gen_toks[32]), parse_int(gen_toks[33]), parse_int(gen_toks[35]),  # vov_dcdc_slope/os, vov_ring_bat_max
        parse_int(gen_toks[36]), parse_int(gen_toks[37]),  # dcdc_verr, dcdc_verr_hyst
        parse_int(gen_toks[38]), parse_int(gen_toks[39]), parse_int(gen_toks[40]), parse_int(gen_toks[41]),  # pd_uvlo/ovlo/oclo/swdrv
        parse_int(gen_toks[42]), parse_int(gen_toks[43]),  # dcdc_uvpol, dcdc_rngtype
        parse_int(gen_toks[44]), parse_int(gen_toks[45]), parse_int(gen_toks[46]),  # ana_toff/tonmin/tonmax
        scale_kaudio, ac_adc_gain,
    ]
    gen_bytes = struct.pack(
        GEN_FMT,
        bom_opt, zcal_en, pm_bom,
        parse_int(gen_toks[47]), parse_int(gen_toks[48]),
        parse_int(gen_toks[49]), parse_int(gen_toks[50]),
        parse_int(gen_toks[51]), parse_int(gen_toks[53]),
        *gen_u32s,
    )
    return gen_bytes, flags, bom, extra_ram


def build_general_26x_28x(chipset, gen_toks, rng_toks, bom, regs_map):
    if len(gen_toks) < 61:
        raise ConfigError(
            "%s General_Configuration has %d fields, expected 61"
            % (chipset, len(gen_toks))
        )
    bom_tok = gen_toks[1]
    bat_tok = gen_toks[2]
    bom_opt = BOM_ENUM.get(bom_tok)
    if bom_opt is None:
        raise ConfigError("unsupported %s BOM_OPT %r" % (chipset, bom_tok))
    bat_type = BAT_ENUM.get(bat_tok)
    if bat_type is None:
        raise ConfigError("unsupported %s batType %r" % (chipset, bat_tok))

    flags = FLAG_RAW_DCDC_THRESH | ((bat_type & 0x7) << FLAG_BAT_SHIFT)
    if parse_int(gen_toks[28]) != 0:
        flags |= FLAG_SWDRV_POL_INV

    zcal_en = parse_int(gen_toks[54], ZCAL_ENUM)
    pm_bom = 0

    if not bom:
        if chipset == "si3228x":
            bom = "LCQC"
        elif bat_type == BAT_ENUM["BO_DCDC_TSS"]:
            bom = "TSS"
        elif bat_type == BAT_ENUM["BO_DCDC_TSS_ISO"]:
            bom = "TSS_ISO"
        else:
            bom = "FB"

    iring_lim_max = (
        0x008B9786
        if (chipset == "si3226x" and bat_type == BAT_ENUM["BO_DCDC_QSS"])
        else IRING_LIM_MAX_BY_CHIP[chipset]
    )

    vov_dcdc_slope = parse_int(rng_toks[34]) if len(rng_toks) > 34 else 0x00FFFFFF
    vov_dcdc_os = parse_int(rng_toks[35]) if len(rng_toks) > 35 else 0x00A18937
    vov_ring_bat_max = parse_int(rng_toks[36]) if len(rng_toks) > 36 else 0x00E49BA5

    gen_u32s = [
        iring_lim_max,
        parse_int(gen_toks[18]), parse_int(gen_toks[19]),  # dcdc_oithresh_lo/hi
        parse_int(gen_toks[26]), parse_int(gen_toks[25]), parse_int(gen_toks[24]),  # ov/uv/uvhyst
        parse_int(gen_toks[45]), parse_int(gen_toks[44]),  # p_th_hvic, coef_p_hvic
        parse_int(gen_toks[3]), parse_int(gen_toks[5]), parse_int(gen_toks[4]),  # bat_hyst, vbath, vbatr
        parse_int(gen_toks[6]), parse_int(gen_toks[7]),  # pwrsave_timer, offhook_thresh
        parse_int(gen_toks[8]), parse_int(gen_toks[9]),  # vbat_track_min, _rng
        parse_int(gen_toks[14]),  # therm_dbi
        vov_dcdc_slope, vov_dcdc_os, vov_ring_bat_max,
        parse_int(gen_toks[16]), parse_int(gen_toks[17]),  # dcdc_verr, dcdc_verr_hyst
        parse_int(gen_toks[20]), parse_int(gen_toks[21]), parse_int(gen_toks[22]), parse_int(gen_toks[23]),
        parse_int(gen_toks[29]), parse_int(gen_toks[32]),  # dcdc_uvpol, dcdc_rngtype
        parse_int(gen_toks[35]), parse_int(gen_toks[36]), parse_int(gen_toks[37]),  # ana_toff/tonmin/tonmax
        parse_int(gen_toks[53]),  # scale_kaudio
        0,  # ac_adc_gain (0 = leave reset default)
    ]
    gen_bytes = struct.pack(
        GEN_FMT,
        bom_opt, zcal_en, pm_bom,
        parse_int(gen_toks[48]), parse_int(gen_toks[49]),
        parse_int(gen_toks[50]), parse_int(gen_toks[51]),
        parse_int(gen_toks[52]), parse_int(gen_toks[47]),
        *gen_u32s,
    )

    # Family-specific General_Cfg RAMs + tracking/fixed-rail RAMs
    extra_named = [
        ("DCDC_VREF_CTRL", parse_int(gen_toks[31])),
        ("DCDC_ANA_GAIN", parse_int(gen_toks[34])),
        ("DCDC_ANA_DSHIFT", parse_int(gen_toks[38])),
        ("DCDC_ANA_LPOLY", parse_int(gen_toks[39])),
        ("LKG_OFHK_OFFSET", parse_int(gen_toks[55])),
        ("LKG_LB_OFFSET", parse_int(gen_toks[56])),
        ("VBATH_DELTA", parse_int(gen_toks[57])),
        ("UVTHRESH_MAX", parse_int(gen_toks[58])),
        ("UVTHRESH_SCALE", parse_int(gen_toks[59])),
        ("UVTHRESH_BIAS", parse_int(gen_toks[60])),
    ]
    if bat_type == BAT_ENUM["BO_DCDC_TRACKING"]:
        oimask = 0xE00000 if bom_tok in ("BO_DCDC_LCFB", "BO_DCDC_LCCB_CP") else 0xC00000
        extra_named.extend([
            ("DCDC_UV_DEBOUNCE", 0x200000),
            ("DCDC_OV_DEBOUNCE", 0x0),
            ("DCDC_OIMASK", oimask),
            ("VCM_HYST", 0x206280),
        ])
        if bom_tok == "BO_DCDC_BUCK_BOOST":
            extra_named.extend([
                ("DCDC_DCFF_ENABLE", 0x10000000),
                ("LPR_SCALE", 0x2A00000),
                ("LPR_CM_OS", 0x61EB80),
                ("VBAT_IRQ_TH", 0x51EB80),
            ])
        else:
            extra_named.extend([
                ("DCDC_DCFF_ENABLE", 0x0),
                ("LPR_SCALE", 0x1F00000),
                ("LPR_CM_OS", 0x51EB80),
            ])
    else:
        extra_named.extend([
            ("DCDC_UV_DEBOUNCE", 0x0),
            ("DCDC_OV_DEBOUNCE", 0xD00000),
            ("DCDC_OIMASK", 0xA00000),
            ("VCM_HYST", 0x306280),
            ("LPR_SCALE", 0x2A00000),
            ("LPR_CM_OS", 0x61EB80),
            ("VBATL_EXPECT", 0xF00000),
            ("MADC_VDC_SCALE", 0xAE924B9),
            ("DCDC_PD_ANA", 0x300000),
            ("P_TH_OFFLOAD", 0x480CBF if bat_type == BAT_ENUM["BO_DCDC_QSS"] else 0x280CBF),
            ("PD_OFFLD_DAC", 0x200000),
            ("PD_OFFLD_GM", 0x200000),
        ])
        if bat_type != BAT_ENUM["BO_DCDC_QSS"]:
            extra_named.append(("DCDC_CPUMP_LP_MASK", 0x100000))

    extra_ram = []
    for sym, val in extra_named:
        if sym in regs_map:
            extra_ram.append((regs_map[sym], val))
    return gen_bytes, flags, bom, extra_ram


def build_config_blob(const_path, chipset=None, bom=None, preset_label="default",
                      dcfeed_idx=0, ring_idx=0, imp_idx=0,
                      intf_path=None, regs_paths=None, rev="c"):
    with open(const_path, "r", errors="replace") as f:
        raw = f.read()
    text = strip_comments_and_preproc(raw)

    if not chipset:
        chipset = detect_chipset(const_path, text)
    chipset = chipset.lower()

    regs_map = parse_register_enum(regs_paths) if regs_paths else {}

    # 1. General configuration
    gen_body = find_struct_body(
        text, r"Si32(?:17|18|19|26|28)[x0]_General_Configuration"
    )
    gen_toks = parse_tokens(gen_body)

    # 2. DC feed preset (24 u32 fields across all 5 families)
    dcf_arr = split_top_level_braces(
        find_struct_body(text, r"Si32(?:17|18|19|26|28)[x0]_DCfeed_Presets")
    )
    if dcfeed_idx >= len(dcf_arr):
        raise ConfigError("dcfeed preset %d out of range (%d)" % (dcfeed_idx, len(dcf_arr)))
    dcf_toks = parse_tokens(dcf_arr[dcfeed_idx])
    if len(dcf_toks) < 24:
        raise ConfigError("DCfeed preset has %d fields, expected 24" % len(dcf_toks))
    dcf_bytes = struct.pack(DCF_FMT, *[parse_int(t) for t in dcf_toks[:24]])

    # 3. Ringing preset (34..39 fields; first 34 match across all 5 families)
    rng_arr = split_top_level_braces(
        find_struct_body(text, r"Si32(?:17|18|19|26|28)[x0]_Ring_Presets")
    )
    if ring_idx >= len(rng_arr):
        raise ConfigError("ring preset %d out of range (%d)" % (ring_idx, len(rng_arr)))
    rng_toks = parse_tokens(rng_arr[ring_idx])
    if len(rng_toks) < 34:
        raise ConfigError("Ring preset has %d fields, expected >= 34" % len(rng_toks))
    rng_u32_idx = list(range(14)) + [27, 30, 31, 32, 33]
    rng_u8_idx = [14, 15, 16, 17, 28, 29]
    rng_bytes = struct.pack(
        RNG_FMT,
        *([parse_int(rng_toks[i]) for i in rng_u32_idx] +
          [parse_int(rng_toks[i]) for i in rng_u8_idx]),
    )

    # 4. Impedance preset (33 flattened fields across all 5 families)
    imp_arr = split_top_level_braces(
        find_struct_body(text, r"Si32(?:17|18|19|26|28)[x0]_Impedance_Presets")
    )
    if imp_idx >= len(imp_arr):
        raise ConfigError("impedance preset %d out of range (%d)" % (imp_idx, len(imp_arr)))
    imp_toks = parse_tokens(imp_arr[imp_idx])
    if len(imp_toks) < 33:
        raise ConfigError("Impedance preset has %d fields, expected 33" % len(imp_toks))
    imp_u32_idx = list(range(25)) + [26, 27, 28, 29, 30]
    imp_bytes = struct.pack(
        IMP_FMT,
        *([parse_int(imp_toks[i]) for i in imp_u32_idx] +
          [parse_int(imp_toks[31]), parse_int(imp_toks[32]), parse_int(imp_toks[25])]),
    )

    # Build family-specific general config + extra pre-cal RAM
    if chipset in ("si3218x", "si3219x"):
        gen_bytes, flags, bom, extra_ram = build_general_18x_19x(chipset, gen_toks, bom)
    elif chipset == "si3217x":
        gen_bytes, flags, bom, extra_ram = build_general_17x(gen_toks, bom, rev=rev)
    elif chipset in ("si3226x", "si3228x"):
        gen_bytes, flags, bom, extra_ram = build_general_26x_28x(
            chipset, gen_toks, rng_toks, bom, regs_map
        )
    else:
        raise ConfigError("unsupported chipset %r" % chipset)

    # 5. Optional pre-cal and PCM narrowband RAM tables from *_intf.c
    pre_cal_ram, pcm_ram = [], []
    if intf_path and regs_map:
        pre_cal_ram, pcm_ram = parse_intf_ram_tables(intf_path, regs_map)
    pre_cal_ram = pre_cal_ram + extra_ram

    if len(pre_cal_ram) > MAX_RAM_PAIRS or len(pcm_ram) > MAX_RAM_PAIRS:
        raise ConfigError("too many RAM pairs (%d/%d)" % (len(pre_cal_ram), len(pcm_ram)))

    ram_bytes = b"".join(struct.pack(PAIR_FMT, a, v & 0xFFFFFFFF) for a, v in pre_cal_ram)
    ram_bytes += b"".join(struct.pack(PAIR_FMT, a, v & 0xFFFFFFFF) for a, v in pcm_ram)

    payload = gen_bytes + dcf_bytes + rng_bytes + imp_bytes + ram_bytes
    crc = binascii.crc32(payload) & 0xFFFFFFFF

    hdr = struct.pack(
        HDR_FMT,
        MAGIC, VERSION, HDR_SIZE, flags,
        len(pre_cal_ram), len(pcm_ram), 0, 0,
        crc,
        chipset.encode()[:8], bom.upper().encode()[:12], preset_label.encode()[:8],
        0,
    )
    assert len(hdr) == HDR_SIZE, len(hdr)
    return hdr + payload, chipset, bom.lower()


def dump(path):
    with open(path, "rb") as f:
        blob = f.read()
    if len(blob) < HDR_SIZE or blob[:8] != MAGIC:
        raise SystemExit("%s: not a ProSLIC config blob" % path)

    (magic, version, hdr_size, flags, n_pre_cal, n_pcm, _r0, _r1,
     crc, chipset, bom, preset, _r2) = struct.unpack_from(HDR_FMT, blob, 0)
    payload = blob[hdr_size:]
    actual = binascii.crc32(payload) & 0xFFFFFFFF

    print("file        %s" % path)
    print("version     %d" % version)
    print("flags       0x%08x" % flags)
    print("chipset     %s" % chipset.rstrip(b"\0").decode())
    print("bom         %s" % (bom.rstrip(b"\0").decode() or "-"))
    print("preset      %s" % (preset.rstrip(b"\0").decode() or "-"))
    print("pre_cal_ram %d entries" % n_pre_cal)
    print("pcm_ram     %d entries" % n_pcm)
    print("size        %d bytes" % len(blob))
    print("crc32       0x%08x (%s)" % (
        crc, "ok" if crc == actual else "MISMATCH 0x%08x" % actual))


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("input", help="constants .c file, or .fw file with --dump")
    parser.add_argument("-o", "--outdir", default="firmware/proslic")
    parser.add_argument("--chipset", help="override chipset (si3217x/18x/19x/26x/28x)")
    parser.add_argument("--bom", help="override BOM name (e.g. lcqc, lccb, bb, fb)")
    parser.add_argument("--rev", default="c", help="Si3217x revision (b or c, default: c)")
    parser.add_argument("--preset", default="default", help="preset label")
    parser.add_argument("--dcfeed-idx", type=int, default=0)
    parser.add_argument("--ring-idx", type=int, default=0)
    parser.add_argument("--imp-idx", type=int, default=0)
    parser.add_argument("--intf", action="append",
                        help="optional vendor *_intf.c (repeatable) for pre-cal/PCM RAM tables")
    parser.add_argument("--regs", action="append",
                        help="optional vendor *_registers.h (repeatable) for RAM resolution")
    parser.add_argument("--outname", help="override output filename (inside --outdir)")
    parser.add_argument("--dump", action="store_true")
    args = parser.parse_args()

    if args.dump:
        dump(args.input)
        return 0

    blob, chipset, bom = build_config_blob(
        args.input,
        chipset=args.chipset,
        bom=args.bom,
        preset_label=args.preset,
        dcfeed_idx=args.dcfeed_idx,
        ring_idx=args.ring_idx,
        imp_idx=args.imp_idx,
        intf_path=args.intf,
        regs_paths=args.regs,
        rev=args.rev,
    )
    os.makedirs(args.outdir, exist_ok=True)
    if args.outname:
        name = args.outname
    else:
        name = "%s_%s_cfg.fw" % (chipset, bom) if bom else "%s_cfg.fw" % chipset
    outpath = os.path.join(args.outdir, name)
    with open(outpath, "wb") as f:
        f.write(blob)
    print("wrote %s (%d bytes)" % (outpath, len(blob)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
