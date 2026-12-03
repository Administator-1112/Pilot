#!/usr/bin/env python3
"""Generate a camera-specific C macro/config header from a Pilot CP target JSON."""

from __future__ import annotations

import argparse
import json
import struct
from pathlib import Path


def parse_u32(val: int | str) -> int:
    if isinstance(val, int):
        return val & 0xFFFFFFFF
    return int(val, 0) & 0xFFFFFFFF


def enc_thumb2_branch(src_va: int, dst_va: int, kind: str) -> bytes:
    """Encode Thumb-2 B.W ('bw'), BL ('bl'), or BLX ('blx')."""
    if kind == "blx":
        if dst_va & 3:
            raise ValueError(f"BLX target must be 4-byte aligned: {dst_va:#x}")
        base_pc = (src_va + 4) & ~3
        offset = dst_va - base_pc
        if not (-(1 << 24) <= offset < (1 << 24)) or (offset & 3):
            raise ValueError(f"BLX out of range: {src_va:#x} -> {dst_va:#x}")
        s = (offset >> 24) & 1
        i1 = (offset >> 23) & 1
        i2 = (offset >> 22) & 1
        j1 = (~(i1 ^ s)) & 1
        j2 = (~(i2 ^ s)) & 1
        imm10h = (offset >> 12) & 0x3FF
        imm10l = (offset >> 2) & 0x3FF
        hw1 = 0xF000 | (s << 10) | imm10h
        hw2 = 0xC000 | (j1 << 13) | (j2 << 11) | (imm10l << 1)
        return struct.pack("<HH", hw1, hw2)

    if kind not in ("bw", "bl"):
        raise ValueError(f"Unknown branch kind: {kind}")
    offset = dst_va - (src_va + 4)
    if not (-(1 << 24) <= offset < (1 << 24)) or (offset & 1):
        raise ValueError(f"Branch out of range: {src_va:#x} -> {dst_va:#x}")
    s = (offset >> 24) & 1
    i1 = (offset >> 23) & 1
    i2 = (offset >> 22) & 1
    j1 = (~(i1 ^ s)) & 1
    j2 = (~(i2 ^ s)) & 1
    imm10 = (offset >> 12) & 0x3FF
    imm11 = (offset >> 1) & 0x7FF
    hw1 = 0xF000 | (s << 10) | imm10
    hw2 = (0xD000 if kind == "bl" else 0x9000) | (j1 << 13) | (j2 << 11) | imm11
    return struct.pack("<HH", hw1, hw2)


def enc_thumb_bic_imm(rd: int, rn: int, imm32: int) -> bytes:
    """Encode Thumb-2 BIC.W Rd, Rn, #const for single-byte/rotated immediates."""
    # Try simple unrotated 8-bit immediate first (i=0, imm3=0, imm8=imm32)
    if 0 <= imm32 <= 0xFF:
        hw1 = 0xF020 | rn
        hw2 = (rd << 8) | imm32
        return struct.pack("<HH", hw1, hw2)
    raise ValueError(f"Unsupported BIC immediate {imm32:#x} in compact stub")


def build_rodata_unlock_stub(cfg: dict) -> tuple[bytes, bytes]:
    uipc = cfg["uipc_v4"]
    ro = cfg["rodata_unlock"]
    stub_va = parse_u32(ro["stub_va"])
    l1_start = parse_u32(ro["l1_start_va"])
    l1_count = int(ro["l1_count"])
    clear_mask = parse_u32(ro["clear_mask"])
    trig_site = parse_u32(uipc["trigger_site_va"])
    callee = parse_u32(uipc["trigger_callee_va"])
    callee_thumb = bool(uipc.get("trigger_callee_is_thumb", False))

    if stub_va & 3:
        raise ValueError(f"stub_va must be 4-byte aligned: {stub_va:#x}")
    if not (1 <= l1_count <= 255):
        raise ValueError(f"Invalid l1_count: {l1_count}")

    code = bytearray()
    # +0: push {r0, r1, r2, r3, r4, lr}
    code += struct.pack("<H", 0xB51F)
    # +2: mrs r4, cpsr
    code += struct.pack("<HH", 0xF3EF, 0x8400)
    # +6: cpsid i
    code += struct.pack("<H", 0xB672)
    # +8: ldr r0, [pc, #imm]  (patch placeholder)
    ldr_off = len(code)
    code += struct.pack("<H", 0x4800)
    # +10: movs r1, #l1_count
    code += struct.pack("<H", 0x2100 | l1_count)
    # +12: loop:
    loop_off = len(code)
    code += struct.pack("<H", 0x6803)                   # ldr r3, [r0]
    code += enc_thumb_bic_imm(3, 3, clear_mask)         # bic.w r3, r3, #clear_mask
    code += struct.pack("<H", 0x6003)                   # str r3, [r0]
    code += struct.pack("<H", 0x3004)                   # adds r0, #4
    code += struct.pack("<H", 0x3901)                   # subs r1, #1
    bne_off = len(code)
    rel_words = (loop_off - (bne_off + 4)) // 2
    code += struct.pack("<H", 0xD100 | (rel_words & 0xFF))  # bne loop
    # After loop, r1 == 0!
    code += struct.pack("<HH", 0xF3BF, 0x8F4F)          # dsb sy
    code += struct.pack("<HH", 0xEE08, 0x1F13)          # mcr p15, 0, r1, c8, c3, 0 (TLBIALLIS)
    code += struct.pack("<HH", 0xF3BF, 0x8F4F)          # dsb sy
    code += struct.pack("<HH", 0xF3BF, 0x8F6F)          # isb sy
    code += struct.pack("<HH", 0xF384, 0x8900)          # msr cpsr_c, r4
    code += struct.pack("<HH", 0xE89D, 0x001F)          # ldmia sp, {r0..r4}
    code += enc_thumb2_branch(stub_va + len(code), callee, "bl" if callee_thumb else "blx")
    code += struct.pack("<H", 0xB005)                   # add sp, #20
    code += struct.pack("<H", 0xBD00)                   # pop {pc}

    while (stub_va + len(code)) & 3:
        code += struct.pack("<H", 0xBF00)               # nop

    lit_off = len(code)
    code += struct.pack("<I", l1_start)

    ldr_pc = (stub_va + ldr_off + 4) & ~3
    imm8 = (stub_va + lit_off - ldr_pc) // 4
    if not (0 <= imm8 <= 255):
        raise ValueError(f"Literal pool offset out of range: {imm8}")
    struct.pack_into("<H", code, ldr_off, 0x4800 | imm8)

    trig_bl = enc_thumb2_branch(trig_site, stub_va, "bl")
    return bytes(code), trig_bl


def fmt_hex_array(b: bytes, indent: int = 8) -> str:
    parts = [f"0x{x:02X}u" for x in b]
    lines = []
    for i in range(0, len(parts), 12):
        lines.append(" " * indent + ", ".join(parts[i:i + 12]))
    return ",\n".join(lines)


def generate_header(json_path: Path, out_path: Path) -> None:
    cfg = json.loads(json_path.read_text(encoding="utf-8"))
    tid = cfg["target_id"]
    tid_upper = tid.upper()
    uipc = cfg["uipc_v4"]
    ro = cfg["rodata_unlock"]
    code_caves = cfg["code_caves"]
    state_caves = cfg["state_caves"]

    trig_orig = bytes.fromhex(uipc["trigger_orig_hex"])
    if len(trig_orig) != 4:
        raise ValueError("trigger_orig_hex must be 4 bytes")

    if ro.get("enabled", False):
        stub_bytes, trig_bl = build_rodata_unlock_stub(cfg)
    else:
        stub_bytes, trig_bl = b"", b"\x00\x00\x00\x00"

    if len(stub_bytes) > int(uipc["scratch_size"]):
        raise ValueError(f"Unlock stub {len(stub_bytes)} B exceeds scratch_size {uipc['scratch_size']}")

    l1_count = int(ro["l1_count"]) if ro.get("enabled", False) else 0
    exp_before = [parse_u32(x) for x in ro.get("expected_before", [])]
    exp_after = [parse_u32(x) for x in ro.get("expected_after", [])]

    lines = [
        f"/* Auto-generated from {json_path.name} by gen_cp_target.py - DO NOT EDIT BY HAND */",
        f"#ifndef PILOT_CP_TARGET_{tid_upper}_H",
        f"#define PILOT_CP_TARGET_{tid_upper}_H",
        "",
        '#include "pilot_cpmem_alloc.h"',
        "",
        f'#define PILOT_CP_TARGET_{tid_upper}_ID "{tid}"',
        f'#define PILOT_CP_TARGET_{tid_upper}_SHA256 "{cfg["cp_image_sha256"]}"',
        f'#define PILOT_CP_TARGET_{tid_upper}_CODE_CAVE_COUNT {len(code_caves)}u',
        f'#define PILOT_CP_TARGET_{tid_upper}_STATE_CAVE_COUNT {len(state_caves)}u',
        "",
        f"static const PilotCpCaveRange kPilotCpCodeCaves_{tid}[] = {{",
    ]
    for c in code_caves:
        s_va = parse_u32(c["start_va"])
        e_va = parse_u32(c["end_va"])
        req_ro = 1 if c.get("requires_rodata_unlock", False) else 0
        lines.append(
            f'    {{ 0x{s_va:08X}u, 0x{e_va:08X}u, {req_ro}u, "{c["name"]}" }}, /* {e_va - s_va} B */'
        )
    lines += [
        "};",
        "",
        f"static const PilotCpCaveRange kPilotCpStateCaves_{tid}[] = {{",
    ]
    for c in state_caves:
        s_va = parse_u32(c["start_va"])
        e_va = parse_u32(c["end_va"])
        lines.append(
            f'    {{ 0x{s_va:08X}u, 0x{e_va:08X}u, 0u, "{c["name"]}" }}, /* {e_va - s_va} B */'
        )
    lines += [
        "};",
        "",
        f"static const uint8_t kPilotCpUnlockStub_{tid}[{max(1, len(stub_bytes))}] = {{",
        fmt_hex_array(stub_bytes if stub_bytes else b"\x00"),
        "};",
        "",
        f"static const PilotCpTargetConfig kPilotCpTarget_{tid} = {{",
        f'    .target_id = "{tid}",',
        f'    .model = "{cfg["model"]}",',
        f'    .firmware = "{cfg["firmware"]}",',
        f'    .cp_base_va = 0x{parse_u32(cfg["cp_base_va"]):08X}u,',
        f'    .uipc_hook_site_va = 0x{parse_u32(uipc["hook_site_va"]):08X}u,',
        f'    .uipc_handler_va = 0x{parse_u32(uipc["handler_va"]):08X}u,',
        f'    .uipc_status_slot_va = 0x{parse_u32(uipc["status_slot_va"]):08X}u,',
        f'    .uipc_scratch_va = 0x{parse_u32(uipc["scratch_va"]):08X}u,',
        f'    .uipc_scratch_size = {int(uipc["scratch_size"])}u,',
        f'    .trigger_site_va = 0x{parse_u32(uipc["trigger_site_va"]):08X}u,',
        f'    .trigger_orig_bytes = {{ 0x{trig_orig[0]:02X}u, 0x{trig_orig[1]:02X}u, 0x{trig_orig[2]:02X}u, 0x{trig_orig[3]:02X}u }},',
        f'    .trigger_patch_bytes = {{ 0x{trig_bl[0]:02X}u, 0x{trig_bl[1]:02X}u, 0x{trig_bl[2]:02X}u, 0x{trig_bl[3]:02X}u }},',
        f'    .rodata_unlock_enabled = {1 if ro.get("enabled", False) else 0}u,',
        f'    .rodata_stub_va = 0x{parse_u32(ro["stub_va"]) if ro.get("enabled", False) else 0:08X}u,',
        f'    .rodata_stub_len = {len(stub_bytes)}u,',
        f'    .rodata_stub_bytes = kPilotCpUnlockStub_{tid},',
        f'    .rodata_l1_start_va = 0x{parse_u32(ro["l1_start_va"]) if ro.get("enabled", False) else 0:08X}u,',
        f'    .rodata_l1_count = {l1_count}u,',
        f'    .rodata_clear_mask = 0x{parse_u32(ro["clear_mask"]) if ro.get("enabled", False) else 0:08X}u,',
        f'    .code_caves = kPilotCpCodeCaves_{tid},',
        f'    .code_cave_count = {len(code_caves)}u,',
        f'    .state_caves = kPilotCpStateCaves_{tid},',
        f'    .state_cave_count = {len(state_caves)}u,',
        "};",
        "",
        "#endif",
        "",
    ]
    out_path.write_text("\n".join(lines), encoding="utf-8")
    print(f"Generated {out_path} (unlock_stub={len(stub_bytes)}B, code_caves={len(code_caves)}, state_caves={len(state_caves)})")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("json_path", type=Path)
    ap.add_argument("out_path", type=Path)
    args = ap.parse_args()
    generate_header(args.json_path, args.out_path)


if __name__ == "__main__":
    main()
