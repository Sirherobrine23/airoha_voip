#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
Convert Zarlink / Microsemi VE886 (Le96xx/ZL88xxx) and VE890 (Le89xxx)
Profile Wizard C files into external firmware blobs for en75xx-slic-le9642
and en75xx-slic-le89xx.

Each Zarlink/Microsemi profile array begins with a 6-byte VpProfile header:
  [0] type MSB   [1] type LSB   [2] index
  [3] length - 4 [4] version    [5] raw-MPI section length
  [6 .. 6 + mpi_len - 1] raw MPI command stream
  [6 + mpi_len ..]       formatted parameters (not streamed to the SLIC)

VE890 device profiles have mpi_len == 0 and store structured fields
(DEVCFG1, CLOCK_SLOT, switching regulator parameters, and regulator timing
parameters). This tool compiles VE890 device profiles into the equivalent
raw-MPI command stream (0x46, 0x44, 0xE4, 0xF6) so both families share the
exact same LE96XXPF v1 firmware blob format with an IEEE CRC32 checksum.

Usage:
    zarlink-profile2fw.py -o firmware/zarlink/le9642.fw \\
        ZLR964124_Le9641_BB_profiles.c
    zarlink-profile2fw.py --batch-sdk /path/to/mod-slic3/src/zarlink \\
        -o firmware/zarlink/
    zarlink-profile2fw.py --list ZLR964124_Le9641_BB_profiles.c
    zarlink-profile2fw.py --dump firmware/zarlink/le9642.fw
"""

import argparse
import binascii
import os
import re
import struct
import sys

MAGIC = b"LE96XXPF"
VERSION = 1
HDR_SIZE = 48
HDR_FMT = "<8sHHHHHHI8s12sI"
MAX_PROFILE_LEN = 256

VP_PROFILE_LEN_IDX = 3
VP_PROFILE_VER_IDX = 4
VP_PROFILE_MPI_LEN_IDX = 5
VP_PROFILE_DATA_START = 6

# VE890 structured device profile offsets (when type == 0x00FF and mpi_len == 0)
VP890_DEV_DEVCFG1_IDX = 8
VP890_DEV_CLKSLOT_IDX = 10
VP890_DEV_SWPARAM_IDX = 15
VP890_DEV_TIMING_IDX = 18
VP890_DEFAULT_TIMING = bytes((0x74, 0x40, 0x98, 0x40, 0xC0, 0x40))

# VE886 device profile formatted-parameter offsets (after 6 + mpi_len)
VP886_DEV_FMT_SWYV_IDX = 11
VP886_DEV_FMT_SWZV_IDX = 12

# Known VE886 device-profile MPI command operand lengths
VP886_DEV_MPI_OP_LENS = {
    0x44: 1,  # CLKSLOTS_WRT
    0x46: 1,  # DEV_CFG / MCLK_CNT_WRT
    0x4A: 1,  # EC_WRT
    0x5E: 2,  # DEVMODE_WRT
    0xE4: 3,  # SWPARAM_WRT
    0xE6: 1,  # SWCTRL_WRT
    0xF6: 6,  # SWTIMING_WRT
}

VE886_2CH_CHIPSETS = frozenset(
    ("le9622", "le9642", "le9652", "le9662", "zl88601", "zl88801")
)
VE886_ABS_CHIPSETS = frozenset(
    ("le9622", "le9642", "le9662", "zl88601", "zl88801")
)

# Default symbol preferences when --dev/--dc/--ac/--ring are not specified.
DEFAULT_DEV_NAMES = (
    "DEV_TBABS_10uH_25V_Step",
    "DEV_PROFILE_100V_BB_124_ZSI",
    "ZLR964124_BB100V_DEVICE",
    "DEV_PROFILE_100V_BB_124",
    "DEV_PROFILE_90V_IB_124",
    "DEV_PROFILE_47UH_PL_400MA",
    "ZLR965222H_135V_IB",
    "LE9662_DEV_PROFILE_47UH",
    "ZLR88621L_ABS81V_DEVICE",
    "ZLR88801_100UL_DEVICE",
    "DEV_PROFILE_BuckBoost",
    "DEV_PROFILE_Inverting_Boost_100V_89156_A",
)
DEFAULT_DC_NAMES = (
    "DC_FXS_23ma",
    "DC_FXS_miSLIC_BB_DEF",
    "DC_FXS_miSLIC_IB_DEF",
    "DC_FXS_miSLIC_IB90V_DEF",
    "DC_FXS_VE960_ABS100V_DEF",
    "DC_FXS_ZL880A_ABS100V_DEF",
    "DC_FXS_ZL880_ABS100V_DEF",
    "DC_FXS_DEF_89156",
    "DC_FXS_DEF",
)
DEFAULT_AC_NAMES = (
    "AC_FXS_RF14_600R_DEFAULT",
    "AC_FXS_RF14_600R_DEF_LE9641",
    "AC_FXS_RF14_600R_DEF_LE9652",
    "AC_FXS_VE960_RF14_600R_DEF",
    "AC_FXS_ZL880A_RF14_600R_DEF",
    "AC_FXS_RF14_600R_DEF",
    "AC_FXS_RF50_600R_DEF_89156",
    "AC_FXS_RF50_600R_DEF",
)
DEFAULT_RING_NAMES = (
    "RING_25HZ_85VPK",
    "RING_ZL880_BB90V_DEF",
    "RING_ZL880_IB90V_DEF",
    "RING_miSLIC_IB90V_DEF",
    "RING_VE960_ABS100V_DEF",
    "RING_FXS_ZL880A_ABS100V_DEF",
    "RING_ZL880_ABS100V_DEF",
    "RING_25HZ_DEF_89156",
    "RING_25HZ_DEF",
)

# Per-chip SDK batch definitions for all 11 Zarlink/Microsemi chips in
# mod-slic3/src/zarlink/.
SDK_CHIP_SPECS = (
    {
        "out": "le9622.fw",
        "chipset": "le9622",
        "variant": "abs",
        "files": ("9622/ZLR962222L_Le9622_BBABS_Device.c",),
        "dev": "DEV_PROFILE_47UH_PL_400MA",
        "dc": "DC_FXS_ZL880A_ABS100V_DEF",
        "ac": "AC_FXS_ZL880A_RF14_600R_DEF",
        "ring": "RING_FXS_ZL880A_ABS100V_DEF",
    },
    {
        "out": "le9641.fw",
        "chipset": "le9641",
        "variant": "bb",
        "files": ("9641/ZLR964124_Le9641_BB_profiles.c",),
        "dev": "DEV_PROFILE_100V_BB_124_ZSI",
        "dc": "DC_FXS_miSLIC_BB_DEF",
        "ac": "AC_FXS_RF14_600R_DEF_LE9641",
        "ring": "RING_ZL880_BB90V_DEF",
    },
    {
        "out": "le9642.fw",
        "chipset": "le9642",
        "variant": "abs",
        "files": ("9662/ZLR964224L_TBABS_profiles.c",),
        "dev": "DEV_TBABS_10uH_25V_Step",
        "dc": "DC_FXS_23ma",
        "ac": "AC_FXS_RF14_600R_DEFAULT",
        "ring": "RING_25HZ_85VPK",
    },
    {
        "out": "le9651.fw",
        "chipset": "le9651",
        "variant": "ib",
        "files": ("9652/ZLR965222H_SM2_FULL.c",),
        "dev": "ZLR965222H_135V_IB",
        "dc": "DC_FXS_miSLIC_IB90V_DEF",
        "ac": "AC_FXS_RF14_600R_DEF_LE9652",
        "ring": "RING_miSLIC_IB90V_DEF",
    },
    {
        "out": "le9652.fw",
        "chipset": "le9652",
        "variant": "ib",
        "files": ("9652/ZLR965222H_SM2_FULL.c",),
        "dev": "ZLR965222H_135V_IB",
        "dc": "DC_FXS_miSLIC_IB90V_DEF",
        "ac": "AC_FXS_RF14_600R_DEF_LE9652",
        "ring": "RING_miSLIC_IB90V_DEF",
    },
    {
        "out": "le9662.fw",
        "chipset": "le9662",
        "variant": "abs",
        "files": ("9662/ZLR96622_SM2_FULL.c",),
        "dev": "LE9662_DEV_PROFILE_47UH",
        "dc": "DC_FXS_VE960_ABS100V_DEF",
        "ac": "AC_FXS_VE960_RF14_600R_DEF",
        "ring": "RING_VE960_ABS100V_DEF",
    },
    {
        "out": "zl88601.fw",
        "chipset": "zl88601",
        "variant": "abs",
        "files": ("88601/ZLR88621L_SM2_DEF.c",),
        "dev": "ZLR88621L_ABS81V_DEVICE",
        "dc": "DC_FXS_ZL880_ABS100V_DEF",
        "ac": "AC_FXS_RF14_600R_DEF",
        "ring": "RING_ZL880_ABS100V_DEF",
    },
    {
        "out": "zl88801.fw",
        "chipset": "zl88801",
        "variant": "abs",
        "files": ("88601/ZLR88621L_SM2_DEF.c",),
        "dev": "ZLR88801_100UL_DEVICE",
        "dc": "DC_FXS_ZL880_ABS100V_DEF",
        "ac": "AC_FXS_RF14_600R_DEF",
        "ring": "RING_ZL880_ABS100V_DEF",
    },
    {
        "out": "le89116.fw",
        "chipset": "le89116",
        "variant": "bb",
        "files": ("89316/VE890_ACA_Rev2_5profiles8.c",),
        "dev": "DEV_PROFILE_BuckBoost",
        "dc": "DC_FXS_DEF",
        "ac": "AC_FXS_RF50_600R_DEF",
        "ring": "RING_25HZ_DEF",
    },
    {
        "out": "le89156.fw",
        "chipset": "le89156",
        "variant": "ib",
        "files": ("89156/Le89156_100V_IB_Profile.c",),
        "dev": "DEV_PROFILE_Inverting_Boost_100V_89156_A",
        "dc": "DC_FXS_DEF_89156",
        "ac": "AC_FXS_RF50_600R_DEF_89156",
        "ring": "RING_25HZ_DEF_89156",
    },
    {
        "out": "le89316.fw",
        "chipset": "le89316",
        "variant": "bb",
        "files": ("89316/VE890_ACA_Rev2_5profiles8.c",),
        "dev": "DEV_PROFILE_BuckBoost",
        "dc": "DC_FXS_DEF",
        "ac": "AC_FXS_RF50_600R_DEF",
        "ring": "RING_25HZ_DEF",
    },
)


class ProfileError(Exception):
    pass


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    text = re.sub(r"^\s*#.*$", "", text, flags=re.M)
    return text


def parse_profile_arrays(text):
    """Return {name: bytes} for every VpProfileDataType/u8 array in text."""
    clean = strip_comments(text)
    pattern = re.compile(
        r"(?:static\s+)?(?:const\s+)?(?:VpProfileDataType|unsigned\s+char|uint8_t|u8)\s+"
        r"(\w+)\s*\[\s*\]\s*=\s*\{(.*?)\}\s*;",
        re.S,
    )
    arrays = {}
    for name, body in pattern.findall(clean):
        vals = []
        for tok in re.split(r"[,\s]+", body.strip()):
            if not tok:
                continue
            tok = tok.rstrip("UuLl")
            if not tok:
                continue
            try:
                v = int(tok, 0)
            except ValueError as exc:
                raise ProfileError(f"unparsable token {tok!r} in {name}") from exc
            if not 0 <= v <= 0xFF:
                raise ProfileError(f"byte out of range ({v}) in {name}")
            vals.append(v)
        arrays[name] = bytes(vals)
    return arrays


def compile_ve890_dev_mpi(name, data):
    """Compile a structured VE890 device profile (mpi_len == 0) into raw MPI."""
    if len(data) < VP890_DEV_SWPARAM_IDX + 3:
        raise ProfileError(
            f"{name}: VE890 device profile too short ({len(data)} bytes)"
        )

    devcfg1 = data[VP890_DEV_DEVCFG1_IDX]
    clkslot = data[VP890_DEV_CLKSLOT_IDX]
    sw = bytearray(data[VP890_DEV_SWPARAM_IDX : VP890_DEV_SWPARAM_IDX + 3])
    # VP890 API clamps ring floor voltage byte to at least 60 V (0x0B).
    if (sw[2] & 0x1F) < 0x0B:
        sw[2] = (sw[2] & ~0x1F) | 0x0B

    if data[VP_PROFILE_VER_IDX] >= 5 and len(data) >= VP890_DEV_TIMING_IDX + 6:
        timing = data[VP890_DEV_TIMING_IDX : VP890_DEV_TIMING_IDX + 6]
    else:
        timing = VP890_DEFAULT_TIMING

    # 0x46 MCLK_CNT_WRT (1B), 0x44 TX_RX_CSLOT_WRT (1B),
    # 0xE4 REGULATOR_PARAM_WRT (3B), 0xF6 REGULATOR_TIMING_WRT (6B)
    return bytes((0x46, devcfg1, 0x44, clkslot, 0xE4)) + bytes(sw) + b"\xf6" + timing


def extract_mpi(name, data, allow_ve890_dev=False):
    """Validate 6-byte VpProfile header and return its raw-MPI slice."""
    if len(data) < VP_PROFILE_DATA_START:
        raise ProfileError(f"{name}: too short ({len(data)} bytes)")

    declared_len = data[VP_PROFILE_LEN_IDX] + 4
    if declared_len != len(data):
        raise ProfileError(
            f"{name}: VpProfile header claims {declared_len} bytes, "
            f"array has {len(data)}"
        )

    mpi_len = data[VP_PROFILE_MPI_LEN_IDX]
    if mpi_len == 0:
        if allow_ve890_dev and data[0] == 0x00 and data[1] == 0xFF:
            return compile_ve890_dev_mpi(name, data)
        raise ProfileError(f"{name}: invalid MPI section length {mpi_len}")

    if mpi_len > MAX_PROFILE_LEN:
        raise ProfileError(f"{name}: invalid MPI section length {mpi_len}")
    if VP_PROFILE_DATA_START + mpi_len > len(data):
        raise ProfileError(
            f"{name}: MPI length {mpi_len} exceeds profile size {len(data)}"
        )

    return data[VP_PROFILE_DATA_START : VP_PROFILE_DATA_START + mpi_len]


def vp_rounded_divide(x, y):
    return (x + (y // 2)) // y


def find_ve886_swparam(dev_mpi):
    """Locate the 3-byte 0xE4 (SWPARAM_WRT) operand in a VE886 dev_mpi stream."""
    i = 0
    n = len(dev_mpi)
    while i < n:
        op = dev_mpi[i]
        op_len = VP886_DEV_MPI_OP_LENS.get(op)
        if op_len is None or i + 1 + op_len > n:
            return None
        if op == 0xE4:
            return dev_mpi[i + 1 : i + 4]
        i += 1 + op_len
    return None


def append_ve886_swparam_ec(name, dev_raw, dev_mpi, chipset, variant):
    """Append explicit EC_1/EC_2 0xE4 SWPARAM commands for 2-ch / ABS VE886."""
    chip_l = chipset.lower()
    is_abs = (variant.lower() == "abs") or (chip_l in VE886_ABS_CHIPSETS)
    is_2ch = is_abs or (chip_l in VE886_2CH_CHIPSETS)
    if not is_2ch:
        return dev_mpi

    swparam = find_ve886_swparam(dev_mpi)
    if swparam is None:
        return dev_mpi

    if is_abs:
        mpi_len = dev_raw[VP_PROFILE_MPI_LEN_IDX]
        fmt = dev_raw[VP_PROFILE_DATA_START + mpi_len :]
        if len(fmt) <= VP886_DEV_FMT_SWZV_IDX:
            raise ProfileError(
                f"{name}: ABS device profile missing swyv/swzv formatted params"
            )
        swyv = fmt[VP886_DEV_FMT_SWYV_IDX]
        swzv = fmt[VP886_DEV_FMT_SWZV_IDX]
        swy_code = max(0, min(0x1F, vp_rounded_divide(swyv, 5) - 1))
        swz_code = max(0, min(0x1F, vp_rounded_divide(swzv, 5) - 1))
        swy = bytes(((swparam[0] & ~0x1F) | swy_code, swparam[1], swparam[2]))
        swz = bytes(((swparam[0] & ~0x1F) | swz_code, swparam[1], swparam[2]))
    else:
        swy = bytes(swparam)
        swz = bytes(swparam)

    # Program EC_1 (SWY) and EC_2 (SWZ) explicitly, then restore EC_1.
    return (
        dev_mpi
        + bytes((0x4A, 0x01, 0xE4))
        + swy
        + bytes((0x4A, 0x02, 0xE4))
        + swz
        + bytes((0x4A, 0x01))
    )


def patch_zsi_clkslot(dev_mpi, clkslot_val):
    """Patch the operand of the 0x44 (CLKSLOTS_WRT) command in dev_mpi."""
    buf = bytearray(dev_mpi)
    for i in range(len(buf) - 1):
        if buf[i] == 0x44:
            buf[i + 1] = clkslot_val & 0xFF
            return bytes(buf)
    raise ProfileError("device profile raw-MPI stream has no 0x44 CLKSLOTS write")


def select_profile(arrays, explicit_name, defaults, kind):
    if explicit_name:
        if explicit_name not in arrays:
            raise ProfileError(
                f"{kind} profile {explicit_name!r} not found in input"
            )
        return explicit_name, arrays[explicit_name]

    for cand in defaults:
        if cand in arrays:
            return cand, arrays[cand]

    raise ProfileError(
        f"no default {kind} profile found; specify --{kind} explicitly "
        f"(available: {', '.join(sorted(arrays))})"
    )


def build_blob(chipset, variant, dev_mpi, dc_mpi, ac_mpi, ring_mpi):
    if len(chipset.encode("ascii")) > 8:
        raise ProfileError(f"chipset name too long (max 8): {chipset!r}")
    if len(variant.encode("ascii")) > 12:
        raise ProfileError(f"variant name too long (max 12): {variant!r}")
    if len(dc_mpi) < 3:
        raise ProfileError(f"DC profile raw-MPI too short ({len(dc_mpi)} < 3)")

    payload = dev_mpi + dc_mpi + ac_mpi + ring_mpi
    crc = binascii.crc32(payload) & 0xFFFFFFFF

    hdr = struct.pack(
        HDR_FMT,
        MAGIC,
        VERSION,
        HDR_SIZE,
        len(dev_mpi),
        len(dc_mpi),
        len(ac_mpi),
        len(ring_mpi),
        crc,
        chipset.encode("ascii").ljust(8, b"\x00"),
        variant.encode("ascii").ljust(12, b"\x00"),
        0,
    )
    assert len(hdr) == HDR_SIZE
    return hdr + payload


def dump_blob(path):
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < HDR_SIZE:
        raise ProfileError(f"{path}: truncated ({len(data)} bytes)")

    (
        magic,
        version,
        hdr_size,
        dev_len,
        dc_len,
        ac_len,
        ring_len,
        crc,
        chipset_b,
        variant_b,
        reserved,
    ) = struct.unpack_from(HDR_FMT, data, 0)

    payload = data[hdr_size:]
    actual_crc = binascii.crc32(payload) & 0xFFFFFFFF
    chipset = chipset_b.rstrip(b"\x00").decode("ascii", errors="replace")
    variant = variant_b.rstrip(b"\x00").decode("ascii", errors="replace")

    print(f"File:     {path} ({len(data)} bytes)")
    print(f"Magic:    {magic!r}  version={version}  hdr_size={hdr_size}")
    print(f"Chipset:  {chipset!r}  variant={variant!r}  reserved={reserved}")
    print(f"Sections: dev={dev_len}  dc={dc_len}  ac={ac_len}  ring={ring_len}")
    print(
        f"CRC32:    {crc:#010x} "
        f"({'OK' if crc == actual_crc else f'MISMATCH ({actual_crc:#010x})'})"
    )
    if magic != MAGIC or version != VERSION or hdr_size != HDR_SIZE or crc != actual_crc:
        return 1
    return 0


def convert_one(input_paths, out_path, chipset, variant, dev=None, dc=None,
                ac=None, ring=None, zsi_clkslot=None):
    arrays = {}
    for path in input_paths:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            arrays.update(parse_profile_arrays(f.read()))

    dev_name, dev_raw = select_profile(arrays, dev, DEFAULT_DEV_NAMES, "dev")
    dc_name, dc_raw = select_profile(arrays, dc, DEFAULT_DC_NAMES, "dc")
    ac_name, ac_raw = select_profile(arrays, ac, DEFAULT_AC_NAMES, "ac")
    ring_name, ring_raw = select_profile(arrays, ring, DEFAULT_RING_NAMES, "ring")

    dev_mpi = extract_mpi(dev_name, dev_raw, allow_ve890_dev=True)
    if dev_raw[VP_PROFILE_MPI_LEN_IDX] != 0:
        dev_mpi = append_ve886_swparam_ec(
            dev_name, dev_raw, dev_mpi, chipset, variant
        )
    dc_mpi = extract_mpi(dc_name, dc_raw)
    ac_mpi = extract_mpi(ac_name, ac_raw)
    ring_mpi = extract_mpi(ring_name, ring_raw)

    if zsi_clkslot is not None:
        dev_mpi = patch_zsi_clkslot(dev_mpi, zsi_clkslot)

    blob = build_blob(chipset, variant, dev_mpi, dc_mpi, ac_mpi, ring_mpi)

    out_dir = os.path.dirname(os.path.abspath(out_path))
    os.makedirs(out_dir, exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(blob)

    print(
        f"Wrote {out_path} ({len(blob)} bytes): "
        f"dev={dev_name}({len(dev_mpi)}), dc={dc_name}({len(dc_mpi)}), "
        f"ac={ac_name}({len(ac_mpi)}), ring={ring_name}({len(ring_mpi)})"
    )


def batch_from_sdk(sdk_dir, out_dir):
    os.makedirs(out_dir, exist_ok=True)
    for spec in SDK_CHIP_SPECS:
        inputs = [os.path.join(sdk_dir, rel) for rel in spec["files"]]
        out_path = os.path.join(out_dir, spec["out"])
        convert_one(
            inputs,
            out_path,
            spec["chipset"],
            spec["variant"],
            dev=spec["dev"],
            dc=spec["dc"],
            ac=spec["ac"],
            ring=spec["ring"],
        )


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Convert Zarlink/Microsemi VE886/VE890 profile C files to firmware blobs."
    )
    ap.add_argument(
        "inputs",
        nargs="*",
        help="Profile C file(s), or .fw file(s) with --dump",
    )
    ap.add_argument("-o", "--output", help="Output .fw file path (or directory with --batch-sdk)")
    ap.add_argument(
        "--batch-sdk",
        metavar="ZARLINK_DIR",
        help="Convert all 11 chips from mod-slic3/src/zarlink/ into -o directory",
    )
    ap.add_argument("--chipset", default="le964x", help="Chipset tag (default: le964x)")
    ap.add_argument("--variant", default="", help="Optional board/BOM variant (e.g. bb, ib, abs)")
    ap.add_argument("--dev", help="Device profile C array name")
    ap.add_argument("--dc", help="DC feed profile C array name")
    ap.add_argument("--ac", help="AC audio profile C array name")
    ap.add_argument("--ring", help="Ringing profile C array name")
    ap.add_argument(
        "--zsi-clkslot",
        type=lambda s: int(s, 0),
        default=None,
        help="Optional override for 0x44 CLKSLOTS byte in device profile (e.g. 0x46)",
    )
    ap.add_argument("--list", action="store_true", help="List profile arrays in input C file(s)")
    ap.add_argument("--dump", action="store_true", help="Inspect existing .fw blob(s)")
    args = ap.parse_args(argv)

    try:
        if args.batch_sdk:
            if not args.output:
                ap.error("-o/--output directory is required with --batch-sdk")
            batch_from_sdk(args.batch_sdk, args.output)
            return 0

        if not args.inputs:
            ap.error("input file(s) required unless --batch-sdk is given")

        if args.dump:
            rc = 0
            for path in args.inputs:
                rc |= dump_blob(path)
            return rc

        if args.list:
            arrays = {}
            for path in args.inputs:
                with open(path, "r", encoding="utf-8", errors="replace") as f:
                    arrays.update(parse_profile_arrays(f.read()))
            for name, raw in sorted(arrays.items()):
                mpi_len = raw[VP_PROFILE_MPI_LEN_IDX] if len(raw) > VP_PROFILE_MPI_LEN_IDX else 0
                print(f"{name:40s} total={len(raw):3d}  mpi={mpi_len:3d}")
            return 0

        if not args.output:
            ap.error("-o/--output is required unless --list or --dump is given")

        convert_one(
            args.inputs,
            args.output,
            args.chipset,
            args.variant,
            dev=args.dev,
            dc=args.dc,
            ac=args.ac,
            ring=args.ring,
            zsi_clkslot=args.zsi_clkslot,
        )
        return 0
    except ProfileError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
