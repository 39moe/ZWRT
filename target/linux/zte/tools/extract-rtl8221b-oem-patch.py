#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
Extract Realtek RTL8221B-VB-CG (PHY ID 0x001cc849) OEM PHY SRAM microcode
patch and post-patch AFE/DSP tuning tables from a ZTE OEM rlt8226b.ko kernel
module (ELF64 little-endian AArch64) into the binary firmware format loaded
by ZWRT's realtek PHY driver via request_firmware_direct().

Output file deployment path on target ZWRT device:
    /lib/firmware/zte/rtl8221b-vb-cg-patch.bin
"""

import argparse
import os
import struct
import sys
import zlib

FW_MAGIC = 0x50545A52  # "RZTP" in little-endian
FW_FMT_VER = 1
RTL_8221B_VB_CG_PHY_ID = 0x001CC849

HDR_FMT = "<IHHIHHHHHHI"
HDR_SIZE = struct.calcsize(HDR_FMT)  # 28 bytes
ENTRY_FMT = "<HH"

ELF_MAGIC = b"\x7fELF"
ELFCLASS64 = 2
ELFDATA2LSB = 1
EM_AARCH64 = 183
SHT_RELA = 4
R_AARCH64_CALL26 = 283

STAGE1_SYMS = (
    "Rtl8226b_n0_ramcode",
    "Rtl8226b_n1_ramcode",
    "Rtl8226b_n2_ramcode",
    "Rtl8226b_uc2_ramcode",
)
STAGE2_SYMS = (
    "Rtl8226b_uc_ramcode",
)


def parse_elf64(data: bytes):
    if len(data) < 64 or data[:4] != ELF_MAGIC:
        raise ValueError("Input file is not a valid ELF binary")
    if data[4] != ELFCLASS64 or data[5] != ELFDATA2LSB:
        raise ValueError("Only 64-bit little-endian ELF modules are supported")
    e_machine = struct.unpack_from("<H", data, 18)[0]
    if e_machine != EM_AARCH64:
        raise ValueError(f"Unsupported ELF e_machine={e_machine} (expected AArch64=183)")

    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 58)
    sections = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        sh = struct.unpack_from("<IIQQQQIIQQ", data, off)
        sections.append({
            "idx": i,
            "name_off": sh[0],
            "type": sh[1],
            "flags": sh[2],
            "addr": sh[3],
            "offset": sh[4],
            "size": sh[5],
            "link": sh[6],
            "info": sh[7],
            "addralign": sh[8],
            "entsize": sh[9],
        })

    shstr_off = sections[e_shstrndx]["offset"]

    def get_cstr(base: int, idx: int) -> str:
        end = data.index(b"\x00", base + idx)
        return data[base + idx:end].decode("ascii", "replace")

    sec_by_name = {}
    for s in sections:
        s["name"] = get_cstr(shstr_off, s["name_off"])
        sec_by_name[s["name"]] = s

    if ".symtab" not in sec_by_name or ".rodata" not in sec_by_name or ".text" not in sec_by_name:
        raise ValueError("Missing required ELF sections (.symtab/.rodata/.text); is module stripped?")

    symtab = sec_by_name[".symtab"]
    strtab = sections[symtab["link"]]
    syms_by_idx = []
    syms_by_name = {}
    for off in range(symtab["offset"], symtab["offset"] + symtab["size"], symtab["entsize"]):
        st_name, st_info, st_other, st_shndx, st_value, st_size = struct.unpack_from("<IBBHQQ", data, off)
        name = get_cstr(strtab["offset"], st_name)
        sym = {
            "name": name,
            "shndx": st_shndx,
            "value": st_value,
            "size": st_size,
        }
        syms_by_idx.append(sym)
        if name:
            syms_by_name[name] = sym

    return sections, sec_by_name, syms_by_idx, syms_by_name


def extract_ramcode_symbol(data: bytes, rodata: dict, sym: dict):
    if sym["size"] == 0 or (sym["size"] % 12) != 0:
        raise ValueError(f"Unexpected size {sym['size']} for {sym['name']} (not a multiple of 12)")
    base = rodata["offset"] + sym["value"]
    entries = []
    for i in range(sym["size"] // 12):
        mmd, reg, val = struct.unpack_from("<III", data, base + i * 12)
        if mmd != 31:
            raise ValueError(f"{sym['name']}[{i}] has unexpected MMD {mmd} (expected 31)")
        if reg > 0xFFFF or val > 0xFFFF:
            raise ValueError(f"{sym['name']}[{i}] out-of-range reg/val: 0x{reg:x}/0x{val:x}")
        entries.append((reg, val))
    return entries


def extract_phy_init_writes(data: bytes, sections, sec_by_name, syms_by_idx, syms_by_name):
    if "Rtl8226b_phy_init" not in syms_by_name:
        raise ValueError("Symbol Rtl8226b_phy_init not found in module")

    init_sym = syms_by_name["Rtl8226b_phy_init"]
    text = sec_by_name[".text"]
    if init_sym["shndx"] != text["idx"]:
        raise ValueError("Rtl8226b_phy_init is not in .text")

    # Map .text offset -> called symbol name for R_AARCH64_CALL26 relocations
    call_targets = {}
    rela_text = sec_by_name.get(".rela.text")
    if rela_text and rela_text["type"] == SHT_RELA:
        for off in range(rela_text["offset"], rela_text["offset"] + rela_text["size"], rela_text["entsize"]):
            r_offset, r_info, _r_addend = struct.unpack_from("<QQq", data, off)
            r_type = r_info & 0xFFFFFFFF
            r_sym = r_info >> 32
            if r_type == R_AARCH64_CALL26 and r_sym < len(syms_by_idx):
                call_targets[r_offset] = syms_by_idx[r_sym]["name"]

    # Also resolve direct PC-relative BL targets within .text
    func_by_addr = {
        s["value"]: s["name"]
        for s in syms_by_idx
        if s["shndx"] == text["idx"] and s["name"] and not s["name"].startswith("$")
    }

    start = init_sym["value"]
    end = start + init_sym["size"]
    regs = {}  # reg_num -> int value (best-effort per basic block)
    events = []  # ("call", target_name, w1, w2, w3)

    for pc in range(start, end, 4):
        insn = struct.unpack_from("<I", data, text["offset"] + pc)[0]

        # BL imm26: 100101 imm26
        if (insn & 0xFC000000) == 0x94000000:
            target = call_targets.get(pc)
            if not target:
                imm26 = insn & 0x03FFFFFF
                if imm26 & 0x02000000:
                    imm26 -= 0x04000000
                target = func_by_addr.get(pc + (imm26 << 2), "")
            events.append((target, regs.get(1), regs.get(2), regs.get(3)))
            # Clobber caller-saved argument regs after call
            for r in (0, 1, 2, 3):
                regs.pop(r, None)
            continue

        # MOVZ Wd, #imm16, LSL #(hw*16): 010100101 hw(2) imm16(16) Rd(5)
        if (insn & 0x7F800000) == 0x52800000:
            rd = insn & 0x1F
            imm16 = (insn >> 5) & 0xFFFF
            hw = (insn >> 21) & 0x3
            regs[rd] = (imm16 << (hw * 16)) & 0xFFFFFFFF
            continue

        # MOVK Wd, #imm16, LSL #(hw*16): 011100101 hw(2) imm16(16) Rd(5)
        if (insn & 0x7F800000) == 0x72800000:
            rd = insn & 0x1F
            imm16 = (insn >> 5) & 0xFFFF
            hw = (insn >> 21) & 0x3
            cur = regs.get(rd, 0)
            mask = ~(0xFFFF << (hw * 16)) & 0xFFFFFFFF
            regs[rd] = (cur & mask) | (imm16 << (hw * 16))
            continue

        # MOVN Wd, #imm16, LSL #(hw*16): 000100101 hw(2) imm16(16) Rd(5)
        if (insn & 0x7F800000) == 0x12800000:
            rd = insn & 0x1F
            imm16 = (insn >> 5) & 0xFFFF
            hw = (insn >> 21) & 0x3
            regs[rd] = (~(imm16 << (hw * 16))) & 0xFFFFFFFF
            continue

        # ORR Wd, WZR, Wm (MOV Wd, Wm): 00101010000 Rm(5) 000000 11111 Rd(5)
        if (insn & 0x7FE0FFE0) == 0x2A0003E0:
            rd = insn & 0x1F
            rm = (insn >> 16) & 0x1F
            if rm in regs:
                regs[rd] = regs[rm]
            else:
                regs.pop(rd, None)
            continue

        # Any LDR/AND/ORR writing w1..w3 invalidates constant tracking for that reg
        rd = insn & 0x1F
        if rd in (1, 2, 3):
            # Ignore branches/stores that don't write Rd
            top = insn >> 24
            if top not in (0x54, 0x14, 0x17, 0xB4, 0xB5, 0x34, 0x35, 0x36, 0x37, 0xB9, 0xF9, 0xA9):
                regs.pop(rd, None)

    # 1) Find patch_key: MmdPhyWrite(31, 0xa436, 0x8024) followed by MmdPhyWrite(31, 0xa438, key)
    patch_key = None
    for i in range(len(events) - 1):
        t0, m0, r0, v0 = events[i]
        t1, m1, r1, v1 = events[i + 1]
        if (t0 == "MmdPhyWrite" and m0 == 31 and r0 == 0xA436 and v0 == 0x8024 and
                t1 == "MmdPhyWrite" and m1 == 31 and r1 == 0xA438 and v1 is not None and v1 != 0):
            patch_key = v1
            break
    if patch_key is None:
        raise ValueError("Could not locate Patch RAM unlock key (31.0x8024) in Rtl8226b_phy_init")

    # 2) Find patch-exit wait: Rtl8226b_wait_for_bit*(w1=0xb800, w2=0x40, w3=0)
    exit_idx = None
    for i, (t, w1, w2, w3) in enumerate(events):
        if t.startswith("Rtl8226b_wait_for_bit") and w1 == 0xB800 and w2 == 0x40 and w3 == 0:
            exit_idx = i
            break
    if exit_idx is None:
        raise ValueError("Could not locate patch-exit poll (0xb800 BIT(6)==0) in Rtl8226b_phy_init")

    # 3) Collect post-patch MmdPhyWrite calls up to version stamp (31, 0xa436, 0x801e)
    post_mmd31 = []
    post_mmd30 = []
    patch_ver = None
    i = exit_idx + 1
    while i < len(events):
        t, mmd, reg, val = events[i]
        if t == "MmdPhyWrite" and mmd == 31 and reg == 0xA436 and val == 0x801E:
            if i + 1 < len(events):
                t1, m1, r1, v1 = events[i + 1]
                if t1 == "MmdPhyWrite" and m1 == 31 and r1 == 0xA438 and v1 is not None:
                    patch_ver = v1
            break
        if t == "MmdPhyWrite" and mmd in (30, 31) and reg is not None and val is not None:
            if mmd == 31:
                post_mmd31.append((reg, val))
            else:
                post_mmd30.append((reg, val))
        i += 1

    if patch_ver is None or patch_ver == 0:
        raise ValueError("Could not locate stamped patch version (31.0x801e) in Rtl8226b_phy_init")

    return patch_ver, patch_key, post_mmd31, post_mmd30


def build_firmware_blob(patch_ver, patch_key, stage1, stage2, post_mmd31, post_mmd30) -> bytes:
    payload = bytearray()
    for tbl in (stage1, stage2, post_mmd31, post_mmd30):
        for reg, val in tbl:
            payload += struct.pack(ENTRY_FMT, reg, val)
    crc = zlib.crc32(payload) & 0xFFFFFFFF
    hdr = struct.pack(
        HDR_FMT,
        FW_MAGIC,
        FW_FMT_VER,
        patch_ver,
        RTL_8221B_VB_CG_PHY_ID,
        patch_key,
        0,  # flags
        len(stage1),
        len(stage2),
        len(post_mmd31),
        len(post_mmd30),
        crc,
    )
    return hdr + bytes(payload)


def verify_firmware_blob(path: str):
    blob = open(path, "rb").read()
    if len(blob) < HDR_SIZE:
        raise ValueError(f"File too small ({len(blob)} < {HDR_SIZE} bytes)")
    (
        magic, fmt_ver, patch_ver, phy_id, patch_key, flags,
        s1_cnt, s2_cnt, p31_cnt, p30_cnt, crc_hdr
    ) = struct.unpack_from(HDR_FMT, blob, 0)
    if magic != FW_MAGIC:
        raise ValueError(f"Bad magic: 0x{magic:08x} (expected 0x{FW_MAGIC:08x})")
    if fmt_ver != FW_FMT_VER:
        raise ValueError(f"Unsupported format version: {fmt_ver}")
    if flags != 0:
        raise ValueError(f"Non-zero reserved flags: 0x{flags:04x}")
    expected_len = HDR_SIZE + (s1_cnt + s2_cnt + p31_cnt + p30_cnt) * 4
    if len(blob) != expected_len:
        raise ValueError(f"Length mismatch: got {len(blob)}, expected {expected_len}")
    crc_calc = zlib.crc32(blob[HDR_SIZE:]) & 0xFFFFFFFF
    if crc_calc != crc_hdr:
        raise ValueError(f"CRC32 mismatch: header=0x{crc_hdr:08x}, calc=0x{crc_calc:08x}")
    print(
        f"OK: {path} ({len(blob)} bytes) | phy_id=0x{phy_id:08x} "
        f"patch_ver=0x{patch_ver:04x} key=0x{patch_key:04x} "
        f"stage1={s1_cnt} stage2={s2_cnt} post_mmd31={p31_cnt} post_mmd30={p30_cnt} "
        f"crc32=0x{crc_hdr:08x}"
    )


def main():
    ap = argparse.ArgumentParser(
        description="Extract RTL8221B-VB-CG OEM PHY SRAM patch firmware from ZTE rlt8226b.ko"
    )
    ap.add_argument("input", help="Path to OEM rlt8226b.ko (or firmware .bin with --verify)")
    ap.add_argument("-o", "--output", default="rtl8221b-vb-cg-patch.bin",
                    help="Output firmware path (default: rtl8221b-vb-cg-patch.bin)")
    ap.add_argument("--verify", action="store_true",
                    help="Verify an existing rtl8221b-vb-cg-patch.bin file instead of extracting")
    args = ap.parse_args()

    if args.verify:
        verify_firmware_blob(args.input)
        return 0

    data = open(args.input, "rb").read()
    sections, sec_by_name, syms_by_idx, syms_by_name = parse_elf64(data)
    rodata = sec_by_name[".rodata"]

    stage1 = []
    for name in STAGE1_SYMS:
        if name not in syms_by_name:
            raise ValueError(f"Missing required symbol {name} in {args.input}")
        stage1.extend(extract_ramcode_symbol(data, rodata, syms_by_name[name]))

    stage2 = []
    for name in STAGE2_SYMS:
        if name not in syms_by_name:
            raise ValueError(f"Missing required symbol {name} in {args.input}")
        stage2.extend(extract_ramcode_symbol(data, rodata, syms_by_name[name]))

    patch_ver, patch_key, post_mmd31, post_mmd30 = extract_phy_init_writes(
        data, sections, sec_by_name, syms_by_idx, syms_by_name
    )

    blob = build_firmware_blob(patch_ver, patch_key, stage1, stage2, post_mmd31, post_mmd30)
    out_dir = os.path.dirname(os.path.abspath(args.output))
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)
    with open(args.output, "wb") as f:
        f.write(blob)

    verify_firmware_blob(args.output)
    return 0


if __name__ == "__main__":
    sys.exit(main())
